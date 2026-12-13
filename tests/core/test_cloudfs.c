// Transactional Copy-on-Write Workspace filesystem tests (core/fs/cloudfs.h):
// - Tenant-salted CAS key isolation (prevents cross-tenant deduplication oracle)
// - Multi-chunk write/read & partial overwrite (only dirty chunks re-uploaded)
// - Crash-consistent partial-upload failure (remote head_rev untouched)
// - 409 Conflict auto-fork (preserves both remote and local offline edits)
// - Memory blob strong binding to workspace rev & zero ASan leaks

#include "core/fs/cloudfs.h"
#include "core/linux_errno.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char key[CLOUDFS_KEY_LEN + 1];
    uint8_t *data;
    size_t len;
    int pinned;
} MockBlob;

typedef CloudHead MockWorkspace;

typedef struct {
    MockBlob blobs[256];
    size_t nblobs;
    MockWorkspace ws[16];
    size_t nws;
    int fail_put_after; // if > 0, fail blob_put when put_calls == fail_put_after
    int put_calls;
    int get_calls;
    int cache_hits;
    CloudReceipt receipt;
    int offline, lose_ack;
} MockCloud;

static MockBlob *find_blob(MockCloud *m, const char *key) {
    for (size_t i = 0; i < m->nblobs; ++i)
        if (strcmp(m->blobs[i].key, key) == 0) return &m->blobs[i];
    return NULL;
}

static MockWorkspace *find_ws(MockCloud *m, const char *id) {
    for (size_t i = 0; i < m->nws; ++i)
        if (strcmp(m->ws[i].id, id) == 0) return &m->ws[i];
    return NULL;
}

static void mock_cloud_free(MockCloud *m) {
    for (size_t i = 0; i < m->nblobs; ++i) free(m->blobs[i].data);
    memset(m, 0, sizeof(*m));
}

static int mock_blobs_have(void *ctx, const char *const *keys, size_t count, uint8_t *out_have) {
    MockCloud *m = ctx;
    for (size_t i = 0; i < count; ++i) out_have[i] = find_blob(m, keys[i]) ? 1 : 0;
    return 0;
}

static int mock_blob_put(void *ctx, const char *key, const void *data, size_t len) {
    MockCloud *m = ctx;
    m->put_calls++;
    if (m->fail_put_after > 0 && m->put_calls == m->fail_put_after) return -LINUX_EIO;
    if (find_blob(m, key)) return 0; // immutable CAS dedup
    if (m->nblobs >= 256) return -LINUX_ENOSPC;
    MockBlob *b = &m->blobs[m->nblobs++];
    memcpy(b->key, key, CLOUDFS_KEY_LEN + 1);
    b->data = len ? malloc(len) : NULL;
    if (len && !b->data) return -LINUX_ENOMEM;
    if (len) memcpy(b->data, data, len);
    b->len = len;
    return 0;
}

static int mock_blob_get(void *ctx, const char *key, void *out, size_t cap, size_t *out_len) {
    MockCloud *m = ctx;
    m->get_calls++;
    MockBlob *b = find_blob(m, key);
    if (!b) return -LINUX_ENOENT;
    if (b->len > cap) return -LINUX_EINVAL;
    if (b->len) memcpy(out, b->data, b->len);
    *out_len = b->len;
    return 0;
}

static int mock_manifest_get(void *ctx, const char *ws_id, uint64_t *out_rev,
                             char out_mem_blob[CLOUDFS_KEY_LEN + 1],
                             char *out_manifest, size_t cap, size_t *out_len) {
    MockCloud *m = ctx;
    MockWorkspace *w = find_ws(m, ws_id);
    if (!w) return -LINUX_ENOENT;
    *out_rev = w->rev;
    memcpy(out_mem_blob, w->memory_blob, CLOUDFS_KEY_LEN + 1);
    if (!w->manifest_key[0]) { *out_len = 0; return 0; }
    MockBlob *b = find_blob(m, w->manifest_key);
    if (!b || b->len > cap) return -LINUX_EIO;
    memcpy(out_manifest, b->data, b->len);
    *out_len = b->len;
    return 0;
}

