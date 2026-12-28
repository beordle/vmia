#ifndef VMIA_CORE_PERSONALITY_H
#define VMIA_CORE_PERSONALITY_H

// A personality: another system's programs over this kernel, whose semantics are Linux's
// (refactor/48-personality.md). core/ knows one only through this table, and what it keeps for a
// process and for a thread only as the pointers KernelProcess.personality_state and
// KernelTask.personality_thread. A process without a table is Linux's: core/'s own paths are taken
// with one test of a pointer.

#include <stdint.h>

struct GuestContext;
struct KernelProcess;
struct KernelTask;

// An instance runs the programs of one personality, by its number in KernelPidTable.instance_personality: 0
// until its first program says which (kernel_ptable_admit).
enum { KERNEL_PERSONALITY_LINUX = 1 }; // the others' numbers are theirs

typedef struct KernelPersonality {
    const char *name;
    uint32_t number;
    // The program `process` runs is one of this personality's: a host may give its processes the
    // personality before their first program, and those then run Linux's.
    int (*runs)(const struct KernelProcess *process);
    // A signal is about to be posted to `process`, whatever becomes of it. Called where the post is,
    // also in a host signal handler: async-signal-safe.
    void (*signal_posting)(struct KernelProcess *process, int signal);
    // A system call of `task` returns `value`, a result or a negative Linux errno: writes it into the
    // guest registers `regs` as the program finds it, in place of GuestAbi.syscall_return, before
    // the signals the call returns to are delivered, whose frames hold these registers.
    void (*syscall_return)(struct KernelTask *task, struct GuestContext *regs, int64_t value);
    // `child`, which a fork makes in this host process and nothing runs yet, is of `parent`'s
    // personality: 0 or a negative errno. (After a fork of the host process the state is its copy.)
    int (*process_forked)(struct KernelProcess *child, const struct KernelProcess *parent);
    // `task` ends, still in its process: what it holds beside the block at personality_thread, which
    // core/ frees with the task (kernel_task_release).
    void (*thread_exit)(struct KernelTask *task);
    const struct KernelPolicy *policy; // what it refuses of its own (core/policy.h); NULL: nothing
} KernelPersonality;

// The number of the personality whose program `process` runs.
uint32_t kernel_process_personality(const struct KernelProcess *process);

#endif
