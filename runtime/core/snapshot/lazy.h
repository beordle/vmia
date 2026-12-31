#ifndef ELF_RUNTIME_CORE_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_CORE_SNAPSHOT_LAZY_H

// Host-independent lazy snapshot restore (refactor/11-snapshot.md, "惰性恢复").
//
// A snapshot's memory contents can be restored on demand from any random-access source
// (SnapshotSource: local file, object storage via HTTP Range, sandbox broker pipe, or memory
// buffer) on any host (Linux userfaultfd or PROT_NONE fallback, Windows PAGE_NOACCESS + VEH,
// macOS PROT_NONE + SIGSEGV/SIGBUS, or WebAssembly software checks).
//
// Core owns the missing-chunk table, SHA-256 verification, retries, prefetch ordering, and
// coordination with memory operations (munmap, mprotect, mremap, madvise, fork, execve). Each
// host supplies only its page-protection and atomic-fill primitives through SnapshotLazyOps.

#include "core/guest.h"
#include "core/host_sync.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SNAPSHOT_LAZY_DEFAULT_CHUNK = 256u * 1024u, // 256 KiB: 64 x86-64 pages, 16 aarch64 pages, 4 Win64 granules
    SNAPSHOT_LAZY_RETRIES = 3,
    SNAPSHOT_LAZY_CODEC_RAW = 0,
    SNAPSHOT_LAZY_CODEC_ZSTD = 1,
    SNAPSHOT_LAZY_CODEC_LZ4 = 2,
    SNAPSHOT_LAZY_CODEC_PACK = 3, // 0-byte content-addressed reference into mounted rootfs pack
};

// Built-in zero-dependency LZ4 raw block codec for SNAPSHOT_LAZY_CODEC_LZ4 (64 KiB page blocks)
// and built-in Zstd decompressor for SNAPSHOT_LAZY_CODEC_ZSTD (vendored third_party/zstd).
// Returns 0 on success (with compressed byte count in *out_len), or negative Linux errno.
int snapshot_lz4_compress(const void *src, size_t src_len, void *dst, size_t dst_cap, size_t *out_len);
int snapshot_lz4_decompress(const void *src, size_t src_len, void *dst, size_t dst_len);
int snapshot_zstd_decompress(const void *src, size_t src_len, void *dst, size_t dst_len);

// A random-access byte source for snapshot contents.
typedef struct SnapshotSource {
    uint64_t size;
    // Reads exactly `length` bytes starting at `offset` into `out`.
    // Error contract:
    //   - Transient (retried up to SNAPSHOT_LAZY_RETRIES): -LINUX_EIO, -LINUX_EAGAIN, -LINUX_ETIMEDOUT.
    //   - Permanent (fail immediately, no retry): -LINUX_ESTALE (ETag/version mismatch),
    //     -LINUX_EINVAL, -LINUX_ENOTSUP.
    int (*read)(void *context, uint64_t offset, size_t length, void *out);
    void *context;
} SnapshotSource;

// Host-independent fixed-size block cache wrapping any SnapshotSource (e.g. COS HTTP Range).
// Shared across parent and zero-pull forked children so a cold chunk faulted by one process is
// served from memory if another process (or snapshot drain) reads the same source range later.
enum {
    SNAPSHOT_BLOCK_CACHE_DEFAULT_BLOCK = 64u * 1024u,
    SNAPSHOT_BLOCK_CACHE_DEFAULT_SLOTS = 256u, // up to 16 MiB cached blocks
};

typedef struct SnapshotBlockCacheSlot {
    uint64_t block_idx;
    unsigned char *data;
    size_t valid;
    uint64_t stamp;
} SnapshotBlockCacheSlot;

// Any thread may read through it: `lock` guards the slots, and is not held while the backing source is
// read (two threads that miss the same block each read it).
typedef struct SnapshotBlockCache {
    KernelMutex lock;
    const SnapshotSource *backing;
    size_t block_size;
    size_t max_slots;
    SnapshotBlockCacheSlot *slots;
    uint64_t clock;
    uint64_t hits;
    uint64_t misses;
    SnapshotSource source; // pass &cache.source to SnapshotLazy / kernel_snapshot_restore_source
} SnapshotBlockCache;

int snapshot_block_cache_init(SnapshotBlockCache *cache, const SnapshotSource *backing,
                              size_t block_size, size_t max_slots);
