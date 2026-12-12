#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_H

// Transactional Copy-on-Write Workspace filesystem (refactor/46-workspace-cloudfs.md).
//
// Pure core/ semantics (zero host headers):
// - Fixed-size chunking (default 1 MiB) with tenant-salted SHA-256 CAS keys (prevents cross-tenant
//   deduplication oracle while preserving per-tenant deduplication and immutable caching).
// - O(1) COW snapshot cut under mutex so concurrent writers never tear an in-flight upload.
// - Two-phase crash-consistent commit: upload all immutable blobs first, then atomically flip
//   head_rev in metadata with optimistic locking (head_rev + lease_token).
// - Automatic 409 Conflict handling: forks an isolated conflict branch so offline edits are never
//   lost and remote state is never overwritten.

#include "../host_sync.h"

#include <stddef.h>
#include <stdint.h>

enum {
    CLOUDFS_DEFAULT_CHUNK_SIZE = 1024u * 1024u, // 1 MiB
    CLOUDFS_KEY_LEN = 64,                        // 64 lowercase hex chars
    CLOUDFS_ID_MAX = 96,
    CLOUDFS_PATH_MAX = 256,
};

// Host primitive 1: local persistent block cache (OPFS -> IndexedDB -> Memory on Browser;
// $VMIA_HOME/cache/blobs/ on macOS/Linux/Windows; PSRAM/Flash on ESP32).
// Entries pinned with pinned_dirty=1 MUST NOT be evicted by LRU until unpin() is called.
typedef struct {
    void *ctx;
    int (*get)(void *ctx, const char *key, void *out, size_t cap, size_t *out_len);
    int (*put)(void *ctx, const char *key, const void *data, size_t len, int pinned_dirty);
    void (*unpin)(void *ctx, const char *key);
} HostLocalCache;

typedef enum {
    CLOUDFS_SYNC_EXPLICIT = 0,  // Edge weak network: instant COW cut + rsync-style resumable push
    CLOUDFS_SYNC_WRITEBACK = 1, // Cloud intranet: dual-watermark backpressure + background flush
} CloudSyncMode;

typedef struct CloudCommitJob CloudCommitJob;

// One immutable proposal. A unique attempt names one authenticated destination.
// The coordinator publishes both blobs at base_rev + 1 or durably cancels the attempt.
typedef struct {
    char ws_id[CLOUDFS_ID_MAX], attempt[CLOUDFS_ID_MAX];
    uint64_t base_rev, manifest_len;
    char manifest[CLOUDFS_KEY_LEN + 1], memory[CLOUDFS_KEY_LEN + 1];
} CloudHandoff;

typedef enum { CLOUD_QUERY, CLOUD_TRANSFER, CLOUD_CANCEL } CloudRequest;
typedef enum { CLOUD_UNDECIDED, CLOUD_KEEP_SOURCE, CLOUD_USE_TARGET } CloudDecision;
typedef enum {
    CLOUD_ACTIVE, CLOUD_FROZEN, CLOUD_PREPARING, CLOUD_OFFERED, CLOUD_STANDBY, CLOUD_STAGED, CLOUD_RETIRED
} CloudPhase;

// Coordinator-side transition. The host authenticates the exact target (one live claimant per
// attempt), verifies durable blobs, and locks the workspace head and (workspace, attempt) row in
// one transaction. Persist both changes before acknowledging. Never recycle a lease or attempt.
// Receipt rows start zeroed and must survive retries. Do not send these records to clients.
typedef struct {
    char id[CLOUDFS_ID_MAX], lease[CLOUDFS_ID_MAX];
    uint64_t rev;
    char manifest_key[CLOUDFS_KEY_LEN + 1], memory_blob[CLOUDFS_KEY_LEN + 1];
} CloudHead;
typedef struct {
    CloudHandoff offer;
    CloudDecision decision;
    char owner[CLOUDFS_ID_MAX];
} CloudReceipt;

int kernel_cloudfs_decide(CloudHead *head, CloudReceipt *receipt, const CloudHandoff *offer, CloudRequest request,
                          const char *source_lease, const char *fresh_lease, CloudDecision *decision,
                          char grant[CLOUDFS_ID_MAX]);

