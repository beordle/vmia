// Keep just two registrations live while failed deletions compete with adds for the next free slot.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/mman.h>

#include "../../../runtime/abi/darwin/wire.h"

extern int kevent_id(uint64_t id, const DarwinKevent *changes, int nchanges, DarwinKevent *events, int nevents,
                     void *data, size_t *available, unsigned flags);

static int change(uint64_t loop, uint64_t ident, uint16_t flags, int expected) {
    enum { WORKLOOP_OPTIONS = 0x403 };
    DarwinKevent in = {.ident = ident, .filter = EVFILT_USER, .flags = flags}, out = {0};
    size_t available = 0;
    int n = kevent_id(loop, &in, 1, &out, 1, NULL, &available, WORKLOOP_OPTIONS);
    if (expected ? n == 1 && (out.flags & EV_ERROR) && out.data == expected : n == 0) return 0;
    fprintf(stderr, "ident=%llu flags=%u: returned %d, error %lld, expected %d\n", ident, flags, n, out.data, expected);
    return 1;
}

static void worker(void *done) { dispatch_semaphore_signal(done); }

static void count_callback(void *ctx) {
    atomic_fetch_add((_Atomic unsigned *)ctx, 1);
}

static int check_groups(void) {
    enum { QUEUES = 16, ROUNDS = 32 };
    dispatch_queue_t queues[QUEUES];
    for (int n = 0; n < QUEUES; ++n) queues[n] = dispatch_queue_create("group.worker", DISPATCH_QUEUE_SERIAL);
    _Atomic unsigned completions = 0, notifications = 0;
    for (int i = 0; i < ROUNDS; ++i) {
        dispatch_group_t work = dispatch_group_create();
        dispatch_group_enter(work);
        for (int n = 0; n < QUEUES; ++n) {
            dispatch_group_notify_f(work, queues[n], &notifications, count_callback);
            dispatch_group_async_f(work, queues[n], &completions, count_callback);
        }
        dispatch_group_leave(work);
        dispatch_release(work);
    }
    for (int i = 0; i < 1500 && notifications < QUEUES * ROUNDS; ++i) usleep(10000);
    if (completions != QUEUES * ROUNDS || notifications != QUEUES * ROUNDS) _exit(1);
    for (int n = 0; n < QUEUES; ++n) dispatch_release(queues[n]);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--groups")) return check_groups();
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), done, worker);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 1;
    uint64_t loop = (uintptr_t)&loop;
    if (argc == 2 && (!strcmp(argv[1], "--fault") || !strcmp(argv[1], "--fault-report"))) {
        size_t page = (size_t)getpagesize();
        void *unreadable = mmap(NULL, page, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (unreadable == MAP_FAILED) return 1;
        DarwinKevent out = {0};
        size_t available = 0;
        int n = kevent_id(loop, unreadable, 1, &out, 1, NULL, &available, 0x403);
        if (n != -1 || errno != EFAULT) {
            fprintf(stderr, "inaccessible kevent change returned %d, errno %d\n", n, errno);
            return 1;
        }
        if (!strcmp(argv[1], "--fault-report")) __builtin_trap();
        return munmap(unreadable, page) != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--guard-report")) {
        // Shadow only. An unmapped guard must produce a receipt before the diagnostic trap.
        DarwinKevent in = {.ident = loop, .filter = -17, .flags = EV_ADD | EV_DELETE | EV_ENABLE,
                           .fflags = 1, .ext = {0, 1, 1, 1}}, out = {0};
        size_t available = 0;
        int n = kevent_id(loop, &in, 1, &out, 1, NULL, &available, 0x403);
        if (n != 1 || !(out.flags & EV_ERROR) || out.data != EFAULT) return 1;
        __builtin_trap();
    }
    if (argc == 2 && !strcmp(argv[1], "--receipt-report")) {
        // Run only under Shadow to check the diagnostic channel.
        if (change(loop, 42, EV_DELETE, ENOENT)) return 1;
        __builtin_trap();
    }
    if (change(loop, 1, EV_ADD, 0) || change(loop, 2, EV_ADD, 0)) return 1;
    for (unsigned i = 1; i < 10000; ++i) {
        if (change(loop, i, EV_DELETE, 0) || change(loop, i, EV_DELETE, ENOENT) ||
            change(loop, i + 2, EV_ADD, 0)) return 1;
    }
    return change(loop, 10000, EV_DELETE, 0) || change(loop, 10001, EV_DELETE, 0);
}
