#ifndef ELF_RUNTIME_CORE_SHARED_PIPE_H
#define ELF_RUNTIME_CORE_SHARED_PIPE_H

#include "core/event/pipe.h"
#include "core/event/wake.h"
#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"

enum {
    KERNEL_PIPE_MIN_CAPACITY = 2u * KERNEL_PIPE_BUF,
    KERNEL_PIPE_PAGES = KERNEL_PIPE_MAX_CAPACITY / KERNEL_PIPE_BUF,
    KERNEL_PIPE_POOL_PAGES = HOST_PIPE_POOL_BYTES / KERNEL_PIPE_BUF, // the host's (instance_limits.h)
    KERNEL_PIPE_CHUNK_PAGES = 16, // 64 KiB per dynamic chunk
    KERNEL_PIPE_CHUNKS = KERNEL_PIPE_POOL_PAGES / KERNEL_PIPE_CHUNK_PAGES,
};
_Static_assert(KERNEL_PIPE_POOL_PAGES <= UINT16_MAX, "a pipe page index plus one must fit (KernelPipeData.spare)");
_Static_assert(KERNEL_PIPE_POOL_PAGES >= KERNEL_PIPE_PAGES && KERNEL_PIPE_POOL_PAGES % 64 == 0,
               "the pool holds a pipe of the largest capacity, in whole words of its map");

typedef struct {
    uint16_t page, begin, end;
} KernelPipeBuffer;

typedef struct {
    uint32_t used, capacity; // capacity of zero means the default
    uint16_t first, count;
    uint16_t spare; // a page the queue keeps for its next buffer, plus one (kernel_pipe_trim)
    KernelPipeBuffer buffers[KERNEL_PIPE_PAGES];
} KernelPipeData;

typedef struct {
    uint8_t *bytes;
    uint8_t **chunks; // optional on-demand 64 KiB chunk table (HOST_PIPE_POOL_DYNAMIC)
    uint64_t *occupied;
    uint32_t pages;
    uint32_t *committed_bytes;
    int (*commit)(void *, size_t);
} KernelPipeStorage;

static inline uint8_t *kernel_pipe_page_ptr(const KernelPipeStorage *storage, unsigned page) {
    if (storage->chunks) {
        uint8_t *chunk = __atomic_load_n(&storage->chunks[page / KERNEL_PIPE_CHUNK_PAGES], __ATOMIC_ACQUIRE);
        return chunk + (size_t)(page % KERNEL_PIPE_CHUNK_PAGES) * KERNEL_PIPE_BUF;
    }
    return storage->bytes + (size_t)page * KERNEL_PIPE_BUF;
}

static inline uint32_t kernel_pipe_data_capacity(const KernelPipeData *data) {
    return data->capacity ? data->capacity : KERNEL_PIPE_CAP;
}

static inline int kernel_pipe_data_full(const KernelPipeData *data) {
    return data->count >= kernel_pipe_data_capacity(data) / KERNEL_PIPE_BUF;
}

uint32_t kernel_pipe_write_ready(const KernelPipeData *data, int readers);

// Gives back the page the queue keeps: before its storage goes, or its capacity shrinks.
void kernel_pipe_trim(KernelPipeData *data, const KernelPipeStorage *storage);
int64_t kernel_pipe_take(KernelPipeData *data, const KernelPipeStorage *storage, int writers, void *out, size_t size);
int64_t kernel_pipe_put(KernelPipeData *data, const KernelPipeStorage *storage, int readers, const void *in, size_t size);
// splice's and tee's view of the queue: up to `size` bytes from `skip` bytes into it, left where
// they are (EAGAIN while there are writers and nothing past `skip`, 0 at the end); and the bytes a
// write may put in it now, in whole buffers (EAGAIN while it is full, EPIPE without readers).
int64_t kernel_pipe_peek(const KernelPipeData *data, const KernelPipeStorage *storage, int writers, void *out,
                         size_t size, size_t skip);
int64_t kernel_pipe_room(const KernelPipeData *data, int readers);
// Linux's link_pipe and splice_pipe_to_pipe on two queues their callers hold locked: up to `size`
// bytes from the front of `from` to the back of `to`, buffer by buffer with the bounds each has,
// copied, and taken from `from` too where `move`. Does not wait: -EPIPE without readers of `to`,
// 0 at the end of `from` (no writers), -EAGAIN while `from` is empty or `to` full.
int64_t kernel_pipe_link(KernelPipeData *from, const KernelPipeStorage *from_storage, int writers, KernelPipeData *to,
                         const KernelPipeStorage *to_storage, int readers, size_t size, int move);
// Adds one buffer with the given bounds to a queue that has room for it.
int kernel_pipe_append_buffer(KernelPipeData *data, const KernelPipeStorage *storage, uint16_t begin, uint16_t end,
                              const void *bytes);

