// Guest program for the object scope checks (runtime/refactor/21-object-scope.md): kernel objects
// whose state Linux shares between processes (after fork, vfork and execve, through SCM_RIGHTS,
// and between unrelated processes that name the same object), each checked from two processes.
// Every check holds on the host kernel (tests/linux/run.sh runs it there first); a worker on which
// one does not hold lists it as a known failure (tests/linux/scope_expected_failures.txt for the
// Linux worker, tests/windows/scope_expected_failures.txt for the Windows x64 worker under wine),
// so that the gaps stay visible and the run stays green.
//
//   scope            run every check, print "ok NAME" or "FAIL NAME: DETAIL", then "DONE"; exit 0
//                    when every check held
//   scope --inet-rights  check TCP/UDP description transfer through AF_UNIX
//   scope --tmpfs-rights check tmpfs description transfer through AF_UNIX
//   scope --event-rights check eventfd, FIFO and timerfd transfer through AF_UNIX
//   scope --epoll-rights check epoll transfer through AF_UNIX
//   scope --status-rights check /dev device and signalfd transfer through AF_UNIX
//   scope --generated-rights check /proc and /sys files and directories through AF_UNIX, fork and execve
//   scope --netlink  check netlink sockets: ports, and one queue through AF_UNIX and fork
//   scope --memfd        checks anonymous files and seals
//   scope waiter P   (internal) the unrelated process of the futex-exec check: map the POSIX shared
//                    memory object P and wait on its futex word
//   scope sem-waiter P  (internal) the same for the sem-exec check: wait on the semaphore in P
//
// Files: a tmpfs (/dev/shm, the instance's on every worker) and a host directory (SCOPE_HOST_DIR,
// default /tmp: the Linux worker's /tmp is the host's; the wine run mounts a host directory).
// Output goes straight to descriptor 1 (dprintf), so that no stdio buffer is copied by fork. No
// check waits without a limit: a child that does not end in time is killed and the check fails.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

static int failures;
static char tmpfs_dir[PATH_MAX], host_dir[PATH_MAX];

static void report(const char *name, int ok, const char *detail) {
    if (ok) dprintf(1, "ok %s\n", name);
    else {
        dprintf(1, "FAIL %s: %s (errno %d)\n", name, detail, errno);
        ++failures;
    }
}

static void sleep_ms(long ms) {
    struct timespec time = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&time, &time) && errno == EINTR) {}
}

static long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// The exit status of child `pid`, waiting at most 10 s: -1 when a signal ended it or it was
// killed for taking too long.
static int reap(pid_t pid) {
    int status;
    for (long start = now_ms(); now_ms() - start < 10000; sleep_ms(5)) {
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (done < 0 && errno != EINTR) return -1;
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}

// A child that runs `body(argument)` and exits 0 when it returns nonzero.
static pid_t start(int (*body)(void *), void *argument) {
    pid_t pid = fork();
    if (pid == 0) _exit(body(argument) ? 0 : 1);
    return pid;
}

static int run(int (*body)(void *), void *argument) { return reap(start(body, argument)) == 0; }

// A child started now that runs `body(argument)` once the parent says go (go_on): a process that
// exists before the parent changes what it checks, so that it holds no copy of the change.
typedef struct {
    pid_t pid;
    int go;
} Later;

static Later start_later(int (*body)(void *), void *argument) {
    int ends[2];
    if (pipe(ends)) return (Later){-1, -1};
    pid_t pid = fork();
    if (pid == 0) {
        close(ends[1]);
        char byte;
        struct pollfd ready = {ends[0], POLLIN, 0};
        _exit(poll(&ready, 1, 5000) == 1 && read(ends[0], &byte, 1) == 1 && body(argument) ? 0 : 1);
    }
    close(ends[0]);
    return (Later){pid, ends[1]};
}

static int go_on(Later later) {
    int said = later.go >= 0 && write(later.go, "g", 1) == 1;
    if (later.go >= 0) close(later.go);
    return later.pid > 0 && reap(later.pid) == 0 && said;
}

static void *shared_page(void) {
    return mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
}

// A file `name` below `dir`, made anew with `bytes`; its path in `path`.
static int make_file(const char *dir, const char *name, const char *bytes, char *path) {
    snprintf(path, PATH_MAX, "%s/%s", dir, name);
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0 && bytes && write(fd, bytes, strlen(bytes)) != (ssize_t)strlen(bytes)) {
        close(fd);
        return -1;
    }
    if (fd >= 0) lseek(fd, 0, SEEK_SET);
    return fd;
}

static long futex(volatile uint32_t *word, int op, uint32_t value, const struct timespec *timeout) {
    return syscall(SYS_futex, word, op, value, timeout, NULL, 0);
}

// ---- Futexes ------------------------------------------------------------------------------------
//
// A futex word in memory two processes map is one futex for both (FUTEX_WAIT without
// FUTEX_PRIVATE_FLAG): what one wakes, the other's waiter sees. The waiter tells the waker through
// `ready` before it sleeps, and gives up after 3 s; the waker changes the word only then, and wakes.
// A waiter that sees the word changed before it slept (EAGAIN) was not missed either.

typedef struct {
    volatile uint32_t word;
    volatile uint32_t ready;
} FutexPair;

static int futex_waiter(void *argument) {
    FutexPair *pair = argument;
    __atomic_store_n(&pair->ready, 1, __ATOMIC_SEQ_CST);
    struct timespec limit = {3, 0};
    long result = futex(&pair->word, FUTEX_WAIT, 0, &limit);
    return result == 0 ? pair->word == 1 : errno == EAGAIN;
}

// Wakes the waiter in process `pid` through `pair` once it is ready: whether it saw the wake.
static int futex_wake_child(FutexPair *pair, pid_t pid) {
    for (int i = 0; i < 2000 && !__atomic_load_n(&pair->ready, __ATOMIC_SEQ_CST); ++i) sleep_ms(1);
    sleep_ms(100); // into its wait
    __atomic_store_n(&pair->word, 1, __ATOMIC_SEQ_CST);
    futex(&pair->word, FUTEX_WAKE, INT_MAX, NULL);
    long started = now_ms();
    int woken = reap(pid) == 0;
    return woken && now_ms() - started < 2500;
}

static int futex_over(FutexPair *pair) {
    if (pair == MAP_FAILED) return 0;
    pair->word = pair->ready = 0;
    return futex_wake_child(pair, start(futex_waiter, pair));
}

static FutexPair *map_file_pair(const char *dir, const char *name, char *path) {
    int fd = make_file(dir, name, NULL, path);
    if (fd < 0 || ftruncate(fd, 4096)) return MAP_FAILED;
    FutexPair *pair = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return pair;
}

// The unrelated process: maps the object by name, as the parent did, and waits there.
static int run_waiter(const char *name) {
    int fd = shm_open(name, O_RDWR, 0);
    FutexPair *pair = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return pair != MAP_FAILED && futex_waiter(pair) ? 0 : 1;
}

// A process-shared semaphore at the start of a POSIX shared memory object, and the word its waiter
// says it is ready in.
typedef struct {
    sem_t sem;
    volatile uint32_t ready;
} SemPage;

static int sem_page_waiter(SemPage *page) {
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 3;
    __atomic_store_n(&page->ready, 1, __ATOMIC_SEQ_CST);
    return sem_timedwait(&page->sem, &limit) == 0;
}

// The unrelated process of the sem-exec check.
static int run_sem_waiter(const char *name) {
    int fd = shm_open(name, O_RDWR, 0);
    SemPage *page = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return page != MAP_FAILED && sem_page_waiter(page) ? 0 : 1;
}

// Starts this program as `mode` NAME in a fork child: a process that shares no memory with this
// one but what it maps by name.
static pid_t start_program(const char *mode, const char *name) {
    pid_t pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", "scope", mode, name, (char *)NULL);
        _exit(127);
    }
    return pid;
}

// FUTEX_CMP_REQUEUE across processes: two children wait on words[0] of shared memory; the requeue
// wakes one and moves the other to words[1], where the next wake finds it. words[2] counts the
// waiters that are ready.
static int requeue_waiter(void *argument) {
    volatile uint32_t *words = argument;
    __atomic_add_fetch(&words[2], 1, __ATOMIC_SEQ_CST);
    struct timespec limit = {3, 0};
    return futex(&words[0], FUTEX_WAIT, 0, &limit) == 0;
}

static int requeue_over(volatile uint32_t *words) {
    words[0] = words[1] = words[2] = 0;
    pid_t first = start(requeue_waiter, (void *)words);
    pid_t second = start(requeue_waiter, (void *)words);
    for (int i = 0; i < 2000 && __atomic_load_n(&words[2], __ATOMIC_SEQ_CST) < 2; ++i) sleep_ms(1);
    sleep_ms(100); // into their waits
    long moved = syscall(SYS_futex, &words[0], FUTEX_CMP_REQUEUE, 1, (unsigned long)INT_MAX, &words[1], 0);
    long woken = futex(&words[1], FUTEX_WAKE, INT_MAX, NULL);
    long started = now_ms();
    int ok = reap(first) == 0;
    ok = reap(second) == 0 && ok;
    return moved == 2 && woken == 1 && ok && now_ms() - started < 2500;
}

// A robust process-shared mutex whose owner, a child, exits holding it while this process waits
// for it: the waiter is woken with EOWNERDEAD, and the mutex is usable once consistent.
static int robust_owner(void *argument) {
    pthread_mutex_t *mutex = argument;
    if (pthread_mutex_lock(mutex)) return 0;
    __atomic_store_n((volatile int *)(mutex + 1), 1, __ATOMIC_SEQ_CST);
    sleep_ms(300); // while the parent waits
    return 1;
}

static int robust_over(pthread_mutex_t *mutex) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    volatile int *locked = (volatile int *)(mutex + 1);
    *locked = 0;
    if (pthread_mutex_init(mutex, &attributes)) return 0;
    pid_t pid = start(robust_owner, mutex);
    for (int i = 0; i < 2000 && !__atomic_load_n(locked, __ATOMIC_SEQ_CST); ++i) sleep_ms(1);
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 3;
    int taken = pthread_mutex_timedlock(mutex, &limit);
    int ok = taken == EOWNERDEAD && !pthread_mutex_consistent(mutex) && !pthread_mutex_unlock(mutex);
    return reap(pid) == 0 && ok;
}

static pthread_mutex_t *shared_mutex;
static pthread_cond_t *shared_cond;
static sem_t *shared_sem;

static int mutex_taker(void *argument) {
    (void)argument;
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 3;
    int taken = pthread_mutex_timedlock(shared_mutex, &limit) == 0;
    if (taken) pthread_mutex_unlock(shared_mutex);
    return taken;
}

// Holds the process-shared mutex while a child waits for it, then lets go: whether the child took
// it in time (a waiter another process does not wake times out).
static int mutex_handoff(int protocol) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    if (protocol) pthread_mutexattr_setprotocol(&attributes, protocol);
    if (pthread_mutex_init(shared_mutex, &attributes) || pthread_mutex_lock(shared_mutex)) return 0;
    pid_t pid = start(mutex_taker, NULL);
    sleep_ms(200);
    pthread_mutex_unlock(shared_mutex);
    long started = now_ms();
    return reap(pid) == 0 && now_ms() - started < 2500;
}

static int cond_waiter(void *argument) {
    volatile int *flag = argument;
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 3;
    pthread_mutex_lock(shared_mutex);
    __atomic_store_n(&flag[1], 1, __ATOMIC_SEQ_CST);
    int result = 0;
    while (!flag[0] && result == 0) result = pthread_cond_timedwait(shared_cond, shared_mutex, &limit);
    pthread_mutex_unlock(shared_mutex);
    return flag[0] && result == 0;
}

static int sem_waiter(void *argument) {
    (void)argument;
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 3;
    return sem_timedwait(shared_sem, &limit) == 0;
}

static void check_futexes(void) {
    char path[PATH_MAX];
    // MAP_SHARED | MAP_ANONYMOUS, inherited by fork.
    report("futex-shared-anon-fork", futex_over(shared_page()), "the waiter in the child was not woken");
    // A tmpfs file each process maps itself: the same object, at different addresses.
    report("futex-shared-tmpfs", futex_over(map_file_pair(tmpfs_dir, "scope-futex", path)),
           "the waiter on a tmpfs mapping was not woken");
    unlink(path);
    report("futex-shared-host-file", futex_over(map_file_pair(host_dir, "scope-futex", path)),
           "the waiter on a host file mapping was not woken");
    unlink(path);
    // An unrelated process: a fork child that execs this program, which opens the object by name.
    const char *name = "/scope-futex-exec";
    shm_unlink(name);
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    FutexPair *pair = fd < 0 || ftruncate(fd, 4096) ? MAP_FAILED
                                                    : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int ok = 0;
    if (pair != MAP_FAILED) {
        pair->word = pair->ready = 0;
        ok = futex_wake_child(pair, start_program("waiter", name));
    }
    report("futex-shared-exec", ok, "the waiter in an exec'd process was not woken");
    if (fd >= 0) close(fd);
    shm_unlink(name);

    // What libc builds on them: a process-shared mutex, condition variable and semaphore.
    char *page = shared_page();
    if (page == MAP_FAILED) {
        report("pthread-mutex-pshared", 0, "no shared memory");
        return;
    }
    shared_mutex = (pthread_mutex_t *)page;
    shared_cond = (pthread_cond_t *)(page + 512);
    shared_sem = (sem_t *)(page + 1024);
    volatile int *flag = (volatile int *)(page + 2048);
    report("pthread-mutex-pshared", mutex_handoff(0), "the child did not get the mutex its parent freed");
    report("pthread-mutex-pi-pshared", mutex_handoff(PTHREAD_PRIO_INHERIT),
           "the child did not get the PI mutex its parent freed");

    pthread_mutexattr_t mutex_attributes;
    pthread_condattr_t cond_attributes;
    pthread_mutexattr_init(&mutex_attributes);
    pthread_mutexattr_setpshared(&mutex_attributes, PTHREAD_PROCESS_SHARED);
    pthread_condattr_init(&cond_attributes);
    pthread_condattr_setpshared(&cond_attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutex_init(shared_mutex, &mutex_attributes);
    pthread_cond_init(shared_cond, &cond_attributes);
    flag[0] = flag[1] = 0;
    pid_t pid = start(cond_waiter, (void *)flag);
    for (int i = 0; i < 2000 && !__atomic_load_n(&flag[1], __ATOMIC_SEQ_CST); ++i) sleep_ms(1);
    sleep_ms(100);
    pthread_mutex_lock(shared_mutex);
    flag[0] = 1;
    pthread_cond_signal(shared_cond);
    pthread_mutex_unlock(shared_mutex);
    report("pthread-cond-pshared", reap(pid) == 0, "the child's condition wait was not signalled");

    ok = sem_init(shared_sem, 1, 0) == 0;
    pid = start(sem_waiter, NULL);
    sleep_ms(200);
    long started = now_ms();
    ok = ok && sem_post(shared_sem) == 0 && reap(pid) == 0 && now_ms() - started < 2500;
    report("sem-pshared", ok, "the child's sem_wait did not see the post");

    report("futex-requeue-pshared", requeue_over((volatile uint32_t *)(page + 2048)),
           "the requeue did not wake one waiter and move the other");
    report("robust-mutex-pshared-exit", robust_over(shared_mutex),
           "the waiter was not woken with EOWNERDEAD when the owner exited");
    munmap(page, 4096);

    // A semaphore in a tmpfs file that an unrelated process maps by name.
    name = "/scope-sem-exec";
    shm_unlink(name);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    SemPage *sem_page = fd < 0 || ftruncate(fd, 4096) ? MAP_FAILED
                                                      : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok = sem_page != MAP_FAILED && sem_init(&sem_page->sem, 1, 0) == 0;
    if (ok) {
        sem_page->ready = 0;
        pid = start_program("sem-waiter", name);
        for (int i = 0; i < 5000 && !__atomic_load_n(&sem_page->ready, __ATOMIC_SEQ_CST); ++i) sleep_ms(1);
        sleep_ms(100); // into its wait
        started = now_ms();
        ok = sem_post(&sem_page->sem) == 0 && reap(pid) == 0 && now_ms() - started < 2500;
    }
    report("sem-pshared-exec", ok, "the exec'd process's sem_wait did not see the post");
    if (fd >= 0) close(fd);
    shm_unlink(name);
}

// ---- Open file descriptions ---------------------------------------------------------------------
//
// fork, dup and SCM_RIGHTS share one open file description: its offset and its status flags.

static int read_three(void *argument) {
    char bytes[3];
    return read(*(int *)argument, bytes, 3) == 3;
}

static void check_exec_description(int fd) {
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid_t pid = fd >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "ofd-reader", number, (char *)NULL);
        _exit(127);
    }
    int ok = pid > 0 && reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) == 3;
    report("ofd-offset-vfork-exec-tmpfs", ok, "the exec'd vfork child's read did not move the parent's offset");
    if (fd >= 0) lseek(fd, 0, SEEK_SET);
}

