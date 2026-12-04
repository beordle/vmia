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

static int set_append(void *argument) {
    int fd = *(int *)argument;
    return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_APPEND | O_NONBLOCK) == 0;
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
static int send_fd(int channel, int fd) {
    char byte = 'f';
    struct iovec vector = {&byte, 1};
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(sizeof(int))];
    } control;
    memset(&control, 0, sizeof(control));
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = &control,
                             .msg_controllen = sizeof(control)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &fd, sizeof(int));
    return sendmsg(channel, &message, 0) == 1 ? 0 : -errno;
}

static int receive_fd(int channel) {
    char byte;
    struct iovec vector = {&byte, 1};
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = &control,
                             .msg_controllen = sizeof(control)};
    struct pollfd ready = {channel, POLLIN, 0};
    if (poll(&ready, 1, 3000) != 1 || recvmsg(channel, &message, 0) != 1) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_type != SCM_RIGHTS) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(header), sizeof(int));
    return fd;
}

static int receiver_reads(void *argument) {
    int fd = receive_fd(*(int *)argument);
    char bytes[3];
    return fd >= 0 && read(fd, bytes, 3) == 3 && bytes[0] == 'a';
}

// A child that exists before the file is opened receives it over a socket and reads from it.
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

static void check_descriptions(void) {
    char path[PATH_MAX];
    int fd = make_file(host_dir, "scope-ofd", "abcdefgh", path);
    check_description("host", fd);
    if (fd >= 0) fcntl(fd, F_SETFL, 0);
    check_passed("host", fd);
    if (fd >= 0) close(fd);
    unlink(path);
    fd = make_file(tmpfs_dir, "scope-ofd", "abcdefgh", path);
    check_description("tmpfs", fd);
    if (fd >= 0) fcntl(fd, F_SETFL, 0);
    check_passed("tmpfs", fd);
    if (fd >= 0) close(fd);
    unlink(path);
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

static void check_events(void) {
    // eventfd: the child's write is the parent's counter.
    int counter = eventfd(0, EFD_NONBLOCK);
    uint64_t value = 0;
    struct pollfd ready = {counter, POLLIN, 0};
    int ok = counter >= 0 && run(bump, &counter) && poll(&ready, 1, 2000) == 1 && read(counter, &value, 8) == 8 &&
             value == 1;
    report("eventfd-fork", ok, "the child's write did not reach the parent's eventfd");
    if (counter >= 0) close(counter);

    // timerfd: the child arms the parent's timer.
    int timer = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec current = {0};
    ok = timer >= 0 && run(arm_timer, &timer) && timerfd_gettime(timer, &current) == 0 && current.it_value.tv_sec > 0;
    report("timerfd-fork", ok, "the child's timerfd_settime did not arm the parent's timer");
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
    int fd = receive_fd(*(int *)argument);
    return fd >= 0 && accept_one(&fd);
}

// A listening TCP socket made before fork: the child accepts (a pre-forking server), and the same
// passed in SCM_RIGHTS.
static void check_sockets(void) {
    for (int passed = 0; passed < 2; ++passed) {
        const char *name = passed ? "tcp-listener-scm" : "tcp-listener-fork";
        int listener = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t length = sizeof(address);
        int ok = listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 &&
                 listen(listener, 4) == 0 && getsockname(listener, (struct sockaddr *)&address, &length) == 0;
        int pair[2] = {-1, -1};
        pid_t pid = -1;
        int sent = 0;
        if (ok && passed) {
            ok = socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0;
            if (ok) pid = start(receive_and_accept, &pair[1]);
            if (ok) sent = send_fd(pair[0], listener);
        } else if (ok) {
            pid = start(accept_one, &listener);
        }
        int client = ok ? socket(AF_INET, SOCK_STREAM, 0) : -1;
        char byte = 0;
        struct pollfd ready = {client, POLLIN, 0};
        ok = ok && !sent && client >= 0 && connect(client, (struct sockaddr *)&address, sizeof(address)) == 0 &&
             poll(&ready, 1, 3000) == 1 && read(client, &byte, 1) == 1 && byte == 'y';
        if (pid > 0) ok = reap(pid) == 0 && ok;
        char detail[96];
        snprintf(detail, sizeof(detail), "sendmsg %d; the child did not accept on the inherited socket", sent);
        report(name, ok, detail);
        if (client >= 0) close(client);
        if (listener >= 0) close(listener);
        if (pair[0] >= 0) close(pair[0]), close(pair[1]);
    }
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
    if (fd >= 0) close(fd);
    unlink(path);
}

// ---- Shared memory objects ----------------------------------------------------------------------

static int write_mapping(void *argument) {
    memcpy(argument, "child", 5);
    return 1;
}

static int write_through_fd(void *argument) { return pwrite(*(int *)argument, "fdwrite", 7, 0) == 7; }

static void check_memory(void) {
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
    check_futexes();
    check_descriptions();
    check_fifo("tmpfs", tmpfs_dir);
    check_fifo("host", host_dir);
    check_events();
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
