// CLONE_VFORK | CLONE_VM exercises vfork with a separate child stack.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PARENT_BYTE = 0, CHILD_BYTE = 64 };

typedef struct {
    const char *path;
    int fd;
    pid_t pid;
    int parent_owner, conflict_error, lock_error, child_owner;
    int release[2], ready[2];
    int cloexec_alias;
} Child;

static int set_lock(int fd, off_t start) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = start, .l_len = 1};
    return fcntl(fd, F_SETLK, &lock) < 0 ? errno : 0;
}

// OFD queries report even this caller's POSIX locks. An unlocked byte has owner zero.
static int lock_owner(int fd, off_t start) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = start, .l_len = 1};
    if (fcntl(fd, F_OFD_GETLK, &lock) < 0) return -errno;
    return lock.l_type == F_UNLCK ? 0 : lock.l_pid;
}

static int close_inherited(void *argument) {
    Child *child = argument;
    return close(child->fd) != 0;
}

static int close_new_open(void *argument) {
    Child *child = argument;
    int fd = open(child->path, O_RDONLY | O_CLOEXEC);
    return fd < 0 || close(fd) != 0;
}

static int take_child_lock(void *argument) {
    Child *child = argument;
    child->pid = getpid();
    child->parent_owner = lock_owner(child->fd, PARENT_BYTE);
    child->conflict_error = set_lock(child->fd, PARENT_BYTE);
    child->lock_error = set_lock(child->fd, CHILD_BYTE);
    child->child_owner = lock_owner(child->fd, CHILD_BYTE);
    return 0;
}

static int start_vfork(int (*entry)(void *), Child *child) {
    static _Alignas(16) unsigned char stack[65536];
    pid_t pid = clone(entry, stack + sizeof(stack), CLONE_VM | CLONE_VFORK | SIGCHLD, child);
    if (pid < 0) perror("clone vfork");
    return pid;
}

static int reap_vfork(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "vfork child %d failed\n", (int)pid);
        return -1;
    }
    return pid;
}

static int run_vfork(int (*entry)(void *), Child *child) {
    int pid = start_vfork(entry, child);
    return pid < 0 ? pid : reap_vfork(pid);
}

static int check_child_close(Child *child) {
    int parent = getpid();
    if (run_vfork(close_inherited, child) < 0) return 1;
    int inherited = lock_owner(child->fd, PARENT_BYTE);
    // Reacquire the lock so the two close paths are tested independently.
    if (set_lock(child->fd, PARENT_BYTE) || run_vfork(close_new_open, child) < 0) return 1;
    int opened = lock_owner(child->fd, PARENT_BYTE);
    if (inherited != parent || opened != parent) {
        fprintf(stderr, "parent %d lock after inherited close: %d; after fresh open and close: %d\n",
                parent, inherited, opened);
        return 1;
    }
    puts("vfork child closes preserved the parent POSIX lock");
    return 0;
}

static int check_child_owner(Child *child) {
    int parent = getpid();
    int pid = run_vfork(take_child_lock, child);
    if (pid < 0) return 1;
    int parent_after = lock_owner(child->fd, PARENT_BYTE);
    int child_after = lock_owner(child->fd, CHILD_BYTE);
    if (child->pid != pid || child->parent_owner != parent ||
        (child->conflict_error != EACCES && child->conflict_error != EAGAIN) ||
        child->lock_error || child->child_owner != pid || parent_after != parent || child_after != 0) {
        fprintf(stderr, "parent %d child %d (reported %d): child saw owners %d/%d, conflict errno %d, "
                        "child lock errno %d, owners after exit %d/%d\n",
                parent, pid, (int)child->pid, child->parent_owner, child->child_owner,
                child->conflict_error, child->lock_error, parent_after, child_after);
        return 1;
    }
    puts("vfork child owned its POSIX lock and released it on exit");
    return 0;
}

