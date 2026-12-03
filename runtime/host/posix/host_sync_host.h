#ifndef ELF_RUNTIME_HOST_POSIX_SYNC_H
#define ELF_RUNTIME_HOST_POSIX_SYNC_H

// Lock and condition-variable types for POSIX hosts (Darwin, Linux). See core/host_sync.h.

#include <pthread.h>

typedef pthread_mutex_t KernelMutex;
typedef pthread_cond_t KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { pthread_mutex_init(m, NULL); }
static inline void kernel_mutex_destroy(KernelMutex *m) { pthread_mutex_destroy(m); }
static inline void kernel_mutex_lock(KernelMutex *m) { pthread_mutex_lock(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { pthread_mutex_unlock(m); }
static inline void kernel_cond_signal(KernelCond *c) { pthread_cond_signal(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { pthread_cond_broadcast(c); }

#endif
