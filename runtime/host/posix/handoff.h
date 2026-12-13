#pragma once

#include "core/linux_errno.h"
#include <errno.h>
#include <unistd.h>

// Read exactly one response. Never buffer the later grant in the launcher.
static inline int handoff_request(const char *message, size_t size, char *reply, size_t remaining) {
    ssize_t written;
    do written = write(STDOUT_FILENO, message, size); while (written < 0 && errno == EINTR);
    if (written != (ssize_t)size) return -LINUX_EIO;
    while (remaining) {
        ssize_t got = read(STDIN_FILENO, reply, remaining);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) return -LINUX_EIO;
        if (!got) return -LINUX_ECANCELED;
        reply += got;
        remaining -= got;
    }
    return 0;
}

#include "host/common/handoff.h"
