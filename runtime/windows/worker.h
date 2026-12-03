#ifndef ELF_RUNTIME_WINDOWS_WORKER_H
#define ELF_RUNTIME_WINDOWS_WORKER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int windows_run_elf(HANDLE input, HANDLE interpreter, const wchar_t *interpreter_path,
                    HANDLE replacement, const wchar_t *replacement_path,
                    HANDLE rootfs, size_t argc, wchar_t **arguments);

// A fork child (windows/fork.h): rebuilds the process the snapshot in `section` describes, and
// goes on as its child. Returns only on failure.
int windows_run_fork(HANDLE section);

#endif
