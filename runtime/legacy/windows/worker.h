#ifndef ELF_RUNTIME_WINDOWS_WORKER_H
#define ELF_RUNTIME_WINDOWS_WORKER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int windows_run_elf(HANDLE input, HANDLE interpreter, const wchar_t *interpreter_path,
                    HANDLE replacement, const wchar_t *replacement_path,
                    HANDLE rootfs, const wchar_t *desktop_home, size_t argc, wchar_t **arguments);
#ifdef VMIA_EMBED_ALPINE
int windows_run_fork_child(HANDLE mapping, HANDLE ready);
#endif

#endif
