#ifndef VMIA_CORE_SYS_MISC_H
#define VMIA_CORE_SYS_MISC_H

// System calls small enough to need no subsystem of their own (sys_misc.c), which the dispatchers
// (syscall.c) call.

#include "guest.h"
#include "core/fs/kernfs.h"
#include "core/task/task.h"

int64_t uname_guest(struct KernelTask *task, GuestAddress address, const char *machine);
// Guest RAM budget (KERNEL_RAM_KB, core/fs/kernfs.h). Charge mapped guest pages once per address space.
// Shared pages can occur in several resident sets. This is not host PSS.
static inline uint64_t kernel_free_kb(uint64_t resident) {
    return resident / 1024 < KERNEL_RAM_KB ? KERNEL_RAM_KB - resident / 1024 : 0;
}
int64_t sysinfo_guest(const GuestMemory *memory, uint64_t address);
int64_t prctl_guest(const uint64_t args[6]);
int64_t prctl_task(KernelTask *task, const uint64_t args[6]);
// getrandom(buffer, count, flags) with Linux's semantics, from the host's generator
// (host_random_bytes): what fits before memory the guest cannot write, at most MAX_RW_COUNT.
int64_t getrandom_guest(KernelTask *task, const uint64_t args[6]);
// On the descriptors of `task`'s process (KernelProcess.files).
int64_t personality_guest(KernelTask *task, uint64_t persona);
int64_t signalfd_guest(KernelTask *task, const uint64_t args[6], int has_flags);
int64_t inotify_init_guest(KernelTask *task, uint32_t flags);
int64_t inotify_add_watch_guest(KernelTask *task, int fd);
int64_t inotify_rm_watch_guest(KernelTask *task, int fd);

#endif
