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
    const GuestMemory *memory;
    // Guest memory lies in [guest_low, guest_high); host memory lies above it.
    uint64_t guest_low, guest_high;
    // The images loaded before the guest starts (the program), for engines that translate ahead
    // of time. Valid until enter.
    const GuestCodeImage *images;
    size_t image_count;
    X86InsnPolicy insn_policy;
} LinuxEngineConfig;

typedef struct {
    const char *name;
    // Checks that the host supports the engine and installs its signal handlers. Returns NULL or
    // a message saying what is missing.
    const char *(*init)(const LinuxEngineConfig *config);
    // Makes the calling host thread a guest thread. Returns 0 or a negative Linux errno.
    int (*attach)(LinuxGuestThread *thread);
    // Starts guest code at `entry` with stack pointer `sp`, in the state Linux starts a process.
    // Does not return.
    void (*enter)(LinuxGuestThread *thread, uint64_t entry, uint64_t sp);
} LinuxEngine;

extern const LinuxEngine linux_shadow_engine;
extern const LinuxEngine linux_aot_engine;

// Shared by the engines' attach: makes `thread` this host thread's guest thread and gives it a
// signal stack. Returns 0 or a negative Linux errno.
int linux_thread_prepare(LinuxGuestThread *thread);
// The guest thread running on this host thread; NULL on host threads. For C code, which always
// runs with the host's FS base.
LinuxGuestThread *linux_thread_current(void);

#endif
