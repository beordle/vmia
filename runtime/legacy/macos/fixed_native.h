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
int fixed_native_checkpoint_prepare(int fd, int elf, int saving);
int fixed_native_restore(GuestMemory *memory, pthread_mutex_t *lock, int diagnostic_fd, int trace);
int fixed_native_restore_session(GuestMemory *memory, pthread_mutex_t *lock, int diagnostic_fd, int trace);

int fixed_native_active(void);
uint64_t fixed_native_hwcap(void);
int fixed_native_has_thread_pending(void);
void fixed_native_reset(GuestMemory *memory);
void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry);
void fixed_native_invalidate(uint64_t start, size_t size);
void fixed_native_host_enter(void);
void fixed_native_host_leave(void);
void fixed_native_host_block(void);
void fixed_native_host_unblock(void);

#endif
