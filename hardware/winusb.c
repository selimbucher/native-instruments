/*
 * winusb.dll for Wine, next to NI's Hardware Connection Service, in place of
 * Wine's stub. The transfers are niwinusb.sys's (niwinusb.h). Only what the
 * service imports.
 *
 * Of the pipe policies only PIPE_TRANSFER_TIMEOUT, and only for calls without
 * an OVERLAPPED, the only ones the service gives a timeout.
 *
 * No CRT, see Makefile. Messages go to OutputDebugString (WINEDEBUG=warn+seh).
 */

#include <windows.h>
#include <winusb.h>
#include "niwinusb.h"

struct usb_interface
{
    HANDLE file;
    UCHAR number;                       /* of the USB interface */
    USB_CONFIGURATION_DESCRIPTOR *config;
    ULONG timeouts[32];                 /* ms by pipe, 0 for none */
};

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

static void log_line(const char *fmt, ...)
{
    char buf[512];
    va_list args;

    va_start(args, fmt);
    wvsprintfA(buf, fmt, args);
    va_end(args);
    OutputDebugStringA(buf);
}

/* pipe ids are endpoint addresses, 0x01-0x0f out and 0x81-0x8f in */
static ULONG *timeout_of(struct usb_interface *iface, UCHAR pipe)
{
    return &iface->timeouts[(pipe & 0x0f) | (pipe & 0x80) >> 3];
}

/* A driver request. Without an OVERLAPPED it is waited for, at most timeout
 * ms (0 for no limit), and cancelled when that runs out. */
static BOOL request(struct usb_interface *iface, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len,
                    DWORD timeout, ULONG *transferred, OVERLAPPED *overlapped)
{
    OVERLAPPED own = {0};
    BOOL ok, timed_out = FALSE;
    DWORD len = 0;
    HANDLE event;

    if (overlapped) return DeviceIoControl(iface->file, code, in, in_len, out, out_len, transferred, overlapped);

    if (!(event = CreateEventW(NULL, TRUE, FALSE, NULL))) return FALSE;
    /* the low bit keeps the completion off a completion port of the handle */
    own.hEvent = (HANDLE)((ULONG_PTR)event | 1);
    ok = DeviceIoControl(iface->file, code, in, in_len, out, out_len, &len, &own);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
    {
        if (WaitForSingleObject(event, timeout ? timeout : INFINITE) == WAIT_TIMEOUT)
        {
            CancelIoEx(iface->file, &own);
            timed_out = TRUE;
        }
        ok = GetOverlappedResult(iface->file, &own, &len, TRUE);
        if (!ok && timed_out && GetLastError() == ERROR_OPERATION_ABORTED) SetLastError(ERROR_SEM_TIMEOUT);
    }
    CloseHandle(event);
    if (transferred) *transferred = ok ? len : 0;
    return ok;
}

static BOOL get_descriptor(struct usb_interface *iface, UCHAR type, UCHAR index, USHORT language,
                           void *buffer, ULONG size, ULONG *len)
{
    struct niwinusb_descriptor in = {type, index, language};

    return request(iface, IOCTL_NIWINUSB_GET_DESCRIPTOR, &in, sizeof(in), buffer, size, 0, len, NULL);
}

static BOOL read_config(struct usb_interface *iface)
{
    USB_CONFIGURATION_DESCRIPTOR header;
    ULONG len;

    if (!get_descriptor(iface, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, &header, sizeof(header), &len))
        return FALSE;
    if (len < sizeof(header) || !(iface->config = HeapAlloc(GetProcessHeap(), 0, header.wTotalLength)))
    {
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    if (!get_descriptor(iface, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, iface->config, header.wTotalLength, &len))
        return FALSE;
    if (len < header.wTotalLength)
    {
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }
    return TRUE;
}

/* the interface's alternate setting at index (not its number) */
static USB_INTERFACE_DESCRIPTOR *find_setting(struct usb_interface *iface, UCHAR index)
{
    UCHAR *p = (UCHAR *)iface->config, *end = p + iface->config->wTotalLength;
    USB_INTERFACE_DESCRIPTOR *d;

    for (; p + 2 <= end && p[0] && p + p[0] <= end; p += p[0])
    {
        d = (USB_INTERFACE_DESCRIPTOR *)p;
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE && d->bInterfaceNumber == iface->number && !index--)
            return d;
    }
    return NULL;
}

