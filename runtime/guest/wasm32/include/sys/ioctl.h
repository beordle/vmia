#ifndef _VMIA_SYS_IOCTL_H
#define _VMIA_SYS_IOCTL_H

#ifdef __cplusplus
extern "C" {
#endif

#define FIONREAD   0x541B
#define FIONBIO    0x5421
#define TIOCGWINSZ 0x5413

int ioctl(int fd, unsigned long request, ...);

#ifdef __cplusplus
}
#endif

#endif
