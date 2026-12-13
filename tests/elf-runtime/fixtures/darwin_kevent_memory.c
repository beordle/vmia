// Splitting a mapping in another thread must not invalidate the unchanged
// pages used for kevent64, local Mach receives, getentropy and psynch.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>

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
    area = mmap(NULL, 5 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (area == MAP_FAILED || mprotect(area + 3 * page, page, PROT_NONE)) return 1;
    struct kevent64_s *change = (void *)(area + 4 * page), *out = change + 1;
    struct timespec *timeout = (void *)(out + 1);
    *timeout = (struct timespec){0, 0};
    pthread_mutex_t *mutex = (void *)(area + 2 * page);
    pthread_cond_t *cond = (void *)(area + 4 * page + page / 2);
    if (pthread_mutex_init(mutex, NULL) || pthread_cond_init(cond, NULL)) return 1;
    pthread_t worker;
    if (pthread_create(&worker, NULL, change_protection, NULL)) return 1;
    while (!atomic_load(&changes)) usleep(100);
    int initial = atomic_load(&changes);
    for (int i = 0; i < 2048; ++i) {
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
        if (i % 16 == 0) {
            // The mapping before the mutex and condition changes while the
            // caller sleeps. Neither object itself loses write permission.
            if (pthread_mutex_lock(mutex)) return 1;
            struct timespec delay = {.tv_nsec = 10000};
            int result = pthread_cond_timedwait_relative_np(cond, mutex, &delay);
            if (result && result != ETIMEDOUT) {
                fprintf(stderr, "condition wait at %d returned %d\n", i, result);
                return 1;
            }
            if (pthread_mutex_unlock(mutex)) return 1;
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
    return munmap(area, 5 * page) != 0;
}
