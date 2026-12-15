#ifndef _VMIA_SYS_SYSCALL_H
#define _VMIA_SYS_SYSCALL_H

#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYS_futex 98
#define __NR_futex 98
#define SYS_gettid 178
#define __NR_gettid 178
#define SYS_memfd_create 279
#define __NR_memfd_create 279

long syscall(long number, ...);

#ifdef __cplusplus
}
#endif

#endif
