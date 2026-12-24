// System calls that wait and are woken (runtime/refactor/34-wasm.md, section 7: park and redo):
// blocking reads and writes of pipes (a reader woken by a writer thread, a signal with and without
// SA_RESTART, one the thread blocks that costs the wait no CPU time, a large write that a reader
// drains slowly, the same write cut short by a signal),
// an eventfd, a timerfd, readv; poll, select and ppoll (woken, timed out, a timeout that wake-ups
// do not stretch, the temporary signal mask); epoll_wait and epoll_pwait the same; and the blocking open of a FIFO. Prints the same
// lines natively and under the worker. Also flock and fcntl F_SETLKW that wait for another holder,
// woken and cut short by signals, waitpid for a child that takes its time, nanosleep and
// clock_nanosleep, sigsuspend, pause and sigtimedwait, and the System V waits: msgrcv, msgsnd on a
// full queue, semop and semtimedop (woken from a thread and from another process, cut by a signal
// whatever SA_RESTART says, counted by GETNCNT while they wait, timed out, ended by IPC_RMID);
// and AF_UNIX sockets: recv, recvfrom and recvmsg woken, cut by a signal with and without
// SA_RESTART, timed out by SO_RCVTIMEO, MSG_WAITALL gathered from two sends, accept woken by a
// connect, and a blocking stream send larger than the socket holds, through write and sendmsg,
// carrying SCM_RIGHTS, drained slowly, or cut short by a signal; sendmmsg and recvmmsg that wait
// in a later message of their batch (drained slowly, with descriptors, cut by a signal; a timeout
// counted from the call's start), and a read and readv that have part and wait for SO_RCVLOWAT
// (with and without a signal); and an open and a truncate that break another process's lease,
// waiting until it lets go, or cut by a signal with and without SA_RESTART.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static void open_pipe(int p[2]) {
    if (pipe(p)) {
        perror("pipe");
        exit(1);
    }
}

static void pause_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static void handler(int sig) { (void)sig; }

static void catch_alarm(int restart) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sa.sa_flags = restart ? SA_RESTART : 0;
    sigaction(SIGALRM, &sa, NULL);
}

// A thread that, after `delay` ms, writes `length` bytes to `fd`, or sends SIGALRM to `target`.
typedef struct {
    int fd;
    long delay;
    size_t length;
    pthread_t target;
    int signal_first;
    int signal; // SIGALRM when 0
} Later;

static void *later(void *arg) {
    Later *l = arg;
    pause_ms(l->delay);
    if (l->signal_first) {
        pthread_kill(l->target, l->signal ? l->signal : SIGALRM);
        pause_ms(l->delay);
    }
    if (l->length) {
        char buffer[64];
        memset(buffer, 'x', sizeof(buffer));
        if (write(l->fd, buffer, l->length) != (ssize_t)l->length) perror("later write");
    }
    return NULL;
}

static pthread_t start(Later *l) {
    pthread_t thread;
    pthread_create(&thread, NULL, later, l);
    return thread;
}

static long elapsed_ms(const struct timespec *since) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

// Sleeps: nanosleep and clock_nanosleep end when they should, a signal ends them with EINTR whether
// or not its handler has SA_RESTART (with what is left in rem for a relative one, nothing for an
// absolute one), signals the thread blocks do not stretch them, and the clocks Linux does not sleep
// on are refused.
typedef struct {
    pthread_t target;
    _Atomic int stop;
} Kicker;

static void *kick(void *arg) {
    Kicker *k = arg;
    while (!k->stop) {
        pthread_kill(k->target, SIGUSR2);
        pause_ms(20);
    }
    return NULL;
}

static void sleeps(void) {
    struct timespec began, request = {0, 50000000}, left = {-1, -1};
    clock_gettime(CLOCK_MONOTONIC, &began);
    int result = nanosleep(&request, &left);
    long took = elapsed_ms(&began);
    printf("nanosleep 50 ms: %d, at least 50 ms %d\n", result, took >= 50);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
        pthread_t thread = start(&l);
        request = (struct timespec){2, 0};
        result = nanosleep(&request, &left);
        int error = result ? errno : 0;
        pthread_join(thread, NULL);
        printf("nanosleep cut, %s: %d %s, left between 1 and 2 s %d\n", restart ? "SA_RESTART" : "no restart",
               result, error ? strerror(error) : "", left.tv_sec == 1);
    }

    catch_alarm(1);
    Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
    pthread_t thread = start(&l);
    request = (struct timespec){2, 0};
    result = clock_nanosleep(CLOCK_MONOTONIC, 0, &request, &left);
    pthread_join(thread, NULL);
    printf("clock_nanosleep monotonic cut: %s, left between 1 and 2 s %d\n", strerror(result), left.tv_sec == 1);

    clock_gettime(CLOCK_REALTIME, &request);
    request.tv_sec += 2;
    left = (struct timespec){7, 7};
    thread = start(&l);
    result = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &request, &left);
    pthread_join(thread, NULL);
    printf("clock_nanosleep realtime absolute cut: %s, rem untouched %d\n", strerror(result),
           left.tv_sec == 7 && left.tv_nsec == 7);

    clock_gettime(CLOCK_MONOTONIC, &began);
    request = began;
    request.tv_nsec += 50000000;
    if (request.tv_nsec >= 1000000000) request.tv_sec += 1, request.tv_nsec -= 1000000000;
    result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &request, NULL);
    took = elapsed_ms(&began);
    printf("clock_nanosleep monotonic absolute: %s, at least 50 ms %d\n", strerror(result), took >= 50);

    clock_gettime(CLOCK_MONOTONIC, &began);
    request = (struct timespec){0, 50000000};
    result = clock_nanosleep(CLOCK_BOOTTIME, 0, &request, NULL);
    took = elapsed_ms(&began);
    printf("clock_nanosleep boottime: %s, at least 50 ms %d\n", strerror(result), took >= 50);

    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);
    Kicker k = {.target = pthread_self()};
    pthread_create(&thread, NULL, kick, &k);
    clock_gettime(CLOCK_MONOTONIC, &began);
    request = (struct timespec){0, 200000000};
    result = nanosleep(&request, NULL);
    took = elapsed_ms(&began);
    k.stop = 1;
    pthread_join(thread, NULL);
    int taken;
    sigwait(&blocked, &taken);
    pthread_sigmask(SIG_UNBLOCK, &blocked, NULL);
    printf("nanosleep with blocked signals: %d, 200 to 350 ms %d\n", result, took >= 200 && took < 350);

    request = (struct timespec){0, 1000};
    printf("clock_nanosleep thread cputime: %s\n", strerror(clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0, &request, NULL)));
    printf("clock_nanosleep monotonic raw: %s\n", strerror(clock_nanosleep(CLOCK_MONOTONIC_RAW, 0, &request, NULL)));
    printf("clock_nanosleep bad clock: %s\n", strerror(clock_nanosleep(99, 0, &request, NULL)));
    request = (struct timespec){0, 1000000000};
    printf("nanosleep bad time: %d %s\n", nanosleep(&request, NULL), strerror(errno));
}

