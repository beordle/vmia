#ifndef ELF_RUNTIME_DARWIN_CHECKPOINT_CHANNEL_H
#define ELF_RUNTIME_DARWIN_CHECKPOINT_CHANNEL_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

// Each image consists of u32-sized byte chunks. Zero completes the image;
// UINT32_MAX cancels it so a rejected checkpoint can be retried on the same channel. A u32 length
// of at most CHECKPOINT_REASON_MAX and that many bytes follow a cancel: why, for the client.
#define CHECKPOINT_STREAM_CANCEL UINT32_MAX
#define CHECKPOINT_REASON_MAX 255

static inline int checkpoint_channel_send(int fd, const void *data, size_t size) {
    const unsigned char *bytes = data;
    while (size) {
        ssize_t count = send(fd, bytes, size, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? errno : EPIPE;
        bytes += count;
        size -= (size_t)count;
    }
    return 0;
}

static inline int checkpoint_channel_read(int fd, void *data, size_t size) {
    unsigned char *bytes = data;
    while (size) {
        ssize_t count = recv(fd, bytes, size, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? errno : EPIPE;
        bytes += count;
        size -= (size_t)count;
    }
    return 0;
}

#endif
