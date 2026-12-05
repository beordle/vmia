// Guest FD closure drops the process's record locks and preserves surviving OFD locks.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int lock_at(int fd, int command, off_t offset) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = offset, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static int expect_lock(int fd, off_t offset, short type, pid_t owner, const char *stage) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = offset, .l_len = 1};
    if (fcntl(fd, F_OFD_GETLK, &lock) == 0 && lock.l_type == type &&
        (type == F_UNLCK || lock.l_pid == owner)) return 0;
    fprintf(stderr, "%s: byte %lld has type %d and owner %d, expected %d and %d (errno %d)\n",
            stage, (long long)offset, lock.l_type, (int)lock.l_pid, type, (int)owner, errno);
    return 1;
}

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int check_closes(const char *path, int fd) {
    int observer = open(path, O_RDONLY | O_CLOEXEC);
    if (observer < 0) return fail("open lock observer");
    pid_t owner = getpid();

    int alias = dup(fd);
    if (alias < 0 || lock_at(fd, F_SETLK, 0) || dup2(fd, fd) != fd) return fail("dup2 to the same fd");
    if (expect_lock(observer, 0, F_WRLCK, owner, "dup2 self")) return 1;
    if (dup2(fd, alias) != alias) return fail("dup2 over alias");
    if (expect_lock(observer, 0, F_UNLCK, 0, "dup2 over alias")) return 1;

    if (lock_at(fd, F_SETLK, 0) || dup3(fd, alias, O_CLOEXEC) != alias ||
        fcntl(alias, F_GETFD) != FD_CLOEXEC)
        return fail("dup3 over alias");
    if (expect_lock(observer, 0, F_UNLCK, 0, "dup3 over alias")) return 1;

    if (lock_at(fd, F_SETLK, 0) || close(alias)) return fail("close alias");
    if (expect_lock(observer, 0, F_UNLCK, 0, "close alias")) return 1;
    if (lock_at(fd, F_SETLK, 0) || close(observer)) return fail("close independent open");
    observer = open(path, O_RDONLY | O_CLOEXEC);
    if (observer < 0) return fail("open lock observer");
    int error = expect_lock(observer, 0, F_UNLCK, 0, "close independent open") ||
                expect_lock(observer, 64, F_WRLCK, -1, "surviving OFD lock");
    return close(observer) ? fail("close lock observer") : error;
}

typedef struct {
    int fd, error;
    _Atomic int tid;
} LockWait;

static void *wait_for_lock(void *argument) {
    LockWait *waiter = argument;
    atomic_store(&waiter->tid, (int)syscall(SYS_gettid));
    waiter->error = lock_at(waiter->fd, F_SETLKW, 0) == -1 ? errno : 0;
    return NULL;
}

static int lock_waiter_is_blocked(const LockWait *waiter) {
    char path[64], status[128];
    const struct timespec retry = {.tv_nsec = 1000000};
    for (int attempt = 0; attempt < 3000; ++attempt) {
        int tid = atomic_load(&waiter->tid);
        if (tid > 0) {
            snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t size = read(fd, status, sizeof(status) - 1);
                close(fd);
                if (size > 0) {
                    status[size] = 0;
                    char *name_end = strrchr(status, ')');
                    if (name_end && name_end[1] == ' ' && name_end[2] == 'S') return 1;
                }
            }
        }
        nanosleep(&retry, NULL);
    }
    return 0;
}

static int check_close_while_waiting(const char *path, int fd) {
    int child_ready[2], release[2];
    if (pipe(child_ready) || pipe(release)) return fail("make lock test gates");
    pid_t child = fork();
    if (child < 0) return fail("fork lock holder");
    char byte;
    if (!child) {
        close(child_ready[0]);
        close(release[1]);
        _exit(lock_at(fd, F_SETLK, 0) || write(child_ready[1], "c", 1) != 1 ||
              read(release[0], &byte, 1) != 0);
    }
    close(child_ready[1]);
    close(release[0]);
    if (read(child_ready[0], &byte, 1) != 1 || close(child_ready[0]))
        return fail("wait for child to hold the lock");

    int alias = dup(fd);
    LockWait waiter = {.fd = alias};
    pthread_t thread;
    if (alias < 0) return fail("duplicate fd for blocking request");
    int create_error = pthread_create(&thread, NULL, wait_for_lock, &waiter);
    if (create_error) {
        fprintf(stderr, "start blocking lock request: %s\n", strerror(create_error));
        close(alias);
        close(release[1]);
        waitpid(child, NULL, 0);
        return 1;
    }
    int blocked = lock_waiter_is_blocked(&waiter);
    int close_error = close(alias);
    int release_error = close(release[1]);
    int join_error = pthread_join(thread, NULL);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("reap lock holder");
    if (!blocked || close_error || release_error || join_error) {
        fputs("failed to close the fd while F_SETLKW was blocked\n", stderr);
        return 1;
    }
    if (waiter.error != EBADF) {
        fprintf(stderr, "lock request on closed fd returned errno %d, expected EBADF\n", waiter.error);
        return 1;
    }
    int observer = open(path, O_RDONLY | O_CLOEXEC);
    if (observer < 0) return fail("open race observer");
    int error = expect_lock(observer, 0, F_UNLCK, 0, "close racing with F_SETLKW") ||
                expect_lock(observer, 64, F_WRLCK, -1, "OFD lock after the race");
    return close(observer) ? fail("close race observer") : error;
}

int main(int argc, char **argv) {
    int race_only = argc == 2 && !strcmp(argv[1], "race");
    if (argc != 1 && !race_only) return 2;
    char path[] = "/tmp/vmia-posix-lock-close.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || lock_at(fd, F_OFD_SETLK, 64)) return fail("take description lock");
    int error = (!race_only && check_closes(path, fd)) || check_close_while_waiting(path, fd);
    if (close(fd) || unlink(path)) return fail("remove lock test file");
    if (error) return error;
    puts("guest fd closure released POSIX locks and preserved OFD locks");
    return 0;
}
