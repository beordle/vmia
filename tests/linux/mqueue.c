// POSIX message queues (runtime/refactor/28-sysv-ipc.md, section 9): mq_open's names and
// attributes, messages in priority order, blocking and timed calls woken from another process,
// an open description shared by fork, mq_notify by signal and by thread (musl's SIGEV_THREAD is a
// netlink socket), and a queue's life after mq_unlink. Every check holds on the host kernel too
// (run.sh runs it there first). Prints one line per check and "PASSED".
//
// Output goes straight to descriptor 1 (dprintf), so that no stdio buffer is copied by fork.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    dprintf(1, "%s %s\n", ok ? "ok" : "FAILED", what);
    failures += !ok;
}

static int reap(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static char name[64];

static mqd_t make(long maxmsg, long msgsize, int flags) {
    struct mq_attr attr = {.mq_maxmsg = maxmsg, .mq_msgsize = msgsize};
    return mq_open(name, O_RDWR | O_CREAT | O_EXCL | flags, 0600, &attr);
}

static void test_names(void) {
    // musl takes the leading '/' off, so "/" asks for the empty name.
    check(mq_open("/", O_RDWR | O_CREAT, 0600, NULL) < 0 && errno == ENOENT, "\"/\" is ENOENT");
    check(mq_open("/a/b", O_RDWR | O_CREAT, 0600, NULL) < 0 && errno == EACCES, "a name with '/' is EACCES");
    check(mq_open(name, O_RDWR, 0) < 0 && errno == ENOENT, "a queue that is not there is ENOENT");
    struct mq_attr bad = {.mq_maxmsg = 0, .mq_msgsize = 8};
    check(mq_open(name, O_RDWR | O_CREAT, 0600, &bad) < 0 && errno == EINVAL, "mq_maxmsg 0 is EINVAL");
    mqd_t q = make(4, 16, 0);
    check(q >= 0, "mq_open O_CREAT|O_EXCL");
    check(make(4, 16, 0) < 0 && errno == EEXIST, "a second O_EXCL is EEXIST");
    struct mq_attr attr;
    check(!mq_getattr(q, &attr) && attr.mq_maxmsg == 4 && attr.mq_msgsize == 16 && attr.mq_curmsgs == 0,
          "mq_getattr shows the attributes asked for");
    char text[64];
    int fd = open("/proc/sys/fs/mqueue/msg_max", O_RDONLY);
    ssize_t got = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
    if (fd >= 0) close(fd);
    check(got > 0 && atoi(text) == 10, "/proc/sys/fs/mqueue/msg_max is 10");
    struct rlimit limit;
    check(!getrlimit(RLIMIT_MSGQUEUE, &limit) && limit.rlim_cur == 819200, "RLIMIT_MSGQUEUE is 819200");
    mq_close(q);
    check(!mq_unlink(name), "mq_unlink");
    check(mq_unlink(name) < 0 && errno == ENOENT, "a second mq_unlink is ENOENT");
}

static void test_messages(void) {
    mqd_t q = make(4, 16, O_NONBLOCK);
    check(!mq_send(q, "low", 4, 1) && !mq_send(q, "high", 5, 7) && !mq_send(q, "low2", 5, 1),
          "three messages sent");
    check(mq_send(q, "x", 1, 32768) < 0 && errno == EINVAL, "a priority of MQ_PRIO_MAX is EINVAL");
    check(mq_send(q, "0123456789abcdefg", 17, 0) < 0 && errno == EMSGSIZE, "a message past mq_msgsize is EMSGSIZE");
    char small[8];
    check(mq_receive(q, small, sizeof(small), NULL) < 0 && errno == EMSGSIZE, "a buffer under mq_msgsize is EMSGSIZE");
    char buffer[16];
    unsigned prio = 0;
    ssize_t n = mq_receive(q, buffer, sizeof(buffer), &prio);
    check(n == 5 && prio == 7 && !strcmp(buffer, "high"), "the highest priority comes first");
    n = mq_receive(q, buffer, sizeof(buffer), &prio);
    check(n == 4 && prio == 1 && !strcmp(buffer, "low"), "then the first of a priority");
    n = mq_receive(q, buffer, sizeof(buffer), &prio);
    check(n == 5 && !strcmp(buffer, "low2"), "then the second");
    check(mq_receive(q, buffer, sizeof(buffer), NULL) < 0 && errno == EAGAIN, "an empty queue is EAGAIN with O_NONBLOCK");
    for (int i = 0; i < 4; ++i) mq_send(q, "f", 1, 0);
    check(mq_send(q, "f", 1, 0) < 0 && errno == EAGAIN, "a full queue is EAGAIN with O_NONBLOCK");
    struct mq_attr clear = {0}, old;
    check(!mq_setattr(q, &clear, &old) && (old.mq_flags & O_NONBLOCK) && old.mq_curmsgs == 4,
          "mq_setattr clears O_NONBLOCK, and gives the old attributes");
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 50 * 1000 * 1000;
    if (deadline.tv_nsec >= 1000000000) deadline.tv_sec++, deadline.tv_nsec -= 1000000000;
    check(mq_timedsend(q, "f", 1, 0, &deadline) < 0 && errno == ETIMEDOUT, "mq_timedsend on a full queue times out");
    while (mq_timedreceive(q, buffer, sizeof(buffer), NULL, &deadline) > 0) {}
    check(errno == ETIMEDOUT, "mq_timedreceive on an empty queue times out");
    struct timespec bad = {.tv_sec = 0, .tv_nsec = 1000000000};
    check(mq_timedreceive(q, buffer, sizeof(buffer), NULL, &bad) < 0 && errno == EINVAL, "a bad tv_nsec is EINVAL");
    mq_close(q);
    mq_unlink(name);
}

// A child blocks in mq_receive; the parent's send wakes it. Then the other way round: the child
// blocks in mq_send on a full queue until the parent receives.
static void test_blocking(void) {
    mqd_t q = make(1, 16, 0);
    pid_t child = fork();
    if (!child) {
        char buffer[16];
        unsigned prio;
        ssize_t n = mq_receive(q, buffer, sizeof(buffer), &prio);
        if (n != 5 || prio != 3 || strcmp(buffer, "wake")) _exit(1);
        if (mq_send(q, "one", 4, 0) || mq_send(q, "two", 4, 0)) _exit(2);
        _exit(0);
    }
    usleep(100 * 1000);
    check(!mq_send(q, "wake", 5, 3), "the parent sends");
    char buffer[16];
    usleep(100 * 1000);
    check(mq_receive(q, buffer, sizeof(buffer), NULL) == 4 && !strcmp(buffer, "one"), "the child's first message");
    check(mq_receive(q, buffer, sizeof(buffer), NULL) == 4 && !strcmp(buffer, "two"), "its second, sent once there was room");
    check(reap(child) == 0, "the child was woken in mq_receive, then in mq_send");
    mq_close(q);
    mq_unlink(name);
}

// Descriptions are shared by fork: O_NONBLOCK set by the child is the parent's too.
static void test_fork_shares(void) {
    mqd_t q = make(2, 8, 0);
    pid_t child = fork();
    if (!child) {
        struct mq_attr set = {.mq_flags = O_NONBLOCK};
        _exit(mq_setattr(q, &set, NULL) ? 1 : 0);
    }
    check(reap(child) == 0, "the child sets O_NONBLOCK");
    struct mq_attr attr;
    check(!mq_getattr(q, &attr) && (attr.mq_flags & O_NONBLOCK), "the parent's description has it");
    mq_close(q);
    mq_unlink(name);
}

static volatile sig_atomic_t signalled, signal_code, signal_value, signal_pid;

static void on_signal(int signo, siginfo_t *info, void *context) {
    (void)signo, (void)context;
    signalled = 1;
    signal_code = info->si_code;
    signal_value = info->si_value.sival_int;
    signal_pid = info->si_pid;
}

static void test_notify_signal(void) {
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO};
    sigaction(SIGUSR1, &action, NULL);
    mqd_t q = make(2, 8, 0);
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 42};
    check(!mq_notify(q, &event), "mq_notify SIGEV_SIGNAL");
    pid_t child = fork();
    if (!child) {
        struct sigevent other = {.sigev_notify = SIGEV_NONE};
        _exit(mq_notify(q, &other) < 0 && errno == EBUSY ? 0 : 1);
    }
    check(reap(child) == 0, "another process's registration is EBUSY");
    child = fork();
    if (!child) _exit(mq_send(q, "n", 1, 0) ? 1 : 0);
    check(reap(child) == 0, "a child sends to the empty queue");
    for (int i = 0; i < 100 && !signalled; ++i) usleep(10 * 1000);
    check(signalled && signal_code == SI_MESGQ && signal_value == 42 && signal_pid == child,
          "the signal came, with SI_MESGQ, the value and the sender's pid");
    signalled = 0;
    mq_send(q, "m", 1, 0);
    usleep(50 * 1000);
    check(!signalled, "the registration went with the notification");
    check(!mq_notify(q, NULL), "mq_notify(NULL) with no registration");
    mq_close(q);
    mq_unlink(name);
}

