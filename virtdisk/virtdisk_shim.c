/*
 * ni-wine virtdisk shim: a virtdisk.dll for the NTK daemon, so Native Access
 * can install products shipped as .iso images.
 *
 * The daemon mounts an image with OpenVirtualDisk + AttachVirtualDisk, looks
 * for the volume whose device reports the product id "Virtual DVD-ROM" and
 * the device number GetVirtualDiskPhysicalPath returned (\\.\CDROM<n>), runs
 * the installer from it and calls DetachVirtualDisk. Wine's virtdisk.dll is
 * stubs only, so the mount fails.
 *
 * AttachVirtualDisk has ni-wine unpack the image (the hook) and makes the
 * folder a drive through Wine's mount manager. A fixed disk, because Wine
 * opens CD-ROM drives through their Linux device node and a folder has none.
 * The daemon's DeviceIoControl import is redirected so that these drives,
 * and only these, answer like an attached ISO on Windows. DetachVirtualDisk
 * removes the drive and has ni-wine delete the files. The other exports fail
 * like Wine's.
 *
 * Loaded by NTKDaemon.exe only (DllOverride for that exe, the DLL sits next
 * to it). No CRT, imports kernel32 and user32 (wsprintf) only.
 *
 * Config file (virtdisk_shim.cfg next to the DLL, one `key=value` per line):
 *   hook=<unix path>     run as `hook attach|detach <token> <image>`
 *   results=<win path>   folder the hook writes virtdisk-<token>.result to:
 *                        "OK <unix dir>" after attach, "OK" after detach,
 *                        an error message otherwise
 *   log=<win path>       append-only log (optional)
 *   timeout=<seconds>    how long to wait for an attach (default 3600)
 * Without a config file every call fails like Wine's stubs.
 */

#include <stdarg.h>
#include <windows.h>
#include <winioctl.h>

/* Lets ni-wine recognise the file without loading it (see isomount.py). */
const char g_ident[] = "ni-wine-virtdisk-shim/1";

/* Wine's mount manager (include/ddk/mountmgr.h) */
#define IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE \
    CTL_CODE(0x6d, 32, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

struct mountmgr_unix_drive {
    ULONG size;
    ULONG type;
    ULONG fs_type;
    DWORD serial;
    ULONGLONG unix_dev;
    WCHAR letter;
    USHORT mount_point_offset;
    USHORT device_offset;
    USHORT label_offset;
};

#define MAX_DISKS 8
#define CFG_MAX 4096
#define UNIX_PATH_MAX 2048
#define DETACH_TIMEOUT 600
/* SCSI peripheral device type of a CD/DVD drive */
#define SCSI_CDROM 5
/* g_disks[i] shows up as CD-ROM number VIRTUAL_CDROM + i, clear of the real ones */
#define VIRTUAL_CDROM 1000

struct disk {
    HANDLE handle;                      /* what OpenVirtualDisk returned, NULL = free slot */
    WCHAR image[MAX_PATH];
    char token[32];                     /* names this disk's files for the hook */
    char unix_dir[UNIX_PATH_MAX];       /* where the hook unpacked the image */
    WCHAR letter;                       /* drive letter while attached */
    STORAGE_DEVICE_NUMBER wine_number;  /* what Wine reports for that drive */
};

typedef BOOL (WINAPI *ioctl_fn)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD,
                                LPOVERLAPPED);

static struct disk g_disks[MAX_DISKS];
static CRITICAL_SECTION g_lock;    /* the slot table, held briefly */
static CRITICAL_SECTION g_attach;  /* one attach/detach at a time, held across the hook */
static char g_dir[MAX_PATH];
static char g_cfg[CFG_MAX];
static const char *g_hook;
static const char *g_results;
static const char *g_log;
static DWORD g_timeout = 3600;
static LONG g_opened;
static ioctl_fn g_real_ioctl;
static BOOL g_hooked;

/* --- freestanding helpers (no CRT) ----------------------------------------- */

/* gcc emits memset/memcpy calls even when freestanding; supply them. */
void *memset(void *dst, int value, size_t count)
{
    unsigned char *d = dst;
    while (count--) *d++ = (unsigned char)value;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t count)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (count--) *d++ = *s++;
    return dst;
}

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void scat(char *dst, int cap, const char *src)
{
    int n = slen(dst), i = 0;
    while (src[i] && n + 1 < cap) dst[n++] = src[i++];
    dst[n] = 0;
}

