#ifndef VMIA_DARWIN_SHADOW_X86_64_H
#define VMIA_DARWIN_SHADOW_X86_64_H

// The x86-64 shadow engine's host on macOS (engine/shadow/x86_64.h): code banks Rosetta runs from a
// writable alias, a thread's state in a pthread slot that translated code reaches through GS, and
// the faults of translated code (SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE), which the engine turns
// into the guest's. The worker (worker/darwin_x86_64.c) gives it the rest.

#include "engine/shadow/x86_64.h"

typedef struct {
    // X86ShadowHost.safe_point: a thread stopped for its signals, or for a fault of its guest code.
    void (*safe_point)(X86ThreadState *state, const X86ShadowSignal *signal);
    // X86ShadowHost.lock_memory/unlock_memory: what keeps the guest's mappings as they are while
    // the engine reads guest code, and while a fault looks at them.
    void (*lock_memory)(void *context);
    void (*unlock_memory)(void *context);
    // X86ShadowHost.try_lock_memory: lock_memory if it can be had at once (nonzero: taken).
    int (*try_lock_memory)(void *context);
} DarwinX86ShadowHost;

typedef struct {
    void *dispatch;
    void *signals;
} DarwinX86ThreadStacks;

// Starts the engine over `memory`. NULL, or what failed.
const char *darwin_x86_shadow_init(GuestMemory *memory, const X86InsnPolicy *policy, const DarwinX86ShadowHost *host,
                                   X86ShadowSpace **engine);
// `state` begins at `rip` with stack pointer `rsp` (a process's first thread, or one after execve).
void darwin_x86_shadow_start(X86ThreadState *state, uint64_t rip, uint64_t rsp);
// The calling host thread runs `state` from now on: its dispatch and signal stacks, and its slot.
int darwin_x86_shadow_thread_stacks(X86ThreadState *state, DarwinX86ThreadStacks *stacks);
void darwin_x86_shadow_release_stacks(DarwinX86ThreadStacks *stacks);
_Noreturn void darwin_x86_shadow_run_thread(X86ThreadState *state);
// On a host thread a host signal interrupted at `context` (its ucontext_t), in the handler: the
// thread stops at its next safe point, where the host's safe_point runs (engine/shadow/x86_64.h,
// "Safe points"): at once at a block entry, single-stepped (the trap flag) through the rest of its
// block otherwise. Async-signal-safe; does nothing on a thread that runs no guest code.
void darwin_x86_shadow_interrupted(void *context);
// The state the calling host thread runs, or NULL.
X86ThreadState *darwin_x86_shadow_current(void);

#endif