// Host primitive 2: remote CAS blob & atomic workspace manifest transport (R2 + D1 Worker).
typedef struct {
    void *ctx;
    // Fetch current workspace head_rev, optional memory_blob key, and manifest payload.
    int (*manifest_get)(void *ctx, const char *ws_id, uint64_t *out_rev,
                        char out_mem_blob[CLOUDFS_KEY_LEN + 1],
                        char *out_manifest, size_t cap, size_t *out_len);
    // Atomically flip workspace head_rev from base_rev -> base_rev+1 if lease matches.
    // Returns 0 on success, -LINUX_EEXIST on 409 Conflict (head_rev/lease mismatch), or < 0 errno.
    int (*manifest_commit)(void *ctx, const char *ws_id, uint64_t base_rev, const char *lease,
                           const char *manifest_key, const char *memory_blob, uint64_t *out_new_rev);
    // O(1) workspace fork from (src_ws_id, src_rev); writes new workspace id and lease token.
    int (*workspace_fork)(void *ctx, const char *src_ws_id, uint64_t src_rev,
                          char *out_new_ws, size_t new_ws_cap,
                          char *out_lease, size_t lease_cap);
    // Optional batch dedup probe (POST /api/blobs/have): sets out_have[i] = 1 if remote has keys[i].
    int (*blobs_have)(void *ctx, const char *const *keys, size_t count, uint8_t *out_have);
    int (*blob_get)(void *ctx, const char *key, void *out, size_t cap, size_t *out_len);
    int (*blob_put)(void *ctx, const char *key, const void *data, size_t len);
    // Optional durable transaction, serialized with manifest_commit. Compare the entire proposal
    // and current source lease. A transfer atomically advances head and invalidates the old lease.
    // Cancel records a permanent tombstone. Retries only report the durable outcome. A NULL lease
    // is an authenticated target query. Only the current winner may receive a live grant, scoped
    // to this exact attempt/revision. Delayed or superseded claims must fail closed.
    int (*handoff)(void *ctx, const CloudHandoff *proposal, CloudRequest request, const char *source_lease,
                   CloudDecision *decision, char grant[CLOUDFS_ID_MAX]);
} HostWorkspaceTransport;

typedef struct CloudChunk {
    uint32_t refcount;
    uint8_t dirty;       // modified in memory, not yet committed to remote
    uint8_t cow_frozen;  // shared with an in-flight commit cut; next write must copy
    uint8_t has_data;    // data buffer is materialized in memory
    uint8_t has_key;     // key holds valid tenant-salted SHA-256
    uint64_t last_access;
    char key[CLOUDFS_KEY_LEN + 1];
    size_t len;
    uint8_t *data;
} CloudChunk;

typedef struct {
    char path[CLOUDFS_PATH_MAX];
    uint64_t size;
    uint64_t write_gen;  // bumped on every write/truncate to detect post-cut mutations
    uint8_t deleted;
    size_t chunk_count;
    size_t chunk_cap;
    CloudChunk **chunks;
} CloudFile;

typedef struct KernelCloudFs {
    KernelMutex lock;
    CloudPhase phase;
    unsigned writers;
    int committing, resolving;
    CloudHandoff offer;
    char ws_id[CLOUDFS_ID_MAX];
    char lease[CLOUDFS_ID_MAX];
    char memory_blob[CLOUDFS_KEY_LEN + 1];
    uint8_t salt[32];
    size_t salt_len;
    size_t chunk_size;
    uint64_t head_rev;
    CloudSyncMode sync_mode;
    uint64_t dirty_soft_bytes; // WRITEBACK: trigger async flush above this threshold
    uint64_t dirty_hard_bytes; // WRITEBACK: backpressure (-LINUX_EAGAIN) above this threshold
    uint64_t dirty_bytes;      // current uncommitted dirty byte count
    uint64_t clean_mem_limit;  // max RAM for clean materialized chunks (0 = unlimited; default 64 MiB)
    uint64_t clean_mem_bytes;  // current RAM held by clean materialized chunks
    uint64_t virtual_quota;    // virtual statfs capacity (default 1 PiB)
    uint64_t access_seq;       // monotonic LRU clock for clean-chunk eviction

    HostLocalCache cache;
    int has_cache;
    HostWorkspaceTransport transport;
    int has_transport;

    CloudFile *files;
    size_t file_count;
    size_t file_cap;
} KernelCloudFs;