static void wcat(WCHAR *dst, int cap, const WCHAR *src)
{
    int n = lstrlenW(dst), i = 0;
    while (src[i] && n + 1 < cap) dst[n++] = src[i++];
    dst[n] = 0;
}

static void wcat_utf8(WCHAR *dst, int cap, const char *src)
{
    int n = lstrlenW(dst);
    if (n + 1 >= cap) return;
    if (!MultiByteToWideChar(CP_UTF8, 0, src, -1, dst + n, cap - n)) dst[n] = 0;
}

static const char *utf8(const WCHAR *text, char *buffer, int size)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, size, NULL, NULL)) buffer[0] = 0;
    return buffer;
}

/* wsprintf formatting, a line is cut at 1024 characters */
static void logline(const char *format, ...)
{
    char line[1100];
    SYSTEMTIME t;
    va_list args;
    HANDLE log;
    DWORD written;
    int n;

    if (!g_log) return;
    GetLocalTime(&t);
    n = wsprintfA(line, "%04d-%02d-%02d %02d:%02d:%02d virtdisk-shim: ",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_start(args, format);
    n += wvsprintfA(line + n, format, args);
    va_end(args);
    if (n > (int)sizeof line - 3) n = sizeof line - 3;
    line[n++] = '\r';
    line[n++] = '\n';

    log = CreateFileA(g_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) return;
    WriteFile(log, line, n, &written, NULL);
    CloseHandle(log);
}

/* --- configuration --------------------------------------------------------- */

static void load_config(void)
{
    char path[MAX_PATH] = "";
    HANDLE file;
    DWORD got = 0;
    char *p;

    scat(path, sizeof path, g_dir);
    scat(path, sizeof path, "virtdisk_shim.cfg");
    file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    ReadFile(file, g_cfg, CFG_MAX - 1, &got, NULL);
    CloseHandle(file);
    g_cfg[got] = 0;

    for (p = g_cfg; *p; ) {
        char *line = p, *value, *end;
        while (*p && *p != '\n') p++;
        end = p;
        if (*p) *p++ = 0;
        while (end > line && (end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
        if (!*line || *line == '#') continue;
        value = line;
        while (*value && *value != '=') value++;
        if (!*value) continue;
        *value++ = 0;

        if (!lstrcmpA(line, "hook")) {
            g_hook = value;
        } else if (!lstrcmpA(line, "results")) {
            g_results = value;
        } else if (!lstrcmpA(line, "log")) {
            g_log = value;
        } else if (!lstrcmpA(line, "timeout")) {
            DWORD seconds = 0;
            while (*value >= '0' && *value <= '9') seconds = seconds * 10 + (*value++ - '0');
            if (seconds) g_timeout = seconds;
        }
    }
}

/* --- the hook -------------------------------------------------------------- */

static BOOL start_hook(const char *verb, const char *token, const WCHAR *arg)
{
    WCHAR command[UNIX_PATH_MAX + MAX_PATH + 64] = L"start.exe /unix \"";
    char logged[1024];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    wcat_utf8(command, ARRAYSIZE(command), g_hook);
    wcat(command, ARRAYSIZE(command), L"\" ");
    wcat_utf8(command, ARRAYSIZE(command), verb);
    wcat(command, ARRAYSIZE(command), L" ");
    wcat_utf8(command, ARRAYSIZE(command), token);
    wcat(command, ARRAYSIZE(command), L" \"");
    wcat(command, ARRAYSIZE(command), arg);
    wcat(command, ARRAYSIZE(command), L"\"");
    logline("running hook: %s", utf8(command, logged, sizeof logged));

    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si,
                        &pi)) {
        logline("could not start the hook, error %lu", GetLastError());
        return FALSE;
    }
    WaitForSingleObject(pi.hProcess, 60000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

/* Waits for the result file and reads its first line into `answer`. */
static BOOL read_result(const WCHAR *path, DWORD timeout, char *answer, int size)
{
    DWORD waited = 0, got = 0;
    HANDLE file;

    for (;;) {
        file = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) break;
        if (waited >= timeout * 1000) return FALSE;
        Sleep(250);
        waited += 250;
    }
    ReadFile(file, answer, size - 1, &got, NULL);
    CloseHandle(file);
    DeleteFileW(path);
    answer[got] = 0;
    for (DWORD i = 0; i < got; i++) {
        if (answer[i] == '\r' || answer[i] == '\n') {
            answer[i] = 0;
            break;
        }
    }
    return TRUE;
}

/* Runs `hook <verb> <token> <arg>` and waits for its answer (`start /unix`
 * returns as soon as the script runs). TRUE for "OK", the rest of the line
 * goes to `detail` if given. */
static BOOL run_hook(const char *verb, const char *token, const WCHAR *arg, DWORD timeout,
                     char *detail, int detail_size)
{
    WCHAR result[MAX_PATH] = L"";
    char answer[UNIX_PATH_MAX + 8];
    BOOL ok;

    if (!g_hook || !g_results) {
        logline("no hook or results in virtdisk_shim.cfg, cannot %s", verb);
        return FALSE;
    }
    wcat_utf8(result, MAX_PATH, g_results);
    wcat(result, MAX_PATH, L"\\virtdisk-");
    wcat_utf8(result, MAX_PATH, token);
    wcat(result, MAX_PATH, L".result");
    DeleteFileW(result);

    if (!start_hook(verb, token, arg)) return FALSE;
    if (!read_result(result, timeout, answer, sizeof answer)) {
        logline("hook timed out: %s", verb);
        return FALSE;
    }
    logline("hook result: %s", answer);

    ok = answer[0] == 'O' && answer[1] == 'K' && (answer[2] == 0 || answer[2] == ' ');
    if (ok && detail) {
        detail[0] = 0;
        if (answer[2] == ' ') scat(detail, detail_size, answer + 3);
    }
    return ok;
}

static void delete_files(const struct disk *disk)
{
    run_hook("detach", disk->token, L"", DETACH_TIMEOUT, NULL, 0);
}

/* --- drives ---------------------------------------------------------------- */

static BOOL mountmgr_define(WCHAR letter, ULONG type, const char *unix_dir)
{
    char buffer[sizeof(struct mountmgr_unix_drive) + UNIX_PATH_MAX];
    struct mountmgr_unix_drive *drive = (struct mountmgr_unix_drive *)buffer;
    DWORD size = sizeof *drive, got;
    HANDLE manager;
    BOOL ok;

    memset(buffer, 0, sizeof buffer);
    drive->letter = letter;
    drive->type = type;
    if (unix_dir) {
        drive->mount_point_offset = sizeof *drive;
        scat(buffer + size, UNIX_PATH_MAX, unix_dir);
        size += slen(unix_dir) + 1;
    }
    drive->size = size;

    manager = CreateFileW(L"\\\\.\\MountPointManager", GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (manager == INVALID_HANDLE_VALUE) {
        logline("cannot open the mount manager, error %lu", GetLastError());
        return FALSE;
    }
    ok = DeviceIoControl(manager, IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE, buffer, size, NULL, 0,
                         &got, NULL);
    CloseHandle(manager);
    return ok;
}

static BOOL add_drive(WCHAR letter, const char *unix_dir)
{
    return mountmgr_define(letter, DRIVE_FIXED, unix_dir);
}

static BOOL remove_drive(WCHAR letter)
{
    return mountmgr_define(letter, DRIVE_NO_ROOT_DIR, NULL);
}

static WCHAR free_letter(void)
{
    DWORD used = GetLogicalDrives();
    for (int i = 'D' - 'A'; i <= 'Y' - 'A'; i++) {
        if (!(used & (1u << i))) return (WCHAR)('A' + i);
    }
    return 0;
}

/* Asks Wine (the real DeviceIoControl) for a device's number. */
static BOOL device_number(HANDLE device, STORAGE_DEVICE_NUMBER *number)
{
    DWORD got = 0;
    BOOL ok = g_real_ioctl(device, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, number,
                           sizeof *number, &got, NULL);
    return ok && got >= sizeof *number;
}

static BOOL drive_number(WCHAR letter, STORAGE_DEVICE_NUMBER *number)
{
    WCHAR path[] = L"\\\\.\\?:";
    HANDLE device;
    BOOL ok;

    path[4] = letter;
    device = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                         NULL);
    if (device == INVALID_HANDLE_VALUE) {
        logline("cannot open drive %c:, error %lu", (char)letter, GetLastError());
        return FALSE;
    }
    ok = device_number(device, number);
    if (!ok) logline("no device number for drive %c:, error %lu", (char)letter, GetLastError());
    CloseHandle(device);
    return ok;
}

/* --- what the daemon sees ------------------------------------------------- */

static BOOL same_device(const STORAGE_DEVICE_NUMBER *a, const STORAGE_DEVICE_NUMBER *b)
{
    return a->DeviceType == b->DeviceType && a->DeviceNumber == b->DeviceNumber
        && a->PartitionNumber == b->PartitionNumber;
}

/* Index of the attached disk whose drive `device` is, or -1. */
static int attached_disk(HANDLE device)
{
    STORAGE_DEVICE_NUMBER number;
    int found = -1;

    if (!device_number(device, &number)) return -1;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < MAX_DISKS; i++) {
        if (g_disks[i].letter && same_device(&g_disks[i].wine_number, &number)) found = i;
    }
    LeaveCriticalSection(&g_lock);
    return found;
}

static BOOL is_device_query(const void *in, DWORD in_size)
{
    const STORAGE_PROPERTY_QUERY *query = in;
    return query && in_size >= sizeof *query && query->PropertyId == StorageDeviceProperty
        && query->QueryType == PropertyStandardQuery;
}

/* IOCTL_STORAGE_QUERY_PROPERTY's answer for an attached ISO on Windows. */
static void describe_virtual_dvd(void *out, DWORD out_size, DWORD *returned)
{
    static const char vendor[] = "Msft    ", product[] = "Virtual DVD-ROM", revision[] = "1.0 ";
    STORAGE_DEVICE_DESCRIPTOR *descriptor = out;
    DWORD offset = sizeof *descriptor;
    DWORD need = offset + sizeof vendor + sizeof product + sizeof revision;

    if (!out) return;
    if (out_size < need) {
        /* a header-sized buffer asks how big the answer is */
        if (out_size >= sizeof(STORAGE_DESCRIPTOR_HEADER)) descriptor->Size = need;
        return;
    }
    memset(out, 0, need);
    descriptor->Version = sizeof *descriptor;
    descriptor->Size = need;
    descriptor->DeviceType = SCSI_CDROM;
    descriptor->RemovableMedia = TRUE;
    descriptor->BusType = BusTypeFileBackedVirtual;

    descriptor->VendorIdOffset = offset;
    memcpy((char *)out + offset, vendor, sizeof vendor);
    offset += sizeof vendor;
    descriptor->ProductIdOffset = offset;
    memcpy((char *)out + offset, product, sizeof product);
    offset += sizeof product;
    descriptor->ProductRevisionOffset = offset;
    memcpy((char *)out + offset, revision, sizeof revision);
    if (returned) *returned = need;
}

static void virtual_device_number(int disk, void *out, DWORD out_size, DWORD *returned)
{
    STORAGE_DEVICE_NUMBER *number = out;

    if (!out || out_size < sizeof *number) return;
    number->DeviceType = FILE_DEVICE_CD_ROM;
    number->DeviceNumber = VIRTUAL_CDROM + disk;
    number->PartitionNumber = ~0u;
    if (returned) *returned = sizeof *number;
}

static BOOL WINAPI daemon_ioctl(HANDLE device, DWORD code, LPVOID in, DWORD in_size,
                                LPVOID out, DWORD out_size, LPDWORD returned,
                                LPOVERLAPPED overlapped)
{
    BOOL ok = g_real_ioctl(device, code, in, in_size, out, out_size, returned, overlapped);

    if (!ok || overlapped) return ok;
    if (code == IOCTL_STORAGE_QUERY_PROPERTY) {
        if (is_device_query(in, in_size) && attached_disk(device) >= 0)
            describe_virtual_dvd(out, out_size, returned);
    } else if (code == IOCTL_STORAGE_GET_DEVICE_NUMBER) {
        int disk = attached_disk(device);
        if (disk >= 0) virtual_device_number(disk, out, out_size, returned);
    }
    return ok;
}

/* Points the exe's DeviceIoControl import at daemon_ioctl. Matches the import
 * slots by address, whichever DLL name the exe imports it by. */
static void hook_daemon_ioctl(void)
{
    BYTE *exe = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(exe + ((IMAGE_DOS_HEADER *)exe)->e_lfanew);
    IMAGE_DATA_DIRECTORY *imports =
        &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int patched = 0;

    if (g_hooked) return;
    g_hooked = TRUE;
    if (!imports->VirtualAddress) return;

    for (IMAGE_IMPORT_DESCRIPTOR *dll = (IMAGE_IMPORT_DESCRIPTOR *)(exe + imports->VirtualAddress);
         dll->Name; dll++) {
        for (IMAGE_THUNK_DATA *slot = (IMAGE_THUNK_DATA *)(exe + dll->FirstThunk);
             slot->u1.Function; slot++) {
            DWORD protection;
            if (slot->u1.Function != (ULONG_PTR)g_real_ioctl) continue;
            if (!VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, PAGE_READWRITE,
                                &protection))
                continue;
            slot->u1.Function = (ULONG_PTR)daemon_ioctl;
            VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, protection, &protection);
            patched++;
        }
    }
    if (patched)
        logline("hooked the daemon's DeviceIoControl import");
    else
        logline("no DeviceIoControl import in the exe, the daemon won't find the drive");
}

