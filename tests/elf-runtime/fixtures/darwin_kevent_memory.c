// Splitting a mapping in another thread must not invalidate the unchanged
// pages used for kevent64, kevent_id, local Mach receives, getentropy and psynch.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

#include "../../../runtime/abi/darwin/wire.h"

extern int kevent_id(uint64_t, const DarwinKevent *, int, DarwinKevent *, int, void *, size_t *, unsigned);
static void signal_ready(void *done) { dispatch_semaphore_signal(done); }

static atomic_int stop, changes;
static char *area;
static size_t page;

static void *change_protection(void *unused) {
    (void)unused;
    for (unsigned i = 0; !atomic_load(&stop); ++i) {
        int prot = i & 1 ? PROT_READ | PROT_WRITE : PROT_READ;
        if (mprotect(area + page, page, prot)) _exit(2);
        atomic_fetch_add(&changes, 1);
    }
    return NULL;
}

int main(void) {
    page = (size_t)getpagesize();
    int queue = kqueue();
    mach_port_t port;
    if (queue < 0 || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    area = mmap(NULL, 129 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (area == MAP_FAILED || mprotect(area + 3 * page, page, PROT_NONE)) return 1;
    // Force the VMA lookup across many disjoint spans.
    for (int i = 7; i < 129; i += 2)
        if (mprotect(area + i * page, page, PROT_READ)) return 1;
    struct kevent64_s *change = (void *)(area + 4 * page), *out = change + 1;
    struct timespec *timeout = (void *)(out + 1);
    *timeout = (struct timespec){0, 0};
    pthread_mutex_t *mutex = (void *)(area + 2 * page + 256);
    pthread_cond_t *cond = (void *)(area + 4 * page + page / 2);
    if (pthread_mutex_init(mutex, NULL) || pthread_cond_init(cond, NULL)) return 1;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), done, signal_ready);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 1;
    dispatch_release(done);
    enum { WORKLOOP_OPTIONS = 0x403, WORKLOOP_FILTER = -17, REQUEST = 1, IGNORE_ESTALE = 0x100 };
    uint64_t loop = (uintptr_t)&loop;
    uint64_t *state = (void *)(area + 2 * page);
    *state = loop;
    DarwinKevent *input = (void *)(area + 4 * page + 512), *receipt = input + 1;
    *input = (DarwinKevent){.ident = loop, .filter = WORKLOOP_FILTER, .flags = EV_ADD | EV_DELETE | EV_ENABLE,
                           .fflags = REQUEST | IGNORE_ESTALE, .udata = loop,
                           .ext = {0, (uintptr_t)state, UINT64_MAX, loop + 1}};
    pthread_t worker;
    if (pthread_create(&worker, NULL, change_protection, NULL)) return 1;
    while (!atomic_load(&changes)) usleep(100);
    int initial = atomic_load(&changes);
    for (int i = 0; i < 2048; ++i) {
        // A stale request must be ignored. The state and both buffers remain mapped.
        size_t available = 0;
        int n = kevent_id(loop, input, 1, receipt, 1, NULL, &available, WORKLOOP_OPTIONS);
        if (n != 0) {
            fprintf(stderr, "workloop change %d returned %d, errno %d, receipt %lld\n",
                    i, n, errno, receipt->data);
            _exit(1);
        }
        if (i % 16 == 0) {
            if (pthread_mutex_lock(mutex)) return 1;
            struct timespec delay = {.tv_nsec = 10000};
            int result = pthread_cond_timedwait_relative_np(cond, mutex, &delay);
            if (result && result != ETIMEDOUT) return 1;
            if (pthread_mutex_unlock(mutex)) return 1;
        }
        mach_msg_header_t send = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
                                  .msgh_size = sizeof(send), .msgh_remote_port = port, .msgh_id = i + 1};
        struct { mach_msg_header_t header; mach_msg_trailer_t trailer; } received = {0};
        mach_msg_return_t kr = mach_msg(&send, MACH_SEND_MSG, sizeof(send), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        if (!kr) kr = mach_msg(&received.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received), port, 0,
                               MACH_PORT_NULL);
        if (kr || received.header.msgh_id != i + 1 || received.trailer.msgh_trailer_size != sizeof(received.trailer)) {
            fprintf(stderr, "local Mach message %d failed (kr %#x)\n", i, kr);
            return 1;
        }
        unsigned char bytes[8];
        if (getentropy(bytes, sizeof(bytes))) {
            perror("getentropy on stack");
            return 1;
        }
        EV_SET64(change, port, EVFILT_MACHPORT, EV_ADD, 0, 0, 0, 0, 0);
        if (kevent64(queue, change, 1, NULL, 0, 0, NULL)) {
            perror("register Mach port");
            return 1;
        }
        EV_SET64(change, 1, EVFILT_USER, EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, 0, 0, 0);
        if (kevent64(queue, change, 1, out, 1, 0, NULL) != 1 || !(out->flags & EV_ERROR) || out->data) {
            fprintf(stderr, "invalid kevent receipt at %d (errno %d)\n", i, errno);
            return 1;
        }
        EV_SET64(change, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
        if (kevent64(queue, change, 1, out, 1, 0, timeout) != 1 || out->filter != EVFILT_USER) {
            fprintf(stderr, "missing user event at %d (errno %d)\n", i, errno);
            return 1;
        }
    }
    atomic_store(&stop, 1);
    if (pthread_join(worker, NULL) || atomic_load(&changes) == initial) return 1;
    if (pthread_cond_destroy(cond) || pthread_mutex_destroy(mutex)) return 1;
    close(queue);
    if (mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1)) return 1;
    return munmap(area, 129 * page) != 0;
}
