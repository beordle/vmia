#pragma once

#include "core/linux_errno.h"
#include <windows.h>

// Read exactly one response. Never buffer the later grant in the launcher.
static inline int handoff_request(const char *message, size_t size, char *reply, size_t remaining) {
    DWORD written;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, (DWORD)size, &written, NULL) || written != size)
        return -LINUX_EIO;
    while (remaining) {
        DWORD got;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), reply, (DWORD)remaining, &got, NULL)) return -LINUX_EIO;
        if (!got) return -LINUX_ECANCELED;
        reply += got;
        remaining -= got;
    }
    return 0;
}

#include "host/common/handoff.h"
