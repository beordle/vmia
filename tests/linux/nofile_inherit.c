/* RLIMIT_NOFILE as Linux keeps it: fork and execve keep a process's limits, whichever way the
   child is started (fork then execve, vfork then execve, posix_spawn, which musl and glibc make
   with clone(CLONE_VM | CLONE_VFORK)), and prlimit on another process changes the limit that
   process's own descriptors are given under. Each child opens descriptors until EMFILE: the last
   it got must be the soft limit less one, whatever the instance started with, a soft limit lower
   than that and one higher alike. Python's subprocess (vfork), posix_spawn and Rust's Command start
   their children so; Wine's server and a service's manager raise a soft limit so. prlimit takes
   any thread's id for its process (Linux's find_task_by_vpid): another process's second thread
   and the caller's own second thread name their processes, and a child that ended but was not yet
   waited for (a zombie) still has limits to read and set; one waited for has none (ESRCH). A soft
   limit of 0 (OpenSSH's sandboxed preauth child sets {0, 0}) gives no descriptor at all: open, dup
   and pipe fail with EMFILE, F_DUPFD with EINVAL and dup2 with EBADF, as Linux's alloc_fd, f_dupfd
   and ksys_dup3 find nothing below it; the descriptors the process has stay, and with {0, 5} the
   soft limit may rise to 5 again. SCM_RIGHTS bounds what a user has in flight by the sender's soft
   limit as Linux's too_many_unix_fds does: refused (ETOOMANYREFS) only when what is in flight
   already is above it, before the message's own descriptors are counted. So an unprivileged
   process at {0, 0} still sends one descriptor, and the next is refused; at {1, 1} one message
   with two goes, and the next is refused.

   Usage: nofile_inherit. Self-checking; the native kernel is its oracle. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { LOW = 64, HIGH = 4096 };

// The child's part: its limit must be `soft`, and it gets descriptors up to soft - 1, then EMFILE.
static int child(const char *how, unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    int last = -1, error = 0;
    for (;;) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) {
            error = errno;
            break;
        }
        last = fd;
        if (fd > (int)soft + 16) break; // past the limit: no need to go on
    }
    if (limit.rlim_cur != soft || last != (int)soft - 1 || error != EMFILE) {
        printf("%s: RLIMIT_NOFILE %lu (wanted %lu), the last descriptor %d, then %s\n", how,
               (unsigned long)limit.rlim_cur, soft, last, error ? strerror(error) : "none");
        return 1;
    }
    return 0;
}

static int wait_for(const char *how, unsigned long soft, pid_t pid) {
    int status;
    if (pid < 0) return printf("%s %lu: cannot start the child: %s\n", how, soft, strerror(errno)), 1;
    if (waitpid(pid, &status, 0) != pid) return perror("waitpid"), 1;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("%s %lu: the child failed (status %#x)\n", how, soft, status);
        return 1;
    }
    return 0;
}

// Sets the soft limit to `soft` and starts this program `how`, as a child that checks it.
static int start(const char *self, const char *how, unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    limit.rlim_cur = soft;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    char number[32];
    snprintf(number, sizeof(number), "%lu", soft);
    char *args[] = {(char *)self, "child", (char *)how, number, NULL};
    pid_t pid;
    if (!strcmp(how, "fork")) {
        if (!(pid = fork())) {
            execv(self, args);
            _exit(127);
        }
    } else if (!strcmp(how, "vfork")) {
        if (!(pid = vfork())) {
            execv(self, args);
            _exit(127);
        }
    } else {
        int error = posix_spawn(&pid, self, NULL, NULL, args, environ);
        if (error) errno = error, pid = -1;
    }
    return wait_for(how, soft, pid);
}

// prlimit on a fork child that waits: the child's soft limit becomes `soft`.
static int other(unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    limit.rlim_cur = soft == LOW ? HIGH : LOW; // the parent's own, which the child starts with
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    int go[2];
    if (pipe2(go, O_CLOEXEC)) return perror("pipe"), 1;
    pid_t pid = fork();
    if (!pid) {
        char byte;
        close(go[1]);
        if (read(go[0], &byte, 1) != 1) _exit(2);
        close(go[0]);
        _exit(child("prlimit", soft));
    }
    close(go[0]);
    struct rlimit wanted = {soft, limit.rlim_max};
    if (pid > 0 && prlimit(pid, RLIMIT_NOFILE, &wanted, NULL)) perror("prlimit");
    struct rlimit seen;
    if (pid > 0 && !prlimit(pid, RLIMIT_NOFILE, NULL, &seen) && seen.rlim_cur != soft)
        printf("prlimit %lu: the child's limit reads %lu\n", soft, (unsigned long)seen.rlim_cur);
    if (write(go[1], "g", 1) != 1) perror("write");
    close(go[1]);
    return wait_for("prlimit", soft, pid);
}

// A second thread: it writes its id to the descriptor `argument` points at, then waits for good.
static void *second_thread(void *argument) {
    pid_t tid = (pid_t)syscall(SYS_gettid);
    if (write(*(int *)argument, &tid, sizeof(tid)) != sizeof(tid)) _exit(3);
    for (;;) pause();
    return NULL;
}

// The id of a new second thread of this process, or -1.
static pid_t start_thread(void) {
    static int ids[2];
    pthread_t thread;
    pid_t tid;
    if (pipe(ids) || pthread_create(&thread, NULL, second_thread, &ids[1])) return -1;
    if (read(ids[0], &tid, sizeof(tid)) != sizeof(tid)) return -1;
    close(ids[0]);
    close(ids[1]);
    return tid;
}

// prlimit on another process's second thread changes that process's limit (`own` 0), and on the
// caller's own second thread the caller's (`own` 1).
static int by_thread(unsigned long soft, int own) {
    const char *how = own ? "prlimit(own thread)" : "prlimit(thread)";
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    limit.rlim_cur = soft == LOW ? HIGH : LOW;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    struct rlimit wanted = {soft, limit.rlim_max};
    int ids[2], go[2];
    if (pipe2(ids, O_CLOEXEC) || pipe2(go, O_CLOEXEC)) return perror("pipe"), 1;
    pid_t pid = fork();
    if (!pid) {
        close(ids[0]);
        close(go[1]);
        pid_t tid = start_thread();
        if (own) {
            if (tid < 0 || prlimit(tid, RLIMIT_NOFILE, &wanted, NULL)) {
                printf("%s %lu: %s\n", how, soft, strerror(errno));
                _exit(1);
            }
        } else {
            char byte;
            if (write(ids[1], &tid, sizeof(tid)) != sizeof(tid) || read(go[0], &byte, 1) != 1) _exit(2);
        }
        close(ids[1]);
        close(go[0]);
        _exit(child(how, soft));
    }
    close(ids[1]);
    close(go[0]);
    if (!own) {
        pid_t tid;
        if (pid > 0 && read(ids[0], &tid, sizeof(tid)) == sizeof(tid) && tid > 0 &&
            prlimit(tid, RLIMIT_NOFILE, &wanted, NULL))
            printf("%s %lu: %s\n", how, soft, strerror(errno));
        if (write(go[1], "g", 1) != 1) perror("write");
    }
    close(ids[0]);
    close(go[1]);
    return wait_for(how, soft, pid);
}

// prlimit on a child that has ended and not been waited for: Linux still finds it (find_task_by_vpid)
// and reads and sets its limits; once waited for, it is gone.
static int zombie(void) {
    struct rlimit limit, seen;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    pid_t pid = fork();
    if (!pid) _exit(0);
    siginfo_t info;
    if (pid < 0 || waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT)) return perror("zombie"), 1;
    struct rlimit wanted = {LOW, limit.rlim_max};
    int failed = 0;
    if (prlimit(pid, RLIMIT_NOFILE, NULL, &seen) || seen.rlim_cur != limit.rlim_cur)
        printf("prlimit(zombie): reading gives %s, %lu\n", strerror(errno), (unsigned long)seen.rlim_cur), failed = 1;
    if (prlimit(pid, RLIMIT_NOFILE, &wanted, NULL)) printf("prlimit(zombie): setting gives %s\n", strerror(errno)), failed = 1;
    if (prlimit(pid, RLIMIT_NOFILE, NULL, &seen) || seen.rlim_cur != LOW)
        printf("prlimit(zombie): then reading gives %s, %lu\n", strerror(errno), (unsigned long)seen.rlim_cur), failed = 1;
    int status;
    if (waitpid(pid, &status, 0) != pid) return perror("waitpid"), 1;
    errno = 0;
    if (!prlimit(pid, RLIMIT_NOFILE, NULL, &seen) || errno != ESRCH)
        printf("prlimit(waited for): %s, not ESRCH\n", strerror(errno)), failed = 1;
    return failed;
}

// A child at `limit` (soft 0): nothing is given, what it has stays; then, where the hard limit is
// above 0, the soft one rises to it and descriptors up to it less one are given again.
static int zero_child(struct rlimit limit) {
    struct rlimit seen;
    const char *what = limit.rlim_max ? "{0, 5}" : "{0, 0}";
    if (setrlimit(RLIMIT_NOFILE, &limit) || getrlimit(RLIMIT_NOFILE, &seen) || seen.rlim_cur != limit.rlim_cur ||
        seen.rlim_max != limit.rlim_max)
        return printf("%s: setrlimit %s, then %lu/%lu\n", what, strerror(errno), (unsigned long)seen.rlim_cur,
                      (unsigned long)seen.rlim_max), 1;
    int failed = 0, ends[2], fd;
    errno = 0;
    if ((fd = open("/dev/null", O_RDONLY)) >= 0 || errno != EMFILE)
        printf("%s: open gives %d (%s), not EMFILE\n", what, fd, strerror(errno)), failed = 1;
    errno = 0;
    if ((fd = dup(1)) >= 0 || errno != EMFILE) printf("%s: dup gives %d (%s), not EMFILE\n", what, fd, strerror(errno)), failed = 1;
    errno = 0;
    if (!pipe(ends) || errno != EMFILE) printf("%s: pipe gives %s, not EMFILE\n", what, strerror(errno)), failed = 1;
    errno = 0;
    if ((fd = fcntl(1, F_DUPFD, 0)) >= 0 || errno != EINVAL)
        printf("%s: F_DUPFD gives %d (%s), not EINVAL\n", what, fd, strerror(errno)), failed = 1;
    errno = 0;
    if ((fd = dup2(1, 3)) >= 0 || errno != EBADF)
        printf("%s: dup2 gives %d (%s), not EBADF\n", what, fd, strerror(errno)), failed = 1;
    if (!limit.rlim_max) return failed;
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return printf("%s: raising the soft limit: %s\n", what, strerror(errno)), 1;
    int last = -1, error = 0;
    for (;;) {
        if ((fd = open("/dev/null", O_RDONLY)) < 0) {
            error = errno;
            break;
        }
        last = fd;
        if (fd > 16) break;
    }
    if (last != (int)limit.rlim_cur - 1 || error != EMFILE)
        printf("%s, then {5, 5}: the last descriptor %d, then %s\n", what, last, error ? strerror(error) : "none"), failed = 1;
    return failed;
}

static int zero(void) {
    const struct rlimit limits[] = {{0, 0}, {0, 5}};
    int failed = 0;
    for (size_t i = 0; i < 2; ++i) {
        pid_t pid = fork();
        if (!pid) _exit(zero_child(limits[i]));
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) return perror("zero"), 1;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) failed = 1;
    }
    return failed;
}

// Sends `count` (1 or 2) of the standard descriptors over `socket` in one message: its result, or -errno.
static int send_rights(int socket, int count) {
    int fds[2] = {0, 1};
    union {
        char buffer[CMSG_SPACE(sizeof(fds))];
        struct cmsghdr align;
    } control;
    memset(&control, 0, sizeof(control));
    struct iovec vector = {.iov_base = "r", .iov_len = 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.buffer,
                             .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)count)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)count);
    memcpy(CMSG_DATA(header), fds, sizeof(int) * (size_t)count);
    ssize_t sent = sendmsg(socket, &message, 0);
    return sent < 0 ? -errno : (int)sent;
}

// An unprivileged child at {soft, soft} sends `first` descriptors in one message: that goes; then
// one more, with `first` in flight, above the limit: ETOOMANYREFS.
static int rights_child(unsigned long soft, int first) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, ends)) return perror("socketpair"), 1;
    if (!getuid() && setuid(65534)) return perror("setuid"), 1;
    struct rlimit limit = {soft, soft};
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    int failed = 0, result;
    if ((result = send_rights(ends[0], first)) != 1)
        printf("SCM_RIGHTS at {%lu, %lu}: %d descriptors give %d, not 1\n", soft, soft, first, result), failed = 1;
    if ((result = send_rights(ends[0], 1)) != -ETOOMANYREFS)
        printf("SCM_RIGHTS at {%lu, %lu}, %d in flight: one more gives %d, not -ETOOMANYREFS (%d)\n", soft, soft,
               first, result, -ETOOMANYREFS), failed = 1;
    return failed;
}

static int rights(void) {
    const struct {
        unsigned long soft;
        int first;
    } cases[] = {{0, 1}, {1, 2}};
    int failed = 0;
    for (size_t i = 0; i < 2; ++i) {
        pid_t pid = fork();
        if (!pid) _exit(rights_child(cases[i].soft, cases[i].first));
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) return perror("rights"), 1;
        if (!WIFEXITED(status) || WEXITSTATUS(status)) failed = 1;
    }
    return failed;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0); // nothing buffered for a fork child to write again
    if (argc == 4 && !strcmp(argv[1], "child")) return child(argv[2], strtoul(argv[3], NULL, 10));
    // No descriptor of the parent's but the standard ones goes to a child.
    for (int fd = 3; fd < 1024; ++fd) close(fd);
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < HIGH) {
        printf("nofile_inherit skipped: the hard limit %lu is below %d\n", (unsigned long)limit.rlim_max, HIGH);
        return 0;
    }
    int failed = 0;
    const char *ways[] = {"fork", "vfork", "spawn"};
    const unsigned long limits[] = {LOW, HIGH};
    for (size_t l = 0; l < 2; ++l) {
        for (size_t w = 0; w < 3; ++w) failed |= start(argv[0], ways[w], limits[l]);
        failed |= other(limits[l]);
        failed |= by_thread(limits[l], 0);
        failed |= by_thread(limits[l], 1);
    }
    failed |= zombie();
    failed |= zero();
    failed |= rights();
    if (failed) return 1;
    puts("nofile_inherit ok");
    return 0;
}