// Waits for signals: sigsuspend and pause end with EINTR once a handler ran, sigsuspend's mask in
// force until then and the thread's own after; sigtimedwait takes a blocked signal sent later,
// times out when it should even while other blocked signals keep coming, and a signal it does not
// wait for that the thread takes ends it with EINTR.
static _Atomic int caught_usr1;
static void count_usr1(int sig) {
    (void)sig;
    ++caught_usr1;
}

static void signal_waits(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = count_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t usr1, none, after;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigemptyset(&none);
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);

    caught_usr1 = 0;
    Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1, .signal = SIGUSR1};
    pthread_t thread = start(&l);
    int result = sigsuspend(&none);
    int error = errno;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_BLOCK, NULL, &after);
    printf("sigsuspend: %d %s, caught %d, blocked after %d\n", result, strerror(error), (int)caught_usr1,
           sigismember(&after, SIGUSR1));

    catch_alarm(1);
    Later a = {.delay = 50, .target = pthread_self(), .signal_first = 1};
    thread = start(&a);
    result = pause();
    error = errno;
    pthread_join(thread, NULL);
    printf("pause: %d %s\n", result, strerror(error));

    caught_usr1 = 0;
    thread = start(&l);
    struct timespec limit = {2, 0};
    siginfo_t info;
    result = sigtimedwait(&usr1, &info, &limit);
    pthread_join(thread, NULL);
    printf("sigtimedwait taken: %d, code tkill %d, caught %d\n", result, info.si_code == SI_TKILL, (int)caught_usr1);

    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    limit = (struct timespec){0, 50000000};
    result = sigtimedwait(&usr1, &info, &limit);
    error = errno;
    printf("sigtimedwait timed out: %d %s, at least 50 ms %d\n", result, strerror(error), elapsed_ms(&began) >= 50);

    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, NULL);
    Kicker k = {.target = pthread_self()};
    pthread_create(&thread, NULL, kick, &k);
    clock_gettime(CLOCK_MONOTONIC, &began);
    limit = (struct timespec){0, 200000000};
    result = sigtimedwait(&usr1, &info, &limit);
    error = errno;
    long took = elapsed_ms(&began);
    k.stop = 1;
    pthread_join(thread, NULL);
    int taken;
    sigwait(&usr2, &taken);
    pthread_sigmask(SIG_UNBLOCK, &usr2, NULL);
    printf("sigtimedwait with other blocked signals: %d %s, 200 to 350 ms %d\n", result, strerror(error),
           took >= 200 && took < 350);

    // musl's sigtimedwait calls again after EINTR: the call itself.
    thread = start(&a);
    limit = (struct timespec){2, 0};
    result = (int)syscall(SYS_rt_sigtimedwait, &usr1, &info, &limit, (size_t)8);
    error = errno;
    pthread_join(thread, NULL);
    printf("sigtimedwait cut: %d %s\n", result, strerror(error));
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
}

static void woken_read(void) {
    int p[2];
    open_pipe(p);
    Later l = {.fd = p[1], .delay = 50, .length = 5};
    pthread_t thread = start(&l);
    char buffer[16];
    ssize_t got = read(p[0], buffer, sizeof(buffer));
    pthread_join(thread, NULL);
    printf("woken read: %zd\n", got);
    close(p[0]);
    close(p[1]);
}

// A signal the waiting thread blocks, which it is still the one to be told of: a child's SIGCHLD
// with the default action (kernel_signal_post_child gives it to a thread that blocks it) comes while
// the only thread that could take it waits in a read. Linux takes the thread's TIF_SIGPENDING off
// again (recalc_sigpending) and the read sleeps on: the wait costs no CPU time, however long it is.
static long thread_cpu_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void blocked_signal_read(void) {
    sigset_t chld, old;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chld, &old);
    int p[2];
    open_pipe(p);
    pid_t child = fork();
    if (child == 0) {
        pause_ms(50);
        _exit(0);
    }
    Later l = {.fd = p[1], .delay = 600, .length = 5};
    pthread_t thread = start(&l);
    long cpu = thread_cpu_ms();
    char buffer[16];
    ssize_t got = read(p[0], buffer, sizeof(buffer));
    cpu = thread_cpu_ms() - cpu;
    pthread_join(thread, NULL);
    int status = 0;
    waitpid(child, &status, 0);
    printf("read past a blocked SIGCHLD: %zd, %s\n", got, cpu < 150 ? "asleep" : "busy");
    if (cpu >= 150) fprintf(stderr, "blocked SIGCHLD read used %ld ms of CPU\n", cpu);
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(p[0]);
    close(p[1]);
}

static void signalled_read(int restart) {
    int p[2];
    open_pipe(p);
    catch_alarm(restart);
    Later l = {.fd = p[1], .delay = 50, .length = 3, .target = pthread_self(), .signal_first = 1};
    pthread_t thread = start(&l);
    char buffer[16];
    ssize_t got = read(p[0], buffer, sizeof(buffer));
    int error = got < 0 ? errno : 0;
    pthread_join(thread, NULL);
    printf("signalled read, %s: %zd %s\n", restart ? "SA_RESTART" : "no restart", got,
           error ? strerror(error) : "");
    close(p[0]);
    close(p[1]);
}

// A reader that takes `chunk` bytes every few milliseconds until it has `stop` bytes, then stops.
typedef struct {
    int fd;
    size_t chunk, stop, total;
    uint32_t sum;
} Drain;

static void *drain(void *arg) {
    Drain *d = arg;
    static char buffer[65536];
    while (d->total < d->stop) {
        size_t want = d->stop - d->total < d->chunk ? d->stop - d->total : d->chunk;
        ssize_t got = read(d->fd, buffer, want);
        if (got <= 0) break;
        for (ssize_t i = 0; i < got; ++i) d->sum = d->sum * 31 + (unsigned char)buffer[i];
        d->total += (size_t)got;
        pause_ms(1);
    }
    return NULL;
}

static unsigned char *pattern(size_t length) {
    unsigned char *bytes = malloc(length);
    for (size_t i = 0; i < length; ++i) bytes[i] = (unsigned char)(i * 7 + i / 251);
    return bytes;
}

static uint32_t sum_of(const unsigned char *bytes, size_t length) {
    uint32_t sum = 0;
    for (size_t i = 0; i < length; ++i) sum = sum * 31 + bytes[i];
    return sum;
}

static void large_write(void) {
    enum { LENGTH = 1 << 20 };
    int p[2];
    open_pipe(p);
    unsigned char *bytes = pattern(LENGTH);
    Drain d = {.fd = p[0], .chunk = 20000, .stop = LENGTH};
    pthread_t thread;
    pthread_create(&thread, NULL, drain, &d);
    ssize_t wrote = write(p[1], bytes, LENGTH);
    pthread_join(thread, NULL);
    printf("large write: %zd, read %zu, same bytes %d\n", wrote, d.total, d.sum == sum_of(bytes, LENGTH));
    free(bytes);
    close(p[0]);
    close(p[1]);
}

