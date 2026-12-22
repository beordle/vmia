#ifndef ELF_RUNTIME_CORE_HOST_READY_H
#define ELF_RUNTIME_CORE_HOST_READY_H

#include "core/event/wake.h"
#include "core/instance/instance_limits.h"

struct Instance;

enum {
    KERNEL_HOST_READY_FILE, KERNEL_HOST_READY_PIPE_WRITER, KERNEL_HOST_READY_LISTENER,
    KERNEL_HOST_READY_STREAM, KERNEL_HOST_READY_DATAGRAM, KERNEL_HOST_READY_SERIAL,
};
typedef uint32_t (*KernelHostReadyPoll)(uintptr_t native, unsigned kind);
// The same for `count` handles at once (one host call): masks[i] is natives[i]'s readiness.
typedef void (*KernelHostReadyPollMany)(const uintptr_t *natives, const unsigned *kinds, uint32_t *masks,
                                        size_t count);
typedef uint32_t (*KernelHostReadyFilter)(uintptr_t native, uint32_t sampled, void *context);
typedef int (*KernelHostReadyPrepare)(void *context);

typedef struct {
    uint64_t bits[(KERNEL_OBJECTS + 63) / 64];
} KernelHostReadySet;

static inline void kernel_host_ready_set_add(KernelHostReadySet *set, KernelObjectId id) {
    set->bits[id.index / 64] |= UINT64_C(1) << (id.index % 64);
}

// Shared readiness is keyed by the open description's generation. A watch does not hold the
// description open. All records below are protected by the shared event table's lock.
typedef struct {
    uint64_t sampled;
    uint64_t pipe_device, pipe_inode; // physical queue identity for a registered pipe writer
    uint32_t generation;
    _Atomic uint32_t watchers;
    uint32_t mask;
    uint32_t synthetic;
    uint32_t read_generation, write_generation;
} KernelHostReady;

static inline void kernel_host_ready_reset(KernelHostReady *ready, uint32_t generation) {
    ready->sampled = 0;
    ready->pipe_device = 0;
    ready->pipe_inode = 0;
    ready->generation = generation;
    atomic_store_explicit(&ready->watchers, 0, memory_order_relaxed);
    ready->mask = 0;
    ready->synthetic = 0;
    ready->read_generation = 0;
    ready->write_generation = 0;
}

typedef struct KernelHostReadyLocal {
    struct Instance *instance;
    KernelMutex lock;
    KernelHostReadyPoll poll;
    KernelHostReadyPollMany poll_many; // optional
    struct KernelHostReadySource *sources;
    // When the relay's service samples every source (kernel_host_ready_sample): a request of the
    // instance's (its host_requests moved past `requests_seen`), a source registered or the
    // process resumed (`kick`), or the recheck time `next_ns` (-1: none). Not at every ring of the
    // doorbell: a process holding many watched host descriptors (a server's) would ask the host
    // about each of them for every wake another process sends it. `requests_seen` and `next_ns`
    // are read and written by the relay's thread alone; a guest thread that needs a fresh look
    // samples without the gate (kernel_host_ready_sample_selected).
    uint32_t requests_seen;
    _Atomic int kick;
    int64_t next_ns;
} KernelHostReadyLocal;

// A weak, local observation of a native handle. The wrapper removes it before closing the
// handle. A source may resolve the native transport of its existing wrapper
// before a sample. The relay does not retain guest FD references.
typedef struct KernelHostReadySource {
    KernelHostReadyLocal *local;
    struct KernelHostReadySource *next, *previous;
    KernelObjectId id;
    uintptr_t native;
    unsigned kind;
    // Runs under the local source lock. The callback may refine readiness without
    // waiting for the description lock.
    KernelHostReadyFilter filter;
    void *context;
    KernelHostReadyPrepare prepare;
    void *prepare_context;
} KernelHostReadySource;

void kernel_host_ready_init(KernelHostReadyLocal *local, struct Instance *instance);
void kernel_host_ready_set_poll(KernelHostReadyLocal *local, KernelHostReadyPoll poll);
void kernel_host_ready_set_poll_many(KernelHostReadyLocal *local, KernelHostReadyPollMany poll_many);
void kernel_host_ready_forked(KernelHostReadyLocal *local);
void kernel_host_ready_resume(KernelHostReadyLocal *local);
void kernel_host_ready_register(struct Instance *instance, KernelHostReadySource *source, KernelObjectId id,
                                uintptr_t native, unsigned kind, KernelHostReadyFilter filter, void *context);
void kernel_host_ready_set_prepare(KernelHostReadySource *source, KernelHostReadyPrepare prepare, void *context);
int kernel_host_ready_prepare(KernelHostReadySource *source);
struct Instance *kernel_host_ready_unregister(KernelHostReadySource *source);
void kernel_host_ready_replace(KernelHostReadySource *source, uintptr_t native);
// The same from a KernelHostReadyPrepare, which runs with the source's lock held.
void kernel_host_ready_replace_locked(KernelHostReadySource *source, uintptr_t native);
void kernel_host_ready_refresh(const KernelHostReadySource *source);
void kernel_host_ready_set_pipe_writer(struct Instance *instance, KernelObjectId id, uint64_t device, uint64_t inode);
void kernel_host_ready_pipe_resized(struct Instance *instance, uint64_t device, uint64_t inode);
int kernel_host_ready_sample(void *context);
void kernel_host_ready_sample_selected(KernelHostReadyLocal *local, const KernelHostReadySet *set);
void kernel_host_ready_drained(struct Instance *instance, KernelObjectId id, int writing);
// Readability produced by core alongside a native queue, such as a synthetic UDP datagram.
void kernel_host_ready_input(struct Instance *instance, KernelObjectId id, int readable);

#endif
