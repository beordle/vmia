#pragma once

#include <string.h>

// Host-specific handoff_request writes a frame and reads exactly the requested
// number of bytes. EOF at any stage must discard the ungranted standby.
static inline int handoff_exchange(const char *message, size_t size, char expected) {
    char answer;
    int error = handoff_request(message, size, &answer, 1);
    if (error) return error;
    return answer == expected ? 0 : -LINUX_ECANCELED;
}

static inline int handoff_wait_cut(const char pack[65], char digest[65]) {
    char line[72] = "PINNED ";
    memcpy(line + 7, pack, 64);
    line[71] = '\n';
    int error = handoff_request(line, sizeof(line), digest, 64);
    if (error) return error;
    digest[64] = 0;
    return strspn(digest, "0123456789abcdef") == 64 ? 0 : -LINUX_EINVAL;
}
