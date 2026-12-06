#ifndef ELF_RUNTIME_DARWIN_GUEST_FUTEX_H
#define ELF_RUNTIME_DARWIN_GUEST_FUTEX_H

#include <pthread.h>
#include "../../core/guest.h"

// Called with the worker's process lock held. Sleep releases it.
int64_t darwin_futex_tid(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6], uint32_t tid);
int darwin_futex_wait_until(const GuestMemory *memory, pthread_mutex_t *lock, uint64_t address, uint32_t expected,
                            const KernelTimespec *deadline, uint32_t tid);
int darwin_futex_wake_word(const GuestMemory *memory, uint64_t address, int count);
void darwin_futex_interrupt_all(void);
void darwin_futex_interrupt_tid(uint32_t tid);
void darwin_futex_exit_robust_list(const GuestMemory *memory, uint64_t head_addr, uint32_t tid);
void darwin_futex_reset_after_fork(void);

#endif
