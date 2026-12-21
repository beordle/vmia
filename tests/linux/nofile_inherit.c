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
   process at {0, 0} with nothing in flight still sends one descriptor (OpenSSH's preauth child),
   and the next is refused; at {1, 1} two go, in one message or in two, and the next is refused.
   The count is the user's, not the sender's: a descriptor another process of the user sent, and
   that is still in flight after it has ended, counts against the next sender (at {0, 0} its first
   is refused). Receiving takes them out of flight at once, as many as the message carried (Linux's
   unix_detach_fds in recvmsg), not when the receiver closes them: the receiver here keeps all it
   got open until the end, and a sender at {0, 0} after a message of two was received again sends
   one.

   Linux counts what is in flight per user (user_struct's unix_inflight), every process of the user
   on the machine at once: a CI runner's other jobs and check L's other tests run as the same user,
   and some (memfd_many) move that count by thousands within a millisecond, so no measurement of it
   holds while the test sends, and no number of attempts makes up for that. The boundary is
   therefore checked only where the count is the test's own: natively as root, by a child that
   takes a uid no process has (RIGHTS_UID on, found free in /proc once the child has it, so two
   runs at once do not share one), and with `alone`, under vmia, where an instance counts its own
   processes alone (core/net/unix.c) and its root takes that uid too (root is not bounded). Linux's
   count is the kernel's uid's on the whole machine, and /proc shows only the processes of its PID
   namespace and those below it: so natively the uid is proved free only in the initial PID
   namespace, with /proc that namespace's and showing processes of other users to the child (no
   hidepid). Where it cannot be proved (in a container), or the uid cannot be taken
   (unprivileged, or unmapped in a user namespace), the native run says that it skipped the
   boundary and why; the rest of the test runs everywhere.

   Usage: nofile_inherit [alone]. Self-checking; the native kernel is its oracle. */
#define _GNU_SOURCE
#include <dirent.h>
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

// The uids the SCM_RIGHTS boundary may take natively, in turn. None is a system's, a first user's or
// systemd's dynamic ones (61184 to 65519), and no other test of tests/linux takes them (cred.c and
// smoke.c take 1000, 1001, 2000 and 4321; run.sh 65534, which other daemons share too).
enum { RIGHTS_UID = 47731, RIGHTS_UIDS = 4 };

// How a child of `rights` ended besides passed (0) and failed (1): its uid has another process, or
// it printed why the boundary is skipped.
enum { RIGHTS_TAKEN = 2, RIGHTS_SKIPPED = 3 };

// The most descriptors this test holds received at once.
enum { HELD = 16 };

// Sends `count` (1 or 2) copies of `fd` over `socket` in one message: its result, or -errno.
static int send_rights(int socket, int fd, int count) {
    int fds[2] = {fd, fd};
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

// Reads every message waiting on `socket` and keeps the descriptors they bring open, in `held` from
// `*count` on (at most HELD in all): 0, or -1.
static int receive(int socket, int held[HELD], int *count) {
    for (;;) {
        char byte;
        union {
            char buffer[CMSG_SPACE(sizeof(int) * 2)];
            struct cmsghdr align;
        } control;
        struct iovec vector = {.iov_base = &byte, .iov_len = 1};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.buffer,
                                 .msg_controllen = sizeof(control.buffer)};
        ssize_t got = recvmsg(socket, &message, MSG_DONTWAIT);
        if (got < 0 && errno == EAGAIN) return 0;
        struct cmsghdr *header = got == 1 ? CMSG_FIRSTHDR(&message) : NULL;
        if (!header || (message.msg_flags & MSG_CTRUNC) || header->cmsg_level != SOL_SOCKET ||
            header->cmsg_type != SCM_RIGHTS || header->cmsg_len < CMSG_LEN(sizeof(int)))
            return -1;
        size_t number = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        if (number > 2 || *count + (int)number > HELD) return -1;
        memcpy(held + *count, CMSG_DATA(header), sizeof(int) * number);
        *count += (int)number;
    }
}

// Whether a process other than the caller has `uid` as any of its user ids (the Uid line of
// /proc/PID/status): 1 yes, 0 no, -1 /proc cannot be read.
static int uid_in_use(uid_t uid) {
    DIR *processes = opendir("/proc");
    if (!processes) return -1;
    int found = 0;
    struct dirent *entry;
    while (!found && (entry = readdir(processes))) {
        char *end, path[64], line[256];
        long pid = strtol(entry->d_name, &end, 10);
        if (*end || pid <= 0 || pid == getpid()) continue;
        snprintf(path, sizeof(path), "/proc/%ld/status", pid);
        FILE *status = fopen(path, "r");
        if (!status) continue; // it ended meanwhile
        while (fgets(line, sizeof(line), status)) {
            unsigned long ids[4];
            if (sscanf(line, "Uid: %lu %lu %lu %lu", &ids[0], &ids[1], &ids[2], &ids[3]) != 4) continue;
            for (int index = 0; index < 4; ++index) found |= ids[index] == uid;
            break;
        }
        fclose(status);
    }
    closedir(processes);
    return found;
}

// Why this process cannot prove from /proc that a uid has no process on the whole machine, or NULL
// when it can: Linux's count is the kernel's uid's, and /proc shows only the processes of the PID
// namespace it belongs to and of those below it, and with hidepid not other users' to this one.
static const char *proc_partial(void) {
    char link[64];
    ssize_t length = readlink("/proc/self/ns/pid", link, sizeof(link) - 1);
    if (length <= 0) return "/proc/self/ns/pid cannot be read";
    link[length] = 0;
    // The initial PID namespace's is always this one (Linux's PROC_PID_INIT_INO); NSpid and
    // /proc/1/ns/pid would not tell, as both are seen from the namespace /proc was mounted for.
    if (strcmp(link, "pid:[4026531836]")) return "not in the initial PID namespace, so /proc does not show the processes of the others";
    length = readlink("/proc/self", link, sizeof(link) - 1);
    if (length <= 0 || (link[length] = 0, strtol(link, NULL, 10) != getpid())) return "/proc is not this PID namespace's";
    if (access("/proc/1/status", R_OK)) return "/proc hides other users' processes (hidepid)";
    return NULL;
}

// One sender's part of the boundary: at {soft, soft}, the user's count as `rights` left it, after
// another process of the user sent `before` descriptors (one a message), ended, and left them in
// flight until this sender is done.
struct rights_case {
    const char *what;
    unsigned long soft;
    int before, messages, counts[3], goes[3]; // each message's descriptors; 1 it goes, 0 ETOOMANYREFS
};

// A child that sends `count` messages of one copy of `fd` over `socket`, each wanted to go, as the
// one that starts a case of the boundary; it has ended when this returns: 0, or 1.
static int send_before(const char *what, int socket, int fd, int count) {
    pid_t pid = fork();
    if (!pid) {
        for (int message = 0; message < count; ++message) {
            int result = send_rights(socket, fd, 1);
            if (result != 1)
                _exit((printf("SCM_RIGHTS at %s: the other process's message %d gives %d, not 1\n", what, message + 1,
                              result), 1));
        }
        _exit(0);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return perror("SCM_RIGHTS"), 1;
    return !WIFEXITED(status) || WEXITSTATUS(status);
}

// Its own user's SCM_RIGHTS boundary, exactly, with nothing else of the user's in flight. Each
// sender is a child at {soft, soft} (OpenSSH's preauth child sets {0, 0}, and no process raises its
// hard limit again); this process receives what each case sent and keeps it open until the end, so
// the count must have fallen at receipt, not when what was received is closed, and by as many as
// each message carried (the last case follows a message of two). The cases with another process's
// descriptors in flight want the count the user's, not the sender's, and kept after that one ends.
static int boundary(void) {
    static const struct rights_case cases[] = {
        {"{0, 0}", 0, 0, 2, {1, 1}, {1, 0}},
        {"{0, 0}, the descriptor sent before received and still open", 0, 0, 2, {1, 1}, {1, 0}},
        {"{0, 0}, another process's descriptor in flight", 0, 1, 1, {1}, {0}},
        {"{1, 1}, another process's descriptor in flight", 1, 1, 2, {1, 1}, {1, 0}},
        {"{1, 1}", 1, 0, 3, {1, 1, 1}, {1, 1, 0}},
        {"{1, 1}, two descriptors in the first message", 1, 0, 2, {2, 1}, {1, 0}},
        {"{0, 0}, after a message of two received", 0, 0, 2, {1, 1}, {1, 0}},
    };
    int ends[2], held[HELD], count = 0, failed = 0;
    int nul = open("/dev/null", O_RDONLY);
    if (nul < 0 || socketpair(AF_UNIX, SOCK_DGRAM, 0, ends)) return perror("SCM_RIGHTS"), 1;
    for (size_t index = 0; !failed && index < sizeof(cases) / sizeof(cases[0]); ++index) {
        const struct rights_case *which = &cases[index];
        if (send_before(which->what, ends[0], nul, which->before)) {
            failed = 1;
            break;
        }
        pid_t pid = fork();
        if (!pid) {
            struct rlimit limit = {which->soft, which->soft};
            if (setrlimit(RLIMIT_NOFILE, &limit)) _exit((perror("setrlimit"), 1));
            for (int message = 0; message < which->messages; ++message) {
                int result = send_rights(ends[0], nul, which->counts[message]);
                int wanted = which->goes[message] ? 1 : -ETOOMANYREFS;
                if (result != wanted)
                    _exit((printf("SCM_RIGHTS at %s: message %d of %d (%d descriptor%s) gives %d, not %d\n", which->what,
                                  message + 1, which->messages, which->counts[message],
                                  which->counts[message] == 1 ? "" : "s", result, wanted), 1));
            }
            _exit(0);
        }
        int status, before = count, sent = which->before;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) return perror("SCM_RIGHTS"), 1;
        failed = !WIFEXITED(status) || WEXITSTATUS(status);
        for (int message = 0; message < which->messages; ++message) sent += which->goes[message] * which->counts[message];
        if (receive(ends[1], held, &count))
            printf("SCM_RIGHTS at %s: what went cannot be read back\n", which->what), failed = 1;
        else if (!failed && count - before != sent)
            printf("SCM_RIGHTS at %s: %d descriptors read back, not %d\n", which->what, count - before, sent), failed = 1;
    }
    for (int index = 0; index < count; ++index) close(held[index]);
    close(ends[0]);
    close(ends[1]);
    close(nul);
    return failed;
}

// A child of `rights` as `uid`: RIGHTS_TAKEN when another process has it, RIGHTS_SKIPPED (having
// said why) when it cannot be taken or proved free; else the boundary's result. With `alone` the
// caller's user is the test's own whatever its uid (as in an instance), and only root, which no
// soft limit bounds, takes `uid`.
static int rights_child(uid_t uid, int alone) {
    if (setuid(uid)) {
        if (alone) return boundary();
        if (errno == EPERM)
            return puts("nofile_inherit: SCM_RIGHTS boundary skipped natively (the user's in-flight count is shared "
                        "with processes this test does not control)"), RIGHTS_SKIPPED;
        return printf("nofile_inherit: SCM_RIGHTS boundary skipped natively (uid %u cannot be taken: %s)\n",
                      (unsigned)uid, strerror(errno)), RIGHTS_SKIPPED;
    }
    if (alone) return boundary();
    const char *partial = proc_partial();
    if (partial)
        return printf("nofile_inherit: SCM_RIGHTS boundary skipped natively (uid %u cannot be proved free on the "
                      "whole machine: %s)\n", (unsigned)uid, partial), RIGHTS_SKIPPED;
    int used = uid_in_use(uid);
    if (used < 0) return perror("/proc"), 1;
    if (used) return RIGHTS_TAKEN;
    return boundary();
}

// SCM_RIGHTS's boundary where the count is the test's own: as a uid of its own (root), or `alone`.
static int rights(int alone) {
    for (int index = 0; index < RIGHTS_UIDS; ++index) {
        pid_t pid = fork();
        if (!pid) _exit(rights_child((uid_t)(RIGHTS_UID + index), alone));
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid) return perror("rights"), 1;
        if (!WIFEXITED(status)) return printf("SCM_RIGHTS: the child failed (status %#x)\n", status), 1;
        int code = WEXITSTATUS(status);
        if (code == RIGHTS_TAKEN) continue;
        return code != 0 && code != RIGHTS_SKIPPED;
    }
    printf("nofile_inherit: SCM_RIGHTS boundary skipped natively (uids %d to %d all have processes)\n", RIGHTS_UID,
           RIGHTS_UID + RIGHTS_UIDS - 1);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0); // nothing buffered for a fork child to write again
    if (argc == 4 && !strcmp(argv[1], "child")) return child(argv[2], strtoul(argv[3], NULL, 10));
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "alone"))) return fprintf(stderr, "usage: nofile_inherit [alone]\n"), 2;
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
    failed |= rights(argc == 2);
    if (failed) return 1;
    puts("nofile_inherit ok");
    return 0;
}
