#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int pipe_fds[2];
static int futex_word;

static void *blocking_read(void *unused) {
    (void)unused;
    printf("perf-fixture read tid=%ld\n", syscall(SYS_gettid));
    char byte;
    return read(pipe_fds[0], &byte, 1) == 1 && byte == 'x' ? NULL : &futex_word;
}

static void *blocking_futex(void *unused) {
    (void)unused;
    printf("perf-fixture futex tid=%ld\n", syscall(SYS_gettid));
    const struct timespec deadline = {.tv_nsec = 60000000};
    long result = syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, &deadline, NULL, 0);
    return result == -1 && errno == ETIMEDOUT ? NULL : &futex_word;
}

static int epoll_child(void) {
    printf("perf-fixture epoll_wait tid=%ld\n", syscall(SYS_gettid));
    int fd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event;
    return fd < 0 || syscall(SYS_epoll_wait, fd, &event, 1, 80) != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 2 && !strcmp(argv[1], "epoll-child")) return epoll_child();
    pthread_t reader, futex;
    if (pipe(pipe_fds) || pthread_create(&reader, NULL, blocking_read, NULL) ||
        pthread_create(&futex, NULL, blocking_futex, NULL)) return 1;
    pid_t child = fork();
    if (!child) {
        execl(argv[0], argv[0], "epoll-child", (char *)NULL);
        _exit(2);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status ||
        write(pipe_fds[1], "x", 1) != 1) return 3;
    void *read_result, *futex_result;
    if (pthread_join(reader, &read_result) || pthread_join(futex, &futex_result) || read_result || futex_result)
        return 4;
    puts("perf-fixture ok");
    return 0;
}
