#pragma once

#include "core/linux_errno.h"
#include <errno.h>
#include <unistd.h>

// Controller pipes are distinct from a running guest's console. EOF aborts.
static inline int handoff_exchange(const char *message, size_t size, char expected) {
    char answer;
    ssize_t written, got;
    do written = write(STDOUT_FILENO, message, size); while (written < 0 && errno == EINTR);
    if (written != (ssize_t)size) return -LINUX_EIO;
    do got = read(STDIN_FILENO, &answer, 1); while (got < 0 && errno == EINTR);
    return got == 1 && answer == expected ? 0 : -LINUX_ECANCELED;
}
