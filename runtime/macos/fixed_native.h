#ifndef ELF_RUNTIME_MACOS_FIXED_NATIVE_H
#define ELF_RUNTIME_MACOS_FIXED_NATIVE_H

#include "../core/guest.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

const char *fixed_native_install(GuestMemory *memory, const ElfImage *program, const unsigned char *program_bytes,
                                 const ElfImage *interpreter, const unsigned char *interpreter_bytes,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry);

int fixed_native_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace);

// fixed_native_run registers this backend's ExecHooks (core/exec_hooks.h).
int fixed_native_active(void);
void fixed_native_reset(GuestMemory *memory);
void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry);

#endif
