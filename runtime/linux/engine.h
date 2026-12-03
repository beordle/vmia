#ifndef ELF_RUNTIME_LINUX_ENGINE_H
#define ELF_RUNTIME_LINUX_ENGINE_H

// Execution engines of the Linux x86-64 worker, and the per-thread block they share.
//
//   native  guest code runs in place on the host CPU; system calls are caught with Syscall User
//           Dispatch, the guest owns the FS base (linux/native.c, Linux 5.11, FSGSBASE)
//   shadow  guest code is translated block by block and runs from a code bank; system calls
//           and the FS base are the translator's (engine/shadow/x86_64.c, linux/shadow.c)
//   aot     the shadow engine with the program's code translated before it starts, or read back
//           from the translation cache (engine/shadow/x86_64_image.c); later code, such as a
//           JIT's, is translated as the shadow engine does
//
// The translating engines enforce an instruction policy (arch/x86_64/insn_policy.h); the native
// engine refuses any policy but running every instruction.
//
// The worker picks one per process (worker.c, select_engine); the kernel layer behind the
// LinuxSyscallHandler is the same for every engine.

#include <signal.h>
#include <stdint.h>

#include "../arch/x86_64/insn_policy.h"
#include "../core/guest.h"

// One guest thread. While it runs, the GS base points here: the native engine's signal stub reads
// the FS bases at offsets 0 and 8, and translated code finds the shadow engine's thread state
// through `self` and `engine_state`, at the offsets of arch/x86_64/shadow_abi.h (X86_THREAD_BLOCK_*).
typedef struct LinuxGuestThread {
    uint64_t host_fs;  // 0x00
    uint64_t guest_fs; // 0x08: the guest's TLS pointer, whichever engine holds it
    uint32_t tid;      // 0x10
    uint64_t signal_mask;
    uint32_t *clear_child_tid;
    void *engine_state;             // 0x28
    struct LinuxGuestThread *self;  // 0x30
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

extern const LinuxEngine linux_native_engine;
extern const LinuxEngine linux_shadow_engine;
extern const LinuxEngine linux_aot_engine;

// Shared by the engines' attach: makes `thread` this host thread's guest thread, records the host
// FS base and gives the thread a signal stack. Returns 0 or a negative Linux errno.
int linux_thread_prepare(LinuxGuestThread *thread, uint64_t host_fs);
// The guest thread running on this host thread; NULL on host threads. For C code, which always
// runs with the host's FS base.
LinuxGuestThread *linux_thread_current(void);

#endif
