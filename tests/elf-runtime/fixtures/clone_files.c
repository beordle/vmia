#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024 };

static void expect_closed(int fd) {
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

static struct flock record_lock(int fd, int operation) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    assert(fcntl(fd, operation, &lock) == 0);
    return lock;
}

static void run_child(void *stack, int (*entry)(void *), void *argument, int expected) {
    int flags = CLONE_VM | CLONE_VFORK | CLONE_FILES | SIGCHLD;
    pid_t child = clone(entry, (char *)stack + STACK_SIZE, flags, argument);
    if (child < 0) perror("clone with CLONE_FILES");
    assert(child > 0);
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

typedef struct {
    int files[2];
    int alias;
    int removed;
    int changed[2];
    int checked[2];
} SharedSlots;

static void *check_while_child_runs(void *argument) {
    SharedSlots *slots = argument;
    char byte;
    assert(read(slots->changed[0], &byte, 1) == 1);
    expect_closed(slots->removed);
    assert(fcntl(slots->alias, F_GETFD) == FD_CLOEXEC);
    assert(fcntl(slots->alias, F_SETFD, 0) == 0);
    assert(write(slots->checked[1], "x", 1) == 1);
    return NULL;
}

static int share_slots(void *argument) {
    SharedSlots *slots = argument;
    char byte;
    assert((slots->alias = fcntl(slots->files[1], F_DUPFD_CLOEXEC, 64)) >= 64);
    assert(close(slots->removed) == 0);
    char *const args[] = {"clone-files-missing", NULL};
    assert(execve("/clone-files-missing", args, NULL) == -1 && errno == ENOENT);
    assert(write(slots->changed[1], "x", 1) == 1);
    assert(read(slots->checked[0], &byte, 1) == 1);
    assert(fcntl(slots->alias, F_GETFD) == 0);
    return 19;
}

static void check_slots(void *stack) {
    SharedSlots slots;
    assert(pipe(slots.files) == 0 && pipe(slots.changed) == 0 && pipe(slots.checked) == 0);
    assert((slots.removed = dup(slots.files[1])) >= 0);
    pthread_t sibling;
    assert(pthread_create(&sibling, NULL, check_while_child_runs, &slots) == 0);
    run_child(stack, share_slots, &slots, 19);
    assert(pthread_join(sibling, NULL) == 0);
    expect_closed(slots.removed);
    char byte;
    assert(write(slots.alias, "y", 1) == 1 && read(slots.files[0], &byte, 1) == 1 && byte == 'y');
    assert(close(slots.alias) == 0 && close(slots.files[0]) == 0 && close(slots.files[1]) == 0);
    assert(close(slots.changed[0]) == 0 && close(slots.changed[1]) == 0);
    assert(close(slots.checked[0]) == 0 && close(slots.checked[1]) == 0);
}

typedef struct {
    int fd;
    int alias;
} LockedFile;

static int share_locks(void *argument) {
    LockedFile *file = argument;
    assert(record_lock(file->fd, F_GETLK).l_type == F_UNLCK);
    assert(close(file->alias) == 0);
    assert(record_lock(file->fd, F_OFD_GETLK).l_type == F_UNLCK);
    record_lock(file->fd, F_SETLK);
    struct flock held = record_lock(file->fd, F_OFD_GETLK);
    assert(held.l_type == F_WRLCK && held.l_pid == getpid());
    pid_t locker = getpid();
    pid_t observer = fork();
    assert(observer >= 0);
    if (!observer) {
        struct flock conflict = record_lock(file->fd, F_GETLK);
        assert(conflict.l_type == F_WRLCK && conflict.l_pid == locker);
        _exit(0);
    }
    int status;
    assert(waitpid(observer, &status, 0) == observer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return 23;
}

static int exec_child(void *argument) {
    LockedFile *file = argument;
    char close_arg[24], keep_arg[24];
    assert(fcntl(file->alias, F_SETFD, FD_CLOEXEC) == 0);
    snprintf(close_arg, sizeof(close_arg), "%d", file->alias);
    snprintf(keep_arg, sizeof(keep_arg), "%d", file->fd);
    execl("/proc/self/exe", "clone_files", close_arg, keep_arg, NULL);
    perror("exec with a shared FD table");
    return 99;
}

static void check_exec_and_locks(void *stack) {
    char path[] = "/dev/shm/vmia-clone-files-XXXXXX";
    LockedFile file = {.fd = mkstemp(path)};
    assert(file.fd >= 0 && unlink(path) == 0);
    assert((file.alias = dup(file.fd)) >= 0);
    record_lock(file.fd, F_SETLK);
    run_child(stack, share_locks, &file, 23);
    expect_closed(file.alias);
    assert(record_lock(file.fd, F_OFD_GETLK).l_type == F_WRLCK);
    assert((file.alias = dup(file.fd)) >= 0);
    run_child(stack, exec_child, &file, 29);
    assert(fcntl(file.alias, F_GETFD) == FD_CLOEXEC);
    assert(record_lock(file.fd, F_OFD_GETLK).l_type == F_WRLCK);
    assert(close(file.alias) == 0);
    assert(record_lock(file.fd, F_OFD_GETLK).l_type == F_UNLCK);
    assert(close(file.fd) == 0);
}

int main(int argc, char **argv) {
    if (argc == 3) {
        expect_closed(atoi(argv[1]));
        int fd = atoi(argv[2]);
        assert(fcntl(fd, F_GETFD) == 0 && close(fd) == 0);
        return 29;
    }
    assert(argc == 1);
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    check_slots(stack);
    check_exec_and_locks(stack);
    assert(munmap(stack, STACK_SIZE) == 0);
    puts("CLONE_FILES shares descriptor slots and POSIX locks, with private close-on-exec handling");
    return 0;
}