static int mock_manifest_commit(void *ctx, const char *ws_id, uint64_t base_rev, const char *lease,
                                const char *manifest_key, const char *memory_blob, uint64_t *out_new_rev) {
    MockCloud *m = ctx;
    MockWorkspace *w = find_ws(m, ws_id);
    if (!w) return -LINUX_ENOENT;
    if (w->rev != base_rev || strcmp(w->lease, lease) != 0) return -LINUX_EEXIST; // 409 Conflict
    w->rev++;
    memcpy(w->manifest_key, manifest_key, CLOUDFS_KEY_LEN + 1);
    if (memory_blob) snprintf(w->memory_blob, sizeof(w->memory_blob), "%s", memory_blob);
    *out_new_rev = w->rev;
    return 0;
}

static int mock_workspace_fork(void *ctx, const char *src_ws_id, uint64_t src_rev,
                               char *out_new_ws, size_t new_ws_cap,
                               char *out_lease, size_t lease_cap) {
    MockCloud *m = ctx;
    MockWorkspace *src = find_ws(m, src_ws_id);
    if (!src || m->nws >= 16) return -LINUX_EINVAL;
    MockWorkspace *dst = &m->ws[m->nws++];
    memset(dst, 0, sizeof(*dst));
    snprintf(dst->id, sizeof(dst->id), "%s-conflict-%zu", src_ws_id, m->nws);
    snprintf(dst->lease, sizeof(dst->lease), "lease-fork-%zu", m->nws);
    dst->rev = src_rev;
    memcpy(dst->manifest_key, src->manifest_key, CLOUDFS_KEY_LEN + 1);
    snprintf(out_new_ws, new_ws_cap, "%s", dst->id);
    snprintf(out_lease, lease_cap, "%s", dst->lease);
    return 0;
}

typedef struct {
    MockBlob items[64];
    size_t count;
} MockCache;

static void mock_cache_free(MockCache *c) {
    for (size_t i = 0; i < c->count; ++i) free(c->items[i].data);
    memset(c, 0, sizeof(*c));
}

static int cache_get(void *ctx, const char *key, void *out, size_t cap, size_t *out_len) {
    MockCache *c = ctx;
    for (size_t i = 0; i < c->count; ++i) {
        if (strcmp(c->items[i].key, key) == 0 && c->items[i].len <= cap) {
            if (c->items[i].len) memcpy(out, c->items[i].data, c->items[i].len);
            *out_len = c->items[i].len;
            return 0;
        }
    }
    return -LINUX_ENOENT;
}

static int cache_put(void *ctx, const char *key, const void *data, size_t len, int pinned_dirty) {
    MockCache *c = ctx;
    for (size_t i = 0; i < c->count; ++i) {
        if (strcmp(c->items[i].key, key) == 0) {
            if (pinned_dirty) c->items[i].pinned = 1;
            return 0;
        }
    }
    if (c->count >= 64) return -LINUX_ENOSPC;
    MockBlob *b = &c->items[c->count++];
    memcpy(b->key, key, CLOUDFS_KEY_LEN + 1);
    b->data = len ? malloc(len) : NULL;
    if (len && !b->data) return -LINUX_ENOMEM;
    if (len) memcpy(b->data, data, len);
    b->len = len;
    b->pinned = pinned_dirty;
    return 0;
}

static void cache_unpin(void *ctx, const char *key) {
    MockCache *c = ctx;
    for (size_t i = 0; i < c->count; ++i)
        if (strcmp(c->items[i].key, key) == 0) c->items[i].pinned = 0;
}