static int set_append(void *argument) {
    int fd = *(int *)argument;
    return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_APPEND | O_NONBLOCK) == 0;
}

static void check_exec_flags(int fd, const char *path) {
    int separate = fd < 0 ? -1 : open(path, O_RDWR);
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid_t pid = separate >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "ofd-set-flags", number, (char *)NULL);
        _exit(127);
    }
    int changed = O_APPEND | O_NONBLOCK;
    int ok = pid > 0 && reap(pid) == 0 && (fcntl(fd, F_GETFL) & changed) == changed &&
             (fcntl(separate, F_GETFL) & changed) == 0;
    report("ofd-flags-vfork-exec-host", ok, "F_SETFL did not follow only the inherited description");
    if (separate >= 0) close(separate);
    if (fd >= 0) fcntl(fd, F_SETFL, 0);
}

static void check_description(const char *kind, int fd) {
    char name[64];
    snprintf(name, sizeof(name), "ofd-offset-fork-%s", kind);
    int ok = fd >= 0 && run(read_three, &fd) && lseek(fd, 0, SEEK_CUR) == 3;
    report(name, ok, "the child's read did not move the parent's offset");
    snprintf(name, sizeof(name), "ofd-flags-fork-%s", kind);
    ok = fd >= 0 && run(set_append, &fd) && (fcntl(fd, F_GETFL) & (O_APPEND | O_NONBLOCK)) == (O_APPEND | O_NONBLOCK);
    report(name, ok, "the child's F_SETFL is not the parent's");
    // vfork: the child shares the parent's memory and runs first; its read moves the offset too.
    snprintf(name, sizeof(name), "ofd-offset-vfork-%s", kind);
    off_t before = fd >= 0 ? lseek(fd, 0, SEEK_SET) : -1;
    pid_t pid = before == 0 ? vfork() : -1;
    if (pid == 0) {
        char bytes[2];
        _exit(read(fd, bytes, 2) == 2 ? 0 : 1);
    }
    ok = pid > 0 && reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) == 2;
    report(name, ok, "the vfork child's read did not move the parent's offset");
}

// Sends descriptor `fd` over the socket `channel`.
static int send_fds(int channel, const int *fds, unsigned count) {
    char byte = 'f';
    struct iovec vector = {&byte, 1};
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(2 * sizeof(int))];
    } control;
    memset(&control, 0, sizeof(control));
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = &control,
                             .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(count * sizeof(int));
    memcpy(CMSG_DATA(header), fds, count * sizeof(int));
    return sendmsg(channel, &message, 0) == 1 ? 0 : -errno;
}

static int send_fd(int channel, int fd) { return send_fds(channel, &fd, 1); }

static int receive_fds(int channel, int *fds, unsigned count, int flags) {
    char byte;
    struct iovec vector = {&byte, 1};
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(2 * sizeof(int))];
    } control;
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = &control,
                             .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct pollfd ready = {channel, POLLIN, 0};
    if (poll(&ready, 1, 3000) != 1 || recvmsg(channel, &message, flags) != 1 || byte != 'f' ||
        (message.msg_flags & MSG_CTRUNC)) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
        header->cmsg_len != CMSG_LEN(count * sizeof(int))) return -1;
    memcpy(fds, CMSG_DATA(header), count * sizeof(int));
    return 0;
}

static int receive_fd(int channel) {
    int fd;
    return receive_fds(channel, &fd, 1, 0) ? -1 : fd;
}

static int read_socket_byte(int fd, char expected) {
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    char byte;
    return fd >= 0 && poll(&ready, 1, 3000) == 1 && read(fd, &byte, 1) == 1 && byte == expected;
}

static int receiver_reads(void *argument) {
    int fd = receive_fd(*(int *)argument);
    char bytes[3];
    return fd >= 0 && read(fd, bytes, 3) == 3 && bytes[0] == 'a';
}

// A child reads through the received descriptor and advances the sender's offset.
static void check_passed(const char *kind, int fd) {
    char name[64];
    snprintf(name, sizeof(name), "ofd-offset-scm-%s", kind);
    int pair[2];
    if (fd < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        report(name, 0, "no file or no socket pair");
        return;
    }
    pid_t pid = start(receiver_reads, &pair[1]);
    lseek(fd, 0, SEEK_SET);
    int sent = send_fd(pair[0], fd);
    int ok = !sent && reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) == 3;
    if (sent) reap(pid);
    char detail[96];
    snprintf(detail, sizeof(detail), "sendmsg %d; the receiver's read did not move the sender's offset", sent);
    report(name, ok, detail);
    close(pair[0]);
    close(pair[1]);
}

static int receive_tmpfs_state(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fds[2];
    if (receive_fds(pair[1], fds, 2, MSG_CMSG_CLOEXEC)) return 0;
    int file = fds[1];
    char byte;
    return fcntl(fds[0], F_GETFD) == FD_CLOEXEC && fcntl(file, F_GETFD) == FD_CLOEXEC &&
           lseek(fds[0], 0, SEEK_CUR) == 2 && read(fds[0], &byte, 1) == 1 && byte == 'c' && close(fds[0]) == 0 &&
           lseek(file, 0, SEEK_CUR) == 3 && fcntl(file, F_SETFL, O_APPEND | O_NONBLOCK) == 0 &&
           send(pair[1], "r", 1, MSG_NOSIGNAL) == 1 && read_socket_byte(pair[1], 'w') &&
           (fcntl(file, F_GETFL) & (O_APPEND | O_NONBLOCK)) == O_APPEND &&
           write(file, "X", 1) == 1 && send_fd(pair[1], file) == 0 && close(file) == 0;
}

static void check_tmpfs_rights_state(void) {
    const char *name = "ofd-state-scm-tmpfs";
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report(name, 0, "could not make the rights channel");
        return;
    }
    // The receiver never inherited the file. A second open of its inode has its own state.
    pid_t child = start(receive_tmpfs_state, pair);
    close(pair[1]);
    char path[PATH_MAX];
    int file = make_file(tmpfs_dir, "scope-rights-state", "abcdefgh", path);
    int separate = file >= 0 ? open(path, O_RDWR) : -1;
    int aliases[2] = {file, file};
    int ok = child > 0 && separate >= 0 && lseek(file, 2, SEEK_SET) == 2 &&
             send_fds(pair[0], aliases, 2) == 0 && read_socket_byte(pair[0], 'r') &&
             lseek(file, 0, SEEK_CUR) == 3 && (fcntl(file, F_GETFL) & (O_APPEND | O_NONBLOCK)) ==
             (O_APPEND | O_NONBLOCK) && lseek(separate, 0, SEEK_CUR) == 0 &&
             (fcntl(separate, F_GETFL) & (O_APPEND | O_NONBLOCK)) == 0 &&
             fcntl(file, F_GETFD) == 0 && fcntl(file, F_SETFL, O_APPEND) == 0 &&
             send(pair[0], "w", 1, MSG_NOSIGNAL) == 1;
    int returned = ok ? receive_fd(pair[0]) : -1;
    if (!ok) {
        close(pair[0]);
        pair[0] = -1;
    }
    int exited = child > 0 && reap(child) == 0;
    char appended;
    // The returned right aliases the sender's existing open description.
    int returned_closed = returned >= 0 && close(returned) == 0;
    ok = exited && returned_closed && lseek(file, 0, SEEK_CUR) == 9 &&
         pread(file, &appended, 1, 8) == 1 && appended == 'X' && lseek(separate, 0, SEEK_CUR) == 0;
    report(name, ok, "offset, status flags or alias lifetime did not stay shared");
    if (pair[0] >= 0) close(pair[0]);
    if (file >= 0) close(file);
    if (separate >= 0) close(separate);
    unlink(path);
}

static int send_unlinked_tmpfs(void *argument) {
    int *pair = argument;
    close(pair[0]);
    char path[PATH_MAX];
    int file = make_file(tmpfs_dir, "scope-rights-unlinked", "abcdefgh", path);
    // Leave the descriptor open for the process exit path.
    return file >= 0 && unlink(path) == 0 && fcntl(file, F_SETFL, O_APPEND | O_NONBLOCK) == 0 &&
           lseek(file, 2, SEEK_SET) == 2 && send_fd(pair[1], file) == 0;
}

static int unlinked_tmpfs_right(int *channel, struct statfs *before) {
    int pair[2];
    *channel = -1;
    if (statfs(tmpfs_dir, before) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) return 0;
    pid_t child = start(send_unlinked_tmpfs, pair);
    close(pair[1]);
    int sent = child > 0 && reap(child) == 0;
    *channel = pair[0];
    struct statfs queued;
    return sent && statfs(tmpfs_dir, &queued) == 0 && queued.f_ffree + 1 == before->f_ffree;
}

static void check_tmpfs_rights_exit(void) {
    int channel;
    struct statfs before, after;
    int queued = unlinked_tmpfs_right(&channel, &before);
    struct stat peeked, consumed;
    int preview;
    int peek_ok = queued && receive_fds(channel, &preview, 1, MSG_PEEK) == 0;
    if (peek_ok) {
        int found = fstat(preview, &peeked) == 0 && peeked.st_nlink == 0;
        peek_ok = close(preview) == 0 && found;
    }
    int file = peek_ok ? receive_fd(channel) : -1;
    char bytes[3], last;
    int ok = file >= 0 && fstat(file, &consumed) == 0 && consumed.st_nlink == 0 &&
             consumed.st_ino == peeked.st_ino && (fcntl(file, F_GETFL) & (O_APPEND | O_NONBLOCK)) ==
             (O_APPEND | O_NONBLOCK) && read(file, bytes, sizeof(bytes)) == sizeof(bytes) &&
             !memcmp(bytes, "cde", sizeof(bytes)) && write(file, "!", 1) == 1 && lseek(file, 0, SEEK_CUR) == 9 &&
             pread(file, &last, 1, 8) == 1 && last == '!';
    int closed = file >= 0 && close(file) == 0;
    ok = ok && closed && statfs(tmpfs_dir, &after) == 0 && after.f_ffree == before.f_ffree;
    report("ofd-exit-scm-tmpfs", ok, "an unlinked file lost its state after sender exit or was not reclaimed");
    if (channel >= 0) close(channel);
}

static void check_tmpfs_rights_discard(int truncate) {
    int channel;
    struct statfs before, after;
    int ok = unlinked_tmpfs_right(&channel, &before);
    if (truncate && ok) {
        char byte;
        struct iovec data = {&byte, 1};
        struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
        ok = recvmsg(channel, &message, MSG_DONTWAIT) == 1 && byte == 'f' &&
             (message.msg_flags & MSG_CTRUNC) && statfs(tmpfs_dir, &after) == 0 && after.f_ffree == before.f_ffree;
    }
    if (channel >= 0) close(channel);
    if (!truncate) ok = ok && statfs(tmpfs_dir, &after) == 0 && after.f_ffree == before.f_ffree;
    report(truncate ? "ofd-truncated-scm-tmpfs" : "ofd-queue-close-scm-tmpfs", ok,
           "discarding the last queued right did not reclaim the unlinked inode");
}

static int next_directory_entry(int fd, const char *name) {
    struct {
        uint64_t ino;
        int64_t offset;
        uint16_t size;
        uint8_t type;
        char name[5];
    } entry = {0};
    // Exactly one entry for the short names in this fixture.
    return syscall(SYS_getdents64, fd, &entry, sizeof(entry)) == (long)sizeof(entry) &&
           entry.size == sizeof(entry) && entry.name[sizeof(entry.name) - 1] == '\0' &&
           !strcmp(entry.name, name);
}

static int receive_tmpfs_directory(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int dir = receive_fd(pair[1]);
    if (dir < 0) return 0;
    struct stat status;
    int item = openat(dir, "item", O_RDONLY);
    char byte;
    int ok = fstat(dir, &status) == 0 && S_ISDIR(status.st_mode) && fsync(dir) == 0 &&
             item >= 0 && read(item, &byte, 1) == 1 && byte == 'x' &&
             next_directory_entry(dir, "..");
    if (item >= 0) close(item);
    close(dir);
    return ok;
}

