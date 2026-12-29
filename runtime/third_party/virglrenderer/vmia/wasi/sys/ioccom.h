// The ioctl request macros under the name BSD gives their header, which upstream's drm-uapi/drm.h
// includes where it is not on Linux. No ioctl is ever made here (port.h).
#ifndef VMIA_WASI_SYS_IOCCOM_H
#define VMIA_WASI_SYS_IOCCOM_H

#define _IOC(direction, type, nr, size) (((direction) << 30) | ((size) << 16) | ((type) << 8) | (nr))
#define _IO(type, nr) _IOC(0u, (type), (nr), 0u)
#define _IOR(type, nr, argument) _IOC(2u, (type), (nr), sizeof(argument))
#define _IOW(type, nr, argument) _IOC(1u, (type), (nr), sizeof(argument))
#define _IOWR(type, nr, argument) _IOC(3u, (type), (nr), sizeof(argument))

#endif
