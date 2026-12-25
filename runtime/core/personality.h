#ifndef VMIA_CORE_PERSONALITY_H
#define VMIA_CORE_PERSONALITY_H

// A personality: another system's programs over this kernel, whose semantics are Linux's
// (refactor/48-personality.md). core/ knows one only through this table, and what it keeps for a
// process and for a thread only as the pointers KernelProcess.personality_state and
// KernelTask.personality_thread. A process without a table is Linux's: core/'s own paths are taken
// with one test of a pointer.

struct KernelProcess;
struct KernelTask;

typedef struct KernelPersonality {
    const char *name;
    // A signal is about to be posted to `process`, whatever becomes of it. Called where the post is,
    // also in a host signal handler: async-signal-safe.
    void (*signal_posting)(struct KernelProcess *process, int signal);
    // `child`, which a fork makes in this host process and nothing runs yet, is of `parent`'s
    // personality: 0 or a negative errno. (After a fork of the host process the state is its copy.)
    int (*process_forked)(struct KernelProcess *child, const struct KernelProcess *parent);
    // `task` ends, still in its process: what it holds beside the block at personality_thread, which
    // core/ frees with the task (kernel_task_release).
    void (*thread_exit)(struct KernelTask *task);
} KernelPersonality;

#endif
