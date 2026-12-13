#pragma once

#include "core/linux_errno.h"
#include <windows.h>

// Controller pipes are distinct from a running guest's console. EOF aborts.
static inline int handoff_exchange(const char *message, size_t size, char expected) {
    char answer;
    DWORD written, got;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, (DWORD)size, &written, NULL) || written != size ||
        !ReadFile(GetStdHandle(STD_INPUT_HANDLE), &answer, 1, &got, NULL)) return -LINUX_EIO;
    return got == 1 && answer == expected ? 0 : -LINUX_ECANCELED;
}
