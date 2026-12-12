#ifndef VMIA_WINDOWS_SHELL_STORAGE_H
#define VMIA_WINDOWS_SHELL_STORAGE_H

#include <windows.h>

// One capability per managed directory, independent of the worker's temporary profile.
typedef struct {
    DWORD sid[(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1) / sizeof(DWORD)];
} WindowsShellStorage;

DWORD windows_shell_storage(HANDLE directory, WindowsShellStorage *storage);

#endif
