// Run guest libdispatch workers on host pthreads and keep their event queues separate.
#include "vtrace.h"
#include "abi/darwin/wire.h"
#include "engine/shadow/gdb_rsp.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum {
    WQ_RETURN = 4, WQ_REQUEST = 0x20, WQ_KEVENT_RETURN = 0x40,
    WQ_MANAGER_PRIORITY = 0x80, WQ_WORKLOOP_RETURN = 0x100, WQ_SETUP_DISPATCH = 0x400,
    KEVENT_IMMEDIATE = 1, KEVENT_ERROR_EVENTS = 2, KEVENT_STACK_DATA = 8,
    KEVENT_WORKQ = 0x20, KEVENT_WORKLOOP = 0x400, KEVENT_MUST_EXIST = 0x20000,
    KEVENT_MUST_NOT_EXIST = 0x40000,
    THREAD_QOS = 0x4000, THREAD_OVERCOMMIT = 0x10000, THREAD_NEW_SPI = 0x40000,
    THREAD_KEVENT = 0x80000, THREAD_MANAGER = 0x100000, THREAD_TSD_SET = 0x200000,
    THREAD_WORKLOOP = 0x400000,
    STACK_SIZE = 512 * 1024, PTHREAD_OFFSET = 12 * 1024, EVENT_DATA = 32 * 1024, EVENT_COUNT = 16,
};

extern int kevent_qos(int fd, const DarwinKevent *changes, int nchanges, DarwinKevent *events,
                      int nevents, void *data, size_t *available, unsigned flags);

typedef struct Workloop {
    uint64_t id;
    int fd;
    struct Workloop *next;
} Workloop;

static pthread_mutex_t workqueue_lock = PTHREAD_MUTEX_INITIALIZER;
static Workloop *workloops;
static int monitor = -1;
static int configured;

static _Noreturn void monitor_failed(const char *operation, int error) {
    fprintf(stderr, "vtrace_darwin: Shadow workqueue %s: %s\n", operation, strerror(error));
    _exit(125);
}

uint32_t vtrace_workqueue_features(void) {
    enum {
        DISPATCHFUNC = 1, FINEPRIO = 2, BSDTHREADCTL = 4, SETSELF = 8, QOS_MAINTENANCE = 0x10,
        KEVENT = 0x40, WORKLOOP = 0x80, QOS_DEFAULT = 0x40000000,
    };
    if (g_vtrace.opts.use_hv || gdb_rsp_active() || !g_vtrace.guest_mach_self_offset)
        return 0;
    return DISPATCHFUNC | FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | KEVENT | WORKLOOP | QOS_DEFAULT;
}

static unsigned thread_qos(uint32_t priority) {
    unsigned qos = (priority & 0x3f00) >> 8;
    return qos && !(qos & (qos - 1)) ? (unsigned)__builtin_ctz(qos) + 1 : 0;
}

static int launch_worker(unsigned flags, uint64_t id, const DarwinKevent *event,
                         const unsigned char *data, size_t data_size) {
    size_t page = (size_t)getpagesize();
    size_t pthread_space = (PTHREAD_OFFSET + g_vtrace.guest_pthread_size + page - 1) & ~(page - 1);
    size_t size = page + STACK_SIZE + pthread_space;
    unsigned char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return errno;
    if (mprotect(memory, page, PROT_NONE)) {
        int error = errno;
        munmap(memory, size);
        return error;
    }

    uintptr_t self = (uintptr_t)memory + page + STACK_SIZE + PTHREAD_OFFSET;
    uintptr_t sp = self;
    AArch64ThreadState initial = {0};
    initial.tls = self + g_vtrace.guest_tsd_offset;
    initial.saved_x[0] = self;
    initial.saved_x[2] = (uintptr_t)memory + page;
    initial.saved_x[4] = flags | THREAD_QOS | THREAD_NEW_SPI | THREAD_TSD_SET;
    if (event) {
        DarwinKevent *events = (DarwinKevent *)(self - EVENT_COUNT * sizeof(*events));
        sp = (uintptr_t)events - 16;
        *(uint64_t *)((uintptr_t)events - 8) = id;
        *events = *event;
        uintptr_t payload = event->ext[0];
        if (event->filter == EVFILT_MACHPORT && payload >= (uintptr_t)data &&
            payload - (uintptr_t)data < data_size) {
            sp -= data_size;
            memcpy((void *)sp, data, data_size);
            events->ext[0] = sp + (payload - (uintptr_t)data);
        }
        initial.saved_x[3] = (uintptr_t)events;
        initial.saved_x[4] |= THREAD_KEVENT | (id ? THREAD_WORKLOOP : 0);
        initial.saved_x[5] = 1;
    }
    initial.saved_sp = sp;
    int error = vtrace_dbt_launch_workqueue(&initial);
    if (error) munmap(memory, size);
    return error;
}

