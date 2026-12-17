#ifndef ELF_RUNTIME_CORE_SYSCALL_TABLE_H
#define ELF_RUNTIME_CORE_SYSCALL_TABLE_H

// What core/ knows about each system call it dispatches, for both guest ABIs (x86-64 and
// aarch64 numbers): the lock class it runs under (core/event/kernel_lock.h) and whether it may sleep.
// syscall_table.c lists every call once, by name, with its number on each architecture that
// dispatches it; refactor/02-context.md 2.9 grows it into the descriptor table.
//
// A number the list does not name is not dispatched: core/syscall.c answers it with ENOSYS before
// its switch, so a call cannot run without an explicit lock class. tests/core/test_syscall_table.c
// checks that the list and the switches name the same numbers.

#include <stdint.h>

#include "guest.h"
#include "core/event/kernel_lock.h"

enum {
    KSYS_LISTED = 1u << 0,      // the list names the number (a zeroed entry does not)
    // The call may sleep: it lets go of its locks while it does (kernel_block_begin), through
    // KernelBlockHooks or a host wait.
    KSYS_MAY_BLOCK = 1u << 1,
    // The call may end the thread or process (exit, exit_group, and munmap, which musl's
    // __unmapself follows with exit). In a vfork child that makes the child a process of its
    // own, which copies the whole process, so it runs under KSYS_LOCK_ALL there.
    KSYS_ENDS_VFORK = 1u << 2,
    // Non-blocking I/O returning EAGAIN/EINPROGRESS marks the descriptor drained for edge-triggered epoll.
    KSYS_DRAIN_READ = 1u << 3,
    KSYS_DRAIN_WRITE = 1u << 4,
};

typedef struct {
    uint8_t lock;  // KernelLockClass
    uint8_t flags; // KSYS_*
} KernelSyscallInfo;

// The entry of system call `number` of `machine`'s ABI; a zeroed entry (no KSYS_LISTED) for a
// number core/ does not dispatch.
KernelSyscallInfo kernel_syscall_info(GuestMachine machine, uint64_t number);

#endif
