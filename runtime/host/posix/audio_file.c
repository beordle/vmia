#include "host/posix/audio_file.h"

#include "core/linux_errno.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

// The one file of the instance's processes: each appends whole records, and a fork's child goes on in
// it. Set before the first guest process, only read after.
static int output = -1;
static HostAudio host;
static uint32_t streams;

static int record(uint32_t stream, uint32_t what, uint32_t format, const void *pcm, size_t bytes) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t head[6] = {(uint32_t)getpid(), stream, what,
                        (uint32_t)((uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000), format, (uint32_t)bytes};
    struct iovec parts[2] = {{head, sizeof(head)}, {(void *)(uintptr_t)pcm, bytes}};
    ssize_t written = writev(output, parts, bytes ? 2 : 1);
    return written == (ssize_t)(sizeof(head) + bytes) ? 0 : -LINUX_EIO;
}

static int64_t file_open(void *context, uint32_t rate, uint32_t channels, uint32_t bits) {
    (void)context;
    (void)bits;
    int error = record(++streams, 'O', rate << 2 | channels, NULL, 0);
    return error ? error : (int64_t)streams;
}

static int64_t file_write(void *context, uint32_t stream, const void *pcm, size_t bytes) {
    (void)context;
    if (bytes > HOST_AUDIO_AHEAD) bytes = HOST_AUDIO_AHEAD;
    int error = record(stream, 'W', 0, pcm, bytes);
    return error ? error : (int64_t)bytes;
}

static void file_drop(void *context, uint32_t stream) {
    (void)context;
    (void)record(stream, 'D', 0, NULL, 0);
}

static void file_close(void *context, uint32_t stream) {
    (void)context;
    (void)record(stream, 'C', 0, NULL, 0);
}

const HostAudio *posix_audio_file(const char *path) {
    output = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
    if (output < 0) return NULL;
    host = (HostAudio){.open = file_open, .write = file_write, .drop = file_drop, .close = file_close};
    return &host;
}