void snapshot_block_cache_destroy(SnapshotBlockCache *cache);

// A source that remembers what is read through it, in order: which parts of a snapshot a restore and the
// program after it need, and when (tools/snapshot_slim.c --order lays the snapshot out so;
// refactor/43-lazy-snapshot-cos.md, section 5.2). Put it over a cache, not under it. Any thread may read
// through it. It stops remembering at SNAPSHOT_TRACE_MOST reads, or without memory for more.
enum { SNAPSHOT_TRACE_MOST = 1 << 20 };
typedef struct {
    uint64_t offset, length;
} SnapshotTraceRead;
typedef struct SnapshotSourceTrace {
    KernelMutex lock;
    const SnapshotSource *backing;
    SnapshotTraceRead *reads; // under `lock`, as the counts are
    size_t count, capacity;
    SnapshotSource source; // pass &trace.source on
} SnapshotSourceTrace;

void snapshot_source_trace_init(SnapshotSourceTrace *trace, const SnapshotSource *backing);
// Copies up to `most` reads from the `from`th on; returns how many.
size_t snapshot_source_trace_reads(SnapshotSourceTrace *trace, size_t from, SnapshotTraceRead *reads, size_t most);
void snapshot_source_trace_destroy(SnapshotSourceTrace *trace);

// Built-in in-memory SnapshotSource (wraps a byte buffer or mmap'd file).
typedef struct {
    const unsigned char *data;
    size_t size;
} SnapshotMemorySource;

void snapshot_source_memory_init(SnapshotSource *source, SnapshotMemorySource *backing,
                                 const void *data, size_t size);

// Built-in sub-range SnapshotSource (wraps `[base, base + size)` of a parent SnapshotSource, e.g.
// one SNAPSHOT_SESSION_MEMBER inside a multi-process session snapshot).
typedef struct {
    const SnapshotSource *parent;
    uint64_t base;
    uint64_t size;
} SnapshotSubSource;

void snapshot_source_sub_init(SnapshotSource *source, SnapshotSubSource *backing,
                              const SnapshotSource *parent, uint64_t base, uint64_t size);

// Host primitives for arming, filling and synchronizing lazy chunks.
typedef struct SnapshotLazyOps {
    // Optional engine/lazy lock. May be NULL on single-threaded hosts (e.g. Wasm).
    void (*lock)(void *host);
    void (*unlock)(void *host);
    // Optional condition wait/wake: `wait` sleeps with lock released until `wake` (or spuriously)
    // and returns with lock held. `wake` wakes all threads in `wait`.
    void (*wait)(void *host);
    void (*wake)(void *host);
    // Marks guest range [start, start + length) as inaccessible / monitored for faults.
    // Returns 0 or a negative Linux errno.
    int (*arm)(void *host, uint64_t start, size_t length, int shared);
    // Atomically populates guest memory [start, start + length) with `data` and sets its host
    // protection to `perms` (GUEST_READ | GUEST_WRITE | GUEST_EXEC).
    // Returns 0 or a negative Linux errno.
    int (*fill)(void *host, uint64_t start, size_t length, const void *data, unsigned perms, int shared);
    // Optional: whether all of [start, start + length) is known to be there, asked without the lock
    // once the chunks are armed. 0 is no answer: the chunks are looked at then.
    int (*loaded)(void *host, uint64_t start, size_t length);
    // Optional: restores permissions when a missing chunk is dropped without being filled.
    void (*unarm)(void *host, uint64_t start, size_t length, unsigned perms, int shared);
    // Optional: called when a chunk cannot be fetched or fails integrity checks after retries
    // while the guest is already running.
    void (*fatal)(void *host, uint64_t address, const char *reason);
    // Optional: pluggable decompressor for non-RAW chunks (e.g. SNAPSHOT_LAZY_CODEC_ZSTD).
    // Decompresses `src[0..src_len)` into `dst[0..dst_len)`. Returns 0 or negative Linux errno.
    int (*decompress)(void *host, uint8_t codec, const void *src, size_t src_len,
                      void *dst, size_t dst_len);
    // Whether a missing part of a shared mapping that nobody can write (GUEST_IMAGE_COPY) may stay missing while
    // the guest runs: whoever reads it, a thread or a forked child, waits for it, and never sees `fill` half done.
    // Otherwise it is loaded with the rest of the shared memory, before the guest runs.
    int lazy_images;
} SnapshotLazyOps;

