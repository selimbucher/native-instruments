/*
 * IOCTLs between ni-wine's winusb.dll and niwinusb.sys, on a handle to one of
 * the driver's device interfaces. Pipes are named by endpoint address, as
 * WinUSB's pipe ids.
 */

#ifndef NIWINUSB_H
#define NIWINUSB_H

/* out: u8 interface number */
#define IOCTL_NIWINUSB_INTERFACE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: struct niwinusb_descriptor; out: the descriptor, read from the device */
#define IOCTL_NIWINUSB_GET_DESCRIPTOR CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: u8 pipe; out: the data. Pends until data arrives. */
#define IOCTL_NIWINUSB_READ CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: u8 pipe, data. Information: bytes written. */
#define IOCTL_NIWINUSB_WRITE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* in: u8 pipe */
#define IOCTL_NIWINUSB_ABORT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)

struct niwinusb_descriptor
{
    UCHAR type;
    UCHAR index;
    USHORT language;
};

#endif
