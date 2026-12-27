#include "poll_wait.h"
#include "waiting_call.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

// A thread polls this pipe alongside native descriptors. Its callback can run late, so the pipe
// lives for the thread's lifetime. The module owns every thread's pipe (`wake_pipes`): Linux's fork
// copies the calling thread alone, and in the child no thread would let go of the others' pipes,
// their memory and two host descriptors each. The child lets go of all of them, its own thread's
// too: that one is the parent's pipe as well, whose wakes are not the child's. It makes another
// when it next waits.
typedef struct WakePipe {
    int read, write;
    _Atomic int dirty;
    struct WakePipe *next, **link; // in wake_pipes
} WakePipe;

static pthread_key_t wake_key;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t wake_lock = PTHREAD_MUTEX_INITIALIZER;
static WakePipe *wake_pipes;

static void wake_pipe_free(WakePipe *pipe) {
    close(pipe->read);
    close(pipe->write);
    free(pipe);
}

// The key's destructor: the thread ends.
static void wake_pipe_close(void *value) {
    WakePipe *pipe = value;
    pthread_mutex_lock(&wake_lock);
    *pipe->link = pipe->next;
    if (pipe->next) pipe->next->link = pipe->link;
    pthread_mutex_unlock(&wake_lock);
    wake_pipe_free(pipe);
}

static void before_fork(void) { pthread_mutex_lock(&wake_lock); }

static void after_fork_parent(void) { pthread_mutex_unlock(&wake_lock); }

static void after_fork_child(void) {
    for (WakePipe *pipe = wake_pipes, *next; pipe; pipe = next) {
        next = pipe->next;
        wake_pipe_free(pipe);
    }
    wake_pipes = NULL;
    pthread_setspecific(wake_key, NULL);
    pthread_mutex_unlock(&wake_lock);
}

static void wake_key_create(void) {
    pthread_key_create(&wake_key, wake_pipe_close);
    pthread_atfork(before_fork, after_fork_parent, after_fork_child);
}

static int nonblocking_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || fcntl(fd, F_SETFD, FD_CLOEXEC) ? -1 : 0;
}

static WakePipe *wake_pipe(void) {
    pthread_once(&wake_once, wake_key_create);
    WakePipe *wake = pthread_getspecific(wake_key);
    if (wake) return wake;
    int ends[2];
    if (pipe(ends)) return NULL;
    wake = calloc(1, sizeof(*wake));
    if (!wake || nonblocking_cloexec(ends[0]) || nonblocking_cloexec(ends[1]) || pthread_setspecific(wake_key, wake)) {
        close(ends[0]);
        close(ends[1]);
        free(wake);
        return NULL;
    }
    wake->read = ends[0];
    wake->write = ends[1];
    pthread_mutex_lock(&wake_lock);
    wake->link = &wake_pipes;
    wake->next = wake_pipes;
    if (wake_pipes) wake_pipes->link = &wake->next;
    wake_pipes = wake;
    pthread_mutex_unlock(&wake_lock);
    return wake;
}

static void wake_up(void *context, uint32_t events) {
    (void)events;
    WakePipe *wake = context;
    char byte = 1;
    ssize_t written;
    do written = write(wake->write, &byte, 1);
    while (written < 0 && errno == EINTR);
    // Publish after the write so a drain racing with a late callback cannot
    // leave an unread byte behind with a clean flag.
    if (written > 0 || (written < 0 && errno == EAGAIN))
        atomic_store_explicit(&wake->dirty, 1, memory_order_release);
}

static void drain(WakePipe *wake) {
    if (!atomic_exchange_explicit(&wake->dirty, 0, memory_order_acquire)) return;
    char bytes[64];
    ssize_t count;
    do count = read(wake->read, bytes, sizeof(bytes));
    while (count > 0 || (count < 0 && errno == EINTR));
}

static void set_wake_callback(KernelThreadBlocker *blocker, KernelWakeCallback callback, void *context,
                              int *signaled) {
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = callback;
    blocker->wake_ctx = context;
    if (signaled) *signaled = blocker->signaled;
    kernel_mutex_unlock(&blocker->lock);
}

// A sleep on `blocker` alone, when the host descriptors cannot be waited on: they are looked at
// again in 5 ms.
static void sleep_briefly(KernelThreadBlocker *blocker, int64_t deadline_ns) {
    int64_t cap = kernel_clock_monotonic_ns() + 5000000;
    kernel_blocker_wait_interruptible(blocker, deadline_ns < 0 || cap < deadline_ns ? cap : deadline_ns);
}

static int wait_poll(struct pollfd *entries, nfds_t count, int64_t deadline_ns) {
    int64_t left = deadline_ns < 0 ? -1 : deadline_ns - kernel_clock_monotonic_ns();
    if (deadline_ns >= 0 && left < 0) left = 0;
#ifdef __linux__
    struct timespec timeout = {.tv_sec = left / 1000000000, .tv_nsec = left % 1000000000};
    struct timespec *limit = left < 0 ? NULL : &timeout;
    // A signal that comes before ppoll sleeps ends it too.
    const uint64_t args[6] = {(uintptr_t)entries, count, (uintptr_t)limit};
    return (int)host_posix_waiting_call(SYS_ppoll, args);
#else
    int64_t ms = left < 0 ? -1 : left / 1000000 + (left % 1000000 != 0);
    return poll(entries, count, ms > INT32_MAX ? INT32_MAX : (int)ms);
#endif
}

// Install the callback and check the blocker under the same lock. A wake before
// installation is recorded on the blocker, and a later wake writes to its pipe.
int host_posix_poll_wait(struct pollfd *entries, nfds_t count, KernelThreadBlocker *blocker, int64_t deadline) {
    WakePipe *wake = entries ? wake_pipe() : NULL;
    if (!wake) {
        sleep_briefly(blocker, deadline);
        return 0;
    }
    entries[0] = (struct pollfd){.fd = wake->read, .events = POLLIN};
    drain(wake);
    int signaled;
    set_wake_callback(blocker, wake_up, wake, &signaled);
    kernel_blocker_enter_interruptible(blocker);
    int ready = 0;
    if (!signaled && !(kernel_current && kernel_signal_deliverable(kernel_current)))
        ready = wait_poll(entries, count, deadline);
    kernel_blocker_leave_interruptible();
    set_wake_callback(blocker, NULL, NULL, NULL);
    // Clear any latched host kick (e.g. a blocked process-directed signal) so a caller that
    // re-enters poll_wait without returning to user space does not spin on immediate -EINTR.
    if (ready == -LINUX_EINTR && kernel_current && !kernel_signal_deliverable(kernel_current) &&
        !atomic_load_explicit(&kernel_current->process->freezing, memory_order_acquire))
        kernel_signal_recalc(kernel_current);
    return ready > 0 && !entries[0].revents;
}
