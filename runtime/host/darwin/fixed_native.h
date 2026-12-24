#ifndef ELF_RUNTIME_MACOS_FIXED_NATIVE_H
#define ELF_RUNTIME_MACOS_FIXED_NATIVE_H

#include "../../core/guest.h"
#include "core/task/darwin_syscall.h"
#include "core/task/image.h"
#include "core/util/debug_options.h"
#include "core/task/inprocess.h"
#include "core/task/program.h"
#include "darwin_guest.h"
#include "snapshot_gate.h"
#include "window_memory.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

// The engine host's debugging switches (core/util/debug_options.h), for a worker's tables.
extern const DebugOptionInfo fixed_native_debug_options[];

// Loads `program` and its interpreter (`interpreter_file` NULL: none) from their files, through the
// images the instance's processes share where they can (core/task/image.h).
const char *fixed_native_install(DarwinGuestSpace *space, KernelProcess *process, const ElfImage *program,
                                 const KernelImageFile *program_file,
                                 const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry);
const char *fixed_native_install_program(DarwinGuestSpace *space, KernelProgram *image,
                                         GuestAddress *sp, GuestAddress *entry);

// The CPU the guest is shown (abi/cpu_model.h): the baseline `name` names (--cpu), or NULL for the
// default one. Once, before the first program is installed. NULL, or why not.
// ---- Programs this engine does not run ---------------------------------------------------------------
//
// An execve of a 32-bit ARM program moves the process, for good, to the engine that runs both
// architectures' programs (worker/darwin_cross_engine.h; refactor/58-aarch32.md, section 8): its space
// becomes one of independent pages, which that engine loads the program into and later forks from. The
// process's part here (its first thread's storage, its descriptors) stays until it ends.
typedef struct {
    DarwinGuestThread *thread; // the process's one thread, which the calling host thread is
    KernelInprocessChild self; // the process, as kernel_inprocess_end takes one that ends alone
    GuestAddress sp, entry;
    // The execve it comes from, whose end (kernel_thread_syscall_end) is the new engine's, with the
    // call's locks held; NULL where the program is a process's first.
    const GuestSyscall *call;
    GuestSyscallResult result;
} FixedNativeMove;

typedef struct {
    // `program` into `space`, emptied and of independent pages, for `process`. NULL with the entry
    // state in *sp and *entry, or why not. The program's files are released.
    const char *(*install)(DarwinGuestSpace *space, KernelProcess *process, KernelProgram *program, GuestAddress *sp,
                           GuestAddress *entry);
    // Runs the thread there. Returns once it ended, with nothing of it left but its storage; the last
    // thread of the root ends the host process instead.
    void (*run)(const FixedNativeMove *move);
    // The operations for the guest processes of both engines, over this one's (aarch64_guest.h), and
    // where they are kept once they start.
    const KernelInprocessOps *(*inprocess_ops)(const KernelInprocessOps *native);
    void (*set_inprocess)(KernelInprocess *inprocess);
} FixedNativeSuccessor;

// Before the first program.
void fixed_native_set_successor(const FixedNativeSuccessor *successor);
const FixedNativeSuccessor *fixed_native_successor(void);

const char *fixed_native_choose_cpu(const char *name);
// Runs the guest; registers this backend's ExecHooks (core/task/exec_hooks.h). With `snapshots`
// (the worker has the gate, snapshot_gate.h), the process can be snapshotted.
// The guest's locks are its process's (darwin_guest_init); the engine has its own.
int fixed_native_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry, int diagnostic_fd, int trace,
                     int snapshots);
struct GuestContext;
// Seamless in-process handoff from hv_aarch64 after fork() (where Apple Hypervisor.framework
// forbids hv_vm_create in a raw fork child without exec): resumes directly in the shadow JIT engine.
int fixed_native_run_from_context(DarwinGuestSpace *space, const struct GuestContext *regs, uint64_t tls,
                                  uint64_t clear_tid, int diagnostic_fd, int trace);
// The process of the snapshot `image` (a file, which it closes) goes on, and with `snapshots` can be
// snapshotted again. `resumed` (unless NULL) is called with `context` once the snapshot is in
// place, before the guest goes on.
int fixed_native_restore(DarwinGuestSpace *space, int diagnostic_fd, int trace, int image, int snapshots,
                         void (*resumed)(const void *context), const void *context);

void fixed_native_reset(DarwinGuestSpace *space);
const DarwinSnapshotEngine *fixed_native_snapshot_engine(void);
// The address space of the guest process whose memory `process` runs in.
DarwinGuestSpace *fixed_native_space(const KernelProcess *process);
void fixed_native_before_fork(void);
void fixed_native_after_fork(int in_child);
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
