/*
 * WinUSB driver for Wine, the kernel half of ni-wine's winusb.dll
 * (niwinusb.h).
 *
 * Wine has no winusb.sys. Like it, this driver attaches to a USB interface
 * device (wineusb's), registers the device interface its INF names in
 * DeviceInterfaceGUIDs and does transfers on the interface's bulk and
 * interrupt pipes. Only what NI's Hardware Connection Service uses.
 *
 * wineusb can't cancel one transfer, only all of an interface's at once
 * (URB_FUNCTION_ABORT_PIPE). A read that is cancelled (winusb.dll's timeouts)
 * leaves its transfer running, and the data it brings goes to the next read.
 * A cancelled write aborts all transfers, other writes in flight fail with it.
 *
 * Messages go to DbgPrint (WINEDEBUG=warn+debugstr).
 */

#include <ntddk.h>
#include <usb.h>
#include <usbioctl.h>
#include <usbdlib.h>
#include "niwinusb.h"

#define MAX_PIPES 30 /* 15 endpoints each way */
#define GUID_LENGTH 38 /* {xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx} */
#define MAX_GUIDS 8
#define POOL_TAG 0x6273756e /* nusb */

#define TRACE(fmt, ...) DbgPrint("niwinusb: %s: " fmt, __func__, ##__VA_ARGS__)

struct transfer;

struct pipe
{
    UCHAR address;
    USBD_PIPE_HANDLE handle;
    ULONG max_packet;
    ULONG writes;               /* in flight */
    /* in pipes */
    LIST_ENTRY reads;           /* pending IOCTL_NIWINUSB_READ */
    struct transfer *reading;   /* in flight */
    struct transfer *arrived;   /* data no read has taken yet, from offset on */
    ULONG offset;
};

struct device
{
    DEVICE_OBJECT *lower;
    IO_REMOVE_LOCK remove_lock;
    UNICODE_STRING iface;
    UCHAR number;               /* of the USB interface */
    struct pipe pipes[MAX_PIPES];
    ULONG pipe_count;
    BOOLEAN started;
    BOOLEAN removed;
    KSPIN_LOCK lock;            /* pipes, handles */
    ULONG handles;
};

/* a bulk or interrupt transfer on its own IRP */
struct transfer
{
    struct device *dev;
    struct pipe *pipe;
    IRP *write;                 /* the request a write is for, NULL for reads */
    struct _URB_BULK_OR_INTERRUPT_TRANSFER urb;
    UCHAR data[];               /* a read's */
};

static NTSTATUS complete(IRP *irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static void complete_all(LIST_ENTRY *done)
{
    while (!IsListEmpty(done))
        IoCompleteRequest(CONTAINING_RECORD(RemoveHeadList(done), IRP, Tail.Overlay.ListEntry), IO_NO_INCREMENT);
}

static NTSTATUS usbd_to_nt(USBD_STATUS status)
{
    if (USBD_SUCCESS(status)) return STATUS_SUCCESS;
    switch (status)
    {
    case USBD_STATUS_CANCELED: return STATUS_CANCELLED;
    case USBD_STATUS_TIMEOUT: return STATUS_IO_TIMEOUT;
    case USBD_STATUS_DEVICE_GONE: return STATUS_DEVICE_NOT_CONNECTED;
    default: return STATUS_UNSUCCESSFUL;
    }
}

static NTSTATUS submit_urb_sync(struct device *dev, URB *urb)
{
    IO_STATUS_BLOCK io;
    NTSTATUS status;
    KEVENT event;
    IRP *irp;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    if (!(irp = IoBuildDeviceIoControlRequest(IOCTL_INTERNAL_USB_SUBMIT_URB, dev->lower,
            NULL, 0, NULL, 0, TRUE, &event, &io)))
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->Parameters.Others.Argument1 = urb;

    if ((status = IoCallDriver(dev->lower, irp)) == STATUS_PENDING)
    {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = io.Status;
    }
    if (NT_SUCCESS(status)) status = usbd_to_nt(urb->UrbHeader.Status);
    return status;
}

static NTSTATUS get_descriptor_sync(struct device *dev, UCHAR type, UCHAR index, USHORT language,
                                    void *buffer, ULONG size, ULONG *ret)
{
    NTSTATUS status;
    URB urb;

    RtlZeroMemory(&urb, sizeof(urb));
    UsbBuildGetDescriptorRequest(&urb, sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST), type, index, language,
                                 buffer, NULL, size, NULL);
    status = submit_urb_sync(dev, &urb);
    *ret = NT_SUCCESS(status) ? urb.UrbControlDescriptorRequest.TransferBufferLength : 0;
    return status;
}