static void check_tmpfs_rights_directory(void) {
    const char *name = "ofd-directory-scm-tmpfs";
    char path[PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s/rights-dir", tmpfs_dir);
    int pair[2];
    if (length < 0 || (size_t)length >= sizeof(path) || mkdir(path, 0700)) {
        report(name, 0, "could not create the test directory");
        return;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        report(name, 0, "could not make the rights channel");
        rmdir(path);
        return;
    }
    pid_t child = start(receive_tmpfs_directory, pair);
    close(pair[1]);
    int dir = open(path, O_RDONLY | O_DIRECTORY);
    int separate = open(path, O_RDONLY | O_DIRECTORY);
    int item = dir >= 0 ? openat(dir, "item", O_CREAT | O_WRONLY, 0600) : -1;
    int sent = child > 0 && item >= 0 && write(item, "x", 1) == 1 &&
               next_directory_entry(dir, ".") && send_fd(pair[0], dir) == 0;
    close(pair[0]);
    int received = child > 0 && reap(child) == 0;
    int ok = sent && received && next_directory_entry(dir, "item") &&
             separate >= 0 && next_directory_entry(separate, ".");
    report(name, ok, "directory right, relative open, fsync or shared cursor failed");
    if (item >= 0) close(item);
    if (separate >= 0) close(separate);
    if (dir >= 0) {
        unlinkat(dir, "item", 0);
        close(dir);
    }
    rmdir(path);
}

static void check_tmpfs_rights(void) {
    check_tmpfs_rights_state();
    check_tmpfs_rights_directory();
    check_tmpfs_rights_exit();
    check_tmpfs_rights_discard(1);
    check_tmpfs_rights_discard(0);
}

// The writer creates the description after fork. Only the Unix queue can keep it
// alive between the writer's exit and the receiver's recvmsg.
static int send_event_right(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fd = eventfd(0, EFD_NONBLOCK);
    return fd >= 0 && eventfd_write(fd, 7) == 0 && send_fd(pair[1], fd) == 0;
}

static int send_timer_right(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec soon = {.it_value.tv_nsec = 1000000};
    struct pollfd ready = {fd, POLLIN, 0};
    return fd >= 0 && timerfd_settime(fd, 0, &soon, NULL) == 0 && poll(&ready, 1, 4000) == 1 &&
           send_fd(pair[1], fd) == 0;
}

static int receive_after_sender_exit(int (*sender)(void *), int *alias) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) return -1;
    pid_t child = start(sender, pair);
    close(pair[1]);
    int sent = child > 0 && reap(child) == 0;
    int peek;
    int peeked = sent && receive_fds(pair[0], &peek, 1, MSG_PEEK | MSG_CMSG_CLOEXEC) == 0;
    int fd = peeked ? receive_fd(pair[0]) : -1;
    close(pair[0]);
    if (fd < 0 && peeked) close(peek);
    if (fd >= 0) *alias = peek;
    return fd;
}

static int epoll_readable(int ep) {
    struct epoll_event ready;
    return epoll_wait(ep, &ready, 1, 4000) == 1 && (ready.events & EPOLLIN) && ready.data.u64 == 70;
}

static int watch_readable(int fd, uint32_t flags) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | flags, .data.u64 = 70};
    if (ep < 0) return -1;
    if (!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event)) return ep;
    close(ep);
    return -1;
}

static void check_event_rights(void) {
    int alias = -1;
    int fd = receive_after_sender_exit(send_event_right, &alias);
    int ep = fd >= 0 ? watch_readable(fd, EPOLLET) : -1;
    eventfd_t value;
    int ok = ep >= 0 && fcntl(alias, F_GETFD) == FD_CLOEXEC && fcntl(fd, F_GETFD) == 0 &&
             epoll_readable(ep) && eventfd_read(alias, &value) == 0 && value == 7 &&
             eventfd_read(fd, &value) == -1 && errno == EAGAIN &&
             eventfd_write(alias, 11) == 0 && epoll_readable(ep) && eventfd_read(fd, &value) == 0 && value == 11;
    report("eventfd-scm-exit-read-write-epoll", ok, "the received counter lost data, aliases or readiness");
    if (ep >= 0) close(ep);
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("eventfd-scm-queue-close", 0, "no rights channel");
        return;
    }
    fd = eventfd(3, EFD_NONBLOCK);
    ep = fd >= 0 ? watch_readable(fd, 0) : -1;
    ok = ep >= 0 && send_fd(pair[0], fd) == 0;
    if (fd >= 0) close(fd);
    // The epoll watch can still observe the only queued reference.
    ok = ok && epoll_readable(ep);
    close(pair[1]);
    struct epoll_event ready;
    // A fresh counter may reuse the descriptor and the core instance slot. The old
    // watch must disappear, including readiness queued by the first counter.
    fd = eventfd(1, EFD_NONBLOCK);
    ok = ok && fd >= 0 && epoll_wait(ep, &ready, 1, 0) == 0;
    report("eventfd-scm-queue-close", ok, "discarding the queue did not retire its eventfd");
    if (fd >= 0) close(fd);
    if (ep >= 0) close(ep);
    close(pair[0]);
}

static int send_fifo_right(void *argument) {
    int *pair = argument;
    close(pair[0]);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/scope-fifo-right", tmpfs_dir);
    if (mkfifo(path, 0600)) return 0;
    int fd = open(path, O_RDWR | O_NONBLOCK);
    return fd >= 0 && unlink(path) == 0 && write(fd, "q", 1) == 1 && send_fd(pair[1], fd) == 0;
}

static void check_fifo_rights(void) {
    int alias = -1;
    int fd = receive_after_sender_exit(send_fifo_right, &alias);
    int ep = fd >= 0 ? watch_readable(fd, EPOLLET) : -1;
    struct stat status;
    char byte;
    int ok = ep >= 0 && fstat(fd, &status) == 0 && status.st_mode == (S_IFIFO | 0600) &&
             status.st_uid == geteuid() && status.st_gid == getegid() && status.st_nlink == 0 &&
             (fcntl(alias, F_GETFL) & O_NONBLOCK) && epoll_readable(ep) &&
             read(alias, &byte, 1) == 1 && byte == 'q' && read(fd, &byte, 1) == -1 && errno == EAGAIN &&
             write(fd, "r", 1) == 1 && epoll_readable(ep) && read(alias, &byte, 1) == 1 && byte == 'r';
    report("fifo-scm-exit-read-write", ok, "the transferred end lost inode metadata, queued bytes, access or readiness");
    if (ep >= 0) close(ep);
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/scope-fifo-discard", tmpfs_dir);
    int pair[2];
    if (mkfifo(path, 0600) || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        unlink(path);
        report("fifo-scm-queue-close", 0, "no FIFO or rights channel");
        return;
    }
    int reader = open(path, O_RDONLY | O_NONBLOCK);
    int writer = reader >= 0 ? open(path, O_WRONLY | O_NONBLOCK) : -1;
    ok = writer >= 0 && send_fd(pair[0], writer) == 0;
    if (writer >= 0) close(writer);
    ok = ok && read(reader, &byte, 1) == -1 && errno == EAGAIN;
    close(pair[1]);
    ok = ok && read(reader, &byte, 1) == 0;
    report("fifo-scm-queue-close", ok, "discarding the last queued writer did not deliver EOF");
    close(pair[0]);
    if (reader >= 0) close(reader);
    unlink(path);
}

static void check_timer_rights(void) {
    int alias = -1;
    int fd = receive_after_sender_exit(send_timer_right, &alias);
    int ep = fd >= 0 ? watch_readable(fd, EPOLLET) : -1;
    struct itimerspec soon = {.it_value.tv_nsec = 25000000};
    uint64_t expirations;
    int ok = ep >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) && epoll_readable(ep) &&
             read(fd, &expirations, sizeof(expirations)) == sizeof(expirations) && expirations == 1 &&
             read(alias, &expirations, sizeof(expirations)) == -1 && errno == EAGAIN &&
             timerfd_settime(alias, 0, &soon, NULL) == 0 && epoll_readable(ep) &&
             read(fd, &expirations, sizeof(expirations)) == sizeof(expirations) && expirations == 1;
    report("timerfd-scm-exit-rearm", ok, "the received timer lost its expiration, alias or readiness");
    if (ep >= 0) close(ep);
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);
}

// Files that are nothing but what they are and their status flags: a device of /dev and a
// signalfd. The received file is the device, and its description's flags are one with the
// sender's; a received signalfd reads the receiver's signals, with the description's mask, which
// signalfd4 on any descriptor of it changes.
static int send_device_right(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fd = open("/dev/zero", O_RDWR);
    return fd >= 0 && send_fd(pair[1], fd) == 0;
}

static int set_nonblock_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    return fd >= 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

static int read_received_signal(void *argument) {
    int fd = receive_fd(*(int *)argument);
    raise(SIGUSR1); // blocked, inherited mask
    struct signalfd_siginfo info;
    struct pollfd ready = {fd, POLLIN, 0};
    sigset_t other;
    sigemptyset(&other);
    sigaddset(&other, SIGUSR2);
    return fd >= 0 && poll(&ready, 1, 2000) == 1 && read(fd, &info, sizeof(info)) == sizeof(info) &&
           info.ssi_signo == SIGUSR1 && info.ssi_pid == (uint32_t)getpid() && signalfd(fd, &other, 0) == fd;
}

static void check_status_rights(void) {
    int alias = -1;
    int fd = receive_after_sender_exit(send_device_right, &alias);
    struct stat status;
    char bytes[4] = {1, 1, 1, 1};
    int ok = fd >= 0 && fstat(fd, &status) == 0 && S_ISCHR(status.st_mode) && status.st_rdev == makedev(1, 5) &&
             (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR && read(fd, bytes, 4) == 4 && !bytes[0] && !bytes[3] &&
             write(fd, bytes, 4) == 4 && fcntl(alias, F_SETFL, O_NONBLOCK) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK);
    report("device-scm-exit", ok, "the received device is not /dev/zero, or its aliases' flags are not one");
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("device-scm-flags", 0, "no rights channel");
        return;
    }
    fd = open("/dev/null", O_WRONLY);
    pid_t pid = start(set_nonblock_received, &pair[1]);
    ok = fd >= 0 && send_fd(pair[0], fd) == 0 && reap(pid) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) &&
         (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY;
    report("device-scm-flags", ok, "the receiver's F_SETFL is not the sender's description's");
    if (fd >= 0) close(fd);

    // execve in a vfork child: the new program's descriptor is the parent's description still.
    fd = open("/dev/null", O_RDWR);
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid = fd >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "ofd-set-flags", number, (char *)NULL);
        _exit(127);
    }
    int changed = O_APPEND | O_NONBLOCK;
    ok = pid > 0 && reap(pid) == 0 && (fcntl(fd, F_GETFL) & changed) == changed && write(fd, "x", 1) == 1;
    report("device-vfork-exec-flags", ok, "the exec'd child's F_SETFL is not the parent's description's");
    if (fd >= 0) close(fd);

    fd = open("/dev/null", O_RDONLY);
    ok = fd >= 0 && run(set_append, &fd) && (fcntl(fd, F_GETFL) & changed) == changed;
    report("device-fork-flags", ok, "the fork child's F_SETFL is not the parent's");
    if (fd >= 0) close(fd);

    sigset_t set, old, other;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigemptyset(&other);
    sigaddset(&other, SIGUSR2);
    sigprocmask(SIG_BLOCK, &set, &old);
    sigprocmask(SIG_BLOCK, &other, NULL);
    fd = signalfd(-1, &set, SFD_NONBLOCK);
    pid = start(read_received_signal, &pair[1]);
    struct signalfd_siginfo info;
    ok = fd >= 0 && send_fd(pair[0], fd) == 0 && reap(pid) == 0 && raise(SIGUSR1) == 0 && raise(SIGUSR2) == 0 &&
         read(fd, &info, sizeof(info)) == sizeof(info) && info.ssi_signo == SIGUSR2 &&
         info.ssi_pid == (uint32_t)getpid() && read(fd, &info, sizeof(info)) == -1 && errno == EAGAIN;
    report("signalfd-scm", ok, "the receiver did not read its own signal, or its signalfd4 did not change the mask");
    if (fd >= 0) close(fd);
    struct timespec none = {0, 0};
    sigaddset(&set, SIGUSR2);
    while (sigtimedwait(&set, NULL, &none) > 0) {}
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(pair[0]);
    close(pair[1]);
}

// Generated files (/proc, /sys): one open file description, whose offset every holder moves, and
// whose text is about the process that opened it, whoever reads it.
static int read_six_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    char bytes[6];
    return fd >= 0 && read(fd, bytes, 6) == 6;
}

static int read_one_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    char byte;
    return fd >= 0 && read(fd, &byte, 1) == 1;
}

static int read_six(void *argument) {
    char bytes[6];
    return read(*(int *)argument, bytes, 6) == 6;
}

// The child opens its own /proc/self/status, sends it and waits until the parent has read it.
static int send_own_status(void *argument) {
    int *pair = argument;
    int fd = open("/proc/self/status", O_RDONLY);
    char go;
    return fd >= 0 && send_fd(pair[1], fd) == 0 && read(pair[1], &go, 1) == 1;
}

static int status_pid(int fd) {
    char text[4096];
    ssize_t length = pread(fd, text, sizeof(text) - 1, 0);
    if (length <= 0) return -1;
    text[length] = 0;
    const char *line = strstr(text, "\nPid:");
    return line ? atoi(line + 6) : -1;
}