static void test_tenant_salt_isolation(void) {
    char k1[CLOUDFS_KEY_LEN + 1], k2[CLOUDFS_KEY_LEN + 1];
    kernel_cloudfs_blob_key((const uint8_t *)"tenant-A", 8, "secret", 6, k1);
    kernel_cloudfs_blob_key((const uint8_t *)"tenant-B", 8, "secret", 6, k2);
    CHECK(strcmp(k1, k2) != 0);
}

static void test_commit_crash_and_conflict_fork(void) {
    MockCloud cloud;
    memset(&cloud, 0, sizeof(cloud));
    MockWorkspace *w0 = &cloud.ws[cloud.nws++];
    snprintf(w0->id, sizeof(w0->id), "ws-main");
    snprintf(w0->lease, sizeof(w0->lease), "lease-1");
    w0->rev = 0;

    MockCache cache;
    memset(&cache, 0, sizeof(cache));

    HostLocalCache hcache = {&cache, cache_get, cache_put, cache_unpin};
    HostWorkspaceTransport htrans = {
        &cloud, mock_manifest_get, mock_manifest_commit, mock_workspace_fork, mock_blobs_have, mock_blob_get, mock_blob_put, NULL,
    };

    KernelCloudFs fs;
    CHECK_EQ(kernel_cloudfs_init(&fs, "ws-main", "lease-1", (const uint8_t *)"saltA", 5, 4096, &hcache, &htrans), 0);

    // 1. Write 10 KiB across 3 chunks (4096 + 4096 + 2048) and commit -> rev=1
    uint8_t payload[10240];
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)((i * 37u) & 0xffu);
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/big.bin", 0, payload, sizeof(payload)), (int64_t)sizeof(payload));
    CHECK_EQ(kernel_cloudfs_commit(&fs, "deadbeef00000000000000000000000000000000000000000000000000000001", NULL, 0), 0);
    CHECK_EQ(fs.head_rev, 1u);
    // All committed chunks unpinned in local cache
    for (size_t i = 0; i < cache.count; ++i) CHECK_EQ(cache.items[i].pinned, 0);

    // 2. Partial overwrite of 1 byte in chunk 1 + simulate crash on blob_put -> remote stays at rev=1!
    uint8_t b = 0x99;
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/big.bin", 5000, &b, 1), 1);
    cloud.put_calls = 0;
    cloud.fail_put_after = 1; // fail the dirty chunk upload
    CHECK(kernel_cloudfs_commit(&fs, NULL, NULL, 0) < 0);
    CHECK_EQ(cloud.ws[0].rev, 1u); // crash-consistent: remote head_rev untouched!

    // Fresh client loading ws-main sees intact rev=1 bytes and bound memory_blob
    KernelCloudFs reader;
    CHECK_EQ(kernel_cloudfs_init(&reader, "ws-main", "lease-r", (const uint8_t *)"saltA", 5, 4096, NULL, &htrans), 0);
    CHECK_EQ(kernel_cloudfs_load(&reader), 0);
    CHECK_EQ(reader.head_rev, 1u);
    CHECK(strcmp(reader.memory_blob, "deadbeef00000000000000000000000000000000000000000000000000000001") == 0);
    uint8_t got[10240];
    CHECK_EQ(kernel_cloudfs_read(&reader, "/drive/big.bin", 0, got, sizeof(got)), (int64_t)sizeof(got));
    CHECK(memcmp(got, payload, sizeof(payload)) == 0);
    kernel_cloudfs_destroy(&reader);

    // 3. Simulate another device advancing ws-main to rev=2 -> local commit hits 409 and auto-forks!
    cloud.fail_put_after = 0;
    cloud.ws[0].rev = 2;
    char conflict_ws[CLOUDFS_ID_MAX];
    memset(conflict_ws, 0, sizeof(conflict_ws));
    CHECK_EQ(kernel_cloudfs_commit(&fs, fs.memory_blob, conflict_ws, sizeof(conflict_ws)), -LINUX_EEXIST);
    CHECK_EQ(cloud.nws, 1u);
    CHECK(!strcmp(fs.ws_id, "ws-main") && !strcmp(fs.lease, "lease-1") && fs.head_rev == 1);
    CHECK_EQ(kernel_cloudfs_commit(&fs, NULL, conflict_ws, sizeof(conflict_ws)), 1);
    CHECK(conflict_ws[0] != '\0');
    CHECK(strcmp(fs.ws_id, conflict_ws) == 0);

    // Load auto-forked conflict workspace and verify local 0x99 edit was preserved!
    KernelCloudFs forked;
    CHECK_EQ(kernel_cloudfs_init(&forked, conflict_ws, "lease-r", (const uint8_t *)"saltA", 5, 4096, NULL, &htrans), 0);
    CHECK_EQ(kernel_cloudfs_load(&forked), 0);
    uint8_t check_byte = 0;
    CHECK_EQ(kernel_cloudfs_read(&forked, "/drive/big.bin", 5000, &check_byte, 1), 1);
    CHECK_EQ(check_byte, 0x99u);
    kernel_cloudfs_destroy(&forked);

    kernel_cloudfs_destroy(&fs);
    mock_cache_free(&cache);
    mock_cloud_free(&cloud);
}