static Workloop *find_loop(uint64_t id) {
    for (Workloop *loop = workloops; loop; loop = loop->next) {
        if (loop->id == id) return loop;
    }
    return NULL;
}

static int open_queue(void) {
    int fd = kqueue();
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC)) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

static int watch_loop(const Workloop *loop, unsigned flags) {
    struct kevent wait;
    EV_SET(&wait, (uintptr_t)loop->fd, EVFILT_READ, flags, 0, 0, (void *)(uintptr_t)loop->id);
    return kevent(monitor, &wait, 1, NULL, 0, NULL);
}

static Workloop *create_loop(uint64_t id) {
    Workloop *loop = calloc(1, sizeof(*loop));
    if (!loop) return NULL;
    loop->id = id;
    loop->fd = open_queue();
    if (loop->fd < 0 || watch_loop(loop, EV_ADD | EV_DISPATCH)) {
        int error = errno;
        if (loop->fd >= 0) close(loop->fd);
        free(loop);
        errno = error;
        return NULL;
    }
    loop->next = workloops;
    workloops = loop;
    return loop;
}

static void *receive_events(void *context) {
    (void)context;
    for (;;) {
        struct kevent ready;
        if (kevent(monitor, NULL, 0, &ready, 1, NULL) < 0) {
            if (errno == EINTR) continue;
            monitor_failed("wait", errno);
        }
        uint64_t id = (uintptr_t)ready.udata;
        DarwinKevent event;
        _Alignas(16) unsigned char data[EVENT_DATA];
        size_t available = sizeof(data);
        pthread_mutex_lock(&workqueue_lock);
        Workloop *loop = find_loop(id);
        if (!loop || (uintptr_t)loop->fd != ready.ident) {
            pthread_mutex_unlock(&workqueue_lock);
            continue;
        }
        int count = kevent_qos(loop->fd, NULL, 0, &event, 1, data, &available, KEVENT_IMMEDIATE);
        int error = errno;
        if (count <= 0) watch_loop(loop, EV_ENABLE);
        pthread_mutex_unlock(&workqueue_lock);
        if (count < 0 && error != EINTR) monitor_failed("read event", error);
        if (count <= 0) continue;
        unsigned qos = thread_qos((uint32_t)event.qos);
        unsigned flags = qos ? qos : 4;
        if (!id && ((event.qos & 0x02000000) || (event.filter == EVFILT_TIMER && !event.qos)))
            flags |= THREAD_MANAGER;
        error = launch_worker(flags, id, &event, data, sizeof(data));
        if (error) monitor_failed("start event worker", error);
    }
}

static int open_workqueue(void) {
    if (monitor >= 0) return 0;
    if (!configured) return EINVAL;
    monitor = open_queue();
    if (monitor < 0) return errno;
    int error = 0;
    Workloop *loop = create_loop(0);
    if (!loop) {
        error = errno;
    } else {
        pthread_t receiver;
        error = pthread_create(&receiver, NULL, receive_events, NULL);
        if (!error) pthread_detach(receiver);
    }
    if (error) {
        if (loop) {
            close(loop->fd);
            free(loop);
            workloops = NULL;
        }
        close(monitor);
        monitor = -1;
    }
    return error;
}

static int configure(const uint64_t args[8]) {
    const DarwinWorkqueueConfig *config = (const void *)(uintptr_t)args[1];
    if (!config || args[2] < 16 || config->flags || !config->version || config->version > 2 ||
        (config->version == 2 && args[2] < sizeof(*config))) return EINVAL;
    configured = 1;
    return 0;
}

static int update_loop(const uint64_t args[8]) {
    struct { uint32_t version, flags; uint64_t id; } params;
    if (!args[2] || args[3] < sizeof(params)) return EINVAL;
    memcpy(&params, (void *)(uintptr_t)args[2], sizeof(params));
    if (!params.id || params.id == UINT64_MAX) return EINVAL;
    if (args[0] == 1) {
        if (params.flags) return ENOTSUP;
        if (find_loop(params.id)) return EEXIST;
        return create_loop(params.id) ? 0 : errno;
    }
    if (args[0] != 2) return EINVAL;
    for (Workloop **at = &workloops; *at; at = &(*at)->next) {
        Workloop *loop = *at;
        if (loop->id != params.id) continue;
        *at = loop->next;
        close(loop->fd);
        free(loop);
        return 0;
    }
    return ENOENT;
}