typedef enum {
    SNAPSHOT_CHUNK_MISSING = 0,
    SNAPSHOT_CHUNK_FETCHING = 1,
    SNAPSHOT_CHUNK_READY = 2,
    SNAPSHOT_CHUNK_DROPPED = 3,
} SnapshotChunkState;

typedef struct SnapshotLazyChunk {
    uint64_t start;          // guest virtual address (page-aligned)
    uint64_t length;         // guest byte length (page-aligned, <= chunk_size)
    uint64_t source_offset;  // byte offset in SnapshotSource
    uint64_t stored_length;  // stored byte length in SnapshotSource (== length for RAW)
    uint8_t codec;           // SNAPSHOT_LAZY_CODEC_RAW / LZ4 / ZSTD
    uint8_t shared;          // nonzero if region is GUEST_SHARED
    uint8_t has_sha256;      // nonzero if sha256[] is populated and must be verified
    uint8_t state;           // SnapshotChunkState
    uint8_t priority;        // nonzero when requested by a fault/ready call
    uint8_t source_index;    // 0 = primary lazy->source; 1..SNAPSHOT_LAZY_MAX_BASES = lazy->bases[idx-1]
    uint8_t sha256[32];
} SnapshotLazyChunk;

enum { SNAPSHOT_LAZY_MAX_BASES = 8 };

// A source beside the primary one. The pagers of a process and of its forked children share it.
typedef struct {
    atomic_uint references;
    char *url;
    char *etag;
    SnapshotSource source;
    void *handle;
    void (*close)(void *handle);
    uint8_t local; // no snapshot, but something of this instance's (its root pack): never named in another snapshot
} SnapshotLazyBaseSource;

typedef struct {
    uint64_t chunks_total;
    uint64_t chunks_filled;
    uint64_t chunks_dropped;
    uint64_t fault_fills;
    uint64_t ready_fills;
    uint64_t prefetch_fills;
    uint64_t bg_fills;
    uint64_t source_reads;
    uint64_t source_bytes;
    uint64_t retries;
    uint64_t errors;
} SnapshotLazyStats;

// Pluggable prefetch decision policy (43-lazy-snapshot-cos.md, section 7).
// NULL policy = pure on-demand single-chunk fetch.
typedef struct SnapshotPrefetchPolicy {
    // Called after a demand fault at [fault_start, fault_end). Returns how many extra adjacent
    // bytes to coalesce/prefetch in one Range request (0 = none).
    uint64_t (*on_fault)(void *context, uint64_t fault_start, uint64_t fault_end,
                         const SnapshotLazyStats *stats);
    void *context;
} SnapshotPrefetchPolicy;

// Pluggable memory/RSS budget policy (43-lazy-snapshot-cos.md, section 7).
// NULL policy = unlimited.
typedef struct SnapshotBudgetPolicy {
    // Returns nonzero if prefetching `bytes` more is permitted under current budget.
    int (*allow_prefetch)(void *context, uint64_t bytes, const SnapshotLazyStats *stats);
    void *context;
} SnapshotBudgetPolicy;

// Built-in adaptive sequential neighbor-chunk prefetch policy.
typedef struct SnapshotSequentialPrefetch {
    uint64_t max_window;     // cap per prefetch burst (e.g. 1 MiB)
    uint64_t current_window; // grows on sequential faults, shrinks on random jumps
    uint64_t last_end;       // end of previous faulted chunk
} SnapshotSequentialPrefetch;

void snapshot_prefetch_sequential_init(SnapshotSequentialPrefetch *state, uint64_t max_window,
                                       SnapshotPrefetchPolicy *out_policy);

// Built-in byte-budget policy: stops speculative/background prefetch once source_bytes >= max_bytes.
typedef struct SnapshotByteBudget {
    uint64_t max_bytes;
} SnapshotByteBudget;

void snapshot_budget_bytes_init(SnapshotByteBudget *state, uint64_t max_bytes,
                                SnapshotBudgetPolicy *out_policy);

