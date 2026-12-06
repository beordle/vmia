#ifndef ELF_RUNTIME_MACOS_FIXED_NATIVE_H
#define ELF_RUNTIME_MACOS_FIXED_NATIVE_H

#include "../../core/guest.h"
#include "core/task/darwin_syscall.h"
#include "core/task/program.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

// Loads `program` and its interpreter (`interpreter_file` NULL: none) from their files, through the
// images the instance's processes share where they can (core/mm/image.h).
const char *fixed_native_install(GuestMemory *memory, const KernelProgram *image,
                                 GuestAddress *sp, GuestAddress *entry);

// Runs the guest; registers this backend's ExecHooks (core/task/exec_hooks.h).
int fixed_native_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace, int checkpoint);
int fixed_native_restore(GuestMemory *memory, pthread_mutex_t *lock, int diagnostic_fd, int trace, int image);

void fixed_native_reset(GuestMemory *memory);
void fixed_native_fork_child(int host_writes);
int64_t fixed_native_console_write(const void *buffer, size_t length);
void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry);
int fixed_native_exec_ready(void);
int fixed_native_start_darwin_thread(struct KernelTask *parent, const DarwinThreadStart *start,
                                      const DarwinAbiThread *thread);
int fixed_native_darwin_rendezvous(struct KernelTask *caller);
int fixed_native_darwin_futex_wait_until(const GuestMemory *memory, uint64_t address, uint32_t expected,
                                        const KernelTimespec *deadline, uint32_t tid);
int fixed_native_subscribe_memory_pressure(void);
void fixed_native_poll_mach_locked(void);
int fixed_native_ingest_mach(uint32_t name, uintptr_t receiver, const void *message, uint32_t capacity);

#endif