// The reader takes some, stops; a signal then ends the write, which returns what it wrote: what the
// reader took and what is left in the pipe.
static void cut_write(void) {
    enum { LENGTH = 1 << 20 };
    int p[2];
    open_pipe(p);
    catch_alarm(0);
    unsigned char *bytes = pattern(LENGTH);
    Drain d = {.fd = p[0], .chunk = 10000, .stop = 100000};
    pthread_t thread;
    pthread_create(&thread, NULL, drain, &d);
    Later l = {.delay = 300, .target = pthread_self(), .signal_first = 1};
    pthread_t signaller = start(&l);
    ssize_t wrote = write(p[1], bytes, LENGTH);
    pthread_join(thread, NULL);
    pthread_join(signaller, NULL);
    // What is left in the pipe.
    size_t left = 0;
    static char buffer[65536];
    for (;;) {
        ssize_t got = read(p[0], buffer, sizeof(buffer));
        if (got <= 0) break;
        left += (size_t)got;
        if (left + d.total >= (size_t)wrote) break;
    }
    printf("cut write: partial %d, all accounted %d\n", wrote > 100000 && wrote < LENGTH,
           d.total + left == (size_t)wrote);
    free(bytes);
    close(p[0]);
    close(p[1]);
}

static void vectors(void) {
    int p[2];
    open_pipe(p);
    Later l = {.fd = p[1], .delay = 50, .length = 10};
    pthread_t thread = start(&l);
    char a[4], b[16];
    struct iovec v[2] = {{a, sizeof(a)}, {b, sizeof(b)}};
    ssize_t got = readv(p[0], v, 2);
    pthread_join(thread, NULL);
    printf("readv: %zd\n", got);
    close(p[0]);
    close(p[1]);
}

static void event(void) {
    int fd = eventfd(0, 0);
    Later l = {.fd = fd, .delay = 50, .length = 8};
    // An eventfd takes 8 bytes as one counter: 0x7878787878787878.
    pthread_t thread = start(&l);
    uint64_t value = 0;
    ssize_t got = read(fd, &value, sizeof(value));
    pthread_join(thread, NULL);
    printf("eventfd: %zd %llx\n", got, (unsigned long long)value);
    close(fd);
}

static void timer(void) {
    int fd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec spec = {.it_value = {0, 50 * 1000000L}};
    timerfd_settime(fd, 0, &spec, NULL);
    uint64_t expiries = 0;
    ssize_t got = read(fd, &expiries, sizeof(expiries));
    printf("timerfd: %zd %llu\n", got, (unsigned long long)expiries);
    close(fd);
}

static long since_ms(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

static void polled(void) {
    int p[2];
    open_pipe(p);
    Later l = {.fd = p[1], .delay = 50, .length = 2};
    pthread_t thread = start(&l);
    struct pollfd fd = {.fd = p[0], .events = POLLIN};
    int got = poll(&fd, 1, -1);
    pthread_join(thread, NULL);
    printf("poll woken: %d %s\n", got, fd.revents & POLLIN ? "POLLIN" : "-");
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    char drain[8];
    if (read(p[0], drain, sizeof(drain)) != 2) perror("drain");
    got = poll(&fd, 1, 100);
    long waited = since_ms(&t0);
    printf("poll timed out: %d, waited enough %d\n", got, waited >= 100);
    close(p[0]);
    close(p[1]);
}

// A reader that takes a byte now and then from a full pipe wakes a writer's poll each time,
// without making the pipe writable: the poll still ends at its timeout, not later.
static void *nibble(void *arg) {
    int fd = *(int *)arg;
    char byte;
    for (int i = 0; i < 8; ++i) {
        pause_ms(30);
        if (read(fd, &byte, 1) != 1) break;
    }
    return NULL;
}

static void poll_woken_early(void) {
    int p[2];
    open_pipe(p);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    static char fill[65536];
    while (write(p[1], fill, sizeof(fill)) > 0) {}
    pthread_t thread;
    pthread_create(&thread, NULL, nibble, &p[0]);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    struct pollfd fd = {.fd = p[1], .events = POLLOUT};
    int got = poll(&fd, 1, 300);
    long waited = since_ms(&t0);
    pthread_join(thread, NULL);
    printf("poll woken early: %d, ended in time %d\n", got, waited >= 300 && waited < 600);
    close(p[0]);
    close(p[1]);
}

static void selected(void) {
    int p[2];
    open_pipe(p);
    Later l = {.fd = p[1], .delay = 50, .length = 1};
    pthread_t thread = start(&l);
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(p[0], &readable);
    int got = select(p[0] + 1, &readable, NULL, NULL, NULL);
    pthread_join(thread, NULL);
    printf("select woken: %d %d\n", got, FD_ISSET(p[0], &readable));
    char byte;
    if (read(p[0], &byte, 1) != 1) perror("drain");
    FD_SET(p[0], &readable);
    struct timeval tv = {0, 80000};
    got = select(p[0] + 1, &readable, NULL, NULL, &tv);
    printf("select timed out: %d, time left %ld.%06ld\n", got, (long)tv.tv_sec, (long)tv.tv_usec);
    close(p[0]);
    close(p[1]);
}

static volatile sig_atomic_t caught;
static void catch_usr1(int sig) {
    (void)sig;
    caught = 1;
}

// ppoll lets SIGUSR1 in for the wait only.
static void ppolled(void) {
    int p[2];
    open_pipe(p);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = catch_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t blocked, during, after;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);
    sigemptyset(&during);
    Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1, .signal = SIGUSR1};
    pthread_t thread = start(&l);
    struct pollfd fd = {.fd = p[0], .events = POLLIN};
    int got = ppoll(&fd, 1, NULL, &during);
    int error = got < 0 ? errno : 0;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_BLOCK, NULL, &after);
    printf("ppoll: %d %s, caught %d, blocked after %d\n", got, error ? strerror(error) : "", (int)caught,
           sigismember(&after, SIGUSR1));
    pthread_sigmask(SIG_UNBLOCK, &blocked, NULL);
    close(p[0]);
    close(p[1]);
}

// A FIFO's blocking open waits for the other end; one that opens and closes at once still ends it.
// In /dev/shm the FIFO is the instance's (the guest's tmpfs); in /tmp under --root / it is a host
// directory's, opened by its whole path (core/fd/sys_file.c, resolve_again). The FIFO is in a
// directory of its own: every instance's first process is pid 1, so a name made from the pid would
// be the same FIFO in /tmp for every run of the test at once on the host.
static char fifo_path[96];

static void *open_writer(void *arg) {
    (void)arg;
    pause_ms(50);
    int fd = open(fifo_path, O_WRONLY);
    if (fd >= 0) close(fd);
    return NULL;
}

// Sends SIGALRM to `target` every 100 us until `stop`.
typedef struct {
    pthread_t target;
    _Atomic int stop;
} Storm;