static void abort_pipe(struct device *dev, struct pipe *pipe)
{
    struct _URB_PIPE_REQUEST urb;

    RtlZeroMemory(&urb, sizeof(urb));
    urb.Hdr.Length = sizeof(urb);
    urb.Hdr.Function = URB_FUNCTION_ABORT_PIPE;
    urb.PipeHandle = pipe->handle;
    submit_urb_sync(dev, (URB *)&urb);
}

/* Clears what an earlier session can leave on the pipes: a halt, or data
 * toggles that differ between host and device (clearing a halt resets both). */
static void reset_pipes(struct device *dev)
{
    struct _URB_PIPE_REQUEST urb;
    ULONG i;

    for (i = 0; i < dev->pipe_count; i++)
    {
        RtlZeroMemory(&urb, sizeof(urb));
        urb.Hdr.Length = sizeof(urb);
        urb.Hdr.Function = URB_FUNCTION_SYNC_RESET_PIPE_AND_CLEAR_STALL;
        urb.PipeHandle = dev->pipes[i].handle;
        submit_urb_sync(dev, (URB *)&urb);
    }
}

static struct pipe *find_pipe(struct device *dev, UCHAR address)
{
    ULONG i;

    for (i = 0; i < dev->pipe_count; i++)
        if (dev->pipes[i].address == address) return &dev->pipes[i];
    return NULL;
}

/* Takes the pipes of the interface's first alternate setting from the
 * configuration descriptor and selects it, which gives their handles. */