/* the setting's endpoint at index, up to the next interface descriptor */
static USB_ENDPOINT_DESCRIPTOR *find_endpoint(struct usb_interface *iface, USB_INTERFACE_DESCRIPTOR *setting,
                                              UCHAR index)
{
    UCHAR *end = (UCHAR *)iface->config + iface->config->wTotalLength;
    UCHAR *p = (UCHAR *)setting + setting->bLength;

    for (; p + 2 <= end && p[0] && p + p[0] <= end && p[1] != USB_INTERFACE_DESCRIPTOR_TYPE; p += p[0])
        if (p[1] == USB_ENDPOINT_DESCRIPTOR_TYPE && !index--) return (USB_ENDPOINT_DESCRIPTOR *)p;
    return NULL;
}

__declspec(dllexport) BOOL WINAPI WinUsb_Initialize(HANDLE file, WINUSB_INTERFACE_HANDLE *handle)
{
    struct usb_interface *iface;
    ULONG len;

    if (!(iface = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*iface))))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    iface->file = file;
    if (!request(iface, IOCTL_NIWINUSB_INTERFACE, NULL, 0, &iface->number, 1, 0, &len, NULL)
        || !read_config(iface))
    {
        log_line("winusb: no interface on handle %p, error %lu\n", file, GetLastError());
        HeapFree(GetProcessHeap(), 0, iface->config);
        HeapFree(GetProcessHeap(), 0, iface);
        return FALSE;
    }
    log_line("winusb: handle %p, interface %u\n", file, iface->number);
    *handle = iface;
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI WinUsb_Free(WINUSB_INTERFACE_HANDLE handle)
{
    struct usb_interface *iface = handle;

    if (!iface) return TRUE;
    HeapFree(GetProcessHeap(), 0, iface->config);
    HeapFree(GetProcessHeap(), 0, iface);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI WinUsb_GetDescriptor(WINUSB_INTERFACE_HANDLE handle, UCHAR type, UCHAR index,
        USHORT language, UCHAR *buffer, ULONG size, ULONG *len)
{
    return get_descriptor(handle, type, index, language, buffer, size, len);
}

__declspec(dllexport) BOOL WINAPI WinUsb_QueryInterfaceSettings(WINUSB_INTERFACE_HANDLE handle, UCHAR setting,
        USB_INTERFACE_DESCRIPTOR *descriptor)
{
    USB_INTERFACE_DESCRIPTOR *found;

    if (!(found = find_setting(handle, setting)))
    {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    memcpy(descriptor, found, sizeof(*descriptor));
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI WinUsb_QueryPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR setting, UCHAR index,
        WINUSB_PIPE_INFORMATION *info)
{
    USB_INTERFACE_DESCRIPTOR *found;
    USB_ENDPOINT_DESCRIPTOR *endpoint;

    if (!(found = find_setting(handle, setting)) || !(endpoint = find_endpoint(handle, found, index)))
    {
        SetLastError(ERROR_NO_MORE_ITEMS);
        return FALSE;
    }
    info->PipeType = endpoint->bmAttributes & USB_ENDPOINT_TYPE_MASK;
    info->PipeId = endpoint->bEndpointAddress;
    info->MaximumPacketSize = endpoint->wMaxPacketSize;
    info->Interval = endpoint->bInterval;
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, ULONG type,
        ULONG size, void *value)
{
    if (type == PIPE_TRANSFER_TIMEOUT && size == sizeof(ULONG))
    {
        *timeout_of(handle, pipe) = *(ULONG *)value;
        log_line("winusb: pipe %#x times out after %lu ms\n", pipe, *(ULONG *)value);
        return TRUE;
    }
    log_line("winusb: pipe %#x: policy %lu not supported\n", pipe, type);
    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}

__declspec(dllexport) BOOL WINAPI WinUsb_ReadPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, UCHAR *buffer,
        ULONG size, ULONG *len, OVERLAPPED *overlapped)
{
    return request(handle, IOCTL_NIWINUSB_READ, &pipe, 1, buffer, size, *timeout_of(handle, pipe), len, overlapped);
}

/* The driver gets the input when the request starts, so it can be freed
 * before an overlapped write is done. */
__declspec(dllexport) BOOL WINAPI WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe, UCHAR *buffer,
        ULONG size, ULONG *len, OVERLAPPED *overlapped)
{
    UCHAR *in;
    BOOL ok;

    if (!(in = HeapAlloc(GetProcessHeap(), 0, size + 1)))
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    in[0] = pipe;
    memcpy(in + 1, buffer, size);
    ok = request(handle, IOCTL_NIWINUSB_WRITE, in, size + 1, NULL, 0, *timeout_of(handle, pipe), len, overlapped);
    HeapFree(GetProcessHeap(), 0, in);
    return ok;
}

__declspec(dllexport) BOOL WINAPI WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE handle, UCHAR pipe)
{
    return request(handle, IOCTL_NIWINUSB_ABORT, &pipe, 1, NULL, 0, 0, NULL, NULL);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