static void *storm_signals(void *arg) {
    Storm *storm = arg;
    while (!storm->stop) {
        pthread_kill(storm->target, SIGALRM);
        struct timespec t = {0, 100000};
        nanosleep(&t, NULL);
    }
    return NULL;
}

static void fifo(const char *directory) {
    char own[64];
    snprintf(own, sizeof(own), "%s/park-fifo-XXXXXX", directory);
    if (!mkdtemp(own)) {
        perror("mkdtemp");
        return;
    }
    snprintf(fifo_path, sizeof(fifo_path), "%s/fifo", own);
    if (mkfifo(fifo_path, 0600)) {
        perror("mkfifo");
        rmdir(own);
        return;
    }
    pthread_t thread;
    pthread_create(&thread, NULL, open_writer, NULL);
    int fd = open(fifo_path, O_RDONLY);
    pthread_join(thread, NULL);
    char byte;
    ssize_t got = fd >= 0 ? read(fd, &byte, 1) : -1;
    printf("fifo %s open: %d, then read %zd\n", directory, fd >= 0, got);
    if (fd >= 0) close(fd);
    catch_alarm(0);
    Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
    thread = start(&l);
    fd = open(fifo_path, O_WRONLY);
    int error = fd < 0 ? errno : 0;
    pthread_join(thread, NULL);
    printf("fifo %s open cut: %d %s\n", directory, fd, error ? strerror(error) : "");
    if (fd >= 0) close(fd);
    // Again and again, with a signal every 100 us until the open returns: some come while the open
    // is on its way to its wait, before it parks, which then ends at once with EINTR. That end of
    // the FIFO was freed twice once (core/event/shared_pipe.c, park_partner).
    enum { CUTS = 200 };
    int cut = 0;
    for (int i = 0; i < CUTS; ++i) {
        Storm storm = {.target = pthread_self()};
        pthread_create(&thread, NULL, storm_signals, &storm);
        fd = open(fifo_path, i & 1 ? O_RDONLY : O_WRONLY);
        error = fd < 0 ? errno : 0;
        storm.stop = 1;
        pthread_join(thread, NULL);
        if (fd < 0 && error == EINTR) ++cut;
        if (fd >= 0) close(fd);
    }
    printf("fifo %s opens cut by a stream of signals: %d of %d\n", directory, cut, CUTS);
    unlink(fifo_path);
    rmdir(own);
}

static void epolled(void) {
    int p[2];
    open_pipe(p);
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.u32 = 7};
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &event);
    Later l = {.fd = p[1], .delay = 50, .length = 1};
    pthread_t thread = start(&l);
    struct epoll_event got_event = {0};
    int got = epoll_wait(ep, &got_event, 1, -1);
    pthread_join(thread, NULL);
    printf("epoll woken: %d %u\n", got, got_event.data.u32);
    char byte;
    if (read(p[0], &byte, 1) != 1) perror("drain");
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    got = epoll_wait(ep, &got_event, 1, 100);
    printf("epoll timed out: %d, waited enough %d\n", got, since_ms(&t0) >= 100);
    // Wake-ups that leave nothing ready: a reader taking bytes from a full pipe watched for EPOLLOUT.
    int q[2];
    open_pipe(q);
    fcntl(q[1], F_SETFL, O_NONBLOCK);
    static char fill[65536];
    while (write(q[1], fill, sizeof(fill)) > 0) {}
    struct epoll_event out = {.events = EPOLLOUT, .data.u32 = 9};
    epoll_ctl(ep, EPOLL_CTL_ADD, q[1], &out);
    pthread_t nibbler;
    pthread_create(&nibbler, NULL, nibble, &q[0]);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    got = epoll_wait(ep, &got_event, 1, 300);
    long waited = since_ms(&t0);
    pthread_join(nibbler, NULL);
    printf("epoll woken early: %d, ended in time %d\n", got, waited >= 300 && waited < 600);
    // epoll_pwait lets SIGUSR1 in for the wait only.
    caught = 0;
    sigset_t blocked, during, after;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, NULL);
    sigemptyset(&during);
    Later s = {.delay = 50, .target = pthread_self(), .signal_first = 1, .signal = SIGUSR1};
    thread = start(&s);
    got = epoll_pwait(ep, &got_event, 1, 2000, &during);
    int error = got < 0 ? errno : 0;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_BLOCK, NULL, &after);
    printf("epoll_pwait: %d %s, caught %d, blocked after %d\n", got, error ? strerror(error) : "", (int)caught,
           sigismember(&after, SIGUSR1));
    pthread_sigmask(SIG_UNBLOCK, &blocked, NULL);
    close(ep);
    close(p[0]);
    close(p[1]);
    close(q[0]);
    close(q[1]);
}

static char lock_path[64];

static void *hold_flock(void *arg) {
    int fd = open(lock_path, O_RDWR);
    flock(fd, LOCK_EX);
    *(volatile int *)arg = 1;
    pause_ms(100);
    close(fd);
    return NULL;
}

// A POSIX lock's wait is seen by deadlock detection while it waits, also after its process forked
// (the child does not have the waiting thread, and its wait stays the parent's): this process's
// thread waits for a byte another process holds, this process forks a child that ends at once,
// then the other process asks for a byte this one holds, which is a deadlock (EDEADLK).
static int lock_fd;

static int set_lock(int fd, int command, short type, off_t start) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static void *wait_byte0(void *arg) {
    (void)arg;
    return (void *)(intptr_t)set_lock(lock_fd, F_SETLKW, F_WRLCK, 0);
}

static void deadlock_after_fork(void) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/shm/park-deadlock-%d", (int)getpid());
    lock_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    set_lock(lock_fd, F_SETLK, F_WRLCK, 1);
    int ready[2], go[2];
    open_pipe(ready);
    open_pipe(go);
    pid_t other = fork();
    if (!other) {
        int fd = open(path, O_RDWR);
        set_lock(fd, F_SETLK, F_WRLCK, 0);
        char byte = 0;
        write(ready[1], &byte, 1);
        read(go[0], &byte, 1);
        alarm(3); // a deadlock not seen would wait for good
        int result = set_lock(fd, F_SETLKW, F_WRLCK, 1);
        _exit(result == 0 ? 0 : errno == EDEADLK ? 1 : 2);
    }
    char byte;
    read(ready[0], &byte, 1);
    pthread_t thread;
    pthread_create(&thread, NULL, wait_byte0, NULL);
    pause_ms(100);
    pid_t child = fork();
    if (!child) _exit(0);
    waitpid(child, NULL, 0);
    write(go[1], &byte, 1);
    int status;
    waitpid(other, &status, 0);
    void *result;
    pthread_join(thread, &result);
    printf("deadlock after a fork: %s, then the wait took the lock %d\n",
           WIFEXITED(status) && WEXITSTATUS(status) == 1 ? "EDEADLK" : WIFEXITED(status) ? "no deadlock seen" : "not seen, timed out",
           (intptr_t)result == 0);
    close(lock_fd);
    for (int i = 0; i < 2; ++i) close(ready[i]), close(go[i]);
    unlink(path);
}