/* --- disks ----------------------------------------------------------------- */

static struct disk *find_disk(HANDLE handle)
{
    for (int i = 0; i < MAX_DISKS; i++) {
        if (handle && g_disks[i].handle == handle) return &g_disks[i];
    }
    return NULL;
}

static BOOL is_iso_path(const WCHAR *path)
{
    int n = lstrlenW(path);
    return n > 4 && !lstrcmpiW(path + n - 4, L".iso");
}

/* Unpacks the image and makes it a drive. */
static DWORD attach(struct disk *disk)
{
    STORAGE_DEVICE_NUMBER number;
    char logged[MAX_PATH * 3];
    WCHAR letter;

    hook_daemon_ioctl();
    if (!run_hook("attach", disk->token, disk->image, g_timeout, disk->unix_dir,
                  sizeof disk->unix_dir) || !disk->unix_dir[0]) {
        logline("could not unpack %s", utf8(disk->image, logged, sizeof logged));
        return ERROR_GEN_FAILURE;
    }
    letter = free_letter();
    if (!letter || !add_drive(letter, disk->unix_dir)) {
        logline("could not add a drive for %s", disk->unix_dir);
        delete_files(disk);
        return ERROR_GEN_FAILURE;
    }
    if (!drive_number(letter, &number)) {
        remove_drive(letter);
        delete_files(disk);
        return ERROR_GEN_FAILURE;
    }

    EnterCriticalSection(&g_lock);
    disk->letter = letter;
    disk->wine_number = number;
    LeaveCriticalSection(&g_lock);
    logline("attached as %c:", (char)letter);
    return ERROR_SUCCESS;
}

