#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { WAITERS = 3, WAIT_MS = 2000 };

typedef struct {
    int epoll;
    int ready_pipe;
    int result;
    uint32_t expected;
} Waiter;

static int wait_for_event(Waiter *waiter) {
    if (write(waiter->ready_pipe, "w", 1) != 1) return 2;
    struct epoll_event event = {0};
    int count = epoll_wait(waiter->epoll, &event, 1, WAIT_MS);
    if (count == 0) return 0;
    if (count == 1 && event.events == waiter->expected) return 1;
    fprintf(stderr, "epoll_wait count=%d errno=%d events=%#x\n", count, errno, event.events);
    return 2;
}

static void *wait_thread(void *arg) {
    Waiter *waiter = arg;
    waiter->result = wait_for_event(waiter);
    return NULL;
}

static int start_waiters(Waiter waiters[], int ready_pipe, int processes, int close_fd,
                         pthread_t threads[], pid_t children[]) {
    for (int i = 0; i < WAITERS; ++i) {
        if (processes) {
            children[i] = fork();
            if (children[i] < 0) return -1;
            if (children[i] == 0) {
                close(ready_pipe);
                if (close_fd >= 0) close(close_fd);
                for (int j = 0; j < WAITERS; ++j)
                    if (j != i) close(waiters[j].epoll);
                _exit(wait_for_event(&waiters[i]));
            }
        } else if (pthread_create(&threads[i], NULL, wait_thread, &waiters[i])) {
            return -1;
        }
    }
    return 0;
}

static int finish_waiter(Waiter *waiter, int processes, pthread_t thread, pid_t child) {
    if (processes) {
        int status;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 2;
        return WEXITSTATUS(status);
    }
    if (pthread_join(thread, NULL)) return 2;
    return waiter->result;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) return 2;
    int fifo = argc == 3 && strcmp(argv[2], "fifo") == 0;
    if (argc == 3 && !fifo) return 2;
    int ordinary = strcmp(argv[1], "ordinary") == 0;
    int mixed = strcmp(argv[1], "mixed") == 0;
    int processes = fifo || strcmp(argv[1], "fork") == 0;
    int burst = strcmp(argv[1], "burst") == 0;
    int eof = fifo && strcmp(argv[1], "eof") == 0;
    if (!ordinary && !mixed && !burst && !eof && strcmp(argv[1], "fork") != 0 && strcmp(argv[1], "exclusive") != 0)
        return 2;

    Waiter waiters[WAITERS] = {0};
    pthread_t threads[WAITERS] = {0};
    pid_t children[WAITERS] = {0};
    int ready[2];
    char fifo_path[] = "/dev/shm/elfrun-epoll-fifo-XXXXXX";
    int writer, readers[WAITERS];
    if (fifo) {
        int temp = mkstemp(fifo_path);
        if (temp < 0 || close(temp) || unlink(fifo_path) || mkfifo(fifo_path, 0600)) return 2;
        for (int i = 0; i < WAITERS; ++i) {
            readers[i] = open(fifo_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (readers[i] < 0) return 2;
        }
        writer = open(fifo_path, O_WRONLY | O_CLOEXEC);
        if (unlink(fifo_path)) return 2;
    } else {
        writer = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        for (int i = 0; i < WAITERS; ++i) readers[i] = writer;
    }
    if (writer < 0 || pipe(ready) < 0) return 2;
    for (int i = 0; i < WAITERS; ++i) {
        waiters[i] = (Waiter){.epoll = epoll_create1(EPOLL_CLOEXEC), .ready_pipe = ready[1],
                              .expected = eof ? EPOLLHUP : EPOLLIN};
        struct epoll_event interest = {.events = EPOLLIN};
        if (!ordinary && !(mixed && i == 0)) interest.events |= EPOLLEXCLUSIVE;
        if (waiters[i].epoll < 0 || epoll_ctl(waiters[i].epoll, EPOLL_CTL_ADD, readers[i], &interest) < 0)
            return 2;
    }
    if (start_waiters(waiters, ready[0], processes, fifo ? writer : -1, threads, children)) return 2;
    for (int i = 0; i < WAITERS; ++i) {
        char arrived;
        if (read(ready[0], &arrived, 1) != 1) return 2;
    }
    // Each waiter signalled immediately before entering epoll_wait. Give them time to block.
    struct timespec delay = {.tv_nsec = 200000000};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
    uint64_t value = 1;
    size_t payload = fifo ? 1 : sizeof(value);
    if (eof) {
        if (close(writer)) return 2;
    } else {
        if (write(writer, &value, payload) != (ssize_t)payload) return 2;
        if (burst && write(writer, &value, payload) != (ssize_t)payload) return 2;
    }

    int notified = 0, first = 0;
    for (int i = 0; i < WAITERS; ++i) {
        int result = finish_waiter(&waiters[i], processes, threads[i], children[i]);
        if (result > 1) return 2;
        if (i == 0) first = result;
        notified += result;
        close(waiters[i].epoll);
    }
    if (fifo) {
        if (read(readers[0], &value, 2) != (eof ? 0 : 1 + burst)) return 2;
        for (int i = 0; i < WAITERS; ++i) close(readers[i]);
    } else if (read(writer, &value, sizeof(value)) != sizeof(value) || value != (uint64_t)(1 + burst)) {
        return 2;
    }
    if (!eof) close(writer);
    if (fifo)
        printf("FANOUT source=fifo mode=%s notified=%d/%d\n", argv[1], notified, WAITERS);
    else
        printf("FANOUT mode=%s notified=%d/%d counter=%llu\n", argv[1], notified, WAITERS,
               (unsigned long long)value);
    int expected = ordinary || eof ? WAITERS : 1 + (mixed || burst);
    return notified != expected || (mixed && !first);
}
