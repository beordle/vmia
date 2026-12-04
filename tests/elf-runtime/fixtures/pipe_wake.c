#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

enum { ROUNDS = 512, CONTROL_ROUNDS = 16 };

static int expect_event(int queue, uint64_t marker, uint32_t flags) {
    struct epoll_event event;
    return epoll_wait(queue, &event, 1, 5000) == 1 && event.data.u64 == marker && event.events == flags;
}

static int add_pipe(int queue, int fd, uint64_t marker) {
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = marker};
    return epoll_ctl(queue, EPOLL_CTL_ADD, fd, &event);
}

static int serve(int request, int reply, int idle) {
    int queue = epoll_create1(EPOLL_CLOEXEC);
    if (queue < 0 || add_pipe(queue, request, 1) || add_pipe(queue, idle, 2)) return 1;
    int reader = dup(request);
    if (reader < 0 || close(request)) return 1;
    for (unsigned i = 0; i < ROUNDS; ++i) {
        unsigned char byte;
        if (!expect_event(queue, 1, EPOLLIN) || read(reader, &byte, 1) != 1 || byte != (unsigned char)i)
            return 2;
        byte ^= 0xff;
        if (write(reply, &byte, 1) != 1) return 3;
    }
    unsigned char byte;
    return !expect_event(queue, 1, EPOLLHUP) || read(reader, &byte, 1) != 0 ? 4 : 0;
}

static int roundtrips(void) {
    int request[2], reply[2], idle[2];
    if (pipe(request) || pipe(reply) || pipe(idle)) return 5;
    unsigned char byte;
    if (fcntl(reply[0], F_SETFL, O_NONBLOCK) || read(reply[0], &byte, 1) != -1 || errno != EAGAIN ||
        fcntl(reply[0], F_SETFL, 0))
        return 6;
    pid_t child = fork();
    if (child < 0) return 7;
    if (!child) {
        close(request[1]);
        close(reply[0]);
        _exit(serve(request[0], reply[1], idle[0]));
    }
    close(request[0]);
    close(reply[1]);
    for (unsigned i = 0; i < ROUNDS; ++i) {
        byte = (unsigned char)i;
        if (write(request[1], &byte, 1) != 1 || read(reply[0], &byte, 1) != 1 ||
            byte != (unsigned char)(i ^ 0xff))
            return 8;
    }
    close(request[1]);
    close(reply[0]);
    close(idle[0]);
    close(idle[1]);
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 9;
}

struct control {
    int queue;
    int target[2];
    int error;
};

static void *add_readable_pipe(void *argument) {
    struct control *control = argument;
    char data = 'x';
    usleep(2000);
    control->error = write(control->target[1], &data, 1) != 1 ||
                     add_pipe(control->queue, control->target[0], 2);
    return NULL;
}

static int control_wakes(void) {
    int queue = epoll_create1(EPOLL_CLOEXEC), idle[2];
    if (queue < 0 || pipe(idle) || add_pipe(queue, idle[0], 1)) return 10;
    for (int i = 0; i < CONTROL_ROUNDS; ++i) {
        struct control control = {.queue = queue};
        pthread_t thread;
        if (pipe(control.target) || pthread_create(&thread, NULL, add_readable_pipe, &control)) return 11;
        int event = expect_event(queue, 2, EPOLLIN);
        if (pthread_join(thread, NULL) || control.error || !event) return 12;
        if (epoll_ctl(queue, EPOLL_CTL_DEL, control.target[0], NULL)) return 13;
        close(control.target[0]);
        close(control.target[1]);
    }
    struct epoll_event event;
    return epoll_wait(queue, &event, 1, 20) == 0 ? 0 : 14;
}

int main(void) {
    int error = roundtrips();
    if (!error) error = control_wakes();
    if (error) {
        fprintf(stderr, "pipe wake check %d failed\n", error);
        return 1;
    }
    puts("pipe replies and epoll wakeups OK");
    return 0;
}
