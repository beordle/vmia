#ifndef ELF_RUNTIME_MACOS_FIXED_NATIVE_H
#define ELF_RUNTIME_MACOS_FIXED_NATIVE_H

#include "../../core/guest.h"
#include "core/task/image.h"
#include "window_memory.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

// Loads `program` and its interpreter (`interpreter_file` NULL: none) from their files, through the
// images the instance's processes share where they can (core/task/image.h).
const char *fixed_native_install(DarwinGuestSpace *space, const ElfImage *program, const KernelImageFile *program_file,
                                 const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry);

// Runs the guest; registers this backend's ExecHooks (core/task/exec_hooks.h).
int fixed_native_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace, int checkpoint);
int fixed_native_restore(DarwinGuestSpace *space, pthread_mutex_t *lock, int diagnostic_fd, int trace, int image);

void fixed_native_reset(DarwinGuestSpace *space);
void fixed_native_fork_child(int host_writes);
void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry);

#endif