static NTSTATUS select_interface(struct device *dev, USB_CONFIGURATION_DESCRIPTOR *config)
{
    const ULONG urb_size = sizeof(struct _URB_SELECT_CONFIGURATION)
                           + (MAX_PIPES - 1) * sizeof(USBD_PIPE_INFORMATION);
    UCHAR *p = (UCHAR *)config, *end = p + config->wTotalLength;
    USB_INTERFACE_DESCRIPTOR *iface = NULL;
    struct _URB_SELECT_CONFIGURATION *urb;
    USBD_INTERFACE_INFORMATION *info;
    NTSTATUS status;
    ULONG i;

    if (!(urb = ExAllocatePoolWithTag(NonPagedPool, urb_size, POOL_TAG)))
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(urb, urb_size);
    info = &urb->Interface;

    for (; p + 2 <= end && p[0]; p += p[0])
    {
        if (p[1] == USB_INTERFACE_DESCRIPTOR_TYPE)
        {
            USB_INTERFACE_DESCRIPTOR *d = (USB_INTERFACE_DESCRIPTOR *)p;
            if (iface) break;
            if (d->bInterfaceNumber == dev->number && !d->bAlternateSetting) iface = d;
        }
        else if (p[1] == USB_ENDPOINT_DESCRIPTOR_TYPE && iface && info->NumberOfPipes < MAX_PIPES)
        {
            USB_ENDPOINT_DESCRIPTOR *d = (USB_ENDPOINT_DESCRIPTOR *)p;
            USBD_PIPE_INFORMATION *pipe = &info->Pipes[info->NumberOfPipes++];
            pipe->EndpointAddress = d->bEndpointAddress;
            pipe->PipeType = d->bmAttributes & USB_ENDPOINT_TYPE_MASK;
            pipe->MaximumPacketSize = d->wMaxPacketSize & 0x7ff;
            pipe->Interval = d->bInterval;
            pipe->MaximumTransferSize = 0x400000;
        }
    }
    if (!iface)
    {
        TRACE("interface %u not in the configuration descriptor\n", dev->number);
        ExFreePool(urb);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    info->Length = sizeof(*info)
                   + (info->NumberOfPipes ? info->NumberOfPipes - 1 : 0) * sizeof(USBD_PIPE_INFORMATION);
    info->InterfaceNumber = iface->bInterfaceNumber;
    info->Class = iface->bInterfaceClass;
    info->SubClass = iface->bInterfaceSubClass;
    info->Protocol = iface->bInterfaceProtocol;
    urb->Hdr.Length = sizeof(*urb) - sizeof(*info) + info->Length;
    urb->Hdr.Function = URB_FUNCTION_SELECT_CONFIGURATION;
    urb->ConfigurationDescriptor = config;

    if (!(status = submit_urb_sync(dev, (URB *)urb)))
    {
        for (i = 0; i < info->NumberOfPipes; i++)
        {
            struct pipe *pipe = &dev->pipes[i];
            pipe->address = info->Pipes[i].EndpointAddress;
            pipe->handle = info->Pipes[i].PipeHandle;
            pipe->max_packet = info->Pipes[i].MaximumPacketSize;
            InitializeListHead(&pipe->reads);
        }
        dev->pipe_count = info->NumberOfPipes;
        TRACE("interface %u, %lu pipes\n", dev->number, dev->pipe_count);
    }
    ExFreePool(urb);
    return status;
}

static NTSTATUS start_device(struct device *dev)
{
    USB_CONFIGURATION_DESCRIPTOR header, *config;
    NTSTATUS status;
    ULONG len;

    if ((status = get_descriptor_sync(dev, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, &header, sizeof(header), &len)))
        return status;
    if (!(config = ExAllocatePoolWithTag(NonPagedPool, header.wTotalLength, POOL_TAG)))
        return STATUS_INSUFFICIENT_RESOURCES;
    if (!(status = get_descriptor_sync(dev, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, config, header.wTotalLength, &len)))
        status = len < header.wTotalLength ? STATUS_DEVICE_DATA_ERROR : select_interface(dev, config);
    ExFreePool(config);
    return status;
}

/* pending reads */

static void WINAPI cancel_read(DEVICE_OBJECT *device, IRP *irp)
{
    struct device *dev = device->DeviceExtension;
    KIRQL irql;

    IoReleaseCancelSpinLock(irp->CancelIrql);
    KeAcquireSpinLock(&dev->lock, &irql);
    RemoveEntryList(&irp->Tail.Overlay.ListEntry);
    KeReleaseSpinLock(&dev->lock, irql);
    complete(irp, STATUS_CANCELLED, 0);
}

/* with dev->lock held */
static NTSTATUS pend(LIST_ENTRY *list, IRP *irp)
{
    IoSetCancelRoutine(irp, cancel_read);
    if (irp->Cancel && IoSetCancelRoutine(irp, NULL))
    {
        irp->IoStatus.Status = STATUS_CANCELLED;
        irp->IoStatus.Information = 0;
        return STATUS_CANCELLED;
    }
    IoMarkIrpPending(irp);
    InsertTailList(list, &irp->Tail.Overlay.ListEntry);
    return STATUS_PENDING;
}

/* With dev->lock held: removes the first request of list, or NULL. Takes
 * only requests that aren't being cancelled. */
static IRP *take(LIST_ENTRY *list)
{
    LIST_ENTRY *entry;
    IRP *irp;

    while (!IsListEmpty(list))
    {
        entry = RemoveHeadList(list);
        irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
        if (IoSetCancelRoutine(irp, NULL)) return irp;
        InitializeListHead(entry); /* cancel routine owns it */
    }
    return NULL;
}

/* With dev->lock held: the pipe's pending reads of file (all if NULL) finish
 * with status, into done. */
static void fail_reads(struct pipe *pipe, FILE_OBJECT *file, NTSTATUS status, LIST_ENTRY *done)
{
    LIST_ENTRY keep;
    IRP *irp;

    InitializeListHead(&keep);
    while ((irp = take(&pipe->reads)))
    {
        if (file && IoGetCurrentIrpStackLocation(irp)->FileObject != file)
        {
            IoSetCancelRoutine(irp, cancel_read);
            InsertTailList(&keep, &irp->Tail.Overlay.ListEntry);
            continue;
        }
        irp->IoStatus.Status = status;
        irp->IoStatus.Information = 0;
        InsertTailList(done, &irp->Tail.Overlay.ListEntry);
    }
    while (!IsListEmpty(&keep)) InsertTailList(&pipe->reads, RemoveHeadList(&keep));
}

/* transfers */

static struct transfer *alloc_transfer(struct device *dev, struct pipe *pipe, ULONG size)
{
    struct transfer *transfer;

    if (!(transfer = ExAllocatePoolWithTag(NonPagedPool, sizeof(*transfer) + size, POOL_TAG))) return NULL;
    RtlZeroMemory(transfer, sizeof(*transfer));
    transfer->dev = dev;
    transfer->pipe = pipe;
    return transfer;
}

static void finish(struct transfer *transfer, NTSTATUS status);

static NTSTATUS WINAPI transfer_done(DEVICE_OBJECT *device, IRP *irp, void *context)
{
    struct transfer *transfer = context;
    struct device *dev = transfer->dev;
    NTSTATUS status = irp->IoStatus.Status;

    if (NT_SUCCESS(status)) status = usbd_to_nt(transfer->urb.Hdr.Status);
    IoFreeIrp(irp);
    finish(transfer, status);
    IoReleaseRemoveLock(&dev->remove_lock, transfer);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static void submit(struct transfer *transfer)
{
    struct device *dev = transfer->dev;
    IO_STACK_LOCATION *stack;
    NTSTATUS status;
    IRP *irp;

    if ((status = IoAcquireRemoveLock(&dev->remove_lock, transfer)))
    {
        finish(transfer, status);
        return;
    }
    if (!(irp = IoAllocateIrp(dev->lower->StackSize, FALSE)))
    {
        finish(transfer, STATUS_INSUFFICIENT_RESOURCES);
        IoReleaseRemoveLock(&dev->remove_lock, transfer);
        return;
    }
    stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    stack->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    stack->Parameters.Others.Argument1 = &transfer->urb;
    IoSetCompletionRoutine(irp, transfer_done, transfer, TRUE, TRUE, TRUE);
    IoCallDriver(dev->lower, irp);
}

/* With dev->lock held: hands the data that arrived to pending reads, as much
 * as each asks for. */
static void deliver(struct pipe *pipe, LIST_ENTRY *done)
{
    ULONG size, len, out_len;
    IRP *irp;

    while (pipe->arrived && (irp = take(&pipe->reads)))
    {
        size = pipe->arrived->urb.TransferBufferLength;
        out_len = IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.OutputBufferLength;
        len = min(size - pipe->offset, out_len);
        RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, pipe->arrived->data + pipe->offset, len);
        irp->IoStatus.Status = STATUS_SUCCESS;
        irp->IoStatus.Information = len;
        InsertTailList(done, &irp->Tail.Overlay.ListEntry);
        if ((pipe->offset += len) == size)
        {
            ExFreePool(pipe->arrived);
            pipe->arrived = NULL;
        }
    }
}

/* With dev->lock held: a transfer for the first pending read when none is in
 * flight and no data is left, for the caller to submit. In whole packets as
 * WinUSB reads, what doesn't fit goes to the next read. */
static struct transfer *next_read(struct device *dev, struct pipe *pipe, LIST_ENTRY *done)
{
    struct transfer *transfer;
    ULONG len;
    IRP *irp;

    if (pipe->reading || pipe->arrived || IsListEmpty(&pipe->reads) || dev->removed) return NULL;
    irp = CONTAINING_RECORD(pipe->reads.Flink, IRP, Tail.Overlay.ListEntry);
    len = IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.OutputBufferLength;
    if (pipe->max_packet) len = (len + pipe->max_packet - 1) / pipe->max_packet * pipe->max_packet;
    if (!(transfer = alloc_transfer(dev, pipe, len)))
    {
        fail_reads(pipe, NULL, STATUS_INSUFFICIENT_RESOURCES, done);
        return NULL;
    }
    UsbBuildInterruptOrBulkTransferRequest((URB *)&transfer->urb, sizeof(transfer->urb), pipe->handle,
            transfer->data, NULL, len, USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK, NULL);
    pipe->reading = transfer;
    return transfer;
}

static void read_done(struct transfer *transfer, NTSTATUS status)
{
    struct device *dev = transfer->dev;
    struct pipe *pipe = transfer->pipe;
    struct transfer *next;
    LIST_ENTRY done;
    KIRQL irql;

    InitializeListHead(&done);
    KeAcquireSpinLock(&dev->lock, &irql);
    pipe->reading = NULL;
    /* data for no handle is dropped, cancelled reads are started again */
    if (NT_SUCCESS(status) && dev->handles)
    {
        pipe->arrived = transfer;
        pipe->offset = 0;
        transfer = NULL;
        deliver(pipe, &done);
    }
    else if (!NT_SUCCESS(status) && status != STATUS_CANCELLED)
    {
        TRACE("pipe %#x: %#lx\n", pipe->address, (long)status);
        fail_reads(pipe, NULL, status, &done);
    }
    next = next_read(dev, pipe, &done);
    KeReleaseSpinLock(&dev->lock, irql);

    if (transfer) ExFreePool(transfer);
    complete_all(&done);
    if (next) submit(next);
}

/* wineusb can't cancel one transfer, this aborts all of the interface's. The
 * write finishes when its transfer does. */
static void WINAPI cancel_write(DEVICE_OBJECT *device, IRP *irp)
{
    struct pipe *pipe = irp->Tail.Overlay.DriverContext[0];

    IoReleaseCancelSpinLock(irp->CancelIrql);
    abort_pipe(device->DeviceExtension, pipe);
}

static void write_done(struct transfer *transfer, NTSTATUS status)
{
    struct device *dev = transfer->dev;
    IRP *irp = transfer->write;
    KIRQL irql;

    KeAcquireSpinLock(&dev->lock, &irql);
    transfer->pipe->writes--;
    KeReleaseSpinLock(&dev->lock, irql);

    /* cancel_write may be running, it is done with the IRP once it releases
     * the cancel lock */
    if (!IoSetCancelRoutine(irp, NULL))
    {
        IoAcquireCancelSpinLock(&irql);
        IoReleaseCancelSpinLock(irql);
    }
    if (!NT_SUCCESS(status)) TRACE("pipe %#x: %#lx\n", transfer->pipe->address, (long)status);
    complete(irp, status, NT_SUCCESS(status) ? transfer->urb.TransferBufferLength : 0);
    ExFreePool(transfer);
}

static void finish(struct transfer *transfer, NTSTATUS status)
{
    if (transfer->write) write_done(transfer, status);
    else read_done(transfer, status);
}

/* IOCTLs */

static NTSTATUS ioctl_get_descriptor(struct device *dev, IRP *irp, ULONG in_len, ULONG out_len)
{
    struct niwinusb_descriptor *in = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status;
    ULONG len;

    if (in_len < sizeof(*in)) return complete(irp, STATUS_INVALID_PARAMETER, 0);
    status = get_descriptor_sync(dev, in->type, in->index, in->language,
                                 irp->AssociatedIrp.SystemBuffer, out_len, &len);
    return complete(irp, status, len);
}

static NTSTATUS ioctl_read(struct device *dev, struct pipe *pipe, IRP *irp)
{
    struct transfer *next;
    LIST_ENTRY done;
    NTSTATUS status;
    KIRQL irql;

    if (!IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.OutputBufferLength)
        return complete(irp, STATUS_SUCCESS, 0);

    InitializeListHead(&done);
    KeAcquireSpinLock(&dev->lock, &irql);
    status = pend(&pipe->reads, irp);
    deliver(pipe, &done);
    next = next_read(dev, pipe, &done);
    KeReleaseSpinLock(&dev->lock, irql);

    if (status != STATUS_PENDING) IoCompleteRequest(irp, IO_NO_INCREMENT);
    complete_all(&done);
    if (next) submit(next);
    return status;
}

/* in: u8 pipe, data */
static NTSTATUS ioctl_write(struct device *dev, struct pipe *pipe, IRP *irp, ULONG in_len)
{
    struct transfer *transfer;
    KIRQL irql;

    if (!(transfer = alloc_transfer(dev, pipe, 0))) return complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    transfer->write = irp;
    UsbBuildInterruptOrBulkTransferRequest((URB *)&transfer->urb, sizeof(transfer->urb), pipe->handle,
            (UCHAR *)irp->AssociatedIrp.SystemBuffer + 1, NULL, in_len - 1, 0, NULL);

    KeAcquireSpinLock(&dev->lock, &irql);
    pipe->writes++;
    KeReleaseSpinLock(&dev->lock, irql);

    IoMarkIrpPending(irp);
    irp->Tail.Overlay.DriverContext[0] = pipe;
    IoSetCancelRoutine(irp, cancel_write);
    if (irp->Cancel && IoSetCancelRoutine(irp, NULL)) finish(transfer, STATUS_CANCELLED);
    else submit(transfer);
    return STATUS_PENDING;
}

/* reads that wait fail, writes in flight are aborted */
static NTSTATUS ioctl_abort(struct device *dev, struct pipe *pipe, IRP *irp)
{
    LIST_ENTRY done;
    BOOLEAN writing;
    KIRQL irql;

    InitializeListHead(&done);
    KeAcquireSpinLock(&dev->lock, &irql);
    fail_reads(pipe, NULL, STATUS_CANCELLED, &done);
    writing = pipe->writes > 0;
    KeReleaseSpinLock(&dev->lock, irql);

    complete_all(&done);
    if (writing) abort_pipe(dev, pipe);
    return complete(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS dispatch_pipe(struct device *dev, IRP *irp, ULONG code, ULONG in_len)
{
    UCHAR *buf = irp->AssociatedIrp.SystemBuffer;
    struct pipe *pipe;

    if (!in_len || !(pipe = find_pipe(dev, buf[0])))
        return complete(irp, STATUS_INVALID_PARAMETER, 0);

    switch (code)
    {
    case IOCTL_NIWINUSB_READ:
        if (!USB_ENDPOINT_DIRECTION_IN(pipe->address)) break;
        return ioctl_read(dev, pipe, irp);
    case IOCTL_NIWINUSB_WRITE:
        if (USB_ENDPOINT_DIRECTION_IN(pipe->address)) break;
        return ioctl_write(dev, pipe, irp, in_len);
    case IOCTL_NIWINUSB_ABORT:
        return ioctl_abort(dev, pipe, irp);
    }
    return complete(irp, STATUS_INVALID_PARAMETER, 0);
}

static NTSTATUS WINAPI dispatch_ioctl(DEVICE_OBJECT *device, IRP *irp)
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    struct device *dev = device->DeviceExtension;
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG in_len = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out_len = stack->Parameters.DeviceIoControl.OutputBufferLength;
    UCHAR *buf = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status;

    if (dev->removed || IoAcquireRemoveLock(&dev->remove_lock, irp))
        return complete(irp, STATUS_DEVICE_NOT_CONNECTED, 0);

    switch (code)
    {
    case IOCTL_NIWINUSB_INTERFACE:
        if (out_len < 1) status = complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        else
        {
            buf[0] = dev->number;
            status = complete(irp, STATUS_SUCCESS, 1);
        }
        break;
    case IOCTL_NIWINUSB_GET_DESCRIPTOR:
        status = ioctl_get_descriptor(dev, irp, in_len, out_len);
        break;
    case IOCTL_NIWINUSB_READ:
    case IOCTL_NIWINUSB_WRITE:
    case IOCTL_NIWINUSB_ABORT:
        status = dispatch_pipe(dev, irp, code, in_len);
        break;
    default:
        TRACE("unknown ioctl %#lx\n", code);
        status = complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }

    IoReleaseRemoveLock(&dev->remove_lock, irp);
    return status;
}

/* handles */

static NTSTATUS WINAPI dispatch_create(DEVICE_OBJECT *device, IRP *irp)
{
    struct device *dev = device->DeviceExtension;
    BOOLEAN first;
    KIRQL irql;

    if (dev->removed || !dev->started || IoAcquireRemoveLock(&dev->remove_lock, irp))
        return complete(irp, STATUS_DEVICE_NOT_CONNECTED, 0);
    KeAcquireSpinLock(&dev->lock, &irql);
    first = !dev->handles++;
    KeReleaseSpinLock(&dev->lock, irql);
    if (first) reset_pipes(dev);
    IoReleaseRemoveLock(&dev->remove_lock, irp);
    return complete(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS WINAPI dispatch_cleanup(DEVICE_OBJECT *device, IRP *irp)
{
    FILE_OBJECT *file = IoGetCurrentIrpStackLocation(irp)->FileObject;
    struct device *dev = device->DeviceExtension;
    LIST_ENTRY done;
    KIRQL irql;
    ULONG i;

    InitializeListHead(&done);
    KeAcquireSpinLock(&dev->lock, &irql);
    for (i = 0; i < dev->pipe_count; i++) fail_reads(&dev->pipes[i], file, STATUS_CANCELLED, &done);
    KeReleaseSpinLock(&dev->lock, irql);
    complete_all(&done);
    return complete(irp, STATUS_SUCCESS, 0);
}

/* the last handle drops what arrived and stops the reads in flight */
static NTSTATUS WINAPI dispatch_close(DEVICE_OBJECT *device, IRP *irp)
{
    struct device *dev = device->DeviceExtension;
    struct pipe *reading = NULL;
    KIRQL irql;
    ULONG i;

    KeAcquireSpinLock(&dev->lock, &irql);
    if (!--dev->handles)
    {
        for (i = 0; i < dev->pipe_count; i++)
        {
            struct pipe *pipe = &dev->pipes[i];
            if (pipe->arrived) ExFreePool(pipe->arrived);
            pipe->arrived = NULL;
            if (pipe->reading) reading = pipe;
        }
    }
    KeReleaseSpinLock(&dev->lock, irql);
    if (reading && !IoAcquireRemoveLock(&dev->remove_lock, irp))
    {
        abort_pipe(dev, reading);
        IoReleaseRemoveLock(&dev->remove_lock, irp);
    }
    return complete(irp, STATUS_SUCCESS, 0);
}

/* PnP */

static void set_removed(struct device *dev)
{
    LIST_ENTRY done;
    KIRQL irql;
    ULONG i;

    IoSetDeviceInterfaceState(&dev->iface, FALSE);
    InitializeListHead(&done);
    KeAcquireSpinLock(&dev->lock, &irql);
    dev->removed = TRUE;
    for (i = 0; i < dev->pipe_count; i++) fail_reads(&dev->pipes[i], NULL, STATUS_DEVICE_NOT_CONNECTED, &done);
    KeReleaseSpinLock(&dev->lock, irql);
    complete_all(&done);
}

static NTSTATUS WINAPI forward_done(DEVICE_OBJECT *device, IRP *irp, void *context)
{
    if (irp->PendingReturned) KeSetEvent(context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS forward_sync(struct device *dev, IRP *irp)
{
    NTSTATUS status;
    KEVENT event;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, forward_done, &event, TRUE, TRUE, TRUE);
    if ((status = IoCallDriver(dev->lower, irp)) == STATUS_PENDING)
    {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = irp->IoStatus.Status;
    }
    return status;
}

static NTSTATUS WINAPI dispatch_pnp(DEVICE_OBJECT *device, IRP *irp)
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    struct device *dev = device->DeviceExtension;
    NTSTATUS status;
    ULONG i;

    switch (stack->MinorFunction)
    {
    case IRP_MN_START_DEVICE:
        if (NT_SUCCESS(status = forward_sync(dev, irp)) && NT_SUCCESS(status = start_device(dev)))
        {
            dev->started = TRUE;
            IoSetDeviceInterfaceState(&dev->iface, TRUE);
        }
        TRACE("start: %#lx\n", (long)status);
        return complete(irp, status, 0);

    case IRP_MN_SURPRISE_REMOVAL:
        set_removed(dev);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_REMOVE_DEVICE:
        if (!dev->removed) set_removed(dev);
        IoAcquireRemoveLock(&dev->remove_lock, irp);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        /* wineusb fails the transfers still in flight */
        status = IoCallDriver(dev->lower, irp);
        IoReleaseRemoveLockAndWait(&dev->remove_lock, irp);
        for (i = 0; i < dev->pipe_count; i++)
            if (dev->pipes[i].arrived) ExFreePool(dev->pipes[i].arrived);
        IoDetachDevice(dev->lower);
        RtlFreeUnicodeString(&dev->iface);
        IoDeleteDevice(device);
        return status;
    }

    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(dev->lower, irp);
}

/* The first GUID in DeviceInterfaceGUIDs, which the INF puts into the
 * device's hardware key as for winusb.sys. */
static NTSTATUS get_interface_guid(DEVICE_OBJECT *pdo, GUID *guid)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"DeviceInterfaceGUIDs"), text;
    union
    {
        KEY_VALUE_PARTIAL_INFORMATION info;
        UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + (MAX_GUIDS * (GUID_LENGTH + 1) + 1) * sizeof(WCHAR)];
    } value;
    NTSTATUS status;
    HANDLE key;
    ULONG len;

    if ((status = IoOpenDeviceRegistryKey(pdo, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &key))) return status;
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, &value, sizeof(value), &len);
    ZwClose(key);
    if (status) return status;
    if (value.info.Type != REG_MULTI_SZ || value.info.DataLength < GUID_LENGTH * sizeof(WCHAR))
        return STATUS_INVALID_PARAMETER;
    text.Buffer = (WCHAR *)value.info.Data;
    text.Length = text.MaximumLength = GUID_LENGTH * sizeof(WCHAR);
    return RtlGUIDFromString(&text, guid);
}

