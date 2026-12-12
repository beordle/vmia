#ifndef ELF_RUNTIME_DARWIN_GUEST_FUTEX_H
#define ELF_RUNTIME_DARWIN_GUEST_FUTEX_H

#include <pthread.h>
#include "../../core/guest.h"
#include "core/event/futex.h"

// futex(2) for the calling task's thread `tid`, with what its system call holds (futex's class
// holds nothing: core takes the address space for reading where it reads the word); a sleep lets go
// of what it holds through kernel_block_begin.
int64_t darwin_futex_tid(KernelFutexTable *table, const GuestMemory *memory, const uint64_t args[6], uint32_t tid);
int darwin_futex_wake_word(KernelFutexTable *table, const GuestMemory *memory, uint64_t address, int count);
void darwin_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid);
void darwin_futex_exit_robust_list(KernelFutexTable *table, const GuestMemory *memory,
                                   uint64_t head_addr, uint32_t tid);
void darwin_futex_reset_after_fork(KernelFutexTable *table);
int darwin_futex_wait_until(KernelFutexTable *table, const GuestMemory *memory, pthread_mutex_t *lock,
                            uint64_t address, uint32_t expected, const KernelTimespec *deadline, uint32_t tid);
// The futexes of the instance's shared mappings wait in its table (core/event/futex.h,
// KernelFutexShared), where another process of the instance wakes them, as on Linux and Windows;
// the others stay this process's. Kept across fork (darwin_futex_reset_after_fork).
void darwin_futex_share(KernelFutexTable *table, KernelFutexShared *shared);

#endif
