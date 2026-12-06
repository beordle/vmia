#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024 };

typedef struct {
    const char *cwd;
    int ready[2], checked[2], data[2];
    int removed, event, epoll;
} Shared;

static void *observe(void *arg) {
    Shared *shared = arg;
    char byte, cwd[4096];
    assert(read(shared->ready[0], &byte, 1) == 1 && byte == 'r');
    assert(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, shared->cwd));
    assert(umask(0027) == 0077);
    assert(fcntl(shared->removed, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(shared->data[1], F_GETFD) == FD_CLOEXEC);
    assert(fcntl(shared->data[1], F_SETFD, 0) == 0);
    assert(write(shared->checked[1], "c", 1) == 1);
    return NULL;
}

static int child(void *arg) {
    Shared *shared = arg;
    assert(chdir(shared->cwd) == 0 && umask(0077) == 0022);
    assert(close(shared->removed) == 0);
    assert(pipe2(shared->data, O_CLOEXEC) == 0);
    shared->event = eventfd(3, EFD_CLOEXEC | EFD_NONBLOCK);
    shared->epoll = epoll_create1(EPOLL_CLOEXEC);
    assert(shared->event >= 0 && shared->epoll >= 0);
    struct epoll_event interest = {.events = EPOLLIN, .data.u64 = 17};
    assert(epoll_ctl(shared->epoll, EPOLL_CTL_ADD, shared->event, &interest) == 0);
    assert(write(shared->ready[1], "r", 1) == 1);
    char byte;
    assert(read(shared->checked[0], &byte, 1) == 1 && byte == 'c');
    assert(umask(0077) == 0027 && fcntl(shared->data[1], F_GETFD) == 0);
    assert(write(shared->data[1], "x", 1) == 1);
    return 19;
}

int main(void) {
    char directory[] = "/tmp/vmia-clone-fd-resources-XXXXXX";
    assert(mkdtemp(directory));
    Shared shared = {.cwd = directory};
    int original = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(original >= 0 && pipe(shared.ready) == 0 && pipe(shared.checked) == 0);
    shared.removed = fcntl(shared.ready[1], F_DUPFD_CLOEXEC, 128);
    assert(shared.removed >= 128);
    mode_t mask = umask(0022);
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, observe, &shared) == 0);
    pid_t pid = clone(child, (char *)stack + STACK_SIZE, CLONE_VM | CLONE_VFORK | CLONE_FILES | CLONE_FS | SIGCHLD,
                      &shared);
    if (pid < 0) perror("clone with CLONE_FILES and CLONE_FS");
    assert(pid > 0);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 19);
    assert(pthread_join(thread, NULL) == 0);
    struct epoll_event event;
    assert(epoll_wait(shared.epoll, &event, 1, 0) == 1 && event.events == EPOLLIN && event.data.u64 == 17);
    uint64_t counter;
    assert(read(shared.event, &counter, sizeof(counter)) == sizeof(counter) && counter == 3);
    assert(epoll_wait(shared.epoll, &event, 1, 0) == 0);
    char byte;
    assert(read(shared.data[0], &byte, 1) == 1 && byte == 'x');
    assert(close(shared.data[1]) == 0 && read(shared.data[0], &byte, 1) == 0);
    const int close_fds[] = {shared.ready[0], shared.ready[1], shared.checked[0], shared.checked[1],
                             shared.data[0], shared.event, shared.epoll};
    for (size_t n = 0; n < sizeof(close_fds) / sizeof(close_fds[0]); ++n) assert(close(close_fds[n]) == 0);
    assert(umask(mask) == 0077);
    assert(fchdir(original) == 0 && close(original) == 0 && rmdir(directory) == 0);
    assert(munmap(stack, STACK_SIZE) == 0);
    puts("clone shares FS state and preserves child-created pipe, eventfd and epoll after exit");
    return 0;
}