static void check_generated_rights(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("generated-scm-offset", 0, "no rights channel");
        return;
    }
    int fd = open("/proc/self/status", O_RDONLY);
    char bytes[6];
    pid_t pid = start(read_six_received, &pair[1]);
    int ok = fd >= 0 && read(fd, bytes, 6) == 6 && send_fd(pair[0], fd) == 0 && reap(pid) == 0 &&
             lseek(fd, 0, SEEK_CUR) == 12;
    report("generated-scm-offset", ok, "the receiver's read did not move the sender's offset");
    if (fd >= 0) close(fd);

    pid = start(send_own_status, pair);
    fd = pid > 0 ? receive_fd(pair[0]) : -1;
    int shown = fd >= 0 ? status_pid(fd) : -1;
    ok = fd >= 0 && shown == pid && shown != getpid();
    if (pid > 0) write(pair[0], "g", 1);
    ok = reap(pid) == 0 && ok;
    char detail[96];
    snprintf(detail, sizeof(detail), "the received /proc/self/status shows pid %d, not its opener %d", shown, (int)pid);
    report("generated-scm-opener", ok, detail);
    if (fd >= 0) close(fd);

    fd = open("/sys/devices/system/cpu/online", O_RDONLY);
    pid = start(read_one_received, &pair[1]);
    int sent = fd >= 0 ? send_fd(pair[0], fd) : -1;
    ok = sent == 0 && reap(pid) == 0;
    if (sent) reap(pid);
    report("generated-scm-sysfs", ok, "a /sys file did not travel");
    if (fd >= 0) close(fd);
    close(pair[0]);
    close(pair[1]);

    fd = open("/proc/self/status", O_RDONLY);
    ok = fd >= 0 && run(read_six, &fd) && lseek(fd, 0, SEEK_CUR) == 6 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0 &&
         run(read_six, &fd) && lseek(fd, 0, SEEK_CUR) == 12;
    report("generated-fork-offset", ok, "the fork child's read did not move the parent's offset");
    if (fd >= 0) close(fd);

    fd = open("/proc/self/status", O_RDONLY);
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid = fd >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "ofd-reader", number, (char *)NULL);
        _exit(127);
    }
    ok = pid > 0 && reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) == 3;
    report("generated-vfork-exec-offset", ok, "the exec'd vfork child's read did not move the parent's offset");
    if (fd >= 0) close(fd);
}

// Generated directories: their position is the description's too, and a received one is a
// directory to open names in.
static int list_some(int fd) {
    char buffer[128];
    return syscall(SYS_getdents64, fd, buffer, sizeof(buffer)) > 0;
}

static int list_some_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    return fd >= 0 && list_some(fd);
}

static int list_some_inherited(void *argument) { return list_some(*(int *)argument); }

static int open_in_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    int file = fd >= 0 ? openat(fd, "online", O_RDONLY) : -1;
    char byte;
    return file >= 0 && read(file, &byte, 1) == 1;
}

static void check_generated_directories(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("generated-dir-scm-position", 0, "no rights channel");
        return;
    }
    int fd = open("/proc", O_RDONLY | O_DIRECTORY);
    off_t before = fd >= 0 && list_some(fd) ? lseek(fd, 0, SEEK_CUR) : -1;
    pid_t pid = start(list_some_received, &pair[1]);
    int ok = before > 0 && send_fd(pair[0], fd) == 0 && reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) > before;
    report("generated-dir-scm-position", ok, "the receiver's getdents did not move the sender's position");
    if (fd >= 0) close(fd);

    fd = open("/sys/devices/system/cpu", O_RDONLY | O_DIRECTORY);
    pid = start(open_in_received, &pair[1]);
    int sent = fd >= 0 ? send_fd(pair[0], fd) : -1;
    ok = sent == 0 && reap(pid) == 0;
    if (sent) reap(pid);
    report("generated-dir-scm-openat", ok, "a received /sys directory does not open its names");
    if (fd >= 0) close(fd);
    close(pair[0]);
    close(pair[1]);

    fd = open("/proc", O_RDONLY | O_DIRECTORY);
    before = fd >= 0 && list_some(fd) ? lseek(fd, 0, SEEK_CUR) : -1;
    ok = before > 0 && run(list_some_inherited, &fd) && lseek(fd, 0, SEEK_CUR) > before;
    report("generated-dir-fork-position", ok, "the fork child's getdents did not move the parent's position");
    if (fd >= 0) close(fd);
}

static int read_fdinfo_rest(void *argument) {
    int fd = receive_fd(*(int *)argument);
    char byte;
    return fd >= 0 && read(fd, &byte, 1) == 1 && byte == '0';
}

// procfs's fdinfo: what the sender's descriptor was, read on where the sender stopped.
static void check_generated_fdinfo(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("generated-fdinfo-scm", 0, "no rights channel");
        return;
    }
    int target = open("/dev/null", O_RDONLY);
    char path[64], bytes[5];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", target);
    int fd = open(path, O_RDONLY);
    pid_t pid = start(read_fdinfo_rest, &pair[1]);
    int ok = fd >= 0 && read(fd, bytes, 5) == 5 && !memcmp(bytes, "pos:\t", 5) && send_fd(pair[0], fd) == 0 &&
             reap(pid) == 0 && lseek(fd, 0, SEEK_CUR) == 6;
    report("generated-fdinfo-scm", ok, "the receiver did not read on in the sender's fdinfo");
    if (fd >= 0) close(fd);
    if (target >= 0) close(target);
    close(pair[0]);
    close(pair[1]);
}

// Netlink: one socket however many processes hold it (its queue, its flags), and ports unique per
// protocol, the process's pid first.
static int netlink_route(void) { return socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE); }

static uint32_t netlink_port(int fd) {
    struct sockaddr_nl address;
    socklen_t length = sizeof(address);
    return getsockname(fd, (struct sockaddr *)&address, &length) ? UINT32_MAX : address.nl_pid;
}

static int netlink_bind(int fd, uint32_t port) {
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_pid = port};
    return bind(fd, (struct sockaddr *)&address, sizeof(address)) ? -errno : 0;
}

static int netlink_dump_links(int fd) {
    struct {
        struct nlmsghdr header;
        struct rtgenmsg body;
    } request = {.header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = 7},
                 .body = {.rtgen_family = AF_UNSPEC}};
    return send(fd, &request, sizeof(request), 0) == sizeof(request);
}

// The messages left, through NLMSG_DONE; -1 when one is not what a dump of links answers.
static int netlink_drain(int fd) {
    int count = 0;
    for (;;) {
        char buffer[16384];
        ssize_t length = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (length <= 0) return -1;
        for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; NLMSG_OK(header, (size_t)length);
             header = NLMSG_NEXT(header, length)) {
            ++count;
            if (header->nlmsg_type == NLMSG_DONE) return count;
            if (header->nlmsg_type != RTM_NEWLINK) return -1;
        }
    }
}

// One datagram off the socket: 1 when it holds a link (or the end), else 0.
static int netlink_take_one(int fd) {
    char buffer[16384];
    ssize_t length = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
    struct nlmsghdr *header = (struct nlmsghdr *)buffer;
    return length > 0 && NLMSG_OK(header, (size_t)length) &&
           (header->nlmsg_type == RTM_NEWLINK || header->nlmsg_type == NLMSG_DONE);
}

static int netlink_take_received(void *argument) {
    int fd = receive_fd(*(int *)argument);
    return fd >= 0 && netlink_take_one(fd);
}

static int netlink_take_inherited(void *argument) { return netlink_take_one(*(int *)argument); }

static int netlink_set_nonblock(void *argument) { return fcntl(*(int *)argument, F_SETFL, O_NONBLOCK) == 0; }

static void check_netlink(void) {
    int first = netlink_route(), second = netlink_route(), third = netlink_route();
    int ok = first >= 0 && second >= 0 && third >= 0 && netlink_port(first) == 0 && netlink_bind(first, 0) == 0 &&
             netlink_port(first) == (uint32_t)getpid() && netlink_bind(second, 0) == 0 &&
             netlink_port(second) != (uint32_t)getpid() && netlink_port(second) != 0 &&
             netlink_bind(third, netlink_port(second)) == -EADDRINUSE;
    report("netlink-ports", ok, "autobind did not give the pid first and a port of its own then, or a taken port bound");
    if (first >= 0) close(first);
    if (second >= 0) close(second);
    if (third >= 0) close(third);

    // How many datagrams a dump of links is, read alone.
    int fd = netlink_route();
    int whole = fd >= 0 && netlink_dump_links(fd) ? netlink_drain(fd) : -1;
    if (fd >= 0) close(fd);
    int datagrams = 0;
    fd = netlink_route();
    if (fd >= 0 && netlink_dump_links(fd)) {
        while (netlink_take_one(fd)) ++datagrams;
    }
    if (fd >= 0) close(fd);

    int pair[2];
    if (whole <= 0 || datagrams < 2 || socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report("netlink-scm-queue", 0, "no dump to read, or no rights channel");
        return;
    }
    fd = netlink_route();
    pid_t pid = start(netlink_take_received, &pair[1]);
    int left = -1;
    ok = fd >= 0 && netlink_dump_links(fd) && send_fd(pair[0], fd) == 0 && reap(pid) == 0;
    if (ok) {
        left = 0;
        while (netlink_take_one(fd)) ++left;
    }
    char detail[96];
    snprintf(detail, sizeof(detail), "the sender read %d datagrams of %d after the receiver took one", left, datagrams);
    report("netlink-scm-queue", ok && left == datagrams - 1, detail);
    if (fd >= 0) close(fd);
    close(pair[0]);
    close(pair[1]);

    fd = netlink_route();
    left = -1;
    ok = fd >= 0 && netlink_dump_links(fd) && run(netlink_take_inherited, &fd);
    if (ok) {
        left = 0;
        while (netlink_take_one(fd)) ++left;
    }
    snprintf(detail, sizeof(detail), "the parent read %d datagrams of %d after the child took one", left, datagrams);
    report("netlink-fork-queue", ok && left == datagrams - 1, detail);
    ok = fd >= 0 && run(netlink_set_nonblock, &fd) && (fcntl(fd, F_GETFL) & O_NONBLOCK);
    report("netlink-fork-flags", ok, "the child's F_SETFL is not the parent's");
    if (fd >= 0) close(fd);
}

static void check_generated(void) {
    check_generated_rights();
    check_generated_directories();
    check_generated_fdinfo();
}

static void check_queued_events(void) {
    check_event_rights();
    check_fifo_rights();
    check_timer_rights();
}

static void check_descriptions(void) {
    char path[PATH_MAX];
    int fd = make_file(host_dir, "scope-ofd", "abcdefgh", path);
    check_exec_flags(fd, path);
    check_description("host", fd);
    if (fd >= 0) fcntl(fd, F_SETFL, 0);
    check_passed("host", fd);
    if (fd >= 0) close(fd);
    unlink(path);
    fd = make_file(tmpfs_dir, "scope-ofd", "abcdefgh", path);
    check_exec_description(fd);
    check_description("tmpfs", fd);
    if (fd >= 0) fcntl(fd, F_SETFL, 0);
    check_passed("tmpfs", fd);
    if (fd >= 0) close(fd);
    unlink(path);
    check_tmpfs_rights();
    // A pipe's status flags (O_NONBLOCK) are its open file description's too.
    int ends[2];
    int ok = pipe(ends) == 0 && run(set_append, &ends[0]) && (fcntl(ends[0], F_GETFL) & O_NONBLOCK);
    report("ofd-flags-fork-pipe", ok, "the child's O_NONBLOCK on a pipe is not the parent's");
    close(ends[0]);
    close(ends[1]);
}

// ---- FIFOs --------------------------------------------------------------------------------------

static int fifo_writer(void *argument) {
    int fd = open(argument, O_WRONLY | O_NONBLOCK); // ENXIO when no process has it open for reading
    return fd >= 0 && write(fd, "x", 1) == 1;
}

static void check_fifo_exec(const char *path) {
    int fd = open(path, O_RDWR | O_NONBLOCK);
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid_t pid = fd >= 0 && write(fd, "abc", 3) == 3 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "ofd-reader", number, (char *)NULL);
        _exit(127);
    }
    char byte;
    int ok = pid > 0 && reap(pid) == 0 && read(fd, &byte, 1) == -1 && errno == EAGAIN;
    report("fifo-vfork-exec-tmpfs", ok, "the exec'd child did not consume the data from the shared FIFO");
    if (fd >= 0) close(fd);
}

// A FIFO opened for reading here, and for writing by a child: one pipe.
static void check_fifo(const char *kind, const char *dir) {
    char path[PATH_MAX], name[64];
    snprintf(path, sizeof(path), "%s/scope-fifo", dir);
    snprintf(name, sizeof(name), "fifo-fork-%s", kind);
    unlink(path);
    if (mkfifo(path, 0600)) {
        report(name, 0, "mkfifo");
        return;
    }
    int reader = open(path, O_RDONLY | O_NONBLOCK);
    int written = reader >= 0 && run(fifo_writer, path);
    struct pollfd ready = {reader, POLLIN, 0};
    char byte = 0;
    int ok = written && poll(&ready, 1, 2000) == 1 && read(reader, &byte, 1) == 1 && byte == 'x';
    report(name, ok, written ? "the reader saw nothing" : "the writer found no reader");
    if (reader >= 0) close(reader);
    if (!strcmp(kind, "tmpfs")) check_fifo_exec(path);
    unlink(path);
}

// ---- Event objects ------------------------------------------------------------------------------

static int bump(void *argument) {
    uint64_t one = 1;
    return write(*(int *)argument, &one, 8) == 8;
}

static int arm_timer(void *argument) {
    struct itimerspec value = {.it_value = {30, 0}};
    return timerfd_settime(*(int *)argument, 0, &value, NULL) == 0;
}

static int read_timer(void *argument) {
    int fd = *(int *)argument;
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    uint64_t count;
    return poll(&ready, 1, 3000) == 1 && read(fd, &count, sizeof(count)) == sizeof(count) && count == 1;
}

static int add_to_epoll(void *argument) {
    int *fds = argument; // epoll, pipe read end
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 99};
    return epoll_ctl(fds[0], EPOLL_CTL_ADD, fds[1], &event) == 0;
}

static int read_own_signal(void *argument) {
    int fd = *(int *)argument;
    raise(SIGUSR1); // blocked, inherited mask
    struct signalfd_siginfo info;
    struct pollfd ready = {fd, POLLIN, 0};
    return poll(&ready, 1, 2000) == 1 && read(fd, &info, sizeof(info)) == sizeof(info) &&
           info.ssi_signo == SIGUSR1 && info.ssi_pid == (uint32_t)getpid();
}

static void check_epoll_without_target(const char *name, int target, int writer, int counter) {
    int epoll = epoll_create1(0);
    int ready[2] = {-1, -1};
    struct epoll_event event = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 14};
    int setup = target >= 0 && writer >= 0 && epoll >= 0 &&
                epoll_ctl(epoll, EPOLL_CTL_ADD, target, &event) == 0 && pipe(ready) == 0;
    pid_t pid = setup ? fork() : -1;
    if (pid == 0) {
        close(target);
        if (writer != target) close(writer);
        close(ready[0]);
        _exit(!(write(ready[1], "r", 1) == 1 && epoll_wait(epoll, &event, 1, 3000) == 1 && event.data.u64 == 14));
    }
    if (ready[1] >= 0) close(ready[1]);
    char byte;
    struct pollfd started = {.fd = ready[0], .events = POLLIN};
    int ok = pid > 0 && poll(&started, 1, 3000) == 1 && read(ready[0], &byte, 1) == 1;
    if (ok) {
        sleep_ms(30);
        ok = counter ? bump(&writer) : write(writer, "x", 1) == 1;
    }
    if (pid > 0) ok = reap(pid) == 0 && ok;
    ok = ok && epoll_wait(epoll, &event, 1, 0) == 0;
    report(name, ok, "a child without the watched fd missed readiness or did not disarm the one-shot watch");
    if (ready[0] >= 0) close(ready[0]);
    if (epoll >= 0) close(epoll);
}

