// The first thing every unit of virglrenderer in vmia includes (units/): its settings, and what a
// host's C library lacks that upstream's code names. WASI (vmia.wasm) has no user ids, no dup, no
// ioctl request macros and no ETIME; upstream calls them only on paths vmia does not take (fence
// file descriptors, setuid checks), so they are here to compile, and fail if they were ever called.
#ifndef VMIA_VIRGLRENDERER_PORT_H
#define VMIA_VIRGLRENDERER_PORT_H

#include "config.h"

#if defined(__wasi__)
// wasi-libc's emulated signals and mmap: virglrenderer names sigfillset for the threads it does
// not make here, and mmap for blob resources, which vmia's device does not offer.
#ifndef _WASI_EMULATED_SIGNAL
#define _WASI_EMULATED_SIGNAL
#endif
#ifndef _WASI_EMULATED_MMAN
#define _WASI_EMULATED_MMAN
#endif
#include <errno.h>
#include <sys/ioctl.h>
#include <unistd.h>

static inline unsigned getuid(void) { return 0; }
static inline unsigned geteuid(void) { return 0; }
static inline int dup(int fd) {
    (void)fd;
    errno = ENOSYS;
    return -1;
}
#ifndef ETIME
#define ETIME ETIMEDOUT
#endif
#define _IOC(direction, type, nr, size) (((direction) << 30) | ((size) << 16) | ((type) << 8) | (nr))
#define _IOR(type, nr, argument) _IOC(2, (type), (nr), sizeof(argument))
#define _IOW(type, nr, argument) _IOC(1, (type), (nr), sizeof(argument))
#define _IOWR(type, nr, argument) _IOC(3, (type), (nr), sizeof(argument))
#endif

// Upstream's code is not written for vmia's warnings; it is checked by upstream, not here.
#if defined(__clang__)
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif

#endif
