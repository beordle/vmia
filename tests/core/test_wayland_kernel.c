// The compositor on an instance's own sockets (display/wayland_kernel.h), whose callbacks the host's window system
// calls from a thread of its own while the runner's dispatches, as on macOS: neither frees what the other uses.
// Without the queue's lock this ends in a crash in well under a second, with AddressSanitizer or not.
#include "display/wayland.c" // NOLINT(bugprone-suspicious-include): no library of these tests has display/
#include "display/wayland_kernel.c" // NOLINT(bugprone-suspicious-include)

#include "core/fd/sys_file.h"
#include "instance.h"

#include <pthread.h>

enum { EVENTS = 100000 };
static HostDisplayCallbacks host;
static _Atomic int done;

static void *window_system(void *unused) {
    (void)unused;
    for (int i = 0; i < EVENTS; ++i) {
        host.on_key(host.ctx, 1, 30, i % 2 == 0, 0, 0, 0, 0);
        host.on_ime_preedit(host.ctx, 1, "abc", 0, 0);
    }
    done = 1;
    return NULL;
}

int main(void) {
    static TestInstance test;
    static KernelTmpFs root;
    static GuestFdTable table;
    static KernelFiles names;
    test_instance_start(&test, 1);
    CHECK_EQ(kernel_tmpfs_init(&root), 0);
    guest_fd_table_init(&table);
    CHECK_EQ(kernel_files_init(&names, &table, GUEST_X86_64, NULL), 0);
    CHECK(kernel_files_mount(&names, "/", &kernel_tmpfs_ops, &root, (KernelFsNode){0}, 0) != NULL);

    const HostDisplayHal hal = wayland_null_display_hal();
    int error = 0;
    WaylandKernel *wk = wayland_kernel_create(&test.local.instance, &names, "/wayland-0", &hal, NULL, &error);
    CHECK_EQ(error, 0);
    if (!wk) return check_result();
    wayland_compositor_callbacks(wayland_kernel_compositor(wk), &host);
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, window_system, NULL), 0);
    int moved;
    while (!done) wayland_kernel_dispatch(wk, &moved);
    CHECK_EQ(pthread_join(thread, NULL), 0);
    wayland_kernel_dispatch(wk, &moved);
    CHECK_EQ(wk->comp->ev_count, 0);
    wayland_kernel_destroy(wk);
    return check_result();
}