static void test_rsync_resumable_and_backpressure(void) {
    MockCloud cloud;
    memset(&cloud, 0, sizeof(cloud));
    MockWorkspace *w0 = &cloud.ws[cloud.nws++];
    snprintf(w0->id, sizeof(w0->id), "ws-rsync");
    snprintf(w0->lease, sizeof(w0->lease), "lease-r");

    HostWorkspaceTransport htrans = {
        &cloud, mock_manifest_get, mock_manifest_commit, mock_workspace_fork, mock_blobs_have, mock_blob_get, mock_blob_put, NULL,
    };
    KernelCloudFs fs;
    CHECK_EQ(kernel_cloudfs_init(&fs, "ws-rsync", "lease-r", (const uint8_t *)"s", 1, 4096, NULL, &htrans), 0);

    // 1. Test WRITEBACK dual-watermark backpressure (soft=4096, hard=8192)
    kernel_cloudfs_set_sync_mode(&fs, CLOUDFS_SYNC_WRITEBACK, 4096, 8192);
    uint8_t blk[4096];
    memset(blk, 0x41, sizeof(blk));
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/a.bin", 0, blk, 4096), 4096);
    uint64_t dirty = 0;
    CHECK_EQ(kernel_cloudfs_dirty_status(&fs, &dirty), 1); // over soft watermark
    CHECK_EQ(dirty, 4096u);

    memset(blk, 0x42, sizeof(blk));
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/a.bin", 4096, blk, 4096), 4096);
    // Now dirty_bytes == 8192 == hard watermark -> next write returns -LINUX_EAGAIN (backpressure!)
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/a.bin", 8192, blk, 16), -LINUX_EAGAIN);

    // 2. Test rsync-style cut_commit + resumable push_step across transient network drop
    kernel_cloudfs_set_sync_mode(&fs, CLOUDFS_SYNC_EXPLICIT, 0, 0);
    memset(blk, 0x43, sizeof(blk));
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/a.bin", 8192, blk, 4096), 4096);

    CloudCommitJob *job = NULL;
    CHECK_EQ(kernel_cloudfs_cut_commit(&fs, NULL, &job), 0);
    CHECK(job != NULL);

    // Step 1: upload only 1 chunk -> returns 2 (more remain)
    cloud.put_calls = 0;
    CHECK_EQ(kernel_cloudfs_push_step(&fs, job, 1, NULL, 0), 2);
    CHECK_EQ(cloud.put_calls, 1);
    size_t up_c = 0, tot_c = 0;
    kernel_cloudfs_job_progress(job, NULL, NULL, &up_c, &tot_c);
    CHECK_EQ(up_c, 1u);
    CHECK_EQ(tot_c, 3u);

    // Step 2: simulate transient network failure on chunk 2 -> remote rev still 0!
    cloud.put_calls = 0;
    cloud.fail_put_after = 1;
    CHECK(kernel_cloudfs_push_step(&fs, job, 2, NULL, 0) < 0);
    CHECK_EQ(cloud.ws[0].rev, 0u);

    // Step 3: resume -> uploads ONLY chunks 2 & 3 + manifest (3 puts, never re-uploads chunk 1!)
    cloud.fail_put_after = 0;
    cloud.put_calls = 0;
    CHECK_EQ(kernel_cloudfs_push_step(&fs, job, 0, NULL, 0), 0);
    CHECK_EQ(cloud.put_calls, 3); // chunk 2 + chunk 3 + manifest
    CHECK_EQ(fs.head_rev, 1u);
    CHECK_EQ(fs.dirty_bytes, 0u);
    kernel_cloudfs_job_free(job);

    // 3. Test blobs_have batch dedup: writing identical bytes to a new file skips blob_put!
    memset(blk, 0x41, sizeof(blk));
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/dup.bin", 0, blk, 4096), 4096);
    cloud.put_calls = 0;
    CHECK_EQ(kernel_cloudfs_commit(&fs, NULL, NULL, 0), 0);
    CHECK_EQ(cloud.put_calls, 1); // ONLY the new manifest was uploaded; dup chunk skipped via blobs_have!

    kernel_cloudfs_destroy(&fs);
    mock_cloud_free(&cloud);
}