static void check_event_exec(void) {
    int fd = eventfd(0, EFD_NONBLOCK);
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    pid_t pid = fd >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "eventfd-writer", number, (char *)NULL);
        _exit(127);
    }
    uint64_t value;
    int ok = pid > 0 && reap(pid) == 0 && read(fd, &value, sizeof(value)) == sizeof(value) && value == 1;
    report("eventfd-vfork-exec", ok, "the exec'd child's write did not reach the inherited eventfd");
    if (fd >= 0) close(fd);
}

static void check_native_pipe_remote_epoll(void) {
    int ends[2] = {-1, -1}, control[2] = {-1, -1};
    int epoll = epoll_create1(0), level = epoll_create1(0);
    int setup = epoll >= 0 && level >= 0 && pipe2(ends, O_NONBLOCK) == 0 &&
                socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0;
    pid_t holder = setup ? fork() : -1;
    char byte;
    if (holder == 0) {
        close(epoll);
        close(level);
        close(ends[1]);
        close(control[0]);
        int ok = read(control[1], &byte, 1) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'a' &&
                 write(control[1], "r", 1) == 1;
        // Exit with the second byte still in the watched pipe.
        _exit(!(ok && read(control[1], &byte, 1) == 0));
    }
    if (control[1] >= 0) close(control[1]);
    // The child's relay must pick up interest added after it forked and closed its epoll FD.
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 37};
    struct epoll_event level_event = {.events = EPOLLIN, .data.u64 = 38};
    int ok = holder > 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &event) == 0 &&
             epoll_ctl(level, EPOLL_CTL_ADD, ends[0], &level_event) == 0;
    if (ends[0] >= 0) close(ends[0]);
    ok = ok && write(ends[1], "a", 1) == 1 && epoll_wait(epoll, &event, 1, 3000) == 1 &&
         (event.events & EPOLLIN) && event.data.u64 == 37 && epoll_wait(epoll, &event, 1, 0) == 0;
    report("epoll-native-pipe-without-target", ok, "the waiter missed the holder's edge or received it twice");
    struct pollfd response = {.fd = control[0], .events = POLLIN};
    int rearmed = ok && write(control[0], "d", 1) == 1 && poll(&response, 1, 3000) == 1 &&
                  read(control[0], &byte, 1) == 1 && write(ends[1], "b", 1) == 1 &&
                  epoll_wait(epoll, &event, 1, 3000) == 1 && (event.events & EPOLLIN) && event.data.u64 == 37;
    report("epoll-native-pipe-remote-edge", rearmed, "the waiter missed the edge after a remote drain and refill");
    int level_ready = rearmed && epoll_wait(level, &level_event, 1, 0) == 1 && level_event.data.u64 == 38;
    if (control[0] >= 0) close(control[0]);
    int closed = holder > 0 && reap(holder) == 0 && epoll_wait(level, &level_event, 1, 0) == 0;
    if (closed) {
        struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;
        sigemptyset(&ignore.sa_mask);
        closed = sigaction(SIGPIPE, &ignore, &previous) == 0;
        if (closed) {
            closed = write(ends[1], "c", 1) == -1 && errno == EPIPE;
            sigaction(SIGPIPE, &previous, NULL);
        }
    }
    report("epoll-native-pipe-last-close", level_ready && closed, "the watch survived the last reader or kept it alive");
    if (ends[1] >= 0) close(ends[1]);
    if (epoll >= 0) close(epoll);
    if (level >= 0) close(level);
}

typedef struct {
    int channel;
    int target;
} EpollRightSender;

static int send_epoll_right(void *argument) {
    const EpollRightSender *sender = argument;
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 79};
    // Exit with the FD open. The queue owns the description once this process exits.
    return ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, sender->target, &event) == 0 && send_fd(sender->channel, ep) == 0;
}

static int wait_on_epoll_right(int channel, int gate) {
    int preview;
    if (!read_socket_byte(gate, 'g') || receive_fds(channel, &preview, 1, MSG_PEEK | MSG_CMSG_CLOEXEC)) return 0;
    int ep = receive_fd(channel);
    int independent = fcntl(preview, F_GETFD) == FD_CLOEXEC && ep >= 0 && fcntl(ep, F_GETFD) == 0;
    struct epoll_event got;
    int ready = independent && epoll_wait(preview, &got, 1, 0) == 0 &&
                send(channel, "r", 1, MSG_NOSIGNAL) == 1 &&
                epoll_wait(preview, &got, 1, 4000) == 1 && (got.events & EPOLLIN) && got.data.u64 == 79;
    close(preview);
    // A peek and a receive share the one-shot interest as well as the epoll description.
    int ok = ready && epoll_wait(ep, &got, 1, 0) == 0;
    if (ep >= 0) close(ep);
    return ok;
}

static void check_epoll_remote_right(int counter) {
    const char *name = counter ? "epoll-scm-eventfd-without-target" : "epoll-scm-pipe-without-target";
    int channel[2] = {-1, -1}, gate[2] = {-1, -1};
    pid_t receiver = -1;
    if (!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) && !socketpair(AF_UNIX, SOCK_STREAM, 0, gate)) {
        receiver = fork();
        if (receiver == 0) {
            close(channel[0]);
            close(gate[0]);
            _exit(!wait_on_epoll_right(channel[1], gate[1]));
        }
    }
    if (channel[1] >= 0) close(channel[1]);
    if (gate[1] >= 0) close(gate[1]);
    // Make the watched file only after the receiver exists. This process owns the target
    // and produces readiness after the sender exits and the receiver installs the epoll FD.
    int ends[2] = {-1, -1};
    int setup = 0;
    if (receiver > 0) {
        if (counter) {
            ends[0] = ends[1] = eventfd(0, EFD_NONBLOCK);
            setup = ends[0] >= 0;
        } else {
            setup = pipe2(ends, O_NONBLOCK) == 0;
        }
    }
    EpollRightSender sender = {.channel = channel[0], .target = ends[0]};
    pid_t owner = setup ? start(send_epoll_right, &sender) : -1;
    int sent = owner > 0 && reap(owner) == 0;
    int ok = sent && send(gate[0], "g", 1, MSG_NOSIGNAL) == 1 && read_socket_byte(channel[0], 'r');
    if (ok) {
        sleep_ms(30); // let the receiver enter its blocking wait before publishing readiness
        ok = counter ? eventfd_write(ends[1], 1) == 0 : write(ends[1], "x", 1) == 1;
    }
    if (gate[0] >= 0) close(gate[0]);
    if (channel[0] >= 0) close(channel[0]);
    if (receiver > 0) ok = reap(receiver) == 0 && ok;
    report(name, ok, "the epoll alias lost its remote one-shot watch after the sender exited");
    if (ends[0] >= 0) close(ends[0]);
    if (ends[1] >= 0 && ends[1] != ends[0]) close(ends[1]);
}

static int discard_epoll_right(int target) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) return 0;
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 63};
    int ok = ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, target, &event) == 0 && send_fd(pair[0], ep) == 0;
    if (ep >= 0) close(ep);
    close(pair[1]);
    close(pair[0]);
    return ok;
}

static void check_nested_epoll(void) {
    int target = eventfd(0, EFD_NONBLOCK);
    int inner = epoll_create1(0), outer = epoll_create1(0);
    struct epoll_event interest = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 1}, ready;
    int ok = inner >= 0 && outer >= 0 && target >= 0 &&
             epoll_ctl(inner, EPOLL_CTL_ADD, target, &interest) == 0;
    interest.data.u64 = 2;
    struct pollfd poll_outer = {outer, POLLIN, 0};
    ok = ok && epoll_ctl(outer, EPOLL_CTL_ADD, inner, &interest) == 0 &&
         epoll_ctl(inner, EPOLL_CTL_ADD, outer, &interest) == -1 && errno == ELOOP &&
         poll(&poll_outer, 1, 0) == 0 && eventfd_write(target, 1) == 0 &&
         poll(&poll_outer, 1, 1000) == 1 && (poll_outer.revents & POLLIN) &&
         epoll_wait(outer, &ready, 1, 500) == 1 && ready.events == EPOLLIN && ready.data.u64 == 2 &&
         epoll_wait(inner, &ready, 1, 0) == 1 && ready.events == EPOLLIN && ready.data.u64 == 1 &&
         epoll_wait(inner, &ready, 1, 0) == 0 && epoll_wait(outer, &ready, 1, 0) == 0;
    report("epoll-nested-readiness", ok, "nested epoll lost readiness, consumed the inner event or accepted a cycle");
    if (outer >= 0) close(outer);
    if (inner >= 0) close(inner);
    if (target >= 0) close(target);
}

static void check_epoll_rights(void) {
    check_epoll_remote_right(1);
    check_epoll_remote_right(0);
    check_nested_epoll();

    // Drop more queued instances than the worker can hold at once. Each drop
    // must release its description while the watched counter itself remains open.
    int target = eventfd(1, EFD_NONBLOCK);
    int ok = target >= 0;
    for (unsigned i = 0; ok && i < 1100; ++i) ok = discard_epoll_right(target);
    eventfd_t counter;
    ok = ok && eventfd_read(target, &counter) == 0 && counter == 1;
    report("epoll-scm-queue-close", ok, "discarded queues retained epoll descriptions or damaged the watch target");
    if (target >= 0) close(target);
}

static void check_events(void) {
    // eventfd: the child's write is the parent's counter.
    int counter = eventfd(0, EFD_NONBLOCK);
    uint64_t value = 0;
    struct pollfd ready = {counter, POLLIN, 0};
    int ok = counter >= 0 && run(bump, &counter) && poll(&ready, 1, 2000) == 1 && read(counter, &value, 8) == 8 &&
             value == 1;
    report("eventfd-fork", ok, "the child's write did not reach the parent's eventfd");
    check_epoll_without_target("epoll-eventfd-without-target", counter, counter, 1);
    if (counter >= 0) close(counter);
    check_event_exec();

    int pair[2] = {-1, -1};
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    check_epoll_without_target("epoll-unix-without-target", pair[0], pair[1], 0);
    if (pair[0] >= 0) close(pair[0]);
    if (pair[1] >= 0) close(pair[1]);
    check_native_pipe_remote_epoll();

    // timerfd: the child arms the parent's timer.
    int timer = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec current = {0};
    ok = timer >= 0 && run(arm_timer, &timer) && timerfd_gettime(timer, &current) == 0 && current.it_value.tv_sec > 0;
    report("timerfd-fork", ok, "the child's timerfd_settime did not arm the parent's timer");
    if (timer >= 0) close(timer);
    timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    pid_t reader = timer >= 0 ? start(read_timer, &timer) : -1;
    struct itimerspec soon = {.it_value = {0, 25000000}};
    if (reader > 0) sleep_ms(50);
    ok = reader > 0 && timerfd_settime(timer, 0, &soon, NULL) == 0;
    if (reader > 0) ok = reap(reader) == 0 && ok;
    report("timerfd-arm-during-wait", ok, "the waiting child did not wake when another process armed its timer");
    if (timer >= 0) close(timer);

    // epoll: the child adds to the interest list the parent waits on.
    int ends[2], fds[2];
    int epoll = epoll_create1(0);
    ok = epoll >= 0 && pipe(ends) == 0;
    fds[0] = epoll;
    fds[1] = ends[0];
    struct epoll_event got;
    ok = ok && run(add_to_epoll, fds) && write(ends[1], "x", 1) == 1 && epoll_wait(epoll, &got, 1, 2000) == 1 &&
         got.data.u64 == 99;
    report("epoll-fork", ok, "the child's EPOLL_CTL_ADD is not in the parent's epoll");
    if (epoll >= 0) close(epoll);
    close(ends[0]);
    close(ends[1]);

    // signalfd: inherited, it reads the signals of the process that reads it.
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    int fd = signalfd(-1, &set, SFD_NONBLOCK);
    report("signalfd-fork", fd >= 0 && run(read_own_signal, &fd), "the child's inherited signalfd");
    if (fd >= 0) close(fd);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

static int touch_file(void *argument) {
    int fd = open(argument, O_WRONLY | O_CREAT, 0600);
    return fd >= 0 && close(fd) == 0;
}

// inotify: a change another process makes is an event.
static void check_inotify(void) {
    char path[PATH_MAX];
    int fd = inotify_init1(IN_NONBLOCK);
    int watch = fd >= 0 ? inotify_add_watch(fd, host_dir, IN_CREATE) : -1;
    snprintf(path, sizeof(path), "%s/scope-inotify", host_dir);
    unlink(path);
    struct pollfd ready = {fd, POLLIN, 0};
    int ok = watch >= 0 && run(touch_file, path) && poll(&ready, 1, 2000) == 1;
    report("inotify-other-process", ok, "no event for a file another process made");
    if (fd >= 0) close(fd);
    unlink(path);
}

// ---- Sockets ------------------------------------------------------------------------------------

static int accept_one(void *argument) {
    int listener = *(int *)argument;
    struct pollfd ready = {listener, POLLIN, 0};
    if (poll(&ready, 1, 3000) != 1) return 0;
    int connection = accept(listener, NULL, NULL);
    return connection >= 0 && write(connection, "y", 1) == 1;
}

static int receive_and_accept(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fd = receive_fd(pair[1]);
    return fd >= 0 && accept_one(&fd);
}

static int listen_loopback(struct sockaddr_in *address) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(*address);
    if (fd < 0) return fd;
    if (bind(fd, (struct sockaddr *)address, length) == 0 && listen(fd, 4) == 0 &&
        getsockname(fd, (struct sockaddr *)address, &length) == 0) return fd;
    close(fd);
    return -1;
}

static int connect_loopback(const struct sockaddr_in *address) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (const struct sockaddr *)address, sizeof(*address)) == 0) return fd;
    close(fd);
    return -1;
}

static int read_tcp_reply(int fd) {
    char byte;
    struct pollfd ready = {fd, POLLIN, 0};
    return fd >= 0 && poll(&ready, 1, 3000) == 1 && read(fd, &byte, 1) == 1 && byte == 'y';
}