static pthread_mutex_t thread_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t thread_cond = PTHREAD_COND_INITIALIZER;
static int thread_value;

static void on_thread(union sigval value) {
    pthread_mutex_lock(&thread_lock);
    thread_value = value.sival_int;
    pthread_cond_signal(&thread_cond);
    pthread_mutex_unlock(&thread_lock);
}

static void test_notify_thread(void) {
    mqd_t q = make(2, 8, 0);
    struct sigevent event = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = on_thread,
                             .sigev_value.sival_int = 7};
    check(!mq_notify(q, &event), "mq_notify SIGEV_THREAD");
    check(!mq_send(q, "t", 1, 0), "a message to the empty queue");
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&thread_lock);
    while (!thread_value)
        if (pthread_cond_timedwait(&thread_cond, &thread_lock, &deadline)) break;
    pthread_mutex_unlock(&thread_lock);
    check(thread_value == 7, "the thread ran with the value");
    mq_close(q);
    mq_unlink(name);
}

// A queue mq_unlink took the name of lives on while it is open; the name is free for a new one.
static void test_unlinked(void) {
    mqd_t q = make(2, 8, 0);
    check(!mq_unlink(name), "mq_unlink of an open queue");
    check(!mq_send(q, "u", 1, 0), "it still takes messages");
    mqd_t fresh = make(2, 8, 0);
    check(fresh >= 0, "the name is free for a new queue");
    struct mq_attr attr;
    check(!mq_getattr(fresh, &attr) && attr.mq_curmsgs == 0 && !mq_getattr(q, &attr) && attr.mq_curmsgs == 1,
          "the two are separate");
    mq_close(fresh);
    mq_close(q);
    mq_unlink(name);
    check(mq_send(q, "u", 1, 0) < 0 && errno == EBADF, "a closed descriptor is EBADF");
    int fd = open("/dev/null", O_RDONLY);
    check(mq_send(fd, "u", 1, 0) < 0 && errno == EBADF, "a descriptor that is not a queue is EBADF");
    close(fd);
}

int main(void) {
    snprintf(name, sizeof(name), "/vmia-mqueue-%d", (int)getpid());
    test_names();
    test_messages();
    test_blocking();
    test_fork_shares();
    test_notify_signal();
    test_notify_thread();
    test_unlinked();
    if (failures) return 1;
    dprintf(1, "PASSED\n");
    return 0;
}
