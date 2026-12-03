#ifndef ELF_RUNTIME_HOST_WIN32_SYNC_H
#define ELF_RUNTIME_HOST_WIN32_SYNC_H

// Lock and condition-variable types for Windows. See core/host_sync.h.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef SRWLOCK KernelMutex;
typedef CONDITION_VARIABLE KernelCond;

static inline void kernel_mutex_init(KernelMutex *m) { InitializeSRWLock(m); }
static inline void kernel_mutex_destroy(KernelMutex *m) { (void)m; }
static inline void kernel_mutex_lock(KernelMutex *m) { AcquireSRWLockExclusive(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { ReleaseSRWLockExclusive(m); }
static inline void kernel_cond_signal(KernelCond *c) { WakeConditionVariable(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { WakeAllConditionVariable(c); }

#endif
