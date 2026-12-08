#ifndef ELF_RUNTIME_HOST_WIN32_SYNC_H
#define ELF_RUNTIME_HOST_WIN32_SYNC_H

// Lock and condition-variable types for Windows. See core/host_sync.h.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK KernelMutex;
typedef SRWLOCK KernelRwLock;
typedef CONDITION_VARIABLE KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { InitializeSRWLock(m); }
static inline void kernel_mutex_destroy(KernelMutex *m) { (void)m; }
static inline void kernel_mutex_lock(KernelMutex *m) { AcquireSRWLockExclusive(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { ReleaseSRWLockExclusive(m); }
static inline int kernel_mutex_trylock(KernelMutex *m) { return TryAcquireSRWLockExclusive(m) != 0; }
static inline void kernel_rwlock_init(KernelRwLock *l) { InitializeSRWLock(l); }
static inline void kernel_rwlock_destroy(KernelRwLock *l) { (void)l; }
static inline void kernel_rwlock_read_lock(KernelRwLock *l) { AcquireSRWLockShared(l); }
static inline int kernel_rwlock_try_read_lock(KernelRwLock *l) { return TryAcquireSRWLockShared(l) != 0; }
static inline void kernel_rwlock_read_unlock(KernelRwLock *l) { ReleaseSRWLockShared(l); }
static inline void kernel_rwlock_write_lock(KernelRwLock *l) { AcquireSRWLockExclusive(l); }
static inline void kernel_rwlock_write_unlock(KernelRwLock *l) { ReleaseSRWLockExclusive(l); }
static inline void kernel_cond_signal(KernelCond *c) { WakeConditionVariable(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { WakeAllConditionVariable(c); }

#endif
