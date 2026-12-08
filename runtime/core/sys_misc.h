#ifndef VMIA_CORE_SYS_MISC_H
#define VMIA_CORE_SYS_MISC_H

// System calls small enough to need no subsystem of their own (sys_misc.c), which the dispatchers
// (syscall.c) call.

#include "guest.h"
#include "core/task/task.h"

int64_t uname_guest(const GuestMemory *memory, GuestAddress address, const char *machine);
int64_t sysinfo_guest(const GuestMemory *memory, uint64_t address);
int64_t prctl_guest(const uint64_t args[6]);
int64_t prctl_task(KernelTask *task, const uint64_t args[6]);
int64_t sched_getaffinity_guest(const GuestMemory *memory, const uint64_t args[6]);
int64_t sched_getparam_guest(const GuestMemory *memory, uint64_t address);
int64_t getcpu_guest(const GuestMemory *memory, const uint64_t args[6]);
// getrandom(buffer, count, flags) with Linux's semantics, from the host's generator
// (host_random_bytes): what fits before memory the guest cannot write, at most MAX_RW_COUNT.
int64_t getrandom_guest(KernelTask *task, const uint64_t args[6]);
int64_t splice_guest(const GuestHost *host, uint64_t fd_in, uint64_t fd_out);
int64_t signalfd_guest(KernelTask *task, const GuestHost *host,
                       const uint64_t args[6], int has_flags);
int64_t inotify_init_guest(const GuestHost *host, uint32_t flags);
int64_t inotify_add_watch_guest(const GuestHost *host, int fd);
int64_t inotify_rm_watch_guest(const GuestHost *host, int fd);

#endif