static void check_listener_exec(void) {
    struct sockaddr_in address;
    int listener = listen_loopback(&address);
    int cloexec = listener < 0 ? -1 : fcntl(listener, F_DUPFD_CLOEXEC, 0);
    char number[16], closed[16], port[8];
    snprintf(number, sizeof(number), "%d", listener);
    snprintf(closed, sizeof(closed), "%d", cloexec);
    snprintf(port, sizeof(port), "%u", (unsigned)ntohs(address.sin_port));
    pid_t pid = cloexec >= 0 ? vfork() : -1;
    if (pid == 0) {
        execl("/proc/self/exe", "scope", "tcp-accept", number, closed, port, (char *)NULL);
        _exit(127);
    }
    if (listener >= 0) close(listener);
    if (cloexec >= 0) close(cloexec);
    int client = pid > 0 ? connect_loopback(&address) : -1;
    int replied = read_tcp_reply(client);
    report("tcp-listener-vfork-exec", pid > 0 && reap(pid) == 0 && replied,
           "the listener did not survive exec with its guest port and descriptor flags");
    if (client >= 0) close(client);
}

typedef struct {
    int fd;
    ino_t inode;
} ListenerDescription;

static int check_inherited_listener(void *argument) {
    const ListenerDescription *description = argument;
    struct stat status;
    return fstat(description->fd, &status) == 0 && status.st_ino == description->inode &&
           fcntl(description->fd, F_SETFL, O_NONBLOCK) == 0;
}

static void check_listener_flags(void) {
    struct sockaddr_in address;
    int listener = listen_loopback(&address);
    int duplicate = listener < 0 ? -1 : dup(listener);
    struct stat status = {0};
    int ok = duplicate >= 0 && fstat(listener, &status) == 0;
    ListenerDescription description = {.fd = duplicate, .inode = status.st_ino};
    ok = ok && run(check_inherited_listener, &description) && (fcntl(listener, F_GETFL) & O_NONBLOCK) != 0;
    int client = ok ? connect_loopback(&address) : -1;
    ok = client >= 0 && accept_one(&listener) && read_tcp_reply(client);
    report("tcp-listener-fork-flags", ok, "the child did not share the listener's inode, flags or lifetime");
    if (client >= 0) close(client);
    if (duplicate >= 0) close(duplicate);
    if (listener >= 0) close(listener);
}

static int accept_from_epoll(void *argument) {
    int *fds = argument;
    struct epoll_event event;
    return epoll_wait(fds[0], &event, 1, 3000) == 1 && event.data.u64 == 23 && accept_one(&fds[1]);
}

static void check_listener_epoll(void) {
    struct sockaddr_in address;
    int fds[2] = {epoll_create1(0), listen_loopback(&address)};
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 23};
    int registered = fds[0] >= 0 && fds[1] >= 0 && epoll_ctl(fds[0], EPOLL_CTL_ADD, fds[1], &event) == 0;
    pid_t child = registered ? start(accept_from_epoll, fds) : -1;
    if (fds[0] >= 0) close(fds[0]);
    if (fds[1] >= 0) close(fds[1]);
    int client = child > 0 ? connect_loopback(&address) : -1;
    int replied = read_tcp_reply(client);
    report("tcp-listener-fork-epoll", child > 0 && reap(child) == 0 && replied,
           "the child did not see readiness on its inherited listener and epoll instance");
    if (client >= 0) close(client);
}

static void check_listener_epoll_without_target(void) {
    struct sockaddr_in address;
    int listener = listen_loopback(&address), epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 41};
    int setup = listener >= 0 && epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, listener, &event) == 0;
    pid_t waiter = setup ? fork() : -1;
    if (waiter == 0) {
        close(listener);
        _exit(!(epoll_wait(epoll, &event, 1, 3000) == 1 && (event.events & EPOLLIN) && event.data.u64 == 41));
    }
    int client = waiter > 0 ? connect_loopback(&address) : -1;
    int notified = waiter > 0 && reap(waiter) == 0;
    int ok = client >= 0 && notified && epoll_wait(epoll, &event, 1, 0) == 0 && accept_one(&listener) &&
             read_tcp_reply(client);
    report("tcp-listener-epoll-without-target", ok,
           "the waiter missed a connection or did not disarm the shared watch");
    if (client >= 0) close(client);
    if (epoll >= 0) close(epoll);
    if (listener >= 0) close(listener);
}

static unsigned socket_port(int fd, int peer) {
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    int error = peer ? getpeername(fd, (struct sockaddr *)&address, &length)
                     : getsockname(fd, (struct sockaddr *)&address, &length);
    return !error && length == sizeof(address) && address.sin_family == AF_INET ? ntohs(address.sin_port) : 0;
}

static int exchange_on_socket(int fd, int alias, unsigned local, unsigned peer) {
    struct stat first, second;
    return local && peer && socket_port(fd, 0) == local && socket_port(fd, 1) == peer &&
           fstat(fd, &first) == 0 && fstat(alias, &second) == 0 && first.st_ino == second.st_ino &&
           fcntl(alias, F_SETFL, O_NONBLOCK) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) &&
           read_socket_byte(fd, 'q') && write(alias, "r", 1) == 1;
}

static pid_t exec_socket_exchange(int fd, int alias, int cloexec, unsigned local, unsigned peer) {
    char number[16], duplicate[16], closed[16], here[8], there[8];
    snprintf(number, sizeof(number), "%d", fd);
    snprintf(duplicate, sizeof(duplicate), "%d", alias);
    snprintf(closed, sizeof(closed), "%d", cloexec);
    snprintf(here, sizeof(here), "%u", local);
    snprintf(there, sizeof(there), "%u", peer);
    pid_t child = vfork();
    if (child == 0) {
        execl("/proc/self/exe", "scope", "socket-exchange", number, duplicate, closed, here, there, (char *)NULL);
        _exit(127);
    }
    return child;
}

static void check_tcp_connection_handoff(int exec) {
    struct sockaddr_in address;
    int listener = listen_loopback(&address);
    int client = listener >= 0 ? connect_loopback(&address) : -1;
    struct pollfd incoming = {.fd = listener, .events = POLLIN};
    int accepted = client >= 0 && poll(&incoming, 1, 3000) == 1 ? accept(listener, NULL, NULL) : -1;
    if (listener >= 0) close(listener);
    int fd = exec ? client : accepted, other = exec ? accepted : client;
    int alias = fd >= 0 ? dup(fd) : -1;
    int cloexec = exec && fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
    unsigned local = socket_port(fd, 0), peer = socket_port(fd, 1);
    int queued = alias >= 0 && other >= 0 && (!exec || cloexec >= 0) && write(other, "q", 1) == 1;
    pid_t child = queued ? (exec ? exec_socket_exchange(fd, alias, cloexec, local, peer) : fork()) : -1;
    if (child == 0) {
        close(other);
        _exit(!(exchange_on_socket(fd, alias, local, peer) && shutdown(alias, SHUT_WR) == 0));
    }
    if (exec) {
        if (alias >= 0) close(alias);
        if (fd >= 0) close(fd);
    }
    int replied = child > 0 && read_socket_byte(other, 'r');
    int ok = child > 0 && reap(child) == 0 && replied;
    if (!exec && ok) {
        struct pollfd ready = {.fd = other, .events = POLLIN};
        char byte;
        ok = (fcntl(fd, F_GETFL) & O_NONBLOCK) && poll(&ready, 1, 3000) == 1 && read(other, &byte, 1) == 0;
    }
    report(exec ? "tcp-connection-vfork-exec" : "tcp-connection-fork", ok,
           "the connection lost queued data, guest endpoints, alias flags or half-close during handoff");
    if (cloexec >= 0) close(cloexec);
    if (!exec && alias >= 0) close(alias);
    if (!exec && fd >= 0) close(fd);
    if (other >= 0) close(other);
}

static int bound_udp(struct sockaddr_in *address) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(*address);
    if (fd < 0) return fd;
    if (bind(fd, (struct sockaddr *)address, length) == 0 && getsockname(fd, (struct sockaddr *)address, &length) == 0)
        return fd;
    close(fd);
    return -1;
}

static void check_udp_handoff(void) {
    struct sockaddr_in local, peer;
    int fd = bound_udp(&local), other = bound_udp(&peer);
    int queued = fd >= 0 && other >= 0 && sendto(other, "q", 1, 0, (struct sockaddr *)&local, sizeof(local)) == 1;
    pid_t child = queued ? fork() : -1;
    if (child == 0) {
        close(other);
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        struct sockaddr_in sender;
        socklen_t length = sizeof(sender);
        char byte;
        int on = 1;
        _exit(!(socket_port(fd, 0) == ntohs(local.sin_port) && poll(&ready, 1, 3000) == 1 &&
                recvfrom(fd, &byte, 1, 0, (struct sockaddr *)&sender, &length) == 1 && byte == 'q' &&
                sender.sin_port == peer.sin_port && sender.sin_addr.s_addr == peer.sin_addr.s_addr &&
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
                connect(fd, (struct sockaddr *)&peer, sizeof(peer)) == 0));
    }
    int on = 0;
    socklen_t length = sizeof(on);
    int ok = child > 0 && reap(child) == 0 && socket_port(fd, 1) == ntohs(peer.sin_port) &&
             getsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, &length) == 0 && on &&
             write(fd, "r", 1) == 1 && read_socket_byte(other, 'r');
    report("udp-bound-fork", ok, "the datagram queue, source address, or new peer and options were not shared");

    int alias = fd >= 0 ? dup(fd) : -1;
    int cloexec = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
    queued = alias >= 0 && cloexec >= 0 && other >= 0 && connect(fd, (struct sockaddr *)&peer, sizeof(peer)) == 0 &&
             sendto(other, "q", 1, 0, (struct sockaddr *)&local, sizeof(local)) == 1;
    child = queued ? exec_socket_exchange(fd, alias, cloexec, ntohs(local.sin_port), ntohs(peer.sin_port)) : -1;
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);
    if (cloexec >= 0) close(cloexec);
    int replied = child > 0 && read_socket_byte(other, 'r');
    report("udp-connected-vfork-exec", child > 0 && reap(child) == 0 && replied,
           "the connected UDP socket lost its peer, aliases or queued datagram across exec");
    if (other >= 0) close(other);
}

// This process is forked before the TCP socket exists. Peek installs two aliases;
// reading the same message later must still install both and consume its only byte.
static int receive_tcp_aliases(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int peeked[2], received[2];
    if (receive_fds(pair[1], peeked, 2, MSG_PEEK | MSG_CMSG_CLOEXEC)) return 0;
    if (fcntl(peeked[0], F_GETFD) != FD_CLOEXEC || fcntl(peeked[1], F_GETFD) != FD_CLOEXEC ||
        close(peeked[0]) || fcntl(peeked[1], F_SETFL, O_NONBLOCK)) return 0;
    if (receive_fds(pair[1], received, 2, 0)) return 0;
    struct stat before, after;
    char byte;
    return fcntl(received[0], F_GETFD) == 0 && fcntl(received[1], F_GETFD) == 0 &&
           (fcntl(received[0], F_GETFL) & O_NONBLOCK) &&
           fstat(peeked[1], &before) == 0 && fstat(received[0], &after) == 0 && before.st_ino == after.st_ino &&
           fstat(received[1], &after) == 0 && before.st_ino == after.st_ino &&
           recv(pair[1], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN &&
           close(peeked[1]) == 0 && read_socket_byte(received[0], 'q') && write(received[1], "r", 1) == 1 &&
           shutdown(received[1], SHUT_WR) == 0 && close(received[0]) == 0 && close(received[1]) == 0;
}

static int read_eof(int fd, int timeout) {
    char byte;
    struct pollfd ready = {fd, POLLIN, 0};
    return fd >= 0 && poll(&ready, 1, timeout) == 1 && read(fd, &byte, 1) == 0;
}

static void check_tcp_rights(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        report("tcp-connected-scm", 0, "could not make the rights channel");
        return;
    }
    Later receiver = start_later(receive_tcp_aliases, pair);
    close(pair[1]);
    struct sockaddr_in address;
    int listener = listen_loopback(&address);
    int client = listener >= 0 ? connect_loopback(&address) : -1;
    struct pollfd incoming = {.fd = listener, .events = POLLIN};
    int accepted = client >= 0 && poll(&incoming, 1, 3000) == 1 ? accept(listener, NULL, NULL) : -1;
    if (listener >= 0) close(listener);
    int same[2] = {accepted, accepted};
    int sent = accepted >= 0 && write(client, "q", 1) == 1 && send_fds(pair[0], same, 2) == 0;
    if (accepted >= 0) close(accepted);
    int received = go_on(receiver);
    report("tcp-connected-scm", sent && received && read_socket_byte(client, 'r') && read_eof(client, 3000),
           "queued data, aliases, peek, descriptor flags or half-close did not survive");
    if (client >= 0) close(client);
    close(pair[0]);
}

typedef struct {
    int pair[2];
    struct sockaddr_in peer;
} UdpRights;

// The child creates the bound socket and exits after sending it. The parent waits for
// that exit before receiving, when the only owner of the description is the queue.
static int send_udp_and_exit(void *argument) {
    UdpRights *test = argument;
    close(test->pair[0]);
    struct sockaddr_in local;
    int fd = bound_udp(&local);
    socklen_t length = sizeof(test->peer);
    int ok = fd >= 0 && connect(fd, (struct sockaddr *)&test->peer, length) == 0 &&
             send_fd(test->pair[1], fd) == 0 && write(fd, "q", 1) == 1;
    return ok;
}

static void check_udp_rights(void) {
    UdpRights test;
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, test.pair)) {
        report("udp-connected-scm", 0, "could not make the rights channel");
        return;
    }
    int peer = bound_udp(&test.peer);
    int sent = peer >= 0 && run(send_udp_and_exit, &test);
    close(test.pair[1]);
    int fd = sent ? receive_fd(test.pair[0]) : -1;
    struct sockaddr_in sender;
    socklen_t length = sizeof(sender);
    struct pollfd ready = {peer, POLLIN, 0};
    char byte;
    int ok = fd >= 0 && socket_port(fd, 1) == ntohs(test.peer.sin_port) && poll(&ready, 1, 3000) == 1 &&
             recvfrom(peer, &byte, 1, 0, (struct sockaddr *)&sender, &length) == 1 && byte == 'q' &&
             sender.sin_addr.s_addr == test.peer.sin_addr.s_addr && ntohs(sender.sin_port) == socket_port(fd, 0) &&
             sendto(peer, "r", 1, 0, (struct sockaddr *)&sender, length) == 1 && read_socket_byte(fd, 'r');
    if (fd >= 0) {
        int rebound = socket(AF_INET, SOCK_DGRAM, 0);
        close(fd);
        ok = ok && rebound >= 0 && bind(rebound, (struct sockaddr *)&sender, length) == 0;
        if (rebound >= 0) close(rebound);
    }
    report("udp-connected-scm", ok, "the sender exit lost a datagram, the guest addresses or the UDP port lifetime");
    close(test.pair[0]);
    if (peer >= 0) close(peer);
}

