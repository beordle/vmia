#ifndef ELF_RUNTIME_HOST_POSIX_SYNC_H
#define ELF_RUNTIME_HOST_POSIX_SYNC_H

// Lock and condition-variable types for POSIX hosts (Darwin, Linux). See core/host_sync.h.

#include <pthread.h>

typedef pthread_mutex_t KernelMutex;
typedef pthread_rwlock_t KernelRwLock;
typedef pthread_cond_t KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { pthread_mutex_init(m, NULL); }
static inline void kernel_mutex_destroy(KernelMutex *m) { pthread_mutex_destroy(m); }
static inline void kernel_mutex_lock(KernelMutex *m) { pthread_mutex_lock(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { pthread_mutex_unlock(m); }
static inline int kernel_mutex_trylock(KernelMutex *m) { return pthread_mutex_trylock(m) == 0; }
// Writers first where the host can say so (glibc): a system call that changes the descriptor table
// or the address space waits for the calls under way only, not for every call that comes after
// it (core/event/kernel_lock.h). No reader takes one of these twice.
static inline void kernel_rwlock_init(KernelRwLock *l) {
#if defined(__GLIBC__) && defined(__USE_GNU)
    pthread_rwlockattr_t attributes;
    pthread_rwlockattr_init(&attributes);
    pthread_rwlockattr_setkind_np(&attributes, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    pthread_rwlock_init(l, &attributes);
    pthread_rwlockattr_destroy(&attributes);
#else
    pthread_rwlock_init(l, NULL);
#endif
}
static inline void kernel_rwlock_destroy(KernelRwLock *l) { pthread_rwlock_destroy(l); }
static inline void kernel_rwlock_read_lock(KernelRwLock *l) { pthread_rwlock_rdlock(l); }
static inline void kernel_rwlock_read_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }
static inline void kernel_rwlock_write_lock(KernelRwLock *l) { pthread_rwlock_wrlock(l); }
static inline void kernel_rwlock_write_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }
static inline void kernel_cond_signal(KernelCond *c) { pthread_cond_signal(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { pthread_cond_broadcast(c); }

#endif