static int change_events(int64_t number, const uint64_t args[8], uint64_t *result) {
    uint64_t id = number == SYS_kevent_id ? args[0] : 0;
    unsigned flags = (unsigned)args[7];
    if (number == SYS_kevent_id && (!id || id == UINT64_MAX)) return EINVAL;
    Workloop *loop = find_loop(id);
    if (loop && (flags & KEVENT_MUST_NOT_EXIST)) return EEXIST;
    if (!loop && (flags & KEVENT_MUST_EXIST)) return ENOENT;
    if (!loop) loop = create_loop(id);
    if (!loop) return errno;
    const DarwinKevent *changes = (const void *)(uintptr_t)args[1];
    DarwinKevent *events = (void *)(uintptr_t)args[3];
    // Event delivery belongs to the guest workqueue threads, even for callers submitting changes.
    int count = kevent_qos(loop->fd, changes, (int)args[2], events, (int)args[4],
                           NULL, NULL, KEVENT_IMMEDIATE | (flags & KEVENT_ERROR_EVENTS));
    if (g_vtrace.opts.trace_enabled && !g_vtrace.opts.quiet && count > 0 && events[0].flags & EV_ERROR)
        fprintf(stderr, "workqueue event error filter=%d, ident=%#llx, flags=%#x, fflags=%#x, errno=%lld\n",
                events[0].filter, (unsigned long long)events[0].ident, events[0].flags,
                events[0].fflags, (long long)events[0].data);
    if (count < 0) return errno;
    *result = (uint64_t)count;
    return 0;
}

static int request_threads(const uint64_t args[8]) {
    unsigned qos = thread_qos((uint32_t)args[3]);
    if (!qos || !args[2] || args[2] > INT32_MAX) return EINVAL;
    unsigned flags = qos | ((args[3] & 0x80000000U) ? THREAD_OVERCOMMIT : 0);
    for (uint64_t i = 0; i < args[2]; ++i) {
        int error = launch_worker(flags, 0, NULL, NULL, 0);
        if (error) return error;
    }
    return 0;
}

// Returns -1 when the syscall is unrelated, or a Darwin errno for an intercepted call.
int vtrace_workqueue_syscall(int64_t number, const uint64_t args[8], uint64_t *result) {
    if (number != SYS_workq_open && number != SYS_workq_kernreturn &&
        number != SYS_kqueue_workloop_ctl && number != SYS_kevent_id &&
        (number != SYS_kevent_qos || !(args[7] & KEVENT_WORKQ))) return -1;
    if (!vtrace_workqueue_features()) return ENOTSUP;
    *result = 0;
    int error = 0;
    if (number == SYS_workq_kernreturn && args[0] == WQ_REQUEST)
        return request_threads(args);
    if (number == SYS_workq_kernreturn && args[0] == WQ_RETURN)
        return vtrace_pthread_restart_workqueue();

    pthread_mutex_lock(&workqueue_lock);
    if (number == SYS_workq_open) {
        error = open_workqueue();
    } else if (number == SYS_workq_kernreturn && args[0] == WQ_SETUP_DISPATCH) {
        error = configure(args);
    } else if (monitor < 0) {
        error = EINVAL;
    } else if (number == SYS_kqueue_workloop_ctl) {
        error = update_loop(args);
    } else if (number != SYS_workq_kernreturn) {
        error = change_events(number, args, result);
    } else if (args[0] == WQ_KEVENT_RETURN || args[0] == WQ_WORKLOOP_RETURN) {
        uint64_t id;
        error = vtrace_pthread_workqueue_id(&id);
        Workloop *loop = error ? NULL : find_loop(id);
        if (loop) {
            if (args[2] && kevent_qos(loop->fd, (const void *)(uintptr_t)args[1], (int)args[2],
                                      NULL, 0, NULL, NULL, KEVENT_IMMEDIATE) < 0) error = errno;
            if (watch_loop(loop, EV_ENABLE)) error = errno;
        }
        pthread_mutex_unlock(&workqueue_lock);
        return error ? error : vtrace_pthread_restart_workqueue();
    } else if (args[0] != WQ_MANAGER_PRIORITY) {
        error = ENOTSUP;
    }
    pthread_mutex_unlock(&workqueue_lock);
    return error;
}