static void test_infinite_disk_eviction_and_statfs(void) {
    MockCloud cloud;
    memset(&cloud, 0, sizeof(cloud));
    MockWorkspace *w0 = &cloud.ws[cloud.nws++];
    snprintf(w0->id, sizeof(w0->id), "ws-inf");
    snprintf(w0->lease, sizeof(w0->lease), "lease-inf");

    HostWorkspaceTransport htrans = {
        &cloud, mock_manifest_get, mock_manifest_commit, mock_workspace_fork, mock_blobs_have, mock_blob_get, mock_blob_put, NULL,
    };
    KernelCloudFs fs;
    CHECK_EQ(kernel_cloudfs_init(&fs, "ws-inf", "lease-inf", (const uint8_t *)"s", 1, 4096, NULL, &htrans), 0);
    // Cap clean-chunk RAM at 8 KiB (2 chunks) while reporting 1 PiB virtual disk!
    kernel_cloudfs_set_memory_limit(&fs, 8192);

    uint8_t data[20480]; // 5 chunks of 4096 bytes
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)((i * 13u + 7u) & 0xffu);
    CHECK_EQ(kernel_cloudfs_write(&fs, "/drive/huge.bin", 0, data, sizeof(data)), (int64_t)sizeof(data));
    CHECK_EQ(kernel_cloudfs_commit(&fs, NULL, NULL, 0), 0);
    CHECK(fs.clean_mem_bytes <= 8192u);

    // Reading all 20 KiB back lazily faults evicted chunks from R2 while keeping RAM <= 8 KiB!
    uint8_t got[20480];
    cloud.get_calls = 0;
    CHECK_EQ(kernel_cloudfs_read(&fs, "/drive/huge.bin", 0, got, sizeof(got)), (int64_t)sizeof(got));
    CHECK(memcmp(got, data, sizeof(data)) == 0);
    CHECK(cloud.get_calls >= 3); // evicted chunks were transparently faulted back from remote
    CHECK(fs.clean_mem_bytes <= 8192u);

    // Virtual statfs reports 1 PiB total capacity
    uint64_t total = 0, used = 0, avail = 0;
    kernel_cloudfs_statfs(&fs, &total, &used, &avail);
    CHECK_EQ(total, (1ull << 50));
    CHECK_EQ(used, 20480u);
    CHECK_EQ(avail, (1ull << 50) - 20480u);

    kernel_cloudfs_destroy(&fs);
    mock_cloud_free(&cloud);
}