static void check_discarded_tcp_right(int truncate) {
    const char *name = truncate ? "tcp-scm-truncated" : "tcp-scm-queue-close";
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        report(name, 0, "could not make the rights channel");
        return;
    }
    struct sockaddr_in address;
    int listener = listen_loopback(&address);
    int client = listener >= 0 ? connect_loopback(&address) : -1;
    struct pollfd incoming = {.fd = listener, .events = POLLIN};
    int accepted = client >= 0 && poll(&incoming, 1, 3000) == 1 ? accept(listener, NULL, NULL) : -1;
    if (listener >= 0) close(listener);
    int ok = accepted >= 0 && send_fd(pair[0], accepted) == 0;
    if (accepted >= 0) close(accepted);
    // With only the queue holding the right, neither data nor EOF should be ready.
    struct pollfd ready = {client, POLLIN, 0};
    ok = ok && poll(&ready, 1, 0) == 0;
    if (truncate && ok) {
        char byte;
        struct iovec vector = {&byte, 1};
        struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
        ok = recvmsg(pair[1], &message, MSG_DONTWAIT) == 1 && byte == 'f' && (message.msg_flags & MSG_CTRUNC) &&
             read_eof(client, 3000);
    }
    close(pair[1]);
    report(name, ok && (truncate || read_eof(client, 3000)), "the queue dropped the socket too early or kept it alive");
    close(pair[0]);
    if (client >= 0) close(client);
}

// A listening TCP socket made before fork: the child accepts (a pre-forking server), and the same
// passed in SCM_RIGHTS.
static void check_sockets(void) {
    for (int passed = 0; passed < 2; ++passed) {
        const char *name = passed ? "tcp-listener-scm" : "tcp-listener-fork";
        struct sockaddr_in address;
        int pair[2] = {-1, -1};
        pid_t pid = -1;
        if (passed && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
            pid = start(receive_and_accept, pair);
            close(pair[1]);
        }
        int listener = listen_loopback(&address);
        int sent = 0;
        if (listener >= 0) {
            if (passed && pid > 0) sent = send_fd(pair[0], listener);
            if (!passed) pid = start(accept_one, &listener);
            close(listener);
        }
        if (pair[0] >= 0) close(pair[0]);
        int client = listener >= 0 && !sent && pid > 0 ? connect_loopback(&address) : -1;
        int ok = read_tcp_reply(client);
        if (pid > 0) ok = reap(pid) == 0 && ok;
        char detail[96];
        snprintf(detail, sizeof(detail), "sendmsg %d; the child did not accept on the listener", sent);
        report(name, ok, detail);
        if (client >= 0) close(client);
    }
    check_listener_exec();
    check_listener_flags();
    check_listener_epoll();
    check_listener_epoll_without_target();
    check_tcp_connection_handoff(0);
    check_tcp_connection_handoff(1);
    check_udp_handoff();
    // An eventfd passed in SCM_RIGHTS.
    int pair[2];
    int counter = eventfd(0, EFD_NONBLOCK);
    int ok = socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && counter >= 0;
    int sent = ok ? send_fd(pair[0], counter) : -1;
    int received = !sent ? receive_fd(pair[1]) : -1;
    uint64_t one = 1, value = 0;
    ok = received >= 0 && write(received, &one, 8) == 8 && read(counter, &value, 8) == 8 && value == 1;
    char detail[64];
    snprintf(detail, sizeof(detail), "sendmsg %d", sent);
    report("eventfd-scm", ok, detail);
    if (received >= 0) close(received);
    if (counter >= 0) close(counter);
    close(pair[0]);
    close(pair[1]);
}

// ---- File locks ---------------------------------------------------------------------------------

static int flock_refused(void *argument) {
    int fd = open(argument, O_RDONLY);
    return fd >= 0 && flock(fd, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK;
}

static int posix_lock_refused(void *argument) {
    int fd = open(argument, O_RDWR);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
    errno = 0;
    return fd >= 0 && fcntl(fd, F_SETLK, &lock) == -1 && (errno == EAGAIN || errno == EACCES);
}

static int ofd_lock_refused(void *argument) {
    int fd = open(argument, O_RDWR);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
    errno = 0;
    return fd >= 0 && fcntl(fd, F_OFD_SETLK, &lock) == -1 && errno == EAGAIN;
}

// The child holds the parent's open file description: its LOCK_UN frees the parent's flock.
static int flock_unlock_inherited(void *argument) { return flock(*(int *)argument, LOCK_UN) == 0; }

static int posix_lock_acquire(void *argument) {
    int fd = open(argument, O_RDWR);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    return fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0;
}

static int ofd_lock_wait(void *argument) {
    int fd = open(argument, O_RDWR);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    return fd >= 0 && fcntl(fd, F_OFD_SETLKW, &lock) == 0;
}

static void check_lock_lifetime(const char *kind, const char *path, int fd) {
    char name[64];
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    int separate = open(path, O_RDWR);
    int ok = separate >= 0 && fcntl(fd, F_SETLK, &lock) == 0;
    if (separate >= 0) close(separate);
    ok = ok && run(posix_lock_acquire, (void *)path);
    snprintf(name, sizeof(name), "fcntl-lock-close-%s", kind);
    report(name, ok, "closing an independently opened descriptor did not release the process's lock");
    lock.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &lock);

    // The waiter must take a lock on a different open description after its owner dies.
    int ready[2] = {-1, -1};
    pid_t owner = -1;
    if (!pipe(ready)) {
        owner = fork();
        if (owner == 0) {
            close(ready[0]);
            int own = open(path, O_RDWR);
            lock.l_type = F_WRLCK;
            if (own < 0 || fcntl(own, F_OFD_SETLK, &lock) != 0 || write(ready[1], "r", 1) != 1) _exit(1);
            for (;;) pause();
        }
        close(ready[1]);
    }
    ok = 0;
    if (owner > 0) {
        char byte;
        struct pollfd started = {.fd = ready[0], .events = POLLIN};
        int acquired = poll(&started, 1, 3000) == 1 && read(ready[0], &byte, 1) == 1;
        pid_t waiter = acquired ? start(ofd_lock_wait, (void *)path) : -1;
        if (waiter > 0) sleep_ms(50);
        kill(owner, SIGKILL);
        reap(owner);
        ok = waiter > 0 && reap(waiter) == 0;
    }
    if (ready[0] >= 0) close(ready[0]);
    snprintf(name, sizeof(name), "ofd-lock-owner-exit-%s", kind);
    report(name, ok, "the wait on a different open description did not survive the lock owner's exit");
}

static void check_locks(const char *kind, const char *dir) {
    char path[PATH_MAX], name[64];
    int fd = make_file(dir, "scope-lock", "0123456789", path);
    // Each child exists before the lock is taken, so that it holds no copy of it.
    snprintf(name, sizeof(name), "flock-fork-%s", kind);
    Later later = start_later(flock_refused, path);
    int ok = fd >= 0 && flock(fd, LOCK_EX) == 0 && go_on(later);
    report(name, ok, "another process's flock was not refused");
    snprintf(name, sizeof(name), "flock-inherited-%s", kind);
    int other = open(path, O_RDONLY);
    ok = ok && other >= 0 && run(flock_unlock_inherited, &fd) && flock(other, LOCK_SH | LOCK_NB) == 0;
    report(name, ok, "the child's LOCK_UN on the shared description did not free the lock");
    if (other >= 0) close(other);
    flock(fd, LOCK_UN);
    snprintf(name, sizeof(name), "fcntl-lock-fork-%s", kind);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1};
    later = start_later(posix_lock_refused, path);
    ok = fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0 && go_on(later);
    report(name, ok, "another process's F_SETLK was not refused");
    lock.l_type = F_UNLCK;
    if (fd >= 0) fcntl(fd, F_SETLK, &lock);
    snprintf(name, sizeof(name), "ofd-lock-fork-%s", kind);
    lock.l_type = F_WRLCK;
    later = start_later(ofd_lock_refused, path);
    ok = fd >= 0 && fcntl(fd, F_OFD_SETLK, &lock) == 0 && go_on(later);
    report(name, ok, "another process's F_OFD_SETLK was not refused");
    lock.l_type = F_UNLCK;
    if (fd >= 0) fcntl(fd, F_OFD_SETLK, &lock);
    check_lock_lifetime(kind, path, fd);
    if (fd >= 0) close(fd);
    unlink(path);
}

// ---- Shared memory objects ----------------------------------------------------------------------

static int write_mapping(void *argument) {
    memcpy(argument, "child", 5);
    return 1;
}

static int write_through_fd(void *argument) { return pwrite(*(int *)argument, "fdwrite", 7, 0) == 7; }

static void check_memfd_create(void) {
    int plain = memfd_create("scope-plain", MFD_CLOEXEC);
    struct stat status;
    char link[PATH_MAX], path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", plain);
    ssize_t size = plain >= 0 ? readlink(path, link, sizeof(link) - 1) : -1;
    if (size >= 0) link[size] = 0;
    int ok = plain >= 0 && fcntl(plain, F_GETFD) == FD_CLOEXEC && fstat(plain, &status) == 0 &&
             status.st_size == 0 && status.st_nlink == 0 && size >= 0 && !strcmp(link, "/memfd:scope-plain (deleted)") &&
             fcntl(plain, F_GET_SEALS) == F_SEAL_SEAL &&
             fcntl(plain, F_ADD_SEALS, F_SEAL_GROW) == -1 && errno == EPERM;
    char long_name[251];
    memset(long_name, 'x', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    ok = ok && memfd_create(long_name, 0) == -1 && errno == EINVAL &&
         memfd_create("unknown", 0x80000000u) == -1 && errno == EINVAL;
    report("memfd-create-anonymous", ok, "wrong descriptor flags, anonymous identity, initial seal or argument handling");
    if (plain >= 0) close(plain);
}

static int send_sealed_memfd(void *argument) {
    int *pair = argument;
    close(pair[0]);
    int fd = memfd_create("scope-sealed", MFD_ALLOW_SEALING);
    return fd >= 0 && ftruncate(fd, 4096) == 0 && pwrite(fd, "a", 1, 0) == 1 &&
           fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0 && send_fd(pair[1], fd) == 0;
}

static void check_memfd_seals(void) {
    int alias = -1;
    int fd = receive_after_sender_exit(send_sealed_memfd, &alias);
    int fixed = F_SEAL_GROW | F_SEAL_SHRINK;
    int ok = fd >= 0 && fcntl(fd, F_GET_SEALS) == fixed &&
             ftruncate(fd, 0) == -1 && errno == EPERM && ftruncate(fd, 8192) == -1 && errno == EPERM;
    char *writable = ok ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, alias, 0) : MAP_FAILED;
    ok = writable != MAP_FAILED && writable[0] == 'a' &&
         fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EBUSY &&
         fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) == 0;
    char *readable = ok ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (writable != MAP_FAILED) {
        writable[0] = 'b';
        munmap(writable, 4096);
    }
    char byte;
    ok = ok && pread(alias, &byte, 1, 0) == 1 && byte == 'b' &&
         pwrite(fd, "c", 1, 0) == -1 && errno == EPERM &&
         fcntl(alias, F_ADD_SEALS, F_SEAL_WRITE) == 0 &&
         fcntl(fd, F_GET_SEALS) == (fixed | F_SEAL_FUTURE_WRITE | F_SEAL_WRITE);
    void *denied = ok ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ok = ok && denied == MAP_FAILED && errno == EPERM;
    if (denied != MAP_FAILED) munmap(denied, 4096);
    ok = ok && readable != MAP_FAILED && mprotect(readable, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES;
    if (fd >= 0) close(fd);
    if (alias >= 0) close(alias);
    if (readable != MAP_FAILED) {
        ok = ok && readable[0] == 'b';
        munmap(readable, 4096);
    }
    report("memfd-seals-scm", ok, "seals or shared mappings did not survive transfer, sender exit or last FD close");
}

static void check_memory(void) {
    check_memfd_create();
    check_memfd_seals();
    // memfd: a mapping inherited by fork, and write() into it from the child.
    int fd = (int)syscall(SYS_memfd_create, "scope", 0);
    char *map = fd >= 0 && ftruncate(fd, 4096) == 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
                                                    : MAP_FAILED;
    int ok = map != MAP_FAILED && run(write_mapping, map) && !memcmp(map, "child", 5) && run(write_through_fd, &fd) &&
             !memcmp(map, "fdwrite", 7);
    report("memfd-fork", ok, "the child's writes are not in the parent's mapping");
    // memfd passed in SCM_RIGHTS, mapped by the receiver.
    int pair[2];
    int sent = -1;
    if (ok && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
        sent = send_fd(pair[0], fd);
        int received = !sent ? receive_fd(pair[1]) : -1;
        char *again = received >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, received, 0) : MAP_FAILED;
        ok = again != MAP_FAILED && !memcmp(again, "fdwrite", 7);
        if (again != MAP_FAILED) munmap(again, 4096);
        if (received >= 0) close(received);
        close(pair[0]);
        close(pair[1]);
    }
    char detail[64];
    snprintf(detail, sizeof(detail), "sendmsg %d", sent);
    report("memfd-scm", ok && !sent, detail);
    if (map != MAP_FAILED) munmap(map, 4096);
    if (fd >= 0) close(fd);

    // A tmpfs file another process writes with write(): this process's mapping sees it.
    char path[PATH_MAX];
    fd = make_file(tmpfs_dir, "scope-coherent", NULL, path);
    map = fd >= 0 && ftruncate(fd, 4096) == 0 ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    ok = map != MAP_FAILED && run(write_through_fd, &fd) && !memcmp(map, "fdwrite", 7);
    report("mmap-coherent-tmpfs", ok, "another process's write() is not in the mapping");
    if (map != MAP_FAILED) munmap(map, 4096);
    if (fd >= 0) close(fd);
    unlink(path);
}

// ---- SysV IPC and message queues ---------------------------------------------------------------

static int sysv_shm_child(void *argument) {
    char *at = shmat(*(int *)argument, NULL, 0);
    return at != (void *)-1 && (memcpy(at, "sysv", 4), shmdt(at) == 0);
}

