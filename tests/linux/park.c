// Blocking reads and writes of kernel files that wait and are woken (runtime/refactor/34-wasm.md,
// section 7: park and redo): a reader woken by a writer thread, a signal with and without
// SA_RESTART, a large write to a pipe that a reader drains slowly, the same write cut short by a
// signal, and the same waits on an eventfd, a timerfd and through readv and writev. Prints the same
// lines natively and under the worker.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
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
} Later;

static void *later(void *arg) {
    Later *l = arg;
    pause_ms(l->delay);
    if (l->signal_first) {
        pthread_kill(l->target, SIGALRM);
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

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    woken_read();
    signalled_read(0);
    signalled_read(1);
    large_write();
    cut_write();
    vectors();
    event();
    timer();
    return 0;
}