// Computes tenant-salted hex key: SHA-256(salt || 0x00 || data).
void kernel_cloudfs_blob_key(const uint8_t *salt, size_t salt_len, const void *data, size_t len,
                             char out_hex[CLOUDFS_KEY_LEN + 1]);

int kernel_cloudfs_init(KernelCloudFs *fs, const char *ws_id, const char *lease,
                        const uint8_t *tenant_salt, size_t salt_len, size_t chunk_size,
                        const HostLocalCache *cache, const HostWorkspaceTransport *transport);
void kernel_cloudfs_destroy(KernelCloudFs *fs);

// The caller stops all guest writers before freeze, then captures the memory image while frozen.
// Failures before a proposal exists can thaw locally. After prepare only a durable decision can
// reactivate either side. Stage on a fresh instance initialized without a lease. Keep the guest
// paused until resolve returns 0. -EAGAIN/errors keep it paused, -ESTALE retires a losing side.
int kernel_cloudfs_freeze(KernelCloudFs *fs);
int kernel_cloudfs_thaw(KernelCloudFs *fs);
int kernel_cloudfs_prepare(KernelCloudFs *fs, const char *attempt, const void *memory, size_t size,
                           CloudHandoff *offer);
int kernel_cloudfs_stage(KernelCloudFs *fs, const CloudHandoff *offer, const void *memory, size_t size);
int kernel_cloudfs_resolve(KernelCloudFs *fs, CloudRequest request);

// Loads workspace head manifest from remote transport (lazy: chunks are fetched on read).
int kernel_cloudfs_load(KernelCloudFs *fs);

// In-memory chunked read/write/unlink/stat (0ms write-back; lazy read-through on cache miss).
int64_t kernel_cloudfs_write(KernelCloudFs *fs, const char *path, uint64_t offset, const void *data, size_t len);
int64_t kernel_cloudfs_read(KernelCloudFs *fs, const char *path, uint64_t offset, void *out, size_t len);
int kernel_cloudfs_unlink(KernelCloudFs *fs, const char *path);
int kernel_cloudfs_stat(KernelCloudFs *fs, const char *path, uint64_t *out_size, int *out_dirty);

// Configures clean-chunk RAM window (for virtually infinite disks) and virtual statfs quota.
void kernel_cloudfs_set_memory_limit(KernelCloudFs *fs, uint64_t clean_mem_limit_bytes);
void kernel_cloudfs_set_quota(KernelCloudFs *fs, uint64_t virtual_quota_bytes);
void kernel_cloudfs_statfs(KernelCloudFs *fs, uint64_t *out_total_bytes,
                           uint64_t *out_used_bytes, uint64_t *out_avail_bytes);

// Configures sync mode and optional dual-watermark backpressure thresholds (WRITEBACK mode).
void kernel_cloudfs_set_sync_mode(KernelCloudFs *fs, CloudSyncMode mode,
                                  uint64_t dirty_soft_bytes, uint64_t dirty_hard_bytes);

// Returns current dirty byte count; returns 1 if WRITEBACK soft watermark is exceeded, 0 otherwise.
int kernel_cloudfs_dirty_status(KernelCloudFs *fs, uint64_t *out_dirty_bytes);

// Rsync-style two-stage asynchronous commit:
// Stage 1: O(1) COW cut + local hash/pin + optional batch blobs_have dedup. Returns immediately.
int kernel_cloudfs_cut_commit(KernelCloudFs *fs, const char *memory_blob, CloudCommitJob **out_job);
// Stage 2: Uploads up to `max_chunks` missing blobs (0 = all). Resumable after transient errors.
// Returns: 2 = more chunks remain, 0 = committed cleanly, 1 = committed to auto-forked conflict ws, < 0 = error.
int kernel_cloudfs_push_step(KernelCloudFs *fs, CloudCommitJob *job, size_t max_chunks,
                             char *conflict_ws_out, size_t conflict_ws_cap);
void kernel_cloudfs_job_progress(const CloudCommitJob *job, uint64_t *uploaded_bytes, uint64_t *total_bytes,
                                 size_t *uploaded_chunks, size_t *total_chunks);
void kernel_cloudfs_job_free(CloudCommitJob *job);

// Convenience synchronous wrapper: cut_commit + push_step(all) + job_free.
int kernel_cloudfs_commit(KernelCloudFs *fs, const char *memory_blob,
                          char *conflict_ws_out, size_t conflict_ws_cap);

#endif