/* wineusb's hardware ids of an interface end in &MI_xx, its number in hex */
static NTSTATUS get_interface_number(DEVICE_OBJECT *pdo, UCHAR *number)
{
    WCHAR ids[512], *p;
    NTSTATUS status;
    ULONG len, i;
    WCHAR c;

    RtlZeroMemory(ids, sizeof(ids));
    if ((status = IoGetDeviceProperty(pdo, DevicePropertyHardwareID, sizeof(ids) - sizeof(WCHAR), ids, &len)))
        return status;
    for (p = ids; p[0]; p++)
    {
        if (p[0] != '&' || p[1] != 'M' || p[2] != 'I' || p[3] != '_') continue;
        *number = 0;
        for (i = 4; i < 6; i++)
        {
            c = p[i];
            if (c >= '0' && c <= '9') *number = *number * 16 + c - '0';
            else if (c >= 'A' && c <= 'F') *number = *number * 16 + c - 'A' + 10;
            else return STATUS_INVALID_PARAMETER;
        }
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_FOUND;
}

static NTSTATUS WINAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
    DEVICE_OBJECT *device;
    struct device *dev;
    NTSTATUS status;
    UCHAR number;
    GUID guid;

    if ((status = get_interface_guid(pdo, &guid)) || (status = get_interface_number(pdo, &number)))
    {
        TRACE("pdo %p: no interface GUID or number, %#lx\n", pdo, (long)status);
        return status;
    }
    if ((status = IoCreateDevice(driver, sizeof(*dev), NULL, FILE_DEVICE_UNKNOWN,
            FILE_DEVICE_SECURE_OPEN, FALSE, &device)))
        return status;

    dev = device->DeviceExtension;
    RtlZeroMemory(dev, sizeof(*dev));
    dev->number = number;
    KeInitializeSpinLock(&dev->lock);
    IoInitializeRemoveLock(&dev->remove_lock, POOL_TAG, 0, 0);

    if ((status = IoRegisterDeviceInterface(pdo, &guid, NULL, &dev->iface)))
    {
        IoDeleteDevice(device);
        return status;
    }
    if (!(dev->lower = IoAttachDeviceToDeviceStack(device, pdo)))
    {
        RtlFreeUnicodeString(&dev->iface);
        IoDeleteDevice(device);
        return STATUS_NO_SUCH_DEVICE;
    }
    TRACE("pdo %p, interface %u\n", pdo, number);

    device->Flags |= DO_BUFFERED_IO;
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void WINAPI unload(DRIVER_OBJECT *driver)
{
}

NTSTATUS WINAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
    driver->DriverExtension->AddDevice = add_device;
    driver->DriverUnload = unload;
    driver->MajorFunction[IRP_MJ_CREATE] = dispatch_create;
    driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch_cleanup;
    driver->MajorFunction[IRP_MJ_CLOSE] = dispatch_close;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
    driver->MajorFunction[IRP_MJ_PNP] = dispatch_pnp;
    return STATUS_SUCCESS;
}
