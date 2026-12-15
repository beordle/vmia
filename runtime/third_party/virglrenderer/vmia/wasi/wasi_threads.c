// POSIX threads in a module of one thread (wasi/pthread.h): a lock is always free, since nothing
// else runs while it is held; a wait on a condition could never end, so it fails; there is no new
// thread. Thread-specific data is the one thread's.

#include "pthread.h"

#include <errno.h>
#include <string.h>

#define VMIA_WASI_WEAK __attribute__((weak))

VMIA_WASI_WEAK int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attributes) {
    (void)attributes;
    memset(mutex, 0, sizeof(*mutex));
    return 0;
}
VMIA_WASI_WEAK int pthread_mutex_destroy(pthread_mutex_t *mutex) { return (void)mutex, 0; }
VMIA_WASI_WEAK int pthread_mutex_lock(pthread_mutex_t *mutex) { return (void)mutex, 0; }
VMIA_WASI_WEAK int pthread_mutex_trylock(pthread_mutex_t *mutex) { return (void)mutex, 0; }
VMIA_WASI_WEAK int pthread_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *deadline) {
    return (void)mutex, (void)deadline, 0;
}
VMIA_WASI_WEAK int pthread_mutex_unlock(pthread_mutex_t *mutex) { return (void)mutex, 0; }
VMIA_WASI_WEAK int pthread_mutexattr_init(pthread_mutexattr_t *attributes) { return (void)attributes, 0; }
VMIA_WASI_WEAK int pthread_mutexattr_settype(pthread_mutexattr_t *attributes, int type) { return (void)attributes, (void)type, 0; }
VMIA_WASI_WEAK int pthread_mutexattr_destroy(pthread_mutexattr_t *attributes) { return (void)attributes, 0; }

VMIA_WASI_WEAK int pthread_cond_init(pthread_cond_t *condition, const pthread_condattr_t *attributes) {
    (void)attributes;
    memset(condition, 0, sizeof(*condition));
    return 0;
}
VMIA_WASI_WEAK int pthread_cond_destroy(pthread_cond_t *condition) { return (void)condition, 0; }
VMIA_WASI_WEAK int pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex) {
    return (void)condition, (void)mutex, EDEADLK;
}
VMIA_WASI_WEAK int pthread_cond_timedwait(pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline) {
    return (void)condition, (void)mutex, (void)deadline, ETIMEDOUT;
}
VMIA_WASI_WEAK int pthread_cond_signal(pthread_cond_t *condition) { return (void)condition, 0; }
VMIA_WASI_WEAK int pthread_cond_broadcast(pthread_cond_t *condition) { return (void)condition, 0; }

int pthread_create(pthread_t *thread, const pthread_attr_t *attributes, void *(*start)(void *), void *argument) {
    (void)thread, (void)attributes, (void)start, (void)argument;
    return EAGAIN;
}
int pthread_join(pthread_t thread, void **result) { return (void)thread, (void)result, ESRCH; }
int pthread_detach(pthread_t thread) { return (void)thread, ESRCH; }
pthread_t pthread_self(void) { return 0; }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }
void pthread_exit(void *result) {
    (void)result;
    __builtin_trap();
}

int pthread_once(pthread_once_t *once, void (*run)(void)) {
    if (!*once) {
        *once = 1;
        run();
    }
    return 0;
}

enum { KEYS = 16 };
static const void *values[KEYS];
static unsigned keys_used;
int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    (void)destructor; // the one thread never exits before the module
    if (keys_used == KEYS) return EAGAIN;
    *key = keys_used++;
    return 0;
}
int pthread_key_delete(pthread_key_t key) {
    if (key < KEYS) values[key] = NULL;
    return 0;
}
void *pthread_getspecific(pthread_key_t key) { return key < KEYS ? (void *)values[key] : NULL; }
int pthread_setspecific(pthread_key_t key, const void *value) {
    if (key >= KEYS) return EINVAL;
    values[key] = value;
    return 0;
}

int pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
    (void)how, (void)set;
    if (old) memset(old, 0, sizeof(*old));
    return 0;
}
int pthread_getcpuclockid(pthread_t thread, clockid_t *clock) { return (void)thread, (void)clock, ENOENT; }
int pthread_barrier_init(pthread_barrier_t *barrier, const pthread_barrierattr_t *attributes, unsigned count) {
    return (void)barrier, (void)attributes, count == 1 ? 0 : EINVAL;
}
int pthread_barrier_destroy(pthread_barrier_t *barrier) { return (void)barrier, 0; }
int pthread_barrier_wait(pthread_barrier_t *barrier) { return (void)barrier, -1; } // PTHREAD_BARRIER_SERIAL_THREAD

int sigemptyset(sigset_t *set) { return memset(set, 0, sizeof(*set)), 0; }
int sigfillset(sigset_t *set) { return memset(set, 0xff, sizeof(*set)), 0; }
int sigdelset(sigset_t *set, int signal) { return (void)set, (void)signal, 0; }
int sched_yield(void) { return 0; }
