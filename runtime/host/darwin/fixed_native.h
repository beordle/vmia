#ifndef ELF_RUNTIME_MACOS_FIXED_NATIVE_H
#define ELF_RUNTIME_MACOS_FIXED_NATIVE_H

#include "../../core/guest.h"
#include "core/task/darwin_syscall.h"
#include "core/task/image.h"
#include "core/task/inprocess.h"
#include "core/task/program.h"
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
const char *fixed_native_install_program(DarwinGuestSpace *space, const KernelProgram *image,
                                         GuestAddress *sp, GuestAddress *entry);

// Runs the guest; registers this backend's ExecHooks (core/task/exec_hooks.h).
int fixed_native_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace, int checkpoint);
int fixed_native_restore(DarwinGuestSpace *space, pthread_mutex_t *lock, int diagnostic_fd, int trace, int image);

void fixed_native_reset(DarwinGuestSpace *space);
// The address space of the guest process whose memory `process` runs in.
DarwinGuestSpace *fixed_native_space(const KernelProcess *process);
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


// Several guest processes in this host process (refactor/22-single-process.md, section 15): the
// engine's side of the worker's KernelInprocessOps (core/task/inprocess.h), each as the operation of
// the same name describes it. fixed_native_set_inprocess, once, as darwin_guest_set_inprocess:
// from then on a guest process other than the root ends alone (an exit_group, a fault it cannot
// take, a signal's default action), and its last thread lets go of it (kernel_inprocess_end).
// process_new makes the process's darwin_guest.c part too (darwin_guest_process_new), and
// process_release lets go of it (darwin_guest_process_free). `load` takes `program` over: it is
// released whatever the result.
void fixed_native_set_inprocess(KernelInprocess *inprocess);
int fixed_native_process_new(KernelTask *creator, KernelInprocessChild *out);
MmSpace fixed_native_mm(KernelProcess *process);
void fixed_native_space_forked(KernelInprocessChild *child, KernelProcess *parent);
int fixed_native_thread_fork(KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request);
int fixed_native_load(KernelInprocessChild *child, KernelProgram *program);
int64_t fixed_native_thread_start(KernelInprocessChild *child, int at_program);
void fixed_native_process_release(KernelInprocessChild *child);

#endif
