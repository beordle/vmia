#ifndef VMIA_CORE_DARWIN_STATE_H
#define VMIA_CORE_DARWIN_STATE_H

// What the Darwin personality keeps of a process and of a thread, and how it is found from them
// (core/personality.h). A process has it from kernel_darwin_attach on: a Linux worker's from its
// first Mach-O program, a macOS worker's from the start. A Linux process has none.

#include "core/personality.h"
#include "personality/darwin/syscall.h"
#include "core/task/task.h"

extern const KernelPersonality kernel_darwin_personality;
extern const struct KernelPolicy kernel_darwin_policy;
enum { KERNEL_PERSONALITY_DARWIN = 2 }; // KernelPidTable.instance_personality

// The process's, NULL without one. Another thread (a worker's relay) may look while it is made.
static inline DarwinAbiState *kernel_darwin_state(const KernelProcess *process) {
    return (DarwinAbiState *)__atomic_load_n(&process->personality_state, __ATOMIC_ACQUIRE);
}

// The thread's, NULL without one: a thread of a process that has none, and what is no guest thread.
static inline DarwinAbiThread *kernel_darwin_thread(const KernelTask *task) {
    return (DarwinAbiThread *)task->personality_thread;
}

// The process runs a Mach-O program that kernel_darwin_activate_process started.
static inline int kernel_darwin_active(const KernelProcess *process) {
    const DarwinAbiState *state = kernel_darwin_state(process);
    return state && state->active;
}

// The process uses Mach's channels or ports, or dyld's shared cache.
static inline int kernel_darwin_in_use(const KernelProcess *process) {
    const DarwinAbiState *state = kernel_darwin_state(process);
    return state && (state->channels || state->shared_cache_base || state->port_slots);
}

// The files behind the shared cache's pieces in its memory: `count` of them.
static inline const DarwinCacheBacking *kernel_darwin_cache_backings(const KernelProcess *process, uint32_t *count) {
    const DarwinAbiState *state = kernel_darwin_state(process);
    *count = !state ? 0 : state->cache_backing_count < DARWIN_CACHE_BACKINGS_MAX ? state->cache_backing_count
                                                                               : DARWIN_CACHE_BACKINGS_MAX;
    return state ? state->cache_backings : NULL;
}

// One more, for the caller to fill; NULL without room, or in a process without the personality.
static inline DarwinCacheBacking *kernel_darwin_cache_backing_new(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    return state && state->cache_backing_count < DARWIN_CACHE_BACKINGS_MAX
               ? &state->cache_backings[state->cache_backing_count++] : NULL;
}

// Gives the process its state, zeroed and with its locks made, unless it has one: 0 or -ENOMEM.
int kernel_darwin_attach(KernelProcess *process);
// Frees the state of a process that ended (what it refers to went with kernel_darwin_reset).
void kernel_darwin_detach(KernelProcess *process);
// Makes the thread's state `from`'s, or a zeroed one (NULL), in the block it has or a new one: 0 or
// -ENOMEM. kernel_task_release frees it.
int kernel_darwin_thread_attach(KernelTask *task, const DarwinAbiThread *from);

#endif
