// Linux Binder reports no read bytes when a blocking read is interrupted after BR_NOOP, and a close of
// any descriptor of the endpoint sends the process's threads back from their reads with BR_NOOP alone
// (binder_flush), whatever they read through.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)

static volatile sig_atomic_t received;

static void interrupt_handler(int signal) { (void)signal; received = 1; }

static void *interrupt_reader(void *argument) {
    pthread_t reader = *(pthread_t *)argument;
    usleep(100000);
    CHECK(pthread_kill(reader, SIGUSR1) == 0);
    return NULL;
}

static int endpoint;
static _Atomic int reading;

static void *looper(void *unused) {
    (void)unused;
    const uint32_t enter = BC_ENTER_LOOPER;
    uint32_t commands[32] = {0};
    struct binder_write_read io = {.write_size = sizeof(enter), .write_buffer = (uintptr_t)&enter};
    CHECK(ioctl(endpoint, BINDER_WRITE_READ, &io) == 0);
    io = (struct binder_write_read){.read_size = sizeof(commands), .read_buffer = (uintptr_t)commands};
    ++reading;
    CHECK(ioctl(endpoint, BINDER_WRITE_READ, &io) == 0);
    CHECK(io.read_consumed == sizeof(commands[0]) && commands[0] == BR_NOOP);
    --reading;
    return NULL;
}

static void close_endpoint(void) {
    enum { LOOPERS = 3 };
    endpoint = open("/dev/binder", O_RDWR | O_CLOEXEC);
    int other = dup(endpoint);
    pthread_t threads[LOOPERS];
    CHECK(endpoint >= 0 && other >= 0);
    for (int i = 0; i < LOOPERS; ++i) CHECK(pthread_create(&threads[i], NULL, looper, NULL) == 0);
    while (reading < LOOPERS) usleep(1000);
    usleep(100000);
    CHECK(reading == LOOPERS && close(other) == 0);
    for (int i = 0; i < LOOPERS; ++i) CHECK(pthread_join(threads[i], NULL) == 0);
    CHECK(close(endpoint) == 0);
}

int main(void) {
    struct sigaction action = {.sa_handler = interrupt_handler};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGUSR1, &action, NULL) == 0);
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    pthread_t self = pthread_self(), sender;
    CHECK(pthread_create(&sender, NULL, interrupt_reader, &self) == 0);
    uint32_t commands[32] = {0};
    struct binder_write_read io = {.read_size = sizeof(commands), .read_buffer = (uintptr_t)commands};
    errno = 0;
    int result = ioctl(fd, BINDER_WRITE_READ, &io);
    CHECK(result == -1 && errno == EINTR && received && io.read_consumed == 0);
    CHECK(pthread_join(sender, NULL) == 0 && close(fd) == 0);
    puts("Binder interrupted read preserved read_consumed=0");
    close_endpoint();
    puts("Binder close sent the readers back");
    return 0;
}