// Model the host transaction. The receipt lives outside both client instances.
static int mock_handoff(void *ctx, const CloudHandoff *offer, CloudRequest request, const char *lease,
                        CloudDecision *decision, char grant[CLOUDFS_ID_MAX]) {
    MockCloud *m = ctx;
    if (m->offline) return -LINUX_EIO;
    MockWorkspace *head = find_ws(m, offer->ws_id);
    if (!head || !find_blob(m, offer->manifest) || !find_blob(m, offer->memory)) return -LINUX_ENOENT;
    int rc = kernel_cloudfs_decide(head, &m->receipt, offer, request, lease, "destination", decision, grant);
    if (!rc && m->lose_ack) { m->lose_ack = 0; return -LINUX_EIO; }
    return rc;
}

static void test_handoff(int cancel) {
    MockCloud cloud = {.nws = 1};
    MockWorkspace *head = &cloud.ws[0];
    strcpy(head->id, "project");
    strcpy(head->lease, "source");
    HostWorkspaceTransport transport = {&cloud, mock_manifest_get, mock_manifest_commit, mock_workspace_fork,
                                         mock_blobs_have, mock_blob_get, mock_blob_put, mock_handoff};
    KernelCloudFs src, dst;
    CloudHandoff offer;
    const char *path = "/work/a b\nc";
    CHECK_EQ(kernel_cloudfs_init(&src, head->id, head->lease, NULL, 0, 4096, NULL, &transport), 0);
    CHECK_EQ(kernel_cloudfs_write(&src, path, 4096, "a", 1), 1);
    CloudCommitJob *job = NULL;
    CHECK_EQ(kernel_cloudfs_cut_commit(&src, NULL, &job), 0);
    CHECK_EQ(kernel_cloudfs_freeze(&src), -LINUX_EBUSY);
    kernel_cloudfs_job_free(job);
    CHECK_EQ(kernel_cloudfs_freeze(&src), 0);
    CHECK_EQ(kernel_cloudfs_write(&src, path, 0, "b", 1), -LINUX_EROFS);
    CHECK_EQ(kernel_cloudfs_unlink(&src, path), -LINUX_EROFS);
    CHECK_EQ(kernel_cloudfs_commit(&src, NULL, NULL, 0), -LINUX_EBUSY);
    cloud.fail_put_after = 1;
    CHECK_EQ(kernel_cloudfs_prepare(&src, "attempt", "mem", 3, &offer), -LINUX_EIO);
    CHECK_EQ(kernel_cloudfs_thaw(&src), 0);
    CHECK_EQ(kernel_cloudfs_freeze(&src), 0);
    CHECK_EQ(kernel_cloudfs_prepare(&src, "attempt", "mem", 3, &offer), 0);
    CHECK_EQ(kernel_cloudfs_thaw(&src), -LINUX_EBUSY);
    CHECK_EQ(head->rev, 0u);

    CHECK_EQ(kernel_cloudfs_init(&dst, head->id, NULL, NULL, 0, 4096, NULL, &transport), 0);
    CHECK_EQ(kernel_cloudfs_stage(&dst, &offer, "old", 3), -LINUX_ESTALE);
    MockBlob *manifest = find_blob(&cloud, offer.manifest);
    CHECK(manifest);
    if (!manifest) return;
    manifest->data[0] ^= 1;
    CHECK_EQ(kernel_cloudfs_stage(&dst, &offer, "mem", 3), -LINUX_EIO);
    manifest->data[0] ^= 1;
    CHECK_EQ(kernel_cloudfs_stage(&dst, &offer, "mem", 3), 0);
    CHECK_EQ(kernel_cloudfs_load(&dst), -LINUX_EBUSY);
    CHECK_EQ(kernel_cloudfs_write(&dst, path, 0, "b", 1), -LINUX_EROFS);
    CHECK_EQ(kernel_cloudfs_resolve(&dst, CLOUD_TRANSFER), -LINUX_EBUSY);
    CHECK_EQ(kernel_cloudfs_resolve(&dst, CLOUD_QUERY), -LINUX_EAGAIN);
    char got[2] = {1, 0};
    CHECK_EQ(kernel_cloudfs_read(&dst, path, 4095, got, 2), 2);
    CHECK(got[0] == 0 && got[1] == 'a');

    cloud.offline = 1;
    CHECK_EQ(kernel_cloudfs_resolve(&src, CLOUD_TRANSFER), -LINUX_EIO);
    CHECK_EQ(src.phase, CLOUD_OFFERED);
    CHECK_EQ(dst.phase, CLOUD_STAGED);
    cloud.offline = 0;
    head->rev++;
    CHECK_EQ(kernel_cloudfs_resolve(&src, CLOUD_TRANSFER), -LINUX_EEXIST);
    CHECK_EQ(cloud.nws, 1u);
    CHECK_EQ(cloud.receipt.decision, CLOUD_UNDECIDED);
    head->rev--;
    if (cancel) kernel_cloudfs_destroy(&dst); // target crash before the decision
    cloud.lose_ack = 1;
    CHECK_EQ(kernel_cloudfs_resolve(&src, cancel ? CLOUD_CANCEL : CLOUD_TRANSFER), -LINUX_EIO);
    CHECK_EQ(kernel_cloudfs_write(&src, path, 0, "x", 1), -LINUX_EROFS);
    if (!cancel) kernel_cloudfs_destroy(&dst); // crash after commit, before learning the decision
    CHECK_EQ(kernel_cloudfs_init(&dst, head->id, NULL, NULL, 0, 4096, NULL, &transport), 0);
    CHECK_EQ(kernel_cloudfs_stage(&dst, &offer, "mem", 3), 0);
    // Late opposite request cannot change ownership, even after losing the original reply.
    CHECK_EQ(kernel_cloudfs_resolve(&src, cancel ? CLOUD_TRANSFER : CLOUD_CANCEL), cancel ? 0 : -LINUX_ESTALE);
    CHECK_EQ(kernel_cloudfs_resolve(&dst, CLOUD_QUERY), cancel ? -LINUX_ESTALE : 0);
    CHECK_EQ(head->rev, cancel ? 0u : 1u);
    CHECK_EQ(kernel_cloudfs_write(&src, path, 0, "s", 1), cancel ? 1 : -LINUX_EROFS);
    CHECK_EQ(kernel_cloudfs_write(&dst, path, 0, "t", 1), cancel ? -LINUX_EROFS : 1);
    if (!cancel) {
        CHECK(!strcmp(head->memory_blob, offer.memory) && !strcmp(head->manifest_key, offer.manifest));
        uint64_t rev;
        CHECK_EQ(mock_manifest_commit(&cloud, head->id, head->rev, "source", offer.manifest, NULL, &rev),
                 -LINUX_EEXIST);
        CHECK_EQ(kernel_cloudfs_commit(&dst, NULL, NULL, 0), 0);
        CloudDecision decision;
        char grant[CLOUDFS_ID_MAX];
        CHECK_EQ(mock_handoff(&cloud, &offer, CLOUD_QUERY, NULL, &decision, grant), -LINUX_ESTALE);
        CHECK(!grant[0]);
    }
    kernel_cloudfs_destroy(&src);
    kernel_cloudfs_destroy(&dst);
    mock_cloud_free(&cloud);
}

int main(void) {
    test_handoff(0);
    test_handoff(1);
    test_tenant_salt_isolation();
    test_commit_crash_and_conflict_fork();
    test_rsync_resumable_and_backpressure();
    test_infinite_disk_eviction_and_statfs();
    return check_result();
}
