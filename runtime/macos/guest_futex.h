#ifndef ELF_RUNTIME_DARWIN_GUEST_FUTEX_H
#define ELF_RUNTIME_DARWIN_GUEST_FUTEX_H

#include <pthread.h>
#include "../core/guest.h"

// Called with the worker's process lock held. Sleep releases it.
int64_t darwin_futex(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6]);
int darwin_futex_wake(uint64_t address, int count, unsigned private_key, uint32_t mask);

#endif