typedef struct SnapshotLazy {
    const SnapshotSource *source;
    const SnapshotLazyOps *ops;
    void *host;
    const GuestMemory *memory; // consulted for current region permissions on fill
    size_t chunk_size;         // max bytes per chunk (power of two, >= page_size)
    SnapshotLazyChunk *chunks; // sorted ascending by start, non-overlapping
    size_t count;
    size_t capacity;
    atomic_size_t missing_count; // lock-free fast-path indicator
    int armed;
    int stopped;
    const SnapshotPrefetchPolicy *prefetch; // optional pluggable prefetch policy
    const SnapshotBudgetPolicy *budget;     // optional pluggable RSS/byte budget policy
    char *primary_url;                      // optional remote URL of source_index 0 (for an incremental save)
    char *primary_etag;                     // optional ETag of source_index 0
    SnapshotLazyBaseSource *bases[SNAPSHOT_LAZY_MAX_BASES];
    unsigned base_count;
    void (*on_drained)(void *context); // optional callback fired once when missing_count reaches 0
    void *on_drained_ctx;
    atomic_int drained_notified;
    SnapshotLazyStats stats;
} SnapshotLazy;

// Records the remote URL/ETag of primary source (source_index 0), by which an incremental snapshot
// (KernelSnapshotSave.incremental) names what this instance has not loaded (SNAPSHOT_BASE_REF, SNAPSHOT_PAGE_REF).
int snapshot_lazy_set_primary_ref(SnapshotLazy *lazy, const char *url, const char *etag);

// Adds an external base SnapshotSource (from SNAPSHOT_BASE_REF) and returns its source_index (1..N)
// or a negative Linux errno. `close(handle)`, when non-NULL, is called once this pager
// and those forked from it are destroyed.
int snapshot_lazy_add_base(SnapshotLazy *lazy, const char *url, const char *etag,
                           const SnapshotSource *source, void *handle, void (*close)(void *handle));
// The same of a source that is no snapshot, but this instance's own, under `name`.
int snapshot_lazy_add_local(SnapshotLazy *lazy, const char *name, const SnapshotSource *source);

// Registers a guest range backed by a specific source_index (0 = primary, 1..N = base).
int snapshot_lazy_add_from(SnapshotLazy *lazy, uint8_t source_index, uint64_t start, uint64_t length,
                           uint64_t source_offset, uint64_t stored_length,
                           uint8_t codec, int shared, const uint8_t sha256[32]);

// What a save needs of memory that is not here yet: the chunk, where its stored bytes are, and the
// address and version of that place where a snapshot may name it (else NULL: it has none, or is this
// instance's own).
typedef struct {
    SnapshotLazyChunk chunk;
    SnapshotSource source;
    int local;
    const char *url, *etag;
} SnapshotLazyMissing;

// Every chunk that has not been loaded, in the order of their addresses (malloc'd; the caller frees it), once
// those being loaded are there. A service thread may load some of them afterwards: while the guest is held,
// what they hold is still what is stored.
int snapshot_lazy_missing(SnapshotLazy *lazy, SnapshotLazyMissing **missing, size_t *count);

// Attaches optional pluggable prefetch and/or budget policies (either may be NULL).
void snapshot_lazy_set_policies(SnapshotLazy *lazy, const SnapshotPrefetchPolicy *prefetch,
                                const SnapshotBudgetPolicy *budget);

// Attaches a one-shot callback invoked (outside the lazy lock) once all missing chunks have been
// filled (used by Post-copy clients to send OP_DONE and release the source deterministically).
void snapshot_lazy_set_on_drained(SnapshotLazy *lazy, void (*callback)(void *context), void *context);

// Initializes a lazy restore controller. `chunk_size` == 0 uses SNAPSHOT_LAZY_DEFAULT_CHUNK.
void snapshot_lazy_init(SnapshotLazy *lazy, const GuestMemory *memory,
                        const SnapshotSource *source, const SnapshotLazyOps *ops, void *host,
                        size_t chunk_size);
void snapshot_lazy_destroy(SnapshotLazy *lazy);

// Lock-free fast check: nonzero while at least one chunk is still missing or being fetched.
static inline int snapshot_lazy_active(const SnapshotLazy *lazy) {
    return lazy && atomic_load_explicit(&lazy->missing_count, memory_order_acquire) != 0;
}