static void locks(void) {
    snprintf(lock_path, sizeof(lock_path), "/dev/shm/park-lock-%d", (int)getpid());
    int fd = open(lock_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    volatile int held = 0;
    pthread_t thread;
    pthread_create(&thread, NULL, hold_flock, (void *)&held);
    while (!held) pause_ms(1);
    int got = flock(fd, LOCK_EX);
    pthread_join(thread, NULL);
    printf("flock waited: %d\n", got);
    // Held by this description now: another one waits until a signal cuts it short.
    int other = open(lock_path, O_RDWR);
    catch_alarm(0);
    Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
    thread = start(&l);
    got = flock(other, LOCK_EX);
    int error = got < 0 ? errno : 0;
    pthread_join(thread, NULL);
    printf("flock cut: %d %s\n", got, error ? strerror(error) : "");
    close(other);
    flock(fd, LOCK_UN);
    // A POSIX lock another process holds for a while.
    int ready[2];
    open_pipe(ready);
    pid_t child = fork();
    if (!child) {
        struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        fcntl(fd, F_SETLK, &whole);
        if (write(ready[1], "x", 1) != 1) _exit(1);
        pause_ms(100);
        _exit(0);
    }
    char byte;
    if (read(ready[0], &byte, 1) != 1) perror("ready");
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    got = fcntl(fd, F_SETLKW, &whole);
    int status;
    waitpid(child, &status, 0);
    printf("F_SETLKW waited: %d\n", got);
    close(ready[0]);
    close(ready[1]);
    close(fd);
    unlink(lock_path);
}

static void children(void) {
    pid_t child = fork();
    if (!child) {
        pause_ms(50);
        _exit(7);
    }
    int status = 0;
    pid_t got = waitpid(child, &status, 0);
    printf("waitpid: %d, exit %d\n", got == child, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    for (int restart = 0; restart < 2; ++restart) {
        child = fork();
        if (!child) {
            pause_ms(200);
            _exit(3);
        }
        catch_alarm(restart);
        Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
        pthread_t thread = start(&l);
        got = waitpid(child, &status, 0);
        int error = got < 0 ? errno : 0;
        pthread_join(thread, NULL);
        if (got < 0) got = waitpid(child, &status, 0);
        printf("waitpid with a signal, %s: %s, exit %d\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "waited", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
}

// ---- System V IPC ----

static int sysv_queue, sysv_set;

typedef struct {
    long type;
    char text[16];
} Message;

static void *send_later(void *arg) {
    (void)arg;
    pause_ms(50);
    Message m = {.type = 1, .text = "hello"};
    return (void *)(intptr_t)msgsnd(sysv_queue, &m, sizeof(m.text), 0);
}

static void *receive_later(void *arg) {
    (void)arg;
    pause_ms(50);
    Message m;
    return (void *)(intptr_t)msgrcv(sysv_queue, &m, sizeof(m.text), 0, 0);
}

static void *post_later(void *arg) {
    (void)arg;
    pause_ms(50);
    // While the other thread waits, GETNCNT counts it.
    intptr_t waiting = semctl(sysv_set, 0, GETNCNT);
    struct sembuf give = {.sem_num = 0, .sem_op = 1};
    semop(sysv_set, &give, 1);
    return (void *)waiting;
}

static void *remove_later(void *arg) {
    (void)arg;
    pause_ms(50);
    return (void *)(intptr_t)msgctl(sysv_queue, IPC_RMID, NULL);
}

static void sysv(void) {
    sysv_queue = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    sysv_set = semget(IPC_PRIVATE, 1, IPC_CREAT | 0600);
    if (sysv_queue < 0 || sysv_set < 0) {
        printf("System V IPC: %s\n", strerror(errno));
        return;
    }
    pthread_t thread;
    void *other;
    Message m;

    pthread_create(&thread, NULL, send_later, NULL);
    long got = msgrcv(sysv_queue, &m, sizeof(m.text), 0, 0);
    pthread_join(thread, &other);
    printf("msgrcv woken: %ld %s, msgsnd %d\n", got, got > 0 ? m.text : "", (int)(intptr_t)other);

    // A full queue: msgsnd waits for a receiver.
    struct msqid_ds ds;
    msgctl(sysv_queue, IPC_STAT, &ds);
    ds.msg_qbytes = sizeof(m.text);
    msgctl(sysv_queue, IPC_SET, &ds);
    m = (Message){.type = 2, .text = "first"};
    msgsnd(sysv_queue, &m, sizeof(m.text), 0);
    pthread_create(&thread, NULL, receive_later, NULL);
    m = (Message){.type = 3, .text = "second"};
    int sent = msgsnd(sysv_queue, &m, sizeof(m.text), 0);
    pthread_join(thread, &other);
    got = msgrcv(sysv_queue, &m, sizeof(m.text), 0, IPC_NOWAIT);
    printf("msgsnd on a full queue waited: %d, the receiver took %d, then %ld %s\n", sent, (int)(intptr_t)other,
           got, got > 0 ? m.text : "");

    // A signal ends msgrcv and semop with EINTR, SA_RESTART or not (signal(7)).
    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later l = {.delay = 50, .target = pthread_self(), .signal_first = 1};
        thread = start(&l);
        got = msgrcv(sysv_queue, &m, sizeof(m.text), 0, 0);
        int error = got < 0 ? errno : 0;
        pthread_join(thread, NULL);
        struct sembuf take = {.sem_num = 0, .sem_op = -1};
        thread = start(&l);
        int taken = semop(sysv_set, &take, 1);
        int sem_error = taken < 0 ? errno : 0;
        pthread_join(thread, NULL);
        printf("signal, %s: msgrcv %s, semop %s, GETNCNT then %d\n", restart ? "SA_RESTART" : "no restart",
               strerror(error), strerror(sem_error), semctl(sysv_set, 0, GETNCNT));
    }

    // semop waits for another thread's post, counted meanwhile.
    pthread_create(&thread, NULL, post_later, NULL);
    struct sembuf take = {.sem_num = 0, .sem_op = -1};
    int taken = semop(sysv_set, &take, 1);
    pthread_join(thread, &other);
    printf("semop woken: %d, GETNCNT while it waited %d, after %d\n", taken, (int)(intptr_t)other,
           semctl(sysv_set, 0, GETNCNT));

    // semtimedop times out with EAGAIN, when it should, signals the thread blocks notwithstanding.
    struct sigaction quiet = {.sa_handler = handler};
    sigaction(SIGUSR2, &quiet, NULL);
    sigset_t usr2, old;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, &old);
    Kicker k = {.target = pthread_self()};
    pthread_create(&thread, NULL, kick, &k);
    struct timespec began, limit = {0, 100000000};
    clock_gettime(CLOCK_MONOTONIC, &began);
    taken = semtimedop(sysv_set, &take, 1, &limit);
    int error = taken < 0 ? errno : 0;
    long took = elapsed_ms(&began);
    k.stop = 1;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    printf("semtimedop: %s, %s\n", strerror(error), took >= 100 && took < 1000 ? "on time" : "not on time");

    // Another process posts: the wait crosses processes.
    pid_t child = fork();
    if (!child) {
        pause_ms(50);
        struct sembuf give = {.sem_num = 0, .sem_op = 1};
        _exit(semop(sysv_set, &give, 1) == 0 ? 0 : 1);
    }
    taken = semop(sysv_set, &take, 1);
    int status;
    waitpid(child, &status, 0);
    printf("semop woken by another process: %d, it exited %d\n", taken, WIFEXITED(status) ? WEXITSTATUS(status) : -1);

    // IPC_RMID ends a waiter with EIDRM.
    pthread_create(&thread, NULL, remove_later, NULL);
    got = msgrcv(sysv_queue, &m, sizeof(m.text), 0, 0);
    error = got < 0 ? errno : 0;
    pthread_join(thread, &other);
    printf("msgrcv of a removed queue: %s, IPC_RMID %d\n", strerror(error), (int)(intptr_t)other);
    semctl(sysv_set, 0, IPC_RMID);
}

// ---- AF_UNIX sockets ----

typedef struct {
    int fd;
    long delay;
    size_t total; // drain this much, `chunk` at a time, `delay` ms between
    size_t chunk;
    unsigned sum;
    int rights; // SCM_RIGHTS seen
} SocketDrain;

static void *drain_socket(void *arg) {
    SocketDrain *d = arg;
    static char buffer[65536];
    size_t got = 0;
    while (got < d->total) {
        pause_ms(d->delay);
        char control[CMSG_SPACE(4 * sizeof(int))];
        struct iovec v = {buffer, d->chunk < sizeof(buffer) ? d->chunk : sizeof(buffer)};
        struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        ssize_t n = recvmsg(d->fd, &m, 0);
        if (n <= 0) break;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                int count = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                d->rights += count;
                for (int i = 0; i < count; ++i) close(((int *)CMSG_DATA(c))[i]);
            }
        for (ssize_t i = 0; i < n; ++i) d->sum = d->sum * 31 + (unsigned char)buffer[i];
        got += (size_t)n;
    }
    d->total = got;
    return NULL;
}

static unsigned pattern_sum(const char *bytes, size_t length) {
    unsigned sum = 0;
    for (size_t i = 0; i < length; ++i) sum = sum * 31 + (unsigned char)bytes[i];
    return sum;
}

static void *connect_later(void *arg) {
    pause_ms(50);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un *address = arg;
    int result = connect(fd, (struct sockaddr *)address, sizeof(*address));
    pause_ms(50);
    close(fd);
    return (void *)(intptr_t)result;
}

static void unix_sockets(void) {
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    char byte = 0;
    Later l = {.fd = pair[1], .delay = 50, .length = 3};
    pthread_t thread = start(&l);
    char got[64];
    ssize_t n = recv(pair[0], got, sizeof(got), 0);
    pthread_join(thread, NULL);
    printf("unix recv woken: %zd\n", n);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        Later cut = {.fd = pair[1], .delay = 50, .length = 2, .target = pthread_self(), .signal_first = 1};
        thread = start(&cut);
        n = recv(pair[0], got, sizeof(got), 0);
        int error = n < 0 ? errno : 0;
        pthread_join(thread, NULL);
        if (n < 0) n = recv(pair[0], got, sizeof(got), 0);
        printf("unix recv with a signal, %s: %s, then %zd\n", restart ? "SA_RESTART" : "no restart",
               error ? strerror(error) : "received", n);
    }

    // SO_RCVTIMEO: EAGAIN when it should, blocked signals notwithstanding.
    struct sigaction quiet = {.sa_handler = handler};
    sigaction(SIGUSR2, &quiet, NULL);
    sigset_t usr2, old;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, &old);
    struct timeval limit = {0, 100000};
    setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    Kicker k = {.target = pthread_self()};
    pthread_create(&thread, NULL, kick, &k);
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    n = recv(pair[0], got, sizeof(got), 0);
    int error = n < 0 ? errno : 0;
    long took = elapsed_ms(&began);
    k.stop = 1;
    pthread_join(thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    printf("unix SO_RCVTIMEO: %s, %s\n", strerror(error), took >= 100 && took < 1000 ? "on time" : "not on time");
    limit = (struct timeval){0, 0};
    setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));

    // MSG_WAITALL gathers two sends, the second later.
    write(pair[1], "abcd", 4);
    l = (Later){.fd = pair[1], .delay = 50, .length = 4};
    thread = start(&l);
    n = recv(pair[0], got, 8, MSG_WAITALL);
    pthread_join(thread, NULL);
    printf("unix MSG_WAITALL: %zd %.4s\n", n, got);

    // A blocking send larger than the socket holds, drained slowly: all of it, in order, through
    // write and through sendmsg with a descriptor, which arrives once.
    size_t big = 1 << 20;
    char *bytes = malloc(big);
    for (size_t i = 0; i < big; ++i) bytes[i] = (char)(i * 7 + i / 4096);
    for (int with_rights = 0; with_rights < 2; ++with_rights) {
        size_t expected = with_rights ? big : 512 * 1024;
        SocketDrain d = {.fd = pair[0], .delay = 1, .total = expected, .chunk = 32768};
        pthread_create(&thread, NULL, drain_socket, &d);
        ssize_t sent;
        if (with_rights) {
            char control[CMSG_SPACE(sizeof(int))];
            struct iovec v = {bytes, big};
            struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
            struct cmsghdr *c = CMSG_FIRSTHDR(&m);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            int fd = pair[1];
            memcpy(CMSG_DATA(c), &fd, sizeof(fd));
            sent = sendmsg(pair[1], &m, 0);
        } else {
            sent = write(pair[1], bytes, 512 * 1024);
        }
        pthread_join(thread, NULL);
        printf("unix %s: sent %zd, received %zu, %s, rights %d\n", with_rights ? "sendmsg of 1 MiB with a descriptor"
               : "write of 512 KiB", sent, d.total, d.sum == pattern_sum(bytes, expected) ? "intact" : "corrupt",
               d.rights);
    }

    // The same cut short by a signal: what went before it.
    catch_alarm(0);
    l = (Later){.delay = 50, .target = pthread_self(), .signal_first = 1};
    thread = start(&l);
    ssize_t sent = send(pair[1], bytes, big, 0);
    error = sent < 0 ? errno : 0;
    pthread_join(thread, NULL);
    printf("unix send cut by a signal: %s\n", sent > 0 && (size_t)sent < big ? "a part" : error ? strerror(error) : "all");
    free(bytes);
    close(pair[0]);
    close(pair[1]);

    // accept waits for a connect.
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "/dev/shm/park-unix-%d", (int)getpid());
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    bind(listener, (struct sockaddr *)&address, sizeof(address));
    listen(listener, 4);
    pthread_create(&thread, NULL, connect_later, &address);
    int accepted = accept(listener, NULL, NULL);
    void *connected;
    pthread_join(thread, &connected);
    printf("unix accept woken: %d, connect %d\n", accepted >= 0, (int)(intptr_t)connected);
    if (accepted >= 0) close(accepted);
    close(listener);
    unlink(address.sun_path);

    // A datagram socket's recvfrom.
    int dgram[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, dgram);
    l = (Later){.fd = dgram[1], .delay = 50, .length = 5};
    thread = start(&l);
    n = recvfrom(dgram[0], got, sizeof(got), 0, NULL, NULL);
    pthread_join(thread, NULL);
    printf("unix datagram recvfrom woken: %zd\n", n);
    close(dgram[0]);
    close(dgram[1]);
    (void)byte;
}

