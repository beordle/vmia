#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int fd;
    int partial;
    char *buffer;
    size_t length;
    atomic_int started, first_done;
    ssize_t first, second;
    int first_error, second_error, first_signals, total_signals;
} Writer;

static _Thread_local volatile sig_atomic_t sigpipes;

static void handle_sigpipe(int signal) { if (signal == SIGPIPE) ++sigpipes; }

static void *write_until_closed(void *argument) {
    Writer *writer = argument;
    atomic_store(&writer->started, 1);
    writer->first = write(writer->fd, writer->buffer, writer->length);
    writer->first_error = writer->first < 0 ? errno : 0;
    writer->first_signals = sigpipes;
    atomic_store(&writer->first_done, 1);
    if (writer->partial) {
        writer->second = write(writer->fd, writer->buffer, writer->length);
        writer->second_error = writer->second < 0 ? errno : 0;
    }
    writer->total_signals = sigpipes;
    return NULL;
}

static void pause_ms(long ms) {
    struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000};
    while (nanosleep(&delay, &delay) && errno == EINTR) {}
}

int main(int argc, char **argv) {
    int partial = argc == 1 || (argc == 2 && !strcmp(argv[1], "partial"));
    if (!partial && (argc != 2 || strcmp(argv[1], "full"))) return 2;
    int fd[2];
    if (signal(SIGPIPE, handle_sigpipe) == SIG_ERR || pipe2(fd, O_NONBLOCK) ||
        fcntl(fd[0], F_SETFL, 0) || fcntl(fd[1], F_SETFL, 0)) return 2;
    int capacity = fcntl(fd[1], F_GETPIPE_SZ);
    if (capacity <= 0 || capacity > 16 * 1024 * 1024) return 2;
    Writer writer = {.fd = fd[1], .partial = partial, .length = partial ? 2 * (size_t)capacity : 1};
    writer.buffer = calloc(partial ? 2 : 1, (size_t)capacity);
    pthread_t thread;
    if (!writer.buffer) return 2;
    if (!partial && write(fd[1], writer.buffer, (size_t)capacity) != capacity) return 2;
    if (pthread_create(&thread, NULL, write_until_closed, &writer)) return 2;

    int available = 0;
    for (int i = 0; i < 1000; ++i) {
        if (ioctl(fd[0], FIONREAD, &available)) return 2;
        if (atomic_load(&writer.started) && available == capacity) break;
        pause_ms(1);
    }
    // Let a writer that returned at the staging boundary publish that result.
    pause_ms(100);
    int started = atomic_load(&writer.started);
    int premature = atomic_load(&writer.first_done);
    if (ioctl(fd[0], FIONREAD, &available) || close(fd[0]) || pthread_join(thread, NULL)) return 2;
    free(writer.buffer);
    printf("%s pipe close capacity=%d visible=%d premature=%d first=%zd errno=%d first_signals=%d"
           " second=%zd errno=%d writer_signals=%d main_signals=%d\n",
           partial ? "partial" : "full", capacity, available, premature, writer.first, writer.first_error,
           writer.first_signals, writer.second, writer.second_error, writer.total_signals, (int)sigpipes);
    if (!started || available != capacity || premature || writer.first_signals != 1 || sigpipes != 0) return 1;
    if (!partial) return writer.first != -1 || writer.first_error != EPIPE || writer.total_signals != 1;
    return writer.first != capacity || writer.first_error || writer.second != -1 ||
           writer.second_error != EPIPE || writer.total_signals != 2;
}
