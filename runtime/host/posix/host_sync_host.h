#ifndef ELF_RUNTIME_HOST_POSIX_SYNC_H
#define ELF_RUNTIME_HOST_POSIX_SYNC_H

// Lock and condition-variable types for POSIX hosts (Darwin, Linux). See core/host_sync.h.

#include <pthread.h>

typedef pthread_mutex_t KernelMutex;
typedef pthread_rwlock_t KernelRwLock;
#ifdef __linux__
#include <stdatomic.h>
#include <stdint.h>
typedef _Atomic uint32_t KernelCond;
void kernel_cond_signal(KernelCond *c);
void kernel_cond_broadcast(KernelCond *c);
#else
typedef pthread_cond_t KernelCond;
static inline void kernel_cond_signal(KernelCond *c) { pthread_cond_signal(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { pthread_cond_broadcast(c); }
#endif

static inline void kernel_mutex_init(KernelMutex *m) { pthread_mutex_init(m, NULL); }
static inline void kernel_mutex_destroy(KernelMutex *m) { pthread_mutex_destroy(m); }
static inline void kernel_mutex_lock(KernelMutex *m) { pthread_mutex_lock(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { pthread_mutex_unlock(m); }
static inline void kernel_rwlock_init(KernelRwLock *l) { pthread_rwlock_init(l, NULL); }
static inline void kernel_rwlock_destroy(KernelRwLock *l) { pthread_rwlock_destroy(l); }
static inline void kernel_rwlock_read_lock(KernelRwLock *l) { pthread_rwlock_rdlock(l); }
static inline void kernel_rwlock_read_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }
static inline void kernel_rwlock_write_lock(KernelRwLock *l) { pthread_rwlock_wrlock(l); }
static inline void kernel_rwlock_write_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }

#endif