/* --- exports --------------------------------------------------------------- */

/* windows.h declares these dllimport (virtdisk.h); this file defines them. */
#pragma GCC diagnostic ignored "-Wattributes"

DWORD WINAPI OpenVirtualDisk(VIRTUAL_STORAGE_TYPE *type, const WCHAR *path,
                             VIRTUAL_DISK_ACCESS_MASK mask, OPEN_VIRTUAL_DISK_FLAG flags,
                             OPEN_VIRTUAL_DISK_PARAMETERS *parameters, HANDLE *handle)
{
    BOOL iso = type && (type->DeviceId == VIRTUAL_STORAGE_TYPE_DEVICE_ISO
                        || (type->DeviceId == VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN
                            && path && is_iso_path(path)));
    char logged[MAX_PATH * 3];
    struct disk *disk = NULL;
    HANDLE event;

    (void)mask;
    (void)flags;
    (void)parameters;
    if (!type || !path || !handle) return ERROR_INVALID_PARAMETER;
    if (!g_hook || !iso) return ERROR_CALL_NOT_IMPLEMENTED;  /* no config, or VHD/VHDX */
    if (lstrlenW(path) >= MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return GetLastError();

    /* a real handle: the daemon closes it with CloseHandle */
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!event) return GetLastError();

    EnterCriticalSection(&g_lock);
    for (int i = 0; !disk && i < MAX_DISKS; i++) {
        if (!g_disks[i].handle) disk = &g_disks[i];
    }
    if (disk) {
        memset(disk, 0, sizeof *disk);
        disk->handle = event;
        lstrcpyW(disk->image, path);
        wsprintfA(disk->token, "%lu-%ld", GetCurrentProcessId(), InterlockedIncrement(&g_opened));
    }
    LeaveCriticalSection(&g_lock);
    if (!disk) {
        CloseHandle(event);
        return ERROR_TOO_MANY_OPEN_FILES;
    }

    logline("opened %s", utf8(path, logged, sizeof logged));
    *handle = event;
    return ERROR_SUCCESS;
}

