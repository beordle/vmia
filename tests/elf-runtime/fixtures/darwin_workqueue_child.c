#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/event.h>
#include <unistd.h>

#include "../../../runtime/abi/darwin/wire.h"

extern int kevent_id(uint64_t id, const DarwinKevent *changes, int nchanges, DarwinKevent *events, int nevents,
                     void *data, size_t *available, unsigned flags);

static void on_worker(void *context) {
    if (pthread_main_np()) _exit(2);
    dispatch_semaphore_signal(context);
}

static int verify_handoff_without_sync_chain(void) {
    enum { WORKLOOP_FILTER = -17, WORKLOOP_OPTIONS = 0x403, SYNC_IPC = 0x80000000u, IGNORE_ESTALE = 0x100 };
    mach_port_t task = mach_task_self(), port;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    uint64_t workloop = (uintptr_t)&workloop;
    uint64_t expected = workloop;
    DarwinKevent change = {.ident = port, .filter = WORKLOOP_FILTER, .flags = EV_ADD | EV_DISABLE,
                          .fflags = SYNC_IPC | IGNORE_ESTALE, .udata = workloop,
                          .ext = {0, (uintptr_t)&expected, UINT64_MAX, workloop}};
    DarwinKevent event;
    size_t available = 0;
    if (kevent_id(workloop, &change, 1, &event, 1, NULL, &available, WORKLOOP_OPTIONS) != 1 ||
        !(event.flags & EV_ERROR) || event.data != ENOENT) return 1;
    ++expected;
    if (kevent_id(workloop, &change, 1, &event, 1, NULL, &available, WORKLOOP_OPTIONS)) return 1;
    change.flags = EV_ADD | EV_DELETE | EV_ENABLE;
    change.fflags = SYNC_IPC;
    if (kevent_id(workloop, &change, 1, &event, 1, NULL, &available, WORKLOOP_OPTIONS) != 1 ||
        !(event.flags & EV_ERROR) || event.data != ENOENT) return 1;
    return mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1) != KERN_SUCCESS;
}

int main(void) {
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    if (!queue || !done) return 1;
    // Submit more jobs than the experimental pool can create threads for.
    for (unsigned i = 0; i < 12; ++i) {
        dispatch_async_f(queue, done, on_worker);
        if (dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER)) return 1;
    }
    if (verify_handoff_without_sync_chain()) return 1;
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