static int lock_and_exec(void *argument) {
    Child *child = argument;
    if (close(child->release[1]) || close(child->ready[0]) || set_lock(child->fd, CHILD_BYTE)) return 1;
    child->child_owner = lock_owner(child->fd, CHILD_BYTE);
    int alias = child->cloexec_alias ? fcntl(child->fd, F_DUPFD_CLOEXEC, 3) : -1;
    if (child->cloexec_alias && alias < 0) return 1;
    char release[24], ready[24], inherited[24], close_on_exec[24];
    snprintf(release, sizeof(release), "%d", child->release[0]);
    snprintf(ready, sizeof(ready), "%d", child->ready[1]);
    snprintf(inherited, sizeof(inherited), "%d", child->fd);
    snprintf(close_on_exec, sizeof(close_on_exec), "%d", alias);
    execl("/proc/self/exe", "posix-lock-vfork", "exec-wait", release, ready, inherited, close_on_exec, (char *)NULL);
    perror("exec vfork child");
    return 1;
}

static int check_child_exec(Child *child) {
    if (pipe(child->release) || pipe(child->ready)) {
        perror("create vfork exec gates");
        return 1;
    }
    int pid = start_vfork(lock_and_exec, child);
    close(child->ready[1]);
    close(child->release[0]);
    if (pid < 0) return 1;
    struct pollfd ready = {.fd = child->ready[0], .events = POLLIN};
    char marker;
    int ran = poll(&ready, 1, 8000) == 1 && read(ready.fd, &marker, 1) == 1 && marker == 'e';
    int parent_after_exec = lock_owner(child->fd, PARENT_BYTE);
    int child_after_exec = lock_owner(child->fd, CHILD_BYTE);
    int child_conflict = child->cloexec_alias ? 0 : set_lock(child->fd, CHILD_BYTE);
    close(child->release[1]);
    close(ready.fd);
    if (reap_vfork(pid) < 0) return 1;
    int parent_after_exit = lock_owner(child->fd, PARENT_BYTE);
    int child_after_exit = lock_owner(child->fd, CHILD_BYTE);
    int relock = child_after_exit == 0 ? set_lock(child->fd, CHILD_BYTE) : -1;
    int parent = getpid();
    int expected_owner = child->cloexec_alias ? 0 : pid;
    if (!ran || child->child_owner != pid || parent_after_exec != parent || child_after_exec != expected_owner ||
        (!child->cloexec_alias && child_conflict != EACCES && child_conflict != EAGAIN) ||
        parent_after_exit != parent || child_after_exit != 0 || relock) {
        fprintf(stderr, "parent %d child %d, exec marker %d: child owner before exec %d, "
                        "owners after exec %d/%d, conflict errno %d, "
                        "owners after exit %d/%d, relock errno %d\n",
                parent, pid, ran, child->child_owner, parent_after_exec, child_after_exec, child_conflict,
                parent_after_exit, child_after_exit, relock);
        return 1;
    }
    puts(child->cloexec_alias ? "vfork exec closed an alias and released only the child POSIX lock" :
                               "vfork child kept its own POSIX lock across exec and released it on exit");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "exec-wait")) {
        int alias = atoi(argv[5]);
        if (fcntl(atoi(argv[4]), F_GETFD) < 0) return 1;
        if (alias >= 0 && (fcntl(alias, F_GETFD) != -1 || errno != EBADF)) return 1;
        char byte;
        return write(atoi(argv[3]), "e", 1) != 1 || read(atoi(argv[2]), &byte, 1) != 0;
    }
    if (argc != 2 && argc != 3) return 2;
    int (*check)(Child *);
    if (!strcmp(argv[1], "close")) check = check_child_close;
    else if (!strcmp(argv[1], "owner")) check = check_child_owner;
    else if (!strcmp(argv[1], "exec") || !strcmp(argv[1], "exec-cloexec")) check = check_child_exec;
    else return 2;
    const char *directory = argc == 3 ? argv[2] : getenv("TMPDIR");
    if (!directory || !*directory) directory = "/tmp";
    char path[4096];
    if (snprintf(path, sizeof(path), "%s/vmia-posix-vfork.XXXXXX", directory) >= (int)sizeof(path)) return 2;
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("make lock test file");
        return 1;
    }
    Child child = {.path = path, .fd = fd, .cloexec_alias = !strcmp(argv[1], "exec-cloexec")};
    int error = set_lock(fd, PARENT_BYTE);
    int failed = error || check(&child);
    if (error) fprintf(stderr, "set parent lock: %s\n", strerror(error));
    close(fd);
    unlink(path);
    return failed;
}