DWORD WINAPI AttachVirtualDisk(HANDLE handle, PSECURITY_DESCRIPTOR security,
                               ATTACH_VIRTUAL_DISK_FLAG flags, ULONG provider_flags,
                               ATTACH_VIRTUAL_DISK_PARAMETERS *parameters, OVERLAPPED *overlapped)
{
    struct disk *disk;
    DWORD status;

    (void)security;
    (void)flags;
    (void)provider_flags;
    (void)parameters;
    EnterCriticalSection(&g_attach);
    EnterCriticalSection(&g_lock);
    disk = find_disk(handle);
    LeaveCriticalSection(&g_lock);
    if (!disk)
        status = ERROR_INVALID_HANDLE;
    else if (disk->letter)
        status = ERROR_SUCCESS;  /* attached already */
    else
        status = attach(disk);
    LeaveCriticalSection(&g_attach);

    if (status == ERROR_SUCCESS && overlapped && overlapped->hEvent) SetEvent(overlapped->hEvent);
    return status;
}

DWORD WINAPI GetVirtualDiskPhysicalPath(HANDLE handle, ULONG *size, WCHAR *path)
{
    WCHAR physical[32];
    struct disk *disk;
    BOOL attached;
    ULONG need;

    if (!size) return ERROR_INVALID_PARAMETER;
    EnterCriticalSection(&g_lock);
    disk = find_disk(handle);
    attached = disk && disk->letter;
    if (attached) wsprintfW(physical, L"\\\\.\\CDROM%d", VIRTUAL_CDROM + (int)(disk - g_disks));
    LeaveCriticalSection(&g_lock);
    if (!disk) return ERROR_INVALID_HANDLE;
    if (!attached) return ERROR_DEV_NOT_EXIST;

    need = (lstrlenW(physical) + 1) * sizeof(WCHAR);
    if (!path || *size < need) {
        *size = need;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    lstrcpyW(path, physical);
    *size = need;
    return ERROR_SUCCESS;
}

DWORD WINAPI DetachVirtualDisk(HANDLE handle, DETACH_VIRTUAL_DISK_FLAG flags,
                               ULONG provider_flags)
{
    struct disk *disk;
    WCHAR letter = 0;

    (void)flags;
    (void)provider_flags;
    EnterCriticalSection(&g_attach);
    EnterCriticalSection(&g_lock);
    disk = find_disk(handle);
    if (disk) {
        letter = disk->letter;
        disk->letter = 0;
    }
    LeaveCriticalSection(&g_lock);
    if (!disk) {
        LeaveCriticalSection(&g_attach);
        return ERROR_INVALID_HANDLE;
    }

    if (letter) {
        if (!remove_drive(letter)) logline("could not remove drive %c:", (char)letter);
        logline("detached %c:", (char)letter);
        delete_files(disk);
    }
    /* the daemon closes the handle next, the slot must not outlive it */
    EnterCriticalSection(&g_lock);
    memset(disk, 0, sizeof *disk);
    LeaveCriticalSection(&g_lock);
    LeaveCriticalSection(&g_attach);
    return ERROR_SUCCESS;
}

/* Every other virtdisk export (see virtdisk.def). */
DWORD WINAPI not_implemented(void)
{
    return ERROR_CALL_NOT_IMPLEMENTED;
}

/* --- setup ----------------------------------------------------------------- */

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    int n;

    (void)reserved;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_attach);
    DisableThreadLibraryCalls(instance);

    n = GetModuleFileNameA(instance, g_dir, sizeof g_dir);
    while (n > 0 && g_dir[n - 1] != '\\') n--;
    g_dir[n] = 0;

    g_real_ioctl = (ioctl_fn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                    "DeviceIoControl");
    if (!g_real_ioctl) return FALSE;
    load_config();
    return TRUE;
}