// Registers a guest memory range [start, start + length) backed by `source` starting at
// `source_offset`. Large runs are automatically split into `chunk_size` pieces (for RAW codec).
// When `sha256` is non-NULL, the whole range must be <= chunk_size and its uncompressed bytes
// are verified against `sha256` on fill. Returns 0 or a negative Linux errno.
int snapshot_lazy_add(SnapshotLazy *lazy, uint64_t start, uint64_t length,
                      uint64_t source_offset, uint64_t stored_length,
                      uint8_t codec, int shared, const uint8_t sha256[32]);

// Arms all currently missing chunks via ops->arm. Returns 0 or a negative Linux errno.
int snapshot_lazy_arm_all(SnapshotLazy *lazy);

// Eagerly fills the chunks covering each guest address in `addresses[0..count)` (e.g. thread PCs,
// stack windows, TLS, vDSO, brk) before guest execution begins. Returns 0 or a negative Linux errno.
int snapshot_lazy_prefetch(SnapshotLazy *lazy, const uint64_t *addresses, size_t count);

// Fetches a contiguous source byte range [file_start, file_end) in ONE single source->read()
// call (1 HTTP Range RTT) and populates every MISSING chunk whose payload lies inside that range.
// Returns the number of chunks filled (>= 0), or a negative Linux errno.
int snapshot_lazy_prefetch_source_range(SnapshotLazy *lazy, uint64_t file_start, uint64_t file_end);

// Populates every MISSING chunk whose payload lies inside [range_start, range_end) using bytes
// already fetched in `buf` covering [buf_start, buf_end) (0 extra I/O).
int snapshot_lazy_fill_from_buffer(SnapshotLazy *lazy, const unsigned char *buf,
                                   uint64_t buf_start, uint64_t buf_end,
                                   uint64_t range_start, uint64_t range_end);

// Called by a host fault handler when a guest or core access faults at `address`.
// Returns:
//   1  if `address` belonged to a missing chunk (now filled; caller retries the instruction),
//   0  if `address` is not covered by any missing chunk (caller passes to watch/guest fault),
//  <0  on fatal read/verification/fill error.
int snapshot_lazy_fault(SnapshotLazy *lazy, uint64_t address);
// Returns 1 if `address` belongs to a chunk already in SNAPSHOT_CHUNK_READY (e.g. filled by another
// thread while this thread's fault was in flight), else 0.
int snapshot_lazy_chunk_ready(SnapshotLazy *lazy, uint64_t address);

// Ensures every missing chunk overlapping [start, start + size) is filled before a host syscall
// accesses guest memory directly. Returns 0 or a negative Linux errno.
int snapshot_lazy_ready(SnapshotLazy *lazy, uint64_t start, size_t size);

// Removes or trims any missing chunks overlapping [start, start + size) when guest memory is
// unmapped or discarded (munmap, MAP_FIXED replacement, madvise MADV_DONTNEED).
void snapshot_lazy_drop(SnapshotLazy *lazy, uint64_t start, uint64_t size);

// Drops all remaining missing chunks (e.g. on execve).
void snapshot_lazy_drop_all(SnapshotLazy *lazy);

// Zero-pull fork: clones only the remaining MISSING chunk metadata descriptors from `src` into
// `dst` (pointing at the same SnapshotSource, 0 bytes fetched) for ranges present in `child_memory`
// (excluding MADV_DONTFORK and MADV_WIPEONFORK regions). Returns 1 if `dst` has missing chunks
// (caller should set child_memory->lazy = dst), 0 if nothing remains lazy, or negative errno.
int snapshot_lazy_fork(SnapshotLazy *dst, SnapshotLazy *src, const GuestMemory *child_memory,
                       const SnapshotLazyOps *ops, void *host);

// Re-arms any still-missing chunks overlapping [start, start + size) after mm_protect changes
// host page permissions.
void snapshot_lazy_rearm(SnapshotLazy *lazy, uint64_t start, uint64_t size);

// Fills all remaining missing chunks (e.g. before fork or taking another snapshot).
// Returns 0 or a negative Linux errno.
int snapshot_lazy_drain(SnapshotLazy *lazy);

// Processes one pending missing chunk (prioritizing demand chunks, then sequential background
// prefetch). Intended to be called in a loop by a background service thread.
// Returns 1 if a chunk was filled, 0 if no missing chunks remain (or stopped), or < 0 on error.
int snapshot_lazy_step(SnapshotLazy *lazy);

// Signals background workers calling snapshot_lazy_step to stop.
void snapshot_lazy_stop(SnapshotLazy *lazy);

#endif
