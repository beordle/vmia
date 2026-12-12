// A process exit must not reclaim the Mach name table under a sibling's kevent64 scan.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

enum { THREADS = 4, PORTS = 256 };
static atomic_int scanning;
static int queue;

static void *poll_ports(void *unused) {
    (void)unused;
    struct kevent64_s out;
    const struct timespec immediate = {0, 0};
    for (int first = 1;; first = 0) {
        if (kevent64(queue, NULL, 0, &out, 1, 0, &immediate) != 0) _exit(2);
        if (first) atomic_fetch_add(&scanning, 1);
    }
}

int main(void) {
    queue = kqueue();
    if (queue < 0) return 1;
    struct kevent64_s changes[PORTS] = {0};
    for (int i = 0; i < PORTS; ++i) {
        mach_port_t port;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &port)) return 1;
        EV_SET64(&changes[i], port, EVFILT_MACHPORT, EV_ADD, 0, 0, 0, 0, 0);
    }
    if (kevent64(queue, changes, PORTS, NULL, 0, 0, NULL)) return 1;
    for (int i = 0; i < THREADS; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, poll_ports, NULL)) return 1;
    }
    for (int i = 0; i < 5000; ++i) {
        if (atomic_load(&scanning) == THREADS) _exit(0);
        usleep(1000);
    }
    fprintf(stderr, "kevent scans did not start\n");
    return 1;
}
