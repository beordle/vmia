#include "poll_wait.h"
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

// A thread polls this pipe alongside native descriptors. Its callback can run late,
// so the pipe lives for the thread's lifetime. A fork child starts with its own pipe.
typedef struct {
    int read, write;
    pid_t owner;
    _Atomic int dirty;
} WakePipe;

static pthread_key_t wake_key;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

static void wake_pipe_close(void *value) {
    WakePipe *pipe = value;
    close(pipe->read);
    close(pipe->write);
    free(pipe);
}

static void wake_key_create(void) { pthread_key_create(&wake_key, wake_pipe_close); }

static int nonblocking_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) || fcntl(fd, F_SETFD, FD_CLOEXEC) ? -1 : 0;
}

static WakePipe *wake_pipe(void) {
    pthread_once(&wake_once, wake_key_create);
    WakePipe *wake = pthread_getspecific(wake_key);
    if (wake && wake->owner == getpid()) return wake;
    if (wake) {
        pthread_setspecific(wake_key, NULL);
        wake_pipe_close(wake);
    }
    int ends[2];
    if (pipe(ends)) return NULL;
    wake = malloc(sizeof(*wake));
    if (!wake || nonblocking_cloexec(ends[0]) || nonblocking_cloexec(ends[1]) || pthread_setspecific(wake_key, wake)) {
        close(ends[0]);
        close(ends[1]);
        free(wake);
        return NULL;
    }
    *wake = (WakePipe){.read = ends[0], .write = ends[1], .owner = getpid()};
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
    KernelTask *task = kernel_current;
    if (task && task->process->host && task->process->host->thread && task->process->host->thread->host_call) {
        // The worker's guarded host call also handles a signal arriving before ppoll sleeps.
        const uint64_t args[6] = {(uintptr_t)entries, count, (uintptr_t)limit};
        return (int)task->process->host->thread->host_call(task, SYS_ppoll, args);
    }
    return ppoll(entries, count, limit, NULL);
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
    return ready > 0 && !entries[0].revents;
}