// ---- Socket batches and partial reads ----

// A thread that, `delay` ms apart, sends each of `pieces` to `fd` (a datagram each on a datagram
// socket), or sends SIGALRM to `target` for a piece that is NULL.
typedef struct {
    int fd;
    long delay;
    int count;
    const char *pieces[6];
    pthread_t target;
} Script;

static void *play(void *arg) {
    Script *s = arg;
    for (int i = 0; i < s->count; ++i) {
        pause_ms(s->delay);
        if (!s->pieces[i]) pthread_kill(s->target, SIGALRM);
        else if (write(s->fd, s->pieces[i], strlen(s->pieces[i])) < 0) perror("script write");
    }
    return NULL;
}

// sendmmsg of eight 64 KiB messages, each with a descriptor, on a stream socket that holds fewer:
// it waits in a later message, and goes on from there, neither sending a message twice nor losing
// one; cut by a signal, it returns the messages it sent, the last perhaps in part.
static void send_batches(void) {
    enum { MESSAGES = 8, SIZE = 65536 };
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    char *bytes = malloc((size_t)MESSAGES * SIZE);
    for (size_t i = 0; i < (size_t)MESSAGES * SIZE; ++i) bytes[i] = (char)(i * 13 + i / 4093);
    struct mmsghdr messages[MESSAGES];
    struct iovec vectors[MESSAGES];
    char controls[MESSAGES][CMSG_SPACE(sizeof(int))];
    for (int with_signal = 0; with_signal < 2; ++with_signal) {
        memset(messages, 0, sizeof(messages));
        // musl's cmsghdr is a 4-byte cmsg_len and padding, which its sendmsg clears in a copy and
        // the raw sendmmsg below does not: Linux reads all 8 bytes as the length.
        memset(controls, 0, sizeof(controls));
        for (int i = 0; i < MESSAGES; ++i) {
            vectors[i] = (struct iovec){bytes + (size_t)i * SIZE, SIZE};
            messages[i].msg_hdr.msg_iov = &vectors[i];
            messages[i].msg_hdr.msg_iovlen = 1;
            if (with_signal) continue;
            messages[i].msg_hdr.msg_control = controls[i];
            messages[i].msg_hdr.msg_controllen = sizeof(controls[i]);
            struct cmsghdr *c = CMSG_FIRSTHDR(&messages[i].msg_hdr);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            int fd = pair[1];
            memcpy(CMSG_DATA(c), &fd, sizeof(fd));
        }
        pthread_t thread;
        int sent;
        if (!with_signal) {
            SocketDrain d = {.fd = pair[0], .delay = 2, .total = (size_t)MESSAGES * SIZE, .chunk = 16384};
            pthread_create(&thread, NULL, drain_socket, &d);
            sent = (int)syscall(SYS_sendmmsg, pair[1], messages, MESSAGES, 0);
            pthread_join(thread, NULL);
            int lengths = 1;
            for (int i = 0; i < MESSAGES; ++i) lengths &= messages[i].msg_len == SIZE;
            printf("unix sendmmsg drained slowly: sent %d, lengths %s, received %zu, %s, rights %d\n", sent,
                   lengths ? "whole" : "not whole", d.total,
                   d.sum == pattern_sum(bytes, (size_t)MESSAGES * SIZE) ? "intact" : "corrupt", d.rights);
            continue;
        }
        catch_alarm(0);
        Later l = {.delay = 100, .target = pthread_self(), .signal_first = 1};
        thread = start(&l);
        sent = (int)syscall(SYS_sendmmsg, pair[1], messages, MESSAGES, 0);
        int error = sent < 0 ? errno : 0;
        pthread_join(thread, NULL);
        size_t total = 0;
        for (int i = 0; i < sent; ++i) total += messages[i].msg_len;
        SocketDrain d = {.fd = pair[0], .delay = 0, .total = total, .chunk = 65536};
        drain_socket(&d);
        int fl = fcntl(pair[0], F_GETFL);
        fcntl(pair[0], F_SETFL, fl | O_NONBLOCK);
        char extra;
        ssize_t more = recv(pair[0], &extra, 1, 0);
        fcntl(pair[0], F_SETFL, fl);
        printf("unix sendmmsg cut by a signal: %s, what it counted arrived %s, nothing more %s\n",
               sent > 0 && sent < MESSAGES ? "some messages" : error ? strerror(error) : "all",
               d.total == total && d.sum == pattern_sum(bytes, total) ? "intact" : "not intact",
               more < 0 && errno == EAGAIN ? "yes" : "no");
    }
    free(bytes);
    close(pair[0]);
    close(pair[1]);
}