// A pipe of the instance. Its own lock word (shared_pipe.c, "Locks") guards its queue, its counts
// and the records of its ends; the store's lock guards the slots.
typedef struct {
    _Alignas(64) _Atomic uint32_t lock; // on a line no other pipe's record shares
    uint64_t device, inode;
    uint64_t reader_opens, writer_opens;
    uint32_t readers, writers;
    uint32_t read_generation, write_generation;
    uint32_t generation; // Lifetime of the queue in this slot, independent of its open ends.
    uint32_t uid, gid; // The creator's filesystem credentials for an anonymous pipe.
    uint16_t anonymous, mode;
    uint32_t async_head; // Open descriptions with O_ASYNC, by instance end index.
    KernelPipeData data;
} KernelSharedFifo;

typedef struct {
    KernelObjectId id;
    uint32_t pipe; // index + 1 while its description exists
    unsigned flags;
    uint64_t writer_opens; // pipe->writer_opens at open time (for named FIFO POLLHUP semantics)
    uint8_t had_writer;    // 1 if anonymous pipe or a writer was already open when this end opened
    GuestFileAsync async;
    uint32_t async_next;
} KernelSharedFifoEnd;

typedef struct {
    _Atomic uint32_t lock; // the slots of pipes and ends, the pages reserved (shared_pipe.c, "Locks")
    uint32_t reserved_pages;
    uint32_t committed_bytes;                       // atomic (core/event/pipe.c)
    uint64_t occupied[KERNEL_PIPE_POOL_PAGES / 64]; // atomic (core/event/pipe.c)
    uint64_t anonymous_inode;
    // Bumped by a process of the instance that makes the first marker file of a host directory
    // mount (core/fs/hostfs.h): the others' hostfs look at the mount's root again.
    _Atomic uint32_t host_markers;
    // Stable per-slot counters. Reopening a FIFO must not reset a remote
    // subscription or broadcast to readers of an unrelated pipe.
    KernelWakePoint changed[KERNEL_INSTANCE_FIFOS];
    KERNEL_SLOT_POOL_STORAGE(end_pool, KERNEL_PIPE_ENDS);
    KERNEL_SLOT_POOL_STORAGE(pipe_pool, KERNEL_INSTANCE_FIFOS);
    KernelSharedFifoEnd ends[KERNEL_PIPE_ENDS];
    KernelSharedFifo pipes[KERNEL_INSTANCE_FIFOS];
} KernelSharedFifos;

typedef struct {
#ifdef HOST_PIPE_POOL_DYNAMIC
    uint8_t *chunks[KERNEL_PIPE_CHUNKS];
#else
    uint8_t bytes[KERNEL_PIPE_POOL_PAGES * KERNEL_PIPE_BUF];
#endif
} KernelPipePayloads;

struct Instance;
// The filesystem owns metadata and the name of a named FIFO. The queue only supplies I/O.
typedef struct KernelFifoInodeOps {
    int (*stat)(struct Instance *instance, KernelObjectId id, KernelStat *out);
    int (*statfs)(struct Instance *instance, KernelObjectId id, KernelStatfs *out);
    int (*chmod)(struct Instance *instance, KernelObjectId id, uint32_t mode);
    // uid, gid and mode (07777) as kernel_cred_may_chown decided them.
    int (*chown)(struct Instance *instance, KernelObjectId id, uint32_t uid, uint32_t gid, uint32_t mode);
} KernelFifoInodeOps;

int kernel_shared_pipe_pair(struct Instance *instance, uint32_t capacity, unsigned flags, uint32_t uid, uint32_t gid,
                            GuestFdResource ends[2]);
int kernel_shared_pipe_create(struct Instance *instance, GuestFdTable *files, uint64_t flags, uint32_t uid, uint32_t gid,
                              int fds[2]);
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_shared_pipe_snapshot_kind;
// Takes the filesystem's open-description hold, including on failure.
int kernel_shared_fifo_open(struct Instance *instance, KernelObjectId id, uint64_t device, uint64_t inode, unsigned flags,
                            const KernelBlockHooks *block, GuestFdResource *out);
// A FIFO that is a marker file of a host directory (core/fs/hostfs.h, refactor/29-host-files.md 2.4):
// the instance's pipe of the marker's dev and ino, whose stat is the marker's (`marker`, what stat of
// it said, with the guest's owner, type and mode). -LINUX_ENXIO without an instance.
int kernel_host_fifo_open(struct Instance *instance, const KernelStat *marker, unsigned flags,
                          const KernelBlockHooks *block, GuestFdResource *out);
int kernel_shared_fifo_file_id(const GuestFdResource *resource, KernelObjectId *id);
int kernel_shared_fifo_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);
void kernel_shared_fifo_reap(struct Instance *instance);
uint32_t kernel_shared_fifo_ready(struct Instance *instance, KernelObjectId id, uint32_t *read_generation,
                                  uint32_t *write_generation);
int kernel_shared_fifo_watch_source(struct Instance *instance, KernelObjectId end, KernelObjectId *source,
                                    unsigned *access, uint32_t *ready);
int kernel_shared_fifo_source_ready(struct Instance *instance, KernelObjectId source, uint32_t ready[2]);

#endif