static int sysv_sem_child(void *argument) {
    struct sembuf up = {0, 1, 0};
    return semop(*(int *)argument, &up, 1) == 0;
}

static int sysv_sem_undo_child(void *argument) {
    struct sembuf up = {0, 2, SEM_UNDO};
    return semop(*(int *)argument, &up, 1) == 0;
}

static int sysv_msg_child(void *argument) {
    struct {
        long type;
        char text[4];
    } message = {1, "msg"};
    return msgsnd(*(int *)argument, &message, 4, 0) == 0;
}

static void check_sysv(void) {
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    char *at = id >= 0 ? shmat(id, NULL, 0) : (void *)-1;
    int ok = at != (void *)-1 && run(sysv_shm_child, &id) && !memcmp(at, "sysv", 4);
    report("sysv-shm-fork", ok, "the child's segment write");
    if (at != (void *)-1) shmdt(at);
    if (id >= 0) shmctl(id, IPC_RMID, NULL);

    id = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
    ok = id >= 0 && run(sysv_sem_child, &id) && semctl(id, 0, GETVAL) == 1;
    report("sysv-sem-fork", ok, "the child's semop");
    ok = ok && run(sysv_sem_undo_child, &id) && semctl(id, 0, GETVAL) == 1;
    report("sysv-sem-undo", ok, "SEM_UNDO of a process that ended");
    if (id >= 0) semctl(id, 0, IPC_RMID);

    id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    struct {
        long type;
        char text[4];
    } message = {0, ""};
    ok = id >= 0 && run(sysv_msg_child, &id) && msgrcv(id, &message, 4, 0, IPC_NOWAIT) == 4 &&
         !strcmp(message.text, "msg");
    report("sysv-msg-fork", ok, "the child's message");
    if (id >= 0) msgctl(id, IPC_RMID, NULL);

    // POSIX message queues: mq_open is open("/dev/mqueue"-like) through the system call.
    struct {
        long flags, maxmsg, msgsize, curmsgs, pad[4];
    } attributes = {0, 4, 16, 0, {0}};
    long queue = syscall(SYS_mq_open, "scope-mq", O_RDWR | O_CREAT, 0600, &attributes);
    report("mqueue", queue >= 0, "mq_open");
    if (queue >= 0) {
        close((int)queue);
        syscall(SYS_mq_unlink, "scope-mq");
    }
}

// ---- Processes ----------------------------------------------------------------------------------

static int orphan_parent(void *argument) {
    volatile pid_t *seen = argument;
    pid_t grandchild = fork();
    if (grandchild == 0) {
        for (int i = 0; i < 2000 && getppid() != seen[0]; ++i) sleep_ms(1);
        seen[1] = getppid();
        _exit(0);
    }
    return 1; // ends at once: the grandchild is an orphan
}

static void *sleeping_thread(void *unused) {
    (void)unused;
    sleep_ms(30000);
    return NULL;
}

static void check_processes(void) {
    // prlimit of another process (a child: same credentials).
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(3000);
        _exit(0);
    }
    struct rlimit limit;
    report("prlimit-other", prlimit(pid, RLIMIT_NOFILE, NULL, &limit) == 0, "prlimit of a child");
    // setpriority of another process, read back.
    errno = 0;
    int ok = setpriority(PRIO_PROCESS, pid, 5) == 0 && getpriority(PRIO_PROCESS, pid) == 5;
    report("priority-other", ok, "setpriority of a child, read back");
    kill(pid, SIGKILL);
    // One that ended has a nice value until it is reaped, and no I/O priority though setting one succeeds.
    siginfo_t ended;
    ok = waitid(P_PID, (id_t)pid, &ended, WEXITED | WNOWAIT) == 0 && setpriority(PRIO_PROCESS, pid, 7) == 0 &&
         getpriority(PRIO_PROCESS, pid) == 7 && syscall(SYS_ioprio_set, 1, pid, 2 << 13 | 3) == 0 &&
         syscall(SYS_ioprio_get, 1, pid) == 0;
    report("priority-zombie", ok, "setpriority and ioprio_set of a zombie, read back");
    reap(pid);
    report("priority-reaped", setpriority(PRIO_PROCESS, pid, 7) == -1 && errno == ESRCH, "setpriority of a reaped child");
    // A first thread that ended is still its group's while another thread runs.
    pid = fork();
    if (pid == 0) {
        pthread_t other;
        if (pthread_create(&other, NULL, sleeping_thread, NULL)) _exit(1);
        syscall(SYS_exit, 0);
    }
    char state = 0;
    for (int i = 0; i < 500 && state != 'Z'; ++i) {
        char path[64], line[256] = {0};
        snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
        FILE *file = fopen(path, "r");
        if (file && fgets(line, sizeof(line), file) && strrchr(line, ')')) state = strrchr(line, ')')[2];
        if (file) fclose(file);
        if (state != 'Z') sleep_ms(10);
    }
    report("priority-ended-leader",
           state == 'Z' && setpriority(PRIO_PROCESS, pid, 7) == 0 && getpriority(PRIO_PROCESS, pid) == 7,
           "setpriority of a first thread that ended before its group");
    kill(pid, SIGKILL);
    reap(pid);

    // A lower RLIMIT_NOFILE is the fork child's too.
    struct rlimit old, lower;
    getrlimit(RLIMIT_NOFILE, &old);
    lower = old;
    lower.rlim_cur = old.rlim_cur > 200 ? 200 : old.rlim_cur - 1;
    ok = setrlimit(RLIMIT_NOFILE, &lower) == 0;
    pid = fork();
    if (pid == 0) {
        struct rlimit seen;
        _exit(getrlimit(RLIMIT_NOFILE, &seen) == 0 && seen.rlim_cur == lower.rlim_cur ? 0 : 1);
    }
    report("rlimit-fork", ok && reap(pid) == 0, "the child's RLIMIT_NOFILE");
    setrlimit(RLIMIT_NOFILE, &old);

    // An interval timer is not inherited by fork.
    struct itimerval timer = {.it_value = {30, 0}};
    signal(SIGALRM, SIG_IGN);
    ok = setitimer(ITIMER_REAL, &timer, NULL) == 0;
    pid = fork();
    if (pid == 0) {
        struct itimerval seen;
        _exit(getitimer(ITIMER_REAL, &seen) == 0 && seen.it_value.tv_sec == 0 && seen.it_value.tv_usec == 0 ? 0 : 1);
    }
    report("itimer-fork", ok && reap(pid) == 0, "a fork child has its parent's ITIMER_REAL");
    timer = (struct itimerval){0};
    setitimer(ITIMER_REAL, &timer, NULL);
    signal(SIGALRM, SIG_DFL);

    // An orphan is reparented to the subreaper.
    volatile pid_t *seen = shared_page();
    ok = seen != MAP_FAILED && prctl(PR_SET_CHILD_SUBREAPER, 1) == 0;
    if (ok) {
        seen[0] = getpid();
        seen[1] = 0;
        ok = run(orphan_parent, (void *)seen);
        for (int i = 0; ok && i < 3000 && !seen[1]; ++i) sleep_ms(1);
        ok = ok && seen[1] == getpid();
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        sleep_ms(50);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }
    report("subreaper-orphan", ok, "the orphan's getppid is not the subreaper");
    prctl(PR_SET_CHILD_SUBREAPER, 0);

    // pidfd_open of a child, and a signal through it.
    pid = fork();
    if (pid == 0) {
        sleep_ms(3000);
        _exit(0);
    }
    long pidfd = syscall(SYS_pidfd_open, pid, 0);
    ok = pidfd >= 0 && syscall(SYS_pidfd_send_signal, (int)pidfd, SIGKILL, NULL, 0) == 0 && reap(pid) == -1;
    report("pidfd", ok, "pidfd_open and pidfd_send_signal");
    if (!ok) {
        kill(pid, SIGKILL);
        reap(pid);
    }
    if (pidfd >= 0) close((int)pidfd);

    // /proc/<pid>/fd of another process.
    int ends[2];
    pid = pipe(ends) == 0 ? fork() : -1;
    if (pid == 0) {
        sleep_ms(3000);
        _exit(0);
    }
    char path[64], target[64] = "";
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", (int)pid, ends[0]);
    ssize_t length = pid > 0 ? readlink(path, target, sizeof(target) - 1) : -1;
    report("proc-other-fd", length > 5 && !strncmp(target, "pipe:", 5), "readlink of another process's fd");
    if (pid > 0) {
        kill(pid, SIGKILL);
        reap(pid);
    }
    close(ends[0]);
    close(ends[1]);
}

// ---- Names other processes changed -------------------------------------------------------------

static int rename_file(void *argument) {
    char *paths = argument;
    return rename(paths, paths + PATH_MAX) == 0;
}

static volatile mode_t *mode_seen; // what the child that changed the mode stats afterwards

static int change_mode(void *argument) {
    struct stat status;
    if (chmod(argument, 0640) || stat(argument, &status)) return 0;
    *mode_seen = status.st_mode;
    return 1;
}

// What this process looked up, another renames: the next lookup here sees the new names.
static void check_names(const char *kind, const char *dir) {
    static char paths[2 * PATH_MAX];
    char name[64];
    snprintf(paths, PATH_MAX, "%s/scope-name-a", dir);
    snprintf(paths + PATH_MAX, PATH_MAX, "%s/scope-name-b", dir);
    unlink(paths);
    unlink(paths + PATH_MAX);
    int fd = open(paths, O_WRONLY | O_CREAT, 0600);
    struct stat status;
    int ok = fd >= 0 && stat(paths, &status) == 0 && stat(paths + PATH_MAX, &status) == -1 && run(rename_file, paths) &&
             stat(paths, &status) == -1 && errno == ENOENT && stat(paths + PATH_MAX, &status) == 0;
    snprintf(name, sizeof(name), "dcache-rename-other-%s", kind);
    report(name, ok, "a stale name after another process's rename");
    // The owner and mode cache: after another process's chmod, stat shows here what it shows there
    // (a host directory that keeps no modes, as wine's, shows the same mode before and after).
    snprintf(name, sizeof(name), "chmod-other-%s", kind);
    if (!mode_seen) mode_seen = shared_page();
    ok = fd >= 0 && mode_seen != MAP_FAILED && stat(paths + PATH_MAX, &status) == 0 &&
         run(change_mode, paths + PATH_MAX) && stat(paths + PATH_MAX, &status) == 0 && status.st_mode == *mode_seen;
    report(name, ok, "a stale mode after another process's chmod");
    if (fd >= 0) close(fd);
    unlink(paths + PATH_MAX);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--inet-rights")) {
        check_tcp_rights();
        check_udp_rights();
        check_discarded_tcp_right(1);
        check_discarded_tcp_right(0);
        dprintf(1, "DONE\n");
        return failures != 0;
    }
    if (argc == 7 && !strcmp(argv[1], "socket-exchange")) {
        return !(fcntl(atoi(argv[4]), F_GETFD) == -1 && errno == EBADF &&
                 exchange_on_socket(atoi(argv[2]), atoi(argv[3]), (unsigned)atoi(argv[5]), (unsigned)atoi(argv[6])));
    }
    if (argc == 5 && !strcmp(argv[1], "tcp-accept")) {
        int fd = atoi(argv[2]);
        struct sockaddr_in address;
        socklen_t length = sizeof(address);
        return !(fcntl(atoi(argv[3]), F_GETFD) == -1 && errno == EBADF &&
                 getsockname(fd, (struct sockaddr *)&address, &length) == 0 &&
                 ntohs(address.sin_port) == atoi(argv[4]) && accept_one(&fd));
    }
    if (argc == 3 && !strcmp(argv[1], "ofd-reader")) {
        int fd = atoi(argv[2]);
        return read_three(&fd) ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "ofd-set-flags")) {
        int fd = atoi(argv[2]);
        return set_append(&fd) ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "eventfd-writer")) {
        int fd = atoi(argv[2]);
        return bump(&fd) ? 0 : 1;
    }
    if (argc == 3 && !strcmp(argv[1], "waiter")) return run_waiter(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "sem-waiter")) return run_sem_waiter(argv[2]);
    const char *host = getenv("SCOPE_HOST_DIR");
    snprintf(host_dir, sizeof(host_dir), "%s/scope.%d", host && *host ? host : "/tmp", (int)getpid());
    snprintf(tmpfs_dir, sizeof(tmpfs_dir), "/dev/shm/scope.%d", (int)getpid());
    // A run killed before it cleaned up leaves its directory: pids repeat between runs.
    if ((mkdir(host_dir, 0700) && errno != EEXIST) || (mkdir(tmpfs_dir, 0700) && errno != EEXIST)) {
        dprintf(1, "FAIL directories: cannot make %s and %s (errno %d)\nDONE\n", host_dir, tmpfs_dir, errno);
        return 1;
    }
    void (*focused)(void) = NULL;
    if (argc == 2 && !strcmp(argv[1], "--memfd")) focused = check_memory;
    if (argc == 2 && !strcmp(argv[1], "--event-rights")) focused = check_queued_events;
    if (argc == 2 && !strcmp(argv[1], "--epoll-rights")) focused = check_epoll_rights;
    if (argc == 2 && !strcmp(argv[1], "--tmpfs-rights")) focused = check_tmpfs_rights;
    if (argc == 2 && !strcmp(argv[1], "--fifo-rights")) focused = check_fifo_rights;
    if (argc == 2 && !strcmp(argv[1], "--status-rights")) focused = check_status_rights;
    if (argc == 2 && !strcmp(argv[1], "--generated-rights")) focused = check_generated;
    if (argc == 2 && !strcmp(argv[1], "--netlink")) focused = check_netlink;
    if (focused) {
        focused();
        rmdir(host_dir);
        rmdir(tmpfs_dir);
        dprintf(1, "DONE\n");
        return failures != 0;
    }
    check_futexes();
    check_descriptions();
    check_fifo("tmpfs", tmpfs_dir);
    check_fifo("host", host_dir);
    check_events();
    check_queued_events();
    check_status_rights();
    check_generated();
    check_netlink();
    check_epoll_rights();
    check_inotify();
    check_sockets();
    check_locks("host", host_dir);
    check_locks("tmpfs", tmpfs_dir);
    check_memory();
    check_sysv();
    check_processes();
    check_names("host", host_dir);
    check_names("tmpfs", tmpfs_dir);
    rmdir(host_dir);
    rmdir(tmpfs_dir);
    dprintf(1, "DONE\n");
    return failures != 0;
}
