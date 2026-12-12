// A level-triggered dispatch source must recheck readiness after the handler drains the socket.
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int reader;
static dispatch_semaphore_t called;
static atomic_char received;

static void on_cancel(void *context) {
    (void)context;
    close(reader);
    dispatch_semaphore_signal(called);
}

static void on_read(void *context) {
    (void)context;
    char byte;
    received = recv(reader, &byte, 1, MSG_DONTWAIT) == 1 ? byte : 0;
    dispatch_semaphore_signal(called);
}

int main(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair)) return 1;
    reader = pair[0];
    called = dispatch_semaphore_create(0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, reader, 0,
                                                     dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    if (!called || !source) return 2;
    dispatch_source_set_event_handler_f(source, on_read);
    dispatch_source_set_cancel_handler_f(source, on_cancel);
    for (char byte = 'a'; byte <= 'b'; ++byte) {
        if (send(pair[1], &byte, 1, 0) != 1) return 3;
        if (byte == 'a') dispatch_activate(source);
        if (dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 5;
        if (received != byte) return 6;
        if (!dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC))) {
            fputs("read event repeated on an empty socket\n", stderr);
            return 4;
        }
    }
    dispatch_source_cancel(source);
    if (dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 7;
    close(pair[1]);
    dispatch_release(source);
    dispatch_release(called);
    return 0;
}
