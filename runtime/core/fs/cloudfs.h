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
    int (*blob_get)(void *ctx, const char *key, void *out, size_t cap, size_t *out_len);
    int (*blob_put)(void *ctx, const char *key, const void *data, size_t len);
} HostWorkspaceTransport;

typedef struct CloudChunk {
    uint32_t refcount;
    uint8_t dirty;       // modified in memory, not yet committed to remote
    uint8_t cow_frozen;  // shared with an in-flight commit cut; next write must copy
    uint8_t has_data;    // data buffer is materialized in memory
    uint8_t has_key;     // key holds valid tenant-salted SHA-256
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
    char ws_id[CLOUDFS_ID_MAX];
    char lease[CLOUDFS_ID_MAX];
    char memory_blob[CLOUDFS_KEY_LEN + 1];
    uint8_t salt[32];
    size_t salt_len;
    size_t chunk_size;
    uint64_t head_rev;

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

// Loads workspace head manifest from remote transport (lazy: chunks are fetched on read).
int kernel_cloudfs_load(KernelCloudFs *fs);

// In-memory chunked read/write/unlink/stat (0ms write-back; lazy read-through on cache miss).
int64_t kernel_cloudfs_write(KernelCloudFs *fs, const char *path, uint64_t offset, const void *data, size_t len);
int64_t kernel_cloudfs_read(KernelCloudFs *fs, const char *path, uint64_t offset, void *out, size_t len);
int kernel_cloudfs_unlink(KernelCloudFs *fs, const char *path);
int kernel_cloudfs_stat(KernelCloudFs *fs, const char *path, uint64_t *out_size, int *out_dirty);

// Two-phase crash-consistent commit:
// 1. O(1) COW cut of all dirty chunks under fs->lock.
// 2. Upload all dirty blobs + manifest blob to remote transport (atomic failure: remote untouched).
// 3. Atomic head_rev flip; on 409 Conflict (-LINUX_EEXIST), automatically forks a conflict branch
//    workspace, commits there, and writes its id to `conflict_ws_out` (if non-NULL).
// Returns 0 on normal commit, 1 if committed to an auto-forked conflict branch, or < 0 errno.
int kernel_cloudfs_commit(KernelCloudFs *fs, const char *memory_blob,
                          char *conflict_ws_out, size_t conflict_ws_cap);

#endif
