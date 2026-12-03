#ifndef ELF_RUNTIME_LINUX_ENGINE_H
#define ELF_RUNTIME_LINUX_ENGINE_H

// Execution engines of the Linux x86-64 worker, and the per-thread block they share.
//
//   shadow  guest code is translated block by block and runs from a code bank; system calls
//           and the FS base are the translator's (engine/shadow/x86_64.c, linux/shadow.c)
//   aot     the shadow engine with the program's code translated before it starts, or read back
//           from the translation cache (engine/shadow/x86_64_image.c); later code, such as a
//           JIT's, is translated as the shadow engine does
//
// Both keep guest code and data at the guest's own addresses and enforce an instruction policy
// (arch/x86_64/insn_policy.h). The worker picks one per process (worker.c, select_engine); the
// kernel layer behind the LinuxSyscallHandler is the same for both.
//
// There is no engine that runs guest code directly on the host CPU: one would see every
// instruction unfiltered, so it could enforce no instruction policy and stop at no safe point.

#include <signal.h>
#include <stdint.h>

#include "../arch/x86_64/insn_policy.h"
#include "../arch/x86_64/shadow_abi.h"
#include "../core/guest.h"
#include "memory.h"

// One guest thread. While it runs, the GS base points here, and translated code finds the engine's
// thread state through `self` and `engine_state`, at the offsets of arch/x86_64/shadow_abi.h
// (X86_THREAD_BLOCK_*). The worker's own fields fill the bytes below them.
typedef struct LinuxGuestThread {
    union {
        struct {
            uint64_t guest_fs; // the guest's TLS pointer, as arch_prctl(ARCH_SET_FS) last set it
            uint64_t signal_mask;
            uint32_t *clear_child_tid;
            uint32_t tid;
        };
        unsigned char below_engine_state[X86_THREAD_BLOCK_STATE];
    };
    void *engine_state;
    struct LinuxGuestThread *self;
    stack_t signal_stack;
} LinuxGuestThread;

// Answers one guest system call on the guest thread, on a host stack. Returns the value for RAX;
// to end the thread or the process it does not return.
typedef int64_t (*LinuxSyscallHandler)(LinuxGuestThread *thread, const GuestSyscall *call);

typedef struct {
    LinuxSyscallHandler handler;
    // The guest's memory, which the engine reads under its read lock when it translates code.
    // Guest memory lies in [space->low, space->high); host memory lies above it.
    LinuxAddressSpace *space;
    X86InsnPolicy insn_policy;
} LinuxEngineConfig;

// A program loaded into guest memory, ready to start (worker.c, and execve).
typedef struct {
    uint64_t entry, sp;
    // The images loaded before it starts (the program and its interpreter), for engines that
    // translate ahead of time.
    const GuestCodeImage *images;
    size_t image_count;
} LinuxProgram;

// Each guest thread runs on a host thread. Engine code and the kernel layer run on a dispatch
// stack the worker gives the thread (attach), not on the guest's stack.
typedef struct {
    const char *name;
    // Checks that the host supports the engine and installs its signal handlers. Returns NULL or
    // a message saying what is missing.
    const char *(*init)(const LinuxEngineConfig *config);
    // Makes the calling host thread run `thread`, with its engine code on the 16-byte aligned
    // stack ending at `dispatch_top`. Returns 0 or a negative Linux errno.
    int (*attach)(LinuxGuestThread *thread, void *dispatch_top);
    // Starts `program` on `thread`, in the state Linux starts a process. Also execve's: the
    // thread's earlier state is dropped. Does not return.
    void (*enter)(LinuxGuestThread *thread, const LinuxProgram *program);
    // During a clone system call of `parent`: gives `child` the parent's guest state with clone
    // returning 0 there, on `stack` (the parent's when 0). Returns 0 or a negative Linux errno.
    int (*clone)(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack);
    // During a system call of `thread`: its guest state becomes `saved`'s, which clone made and
    // which this releases; the call returns what the handler returns (vfork's parent resuming).
    void (*restore)(LinuxGuestThread *thread, LinuxGuestThread *saved);
    // During a system call of `thread`: its guest code continues on stack pointer `sp`.
    void (*set_stack)(LinuxGuestThread *thread, uint64_t sp);
    // Continues `thread` (attached on this host thread) from the state clone gave it. Does not
    // return.
    void (*resume)(LinuxGuestThread *thread);
    // Releases what attach and clone allocated, once the thread runs no more guest code.
    void (*detach)(LinuxGuestThread *thread);
} LinuxEngine;

extern const LinuxEngine linux_shadow_engine;
extern const LinuxEngine linux_aot_engine;

// Shared by the engines' attach: makes `thread` this host thread's guest thread and gives it a
// signal stack. Returns 0 or a negative Linux errno.
int linux_thread_prepare(LinuxGuestThread *thread);
// Undoes linux_thread_prepare on this host thread; nothing for a thread it did not prepare.
void linux_thread_release(LinuxGuestThread *thread);
// The guest thread running on this host thread; NULL on host threads. For C code, which always
// runs with the host's FS base.
LinuxGuestThread *linux_thread_current(void);

#endif