// recvmmsg of four datagrams that come one by one: it waits in a later message and goes on from
// there; its timeout counts from the call's start, not from a wake-up.
static void receive_batches(void) {
    int pair[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
    enum { COUNT = 4 };
    char buffers[COUNT][16];
    struct iovec vectors[COUNT];
    struct mmsghdr messages[COUNT];
    for (int timed = 0; timed < 2; ++timed) {
        memset(messages, 0, sizeof(messages));
        memset(buffers, 0, sizeof(buffers));
        for (int i = 0; i < COUNT; ++i) {
            vectors[i] = (struct iovec){buffers[i], sizeof(buffers[i])};
            messages[i].msg_hdr.msg_iov = &vectors[i];
            messages[i].msg_hdr.msg_iovlen = 1;
        }
        write(pair[1], "one", 3);
        Script s = {.fd = pair[1], .delay = timed ? 100 : 30, .count = 3, .pieces = {"two", "three", "four"}};
        pthread_t thread;
        pthread_create(&thread, NULL, play, &s);
        // Timed: 150 ms; "two" comes at 100 ms, "three" at 200, after which the time is up.
        struct timespec limit = {0, 150000000};
        int got = (int)syscall(SYS_recvmmsg, pair[0], messages, COUNT, 0, timed ? &limit : NULL);
        pthread_join(thread, NULL);
        printf("unix recvmmsg%s: %d:", timed ? " with a timeout" : "", got);
        for (int i = 0; i < got; ++i) printf(" %.*s", (int)messages[i].msg_len, buffers[i]);
        printf("\n");
        // What the batch left.
        int fl = fcntl(pair[0], F_GETFL);
        fcntl(pair[0], F_SETFL, fl | O_NONBLOCK);
        char rest[16];
        ssize_t n;
        printf("  left:");
        while ((n = recv(pair[0], rest, sizeof(rest), 0)) > 0) printf(" %.*s", (int)n, rest);
        printf("\n");
        fcntl(pair[0], F_SETFL, fl);
    }
    close(pair[0]);
    close(pair[1]);
}

// A stream read that has some and waits for SO_RCVLOWAT: it keeps what it has, and returns it
// whole with the rest, or alone when a signal cuts the wait (whatever SA_RESTART says).
static void low_water_reads(void) {
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    int low = 8;
    setsockopt(pair[0], SOL_SOCKET, SO_RCVLOWAT, &low, sizeof(low));
    char buffer[32];
    Script s = {.fd = pair[1], .delay = 30, .count = 2, .pieces = {"abc", "defgh"}};
    pthread_t thread;
    pthread_create(&thread, NULL, play, &s);
    ssize_t n = read(pair[0], buffer, sizeof(buffer));
    pthread_join(thread, NULL);
    printf("unix read with SO_RCVLOWAT: %zd %.*s\n", n, n > 0 ? (int)n : 0, buffer);

    char first[4], second[28];
    struct iovec v[2] = {{first, 2}, {second, sizeof(second)}};
    s = (Script){.fd = pair[1], .delay = 30, .count = 3, .pieces = {"ab", "cd", "efgh"}};
    pthread_create(&thread, NULL, play, &s);
    n = readv(pair[0], v, 2);
    pthread_join(thread, NULL);
    printf("unix readv with SO_RCVLOWAT: %zd %.2s%.*s\n", n, first, n > 2 ? (int)n - 2 : 0, second);

    for (int restart = 0; restart < 2; ++restart) {
        catch_alarm(restart);
        s = (Script){.fd = pair[1], .delay = 50, .count = 3, .pieces = {"abc", NULL, "defgh"}, .target = pthread_self()};
        pthread_create(&thread, NULL, play, &s);
        n = read(pair[0], buffer, sizeof(buffer));
        int error = n < 0 ? errno : 0;
        pthread_join(thread, NULL);
        int one = 1;
        setsockopt(pair[0], SOL_SOCKET, SO_RCVLOWAT, &one, sizeof(one));
        ssize_t rest = read(pair[0], buffer + (n > 0 ? n : 0), sizeof(buffer) - 8);
        setsockopt(pair[0], SOL_SOCKET, SO_RCVLOWAT, &low, sizeof(low));
        printf("unix read with SO_RCVLOWAT and a signal, %s: %zd %s, then %zd, %.*s\n",
               restart ? "SA_RESTART" : "no restart", n, error ? strerror(error) : "", rest,
               (int)((n > 0 ? n : 0) + (rest > 0 ? rest : 0)), buffer);
    }
    close(pair[0]);
    close(pair[1]);
}

// ---- Leases ----

// A child holds a read lease on `path` and lets go after `hold_ms`, or when told by a byte on
// `go` (hold_ms 0).
static pid_t lease_holder(const char *path, long hold_ms, int ready, int go) {
    pid_t child = fork();
    if (child) return child;
    int fd = open(path, O_RDONLY);
    signal(SIGIO, SIG_IGN);
    int set = fcntl(fd, F_SETLEASE, F_RDLCK);
    char byte = set == 0 ? 'y' : 'n';
    write(ready, &byte, 1);
    if (hold_ms) pause_ms(hold_ms);
    else read(go, &byte, 1);
    fcntl(fd, F_SETLEASE, F_UNLCK);
    _exit(0);
}

static void leases(void) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/shm/park-lease-%d", (int)getpid());
    close(open(path, O_RDWR | O_CREAT | O_TRUNC, 0600));
    int ready[2], go[2];
    open_pipe(ready);
    open_pipe(go);
    char byte;
    pid_t child = lease_holder(path, 100, ready[1], go[0]);
    read(ready[0], &byte, 1);
    struct timespec began;
    clock_gettime(CLOCK_MONOTONIC, &began);
    int fd = open(path, O_WRONLY);
    long took = elapsed_ms(&began);
    waitpid(child, NULL, 0);
    printf("open of a leased file: lease %c, opened %d, %s\n", byte, fd >= 0,
           took >= 50 && took < 2000 ? "waited for the holder" : "did not wait");
    if (fd >= 0) close(fd);
    for (int restart = 0; restart < 2; ++restart) {
        child = lease_holder(path, 0, ready[1], go[0]);
        read(ready[0], &byte, 1);
        catch_alarm(restart);
        // The signal, then the holder lets go: a restarted open waits for that.
        Later l = {.fd = go[1], .delay = 50, .length = 1, .target = pthread_self(), .signal_first = 1};
        pthread_t thread = start(&l);
        fd = open(path, O_WRONLY);
        int error = fd < 0 ? errno : 0;
        pthread_join(thread, NULL);
        waitpid(child, NULL, 0);
        printf("open of a leased file with a signal, %s: %s\n", restart ? "SA_RESTART" : "no restart",
               fd >= 0 ? "opened" : strerror(error));
        if (fd >= 0) close(fd);
    }
    // truncate breaks the lease as an open for writing does, and waits the same way.
    child = lease_holder(path, 100, ready[1], go[0]);
    read(ready[0], &byte, 1);
    clock_gettime(CLOCK_MONOTONIC, &began);
    int result = truncate(path, 5);
    took = elapsed_ms(&began);
    waitpid(child, NULL, 0);
    struct stat status;
    stat(path, &status);
    printf("truncate of a leased file: lease %c, %d, size %lld, %s\n", byte, result, (long long)status.st_size,
           took >= 50 && took < 2000 ? "waited for the holder" : "did not wait");
    for (int restart = 0; restart < 2; ++restart) {
        child = lease_holder(path, 0, ready[1], go[0]);
        read(ready[0], &byte, 1);
        catch_alarm(restart);
        Later l = {.fd = go[1], .delay = 50, .length = 1, .target = pthread_self(), .signal_first = 1};
        pthread_t thread = start(&l);
        result = truncate(path, 7 + restart);
        int error = result < 0 ? errno : 0;
        pthread_join(thread, NULL);
        waitpid(child, NULL, 0);
        stat(path, &status);
        printf("truncate of a leased file with a signal, %s: %s, size %lld\n", restart ? "SA_RESTART" : "no restart",
               result == 0 ? "truncated" : strerror(error), (long long)status.st_size);
    }
    for (int i = 0; i < 2; ++i) close(ready[i]), close(go[i]);
    unlink(path);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    woken_read();
    signalled_read(0);
    signalled_read(1);
    blocked_signal_read();
    large_write();
    cut_write();
    vectors();
    event();
    timer();
    polled();
    poll_woken_early();
    selected();
    ppolled();
    epolled();
    fifo("/dev/shm");
    fifo("/tmp");
    locks();
    deadlock_after_fork();
    children();
    sleeps();
    signal_waits();
    sysv();
    unix_sockets();
    send_batches();
    receive_batches();
    low_water_reads();
    leases();
    return 0;
}
