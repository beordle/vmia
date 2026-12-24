#ifndef VMIA_HOST_LINUX_DARWIN_HOST_H
#define VMIA_HOST_LINUX_DARWIN_HOST_H

#if defined(__aarch64__)

#include "core/task/darwin_syscall.h"
#include "host/linux/memory.h"

// Linux/Android AArch64 host primitives for Darwin/iOS Mach-O guests.
const DarwinHost *linux_darwin_host(void);

// Synthesizes the ARM64 XNU commpage at 0x0000000fffffc000 (and adjacent commpage pages)
// inside a chunked/windowed LinuxAddressSpace.
int linux_map_darwin_commpage(LinuxAddressSpace *space);

// Optional thread-start callback installed by the Linux worker so Darwin bsdthread_create /
// workqueue threads spawn real host pthreads.
typedef int (*LinuxDarwinThreadStartFn)(struct KernelTask *parent, const DarwinThreadStart *start,
                                        const DarwinAbiThread *thread);
void linux_darwin_set_thread_start(LinuxDarwinThreadStartFn fn);

// Optional posix_spawn callback installed by the Linux worker.
typedef int64_t (*LinuxDarwinSpawnFn)(struct KernelTask *task, const DarwinSpawnRequest *request);
void linux_darwin_set_spawn(LinuxDarwinSpawnFn fn);

// Record (st_ino -> guest_path) when a Darwin guest opens a file so fsgetpath(427) resolves it even after close.
void linux_darwin_record_open(struct KernelTask *task, int guest_fd, uint64_t guest_path_addr);

#endif // __aarch64__

#endif // VMIA_HOST_LINUX_DARWIN_HOST_H
