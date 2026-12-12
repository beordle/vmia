// Keep just two registrations live while failed deletions compete with adds for the next free slot.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdio.h>
#include <sys/event.h>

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

int main(void) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), done, worker);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 1;
    uint64_t loop = (uintptr_t)&loop;
    if (change(loop, 1, EV_ADD, 0) || change(loop, 2, EV_ADD, 0)) return 1;
    for (unsigned i = 1; i < 10000; ++i) {
        if (change(loop, i, EV_DELETE, 0) || change(loop, i, EV_DELETE, ENOENT) ||
            change(loop, i + 2, EV_ADD, 0)) return 1;
    }
    return change(loop, 10000, EV_DELETE, 0) || change(loop, 10001, EV_DELETE, 0);
}
