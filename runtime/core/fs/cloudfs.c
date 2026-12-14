// Transactional Copy-on-Write Workspace filesystem (core/fs/cloudfs.h).

#include "cloudfs.h"
#include "../linux_errno.h"
#include "../util/sha256.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void hex_encode(const uint8_t digest[SHA256_DIGEST_BYTES], char out[CLOUDFS_KEY_LEN + 1]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < SHA256_DIGEST_BYTES; ++i) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0fu];
    }
    out[CLOUDFS_KEY_LEN] = '\0';
}

void kernel_cloudfs_blob_key(const uint8_t *salt, size_t salt_len, const void *data, size_t len,
                             char out_hex[CLOUDFS_KEY_LEN + 1]) {
    Sha256 h;
    sha256_init(&h);
    if (salt && salt_len) sha256_update(&h, salt, salt_len);
    uint8_t sep = 0;
    sha256_update(&h, &sep, 1);
    if (data && len) sha256_update(&h, data, len);
    uint8_t digest[SHA256_DIGEST_BYTES];
    sha256_final(&h, digest);
    hex_encode(digest, out_hex);
}

static CloudChunk *chunk_new(void) {
    CloudChunk *c = calloc(1, sizeof(*c));
    if (c) c->refcount = 1;
    return c;
}

static void chunk_put(CloudChunk *c) {
    if (!c) return;
    if (--c->refcount == 0) {
        free(c->data);
        free(c);
    }
}

static CloudChunk *chunk_clone_writable(const CloudChunk *src, size_t min_cap) {
    CloudChunk *c = chunk_new();
    if (!c) return NULL;
    size_t alloc = src && src->len > min_cap ? src->len : min_cap;
    if (alloc > 0) {
        c->data = calloc(1, alloc);
        if (!c->data) { free(c); return NULL; }
        if (src && src->data && src->len > 0) memcpy(c->data, src->data, src->len);
    }
    c->len = src ? src->len : 0;
    c->has_data = 1;
    c->dirty = 1;
    return c;
}

static void evict_clean_chunks_locked(KernelCloudFs *fs) {
    if (!fs->clean_mem_limit) return;
    while (fs->clean_mem_bytes > fs->clean_mem_limit) {
        CloudChunk *victim = NULL;
        for (size_t i = 0; i < fs->file_count; ++i) {
            CloudFile *f = &fs->files[i];
            if (f->deleted) continue;
            for (size_t j = 0; j < f->chunk_count; ++j) {
                CloudChunk *c = f->chunks[j];
                if (!c || c->dirty || !c->has_data || !c->has_key || c->refcount > 1) continue;
                if (!victim || c->last_access < victim->last_access) victim = c;
            }
        }
        if (!victim) break;
        free(victim->data);
        victim->data = NULL;
        victim->has_data = 0;
        if (fs->clean_mem_bytes >= victim->len) fs->clean_mem_bytes -= victim->len;
        else fs->clean_mem_bytes = 0;
    }
}

static void file_clear_chunks(KernelCloudFs *fs, CloudFile *f) {
    for (size_t i = 0; i < f->chunk_count; ++i) {
        CloudChunk *c = f->chunks[i];
        if (c && !c->dirty && c->has_data && c->refcount == 1) {
            if (fs->clean_mem_bytes >= c->len) fs->clean_mem_bytes -= c->len;
            else fs->clean_mem_bytes = 0;
        }
        chunk_put(c);
    }
    free(f->chunks);
    f->chunks = NULL;
    f->chunk_count = 0;
    f->chunk_cap = 0;
}

static CloudFile *find_file_locked(KernelCloudFs *fs, const char *path) {
    for (size_t i = 0; i < fs->file_count; ++i) {
        if (strcmp(fs->files[i].path, path) == 0) return &fs->files[i];
    }
    return NULL;
}

static CloudFile *get_or_create_file_locked(KernelCloudFs *fs, const char *path) {
    CloudFile *f = find_file_locked(fs, path);
    if (f) {
        if (f->deleted) {
            file_clear_chunks(fs, f);
            f->size = 0;
            f->deleted = 0;
            f->write_gen++;
        }
        return f;
    }
    if (fs->file_count == fs->file_cap) {
        size_t ncap = fs->file_cap ? fs->file_cap * 2 : 16;
        CloudFile *grown = realloc(fs->files, ncap * sizeof(*grown));
        if (!grown) return NULL;
        fs->files = grown;
        fs->file_cap = ncap;
    }
    f = &fs->files[fs->file_count++];
    memset(f, 0, sizeof(*f));
    size_t plen = strlen(path);
    if (plen >= CLOUDFS_PATH_MAX) plen = CLOUDFS_PATH_MAX - 1;
    memcpy(f->path, path, plen);
    f->path[plen] = '\0';
    return f;
}

static int ensure_chunk_slots_locked(CloudFile *f, size_t needed) {
    if (needed <= f->chunk_cap) return 0;
    size_t ncap = f->chunk_cap ? f->chunk_cap : 4;
    while (ncap < needed) ncap *= 2;
    CloudChunk **grown = realloc(f->chunks, ncap * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    for (size_t i = f->chunk_cap; i < ncap; ++i) grown[i] = NULL;
    f->chunks = grown;
    f->chunk_cap = ncap;
    return 0;
}

// Fetches chunk bytes from local cache or remote transport (called without holding fs->lock).
static int fetch_blob_bytes(KernelCloudFs *fs, const char *key, uint8_t **out_buf, size_t *out_len) {
    uint8_t *buf = malloc(fs->chunk_size ? fs->chunk_size : 1);
    if (!buf) return -LINUX_ENOMEM;
    size_t got = 0;
    if (fs->has_cache && fs->cache.get &&
        fs->cache.get(fs->cache.ctx, key, buf, fs->chunk_size, &got) == 0) {
        *out_buf = buf;
        *out_len = got;
        return 0;
    }
    if (!fs->has_transport || !fs->transport.blob_get) {
        free(buf);
        return -LINUX_ENOENT;
    }
    int err = fs->transport.blob_get(fs->transport.ctx, key, buf, fs->chunk_size, &got);
    if (err < 0) {
        free(buf);
        return err;
    }
    if (fs->has_cache && fs->cache.put)
        fs->cache.put(fs->cache.ctx, key, buf, got, 0);
    *out_buf = buf;
    *out_len = got;
    return 0;
}

// Simple line-oriented manifest format (zero external JSON parser dependency in core/):
//   VMIAWS01\n
//   F <size> <nchunks> <path>\n
//     <64-hex-chunk-key> <chunk-len>\n
//     ...
static int parse_manifest_locked(KernelCloudFs *fs, const char *text, size_t len) {
    for (size_t i = 0; i < fs->file_count; ++i) file_clear_chunks(fs, &fs->files[i]);
    fs->file_count = 0;
    fs->clean_mem_bytes = 0;
    if (!text || len == 0) return 0;

    const char *p = text;
    const char *end = text + len;
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl || (size_t)(nl - p) < 8 || memcmp(p, "VMIAWS01", 8) != 0) return -LINUX_EINVAL;
    p = nl + 1;

    while (p < end) {
        nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        if (p < line_end && *p == 'F' && (p + 1 < line_end && p[1] == ' ')) {
            char line[512];
            size_t llen = (size_t)(line_end - p);
            if (llen >= sizeof(line)) llen = sizeof(line) - 1;
            memcpy(line, p, llen);
            line[llen] = '\0';
            unsigned long long fsize = 0;
            unsigned long nchunks = 0;
            char fpath[CLOUDFS_PATH_MAX];
            if (sscanf(line, "F %llu %lu %255s", &fsize, &nchunks, fpath) == 3) {
                CloudFile *f = get_or_create_file_locked(fs, fpath);
                if (!f) return -LINUX_ENOMEM;
                f->size = (uint64_t)fsize;
                if (ensure_chunk_slots_locked(f, (size_t)nchunks) < 0) return -LINUX_ENOMEM;
                f->chunk_count = (size_t)nchunks;
                p = nl ? nl + 1 : end;
                for (size_t ci = 0; ci < (size_t)nchunks && p < end; ++ci) {
                    const char *cnl = memchr(p, '\n', (size_t)(end - p));
                    const char *cend = cnl ? cnl : end;
                    char cline[160];
                    size_t clen = (size_t)(cend - p);
                    if (clen >= sizeof(cline)) clen = sizeof(cline) - 1;
                    memcpy(cline, p, clen);
                    cline[clen] = '\0';
                    char key[CLOUDFS_KEY_LEN + 1];
                    unsigned long klen = 0;
                    if (sscanf(cline, " %64s %lu", key, &klen) == 2) {
                        CloudChunk *c = chunk_new();
                        if (!c) return -LINUX_ENOMEM;
                        memcpy(c->key, key, CLOUDFS_KEY_LEN + 1);
                        c->has_key = 1;
                        c->len = (size_t)klen;
                        f->chunks[ci] = c;
                    }
                    p = cnl ? cnl + 1 : end;
                }
                continue;
            }
        }
        p = nl ? nl + 1 : end;
    }
    return 0;
}

int kernel_cloudfs_init(KernelCloudFs *fs, const char *ws_id, const char *lease,
                        const uint8_t *tenant_salt, size_t salt_len, size_t chunk_size,
                        const HostLocalCache *cache, const HostWorkspaceTransport *transport) {
    if (!fs || !ws_id || !ws_id[0]) return -LINUX_EINVAL;
    memset(fs, 0, sizeof(*fs));
    kernel_mutex_init(&fs->lock);
    snprintf(fs->ws_id, sizeof(fs->ws_id), "%s", ws_id);
    if (lease) snprintf(fs->lease, sizeof(fs->lease), "%s", lease);
    if (tenant_salt && salt_len > 0) {
        fs->salt_len = salt_len > sizeof(fs->salt) ? sizeof(fs->salt) : salt_len;
        memcpy(fs->salt, tenant_salt, fs->salt_len);
    }
    fs->chunk_size = chunk_size ? chunk_size : CLOUDFS_DEFAULT_CHUNK_SIZE;
    fs->clean_mem_limit = 64ull * 1024ull * 1024ull;    // 64 MiB default RAM window
    fs->virtual_quota = 1ull << 50;                     // 1 PiB virtual capacity
    if (cache) { fs->cache = *cache; fs->has_cache = 1; }
    if (transport) { fs->transport = *transport; fs->has_transport = 1; }
    return 0;
}

void kernel_cloudfs_set_memory_limit(KernelCloudFs *fs, uint64_t clean_mem_limit_bytes) {
    if (!fs) return;
    kernel_mutex_lock(&fs->lock);
    fs->clean_mem_limit = clean_mem_limit_bytes;
    evict_clean_chunks_locked(fs);
    kernel_mutex_unlock(&fs->lock);
}

void kernel_cloudfs_set_quota(KernelCloudFs *fs, uint64_t virtual_quota_bytes) {
    if (!fs) return;
    kernel_mutex_lock(&fs->lock);
    fs->virtual_quota = virtual_quota_bytes;
    kernel_mutex_unlock(&fs->lock);
}

void kernel_cloudfs_statfs(KernelCloudFs *fs, uint64_t *out_total_bytes,
                           uint64_t *out_used_bytes, uint64_t *out_avail_bytes) {
    if (!fs) return;
    kernel_mutex_lock(&fs->lock);
    uint64_t used = 0;
    for (size_t i = 0; i < fs->file_count; ++i)
        if (!fs->files[i].deleted) used += fs->files[i].size;
    uint64_t total = fs->virtual_quota;
    uint64_t avail = total > used ? total - used : 0;
    kernel_mutex_unlock(&fs->lock);
    if (out_total_bytes) *out_total_bytes = total;
    if (out_used_bytes) *out_used_bytes = used;
    if (out_avail_bytes) *out_avail_bytes = avail;
}

void kernel_cloudfs_destroy(KernelCloudFs *fs) {
    if (!fs) return;
    kernel_mutex_lock(&fs->lock);
    for (size_t i = 0; i < fs->file_count; ++i) file_clear_chunks(fs, &fs->files[i]);
    free(fs->files);
    fs->files = NULL;
    fs->file_count = 0;
    fs->file_cap = 0;
    kernel_mutex_unlock(&fs->lock);
    kernel_mutex_destroy(&fs->lock);
}

int kernel_cloudfs_load(KernelCloudFs *fs) {
    if (!fs || !fs->has_transport || !fs->transport.manifest_get) return -LINUX_EINVAL;
    size_t cap = 256u * 1024u;
    char *buf = malloc(cap);
    if (!buf) return -LINUX_ENOMEM;
    uint64_t rev = 0;
    char mem_blob[CLOUDFS_KEY_LEN + 1];
    memset(mem_blob, 0, sizeof(mem_blob));
    size_t len = 0;
    int err = fs->transport.manifest_get(fs->transport.ctx, fs->ws_id, &rev, mem_blob, buf, cap, &len);
    if (err < 0) {
        free(buf);
        return err;
    }
    kernel_mutex_lock(&fs->lock);
    fs->head_rev = rev;
    memcpy(fs->memory_blob, mem_blob, sizeof(fs->memory_blob));
    err = parse_manifest_locked(fs, buf, len);
    kernel_mutex_unlock(&fs->lock);
    free(buf);
    return err;
}

void kernel_cloudfs_set_sync_mode(KernelCloudFs *fs, CloudSyncMode mode,
                                  uint64_t dirty_soft_bytes, uint64_t dirty_hard_bytes) {
    if (!fs) return;
    kernel_mutex_lock(&fs->lock);
    fs->sync_mode = mode;
    fs->dirty_soft_bytes = dirty_soft_bytes;
    fs->dirty_hard_bytes = dirty_hard_bytes;
    kernel_mutex_unlock(&fs->lock);
}

int kernel_cloudfs_dirty_status(KernelCloudFs *fs, uint64_t *out_dirty_bytes) {
    if (!fs) return 0;
    kernel_mutex_lock(&fs->lock);
    uint64_t d = fs->dirty_bytes;
    int over_soft = (fs->sync_mode == CLOUDFS_SYNC_WRITEBACK && fs->dirty_soft_bytes > 0 && d >= fs->dirty_soft_bytes);
    kernel_mutex_unlock(&fs->lock);
    if (out_dirty_bytes) *out_dirty_bytes = d;
    return over_soft;
}

int64_t kernel_cloudfs_write(KernelCloudFs *fs, const char *path, uint64_t offset, const void *data, size_t len) {
    if (!fs || !path || !path[0]) return -LINUX_EINVAL;
    if (len == 0) return 0;
    // Cloud intranet WRITEBACK mode: apply hard-watermark backpressure to prevent OOM.
    kernel_mutex_lock(&fs->lock);
    int backpressure = (fs->sync_mode == CLOUDFS_SYNC_WRITEBACK && fs->dirty_hard_bytes > 0 &&
                        fs->dirty_bytes >= fs->dirty_hard_bytes);
    kernel_mutex_unlock(&fs->lock);
    if (backpressure) return -LINUX_EAGAIN;
    const uint8_t *src = data;
    size_t written = 0;

    while (written < len) {
        uint64_t pos = offset + written;
        size_t ci = (size_t)(pos / fs->chunk_size);
        size_t coff = (size_t)(pos % fs->chunk_size);
        size_t take = fs->chunk_size - coff;
        if (take > len - written) take = len - written;

        // Check if we need to fault in an existing remote chunk before partial overwrite.
        char need_key[CLOUDFS_KEY_LEN + 1];
        need_key[0] = '\0';
        kernel_mutex_lock(&fs->lock);
        CloudFile *f = get_or_create_file_locked(fs, path);
        if (!f) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOMEM; }
        if (ensure_chunk_slots_locked(f, ci + 1) < 0) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOMEM; }
        if (ci < f->chunk_count && f->chunks[ci] && !f->chunks[ci]->has_data && f->chunks[ci]->has_key &&
            (coff > 0 || take < f->chunks[ci]->len)) {
            memcpy(need_key, f->chunks[ci]->key, CLOUDFS_KEY_LEN + 1);
        }
        kernel_mutex_unlock(&fs->lock);

        uint8_t *fetched = NULL;
        size_t fetched_len = 0;
        if (need_key[0]) {
            int err = fetch_blob_bytes(fs, need_key, &fetched, &fetched_len);
            if (err < 0) return err;
        }

        kernel_mutex_lock(&fs->lock);
        f = get_or_create_file_locked(fs, path);
        if (!f || ensure_chunk_slots_locked(f, ci + 1) < 0) {
            kernel_mutex_unlock(&fs->lock);
            free(fetched);
            return -LINUX_ENOMEM;
        }
        while (f->chunk_count <= ci) {
            f->chunks[f->chunk_count++] = chunk_new();
            if (!f->chunks[f->chunk_count - 1]) {
                kernel_mutex_unlock(&fs->lock);
                free(fetched);
                return -LINUX_ENOMEM;
            }
        }
        CloudChunk *c = f->chunks[ci];
        if (!c->has_data && fetched) {
            c->data = fetched;
            c->len = fetched_len;
            c->has_data = 1;
            fetched = NULL;
        }
        free(fetched);

        size_t need_len = coff + take;
        // COW split if chunk is frozen/shared with an in-flight commit cut!
        if (c->cow_frozen || c->refcount > 1) {
            CloudChunk *nc = chunk_clone_writable(c, need_len);
            if (!nc) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOMEM; }
            chunk_put(c);
            f->chunks[ci] = nc;
            c = nc;
        } else if (!c->data || c->len < need_len) {
            size_t new_alloc = need_len > c->len ? need_len : c->len;
            uint8_t *nb = realloc(c->data, new_alloc);
            if (!nb) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOMEM; }
            if (new_alloc > c->len) memset(nb + c->len, 0, new_alloc - c->len);
            c->data = nb;
            c->has_data = 1;
        }
        size_t old_len = c->dirty ? c->len : 0;
        if (!c->dirty && c->has_data && fs->clean_mem_bytes >= c->len) fs->clean_mem_bytes -= c->len;
        assert(c->data); // a writable chunk has its bytes (chunk_clone_writable, or made above)
        memcpy(c->data + coff, src + written, take);
        if (need_len > c->len) c->len = need_len;
        if (!c->dirty) fs->dirty_bytes += c->len;
        else if (c->len > old_len) fs->dirty_bytes += (c->len - old_len);
        c->dirty = 1;
        c->last_access = ++fs->access_seq;
        c->has_key = 0;
        if (pos + take > f->size) f->size = pos + take;
        f->write_gen++;
        kernel_mutex_unlock(&fs->lock);

        written += take;
    }
    return (int64_t)written;
}

int64_t kernel_cloudfs_read(KernelCloudFs *fs, const char *path, uint64_t offset, void *out, size_t len) {
    if (!fs || !path || !path[0]) return -LINUX_EINVAL;
    uint8_t *dst = out;
    size_t done = 0;

    while (done < len) {
        uint64_t pos = offset + done;
        size_t ci = (size_t)(pos / fs->chunk_size);
        size_t coff = (size_t)(pos % fs->chunk_size);

        char need_key[CLOUDFS_KEY_LEN + 1];
        need_key[0] = '\0';
        size_t take = 0;

        kernel_mutex_lock(&fs->lock);
        CloudFile *f = find_file_locked(fs, path);
        if (!f || f->deleted) { kernel_mutex_unlock(&fs->lock); return done ? (int64_t)done : -LINUX_ENOENT; }
        if (pos >= f->size) { kernel_mutex_unlock(&fs->lock); break; }
        take = fs->chunk_size - coff;
        if (take > len - done) take = len - done;
        if (pos + take > f->size) take = (size_t)(f->size - pos);

        if (ci >= f->chunk_count || !f->chunks[ci]) {
            memset(dst + done, 0, take);
            kernel_mutex_unlock(&fs->lock);
            done += take;
            continue;
        }
        CloudChunk *c = f->chunks[ci];
        if (c->has_data) {
            c->last_access = ++fs->access_seq;
            size_t avail = coff < c->len ? c->len - coff : 0;
            size_t copy = avail < take ? avail : take;
            if (copy > 0) memcpy(dst + done, c->data + coff, copy);
            if (copy < take) memset(dst + done + copy, 0, take - copy);
            kernel_mutex_unlock(&fs->lock);
            done += take;
            continue;
        }
        if (c->has_key) memcpy(need_key, c->key, CLOUDFS_KEY_LEN + 1);
        kernel_mutex_unlock(&fs->lock);

        if (!need_key[0]) {
            memset(dst + done, 0, take);
            done += take;
            continue;
        }
        uint8_t *fetched = NULL;
        size_t fetched_len = 0;
        int err = fetch_blob_bytes(fs, need_key, &fetched, &fetched_len);
        if (err < 0) return err;

        size_t avail = coff < fetched_len ? fetched_len - coff : 0;
        size_t copy = avail < take ? avail : take;
        if (copy > 0) memcpy(dst + done, fetched + coff, copy);
        if (copy < take) memset(dst + done + copy, 0, take - copy);

        // Cache materialized chunk back into file if still pointing to same key.
        kernel_mutex_lock(&fs->lock);
        f = find_file_locked(fs, path);
        if (f && !f->deleted && ci < f->chunk_count && f->chunks[ci] &&
            !f->chunks[ci]->has_data && f->chunks[ci]->has_key &&
            strcmp(f->chunks[ci]->key, need_key) == 0) {
            f->chunks[ci]->data = fetched;
            f->chunks[ci]->len = fetched_len;
            f->chunks[ci]->has_data = 1;
            f->chunks[ci]->last_access = ++fs->access_seq;
            if (!f->chunks[ci]->dirty) {
                fs->clean_mem_bytes += fetched_len;
                evict_clean_chunks_locked(fs);
            }
            fetched = NULL;
        }
        kernel_mutex_unlock(&fs->lock);
        free(fetched);
        done += take;
    }
    return (int64_t)done;
}

int kernel_cloudfs_unlink(KernelCloudFs *fs, const char *path) {
    if (!fs || !path) return -LINUX_EINVAL;
    kernel_mutex_lock(&fs->lock);
    CloudFile *f = find_file_locked(fs, path);
    if (!f || f->deleted) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOENT; }
    file_clear_chunks(fs, f);
    f->size = 0;
    f->deleted = 1;
    f->write_gen++;
    kernel_mutex_unlock(&fs->lock);
    return 0;
}

int kernel_cloudfs_stat(KernelCloudFs *fs, const char *path, uint64_t *out_size, int *out_dirty) {
    if (!fs || !path) return -LINUX_EINVAL;
    kernel_mutex_lock(&fs->lock);
    CloudFile *f = find_file_locked(fs, path);
    if (!f || f->deleted) { kernel_mutex_unlock(&fs->lock); return -LINUX_ENOENT; }
    if (out_size) *out_size = f->size;
    if (out_dirty) {
        int d = 0;
        for (size_t i = 0; i < f->chunk_count; ++i)
            if (f->chunks[i] && f->chunks[i]->dirty) { d = 1; break; }
        *out_dirty = d;
    }
    kernel_mutex_unlock(&fs->lock);
    return 0;
}

// ---- Rsync-style two-stage asynchronous commit -----------------------------------------------------

typedef struct {
    char path[CLOUDFS_PATH_MAX];
    uint64_t size;
    size_t chunk_count;
    CloudChunk **chunks; // retained COW references
} CutFile;

typedef struct {
    CloudChunk *chunk;
    uint8_t uploaded;
} PendingUpload;

struct CloudCommitJob {
    char ws_id[CLOUDFS_ID_MAX];
    char lease[CLOUDFS_ID_MAX];
    char memory_blob[CLOUDFS_KEY_LEN + 1];
    uint64_t base_rev;

    CutFile *cut;
    size_t ncut;

    PendingUpload *uploads;
    size_t nuploads;
    size_t uploaded_chunks;
    uint64_t uploaded_bytes;
    uint64_t total_bytes;

    char *manifest;
    size_t manifest_len;
    char manifest_key[CLOUDFS_KEY_LEN + 1];
    uint8_t manifest_uploaded;
};

static void free_cut(CutFile *cut, size_t ncut) {
    if (!cut) return; // a job whose cut was never allocated
    for (size_t i = 0; i < ncut; ++i) {
        assert(cut[i].chunks || !cut[i].chunk_count);
        for (size_t j = 0; j < cut[i].chunk_count; ++j) chunk_put(cut[i].chunks[j]);
        free(cut[i].chunks);
    }
    free(cut);
}

void kernel_cloudfs_job_free(CloudCommitJob *job) {
    if (!job) return;
    free_cut(job->cut, job->ncut);
    free(job->uploads);
    free(job->manifest);
    free(job);
}

void kernel_cloudfs_job_progress(const CloudCommitJob *job, uint64_t *uploaded_bytes, uint64_t *total_bytes,
                                 size_t *uploaded_chunks, size_t *total_chunks) {
    if (!job) return;
    if (uploaded_bytes) *uploaded_bytes = job->uploaded_bytes;
    if (total_bytes) *total_bytes = job->total_bytes;
    if (uploaded_chunks) *uploaded_chunks = job->uploaded_chunks;
    if (total_chunks) *total_chunks = job->nuploads;
}

int kernel_cloudfs_cut_commit(KernelCloudFs *fs, const char *memory_blob, CloudCommitJob **out_job) {
    if (!fs || !out_job || !fs->has_transport || !fs->transport.blob_put || !fs->transport.manifest_commit)
        return -LINUX_EINVAL;
    *out_job = NULL;

    CloudCommitJob *job = calloc(1, sizeof(*job));
    if (!job) return -LINUX_ENOMEM;

    // Stage 1: O(1) COW snapshot cut under lock (only bumps refcounts & marks cow_frozen).
    kernel_mutex_lock(&fs->lock);
    job->base_rev = fs->head_rev;
    memcpy(job->ws_id, fs->ws_id, sizeof(job->ws_id));
    memcpy(job->lease, fs->lease, sizeof(job->lease));
    if (memory_blob) snprintf(job->memory_blob, sizeof(job->memory_blob), "%s", memory_blob);

    size_t nlive = 0;
    for (size_t i = 0; i < fs->file_count; ++i)
        if (!fs->files[i].deleted) nlive++;
    job->cut = nlive ? calloc(nlive, sizeof(*job->cut)) : NULL;
    if (nlive && !job->cut) {
        kernel_mutex_unlock(&fs->lock);
        kernel_cloudfs_job_free(job);
        return -LINUX_ENOMEM;
    }
    job->ncut = nlive;

    size_t idx = 0, dirty_total = 0;
    for (size_t i = 0; i < fs->file_count; ++i) {
        CloudFile *f = &fs->files[i];
        if (f->deleted) continue;
        memcpy(job->cut[idx].path, f->path, sizeof(job->cut[idx].path));
        job->cut[idx].size = f->size;
        job->cut[idx].chunk_count = f->chunk_count;
        if (f->chunk_count > 0) {
            job->cut[idx].chunks = calloc(f->chunk_count, sizeof(CloudChunk *));
            if (!job->cut[idx].chunks) {
                kernel_mutex_unlock(&fs->lock);
                kernel_cloudfs_job_free(job);
                return -LINUX_ENOMEM;
            }
            for (size_t j = 0; j < f->chunk_count; ++j) {
                CloudChunk *c = f->chunks[j];
                if (c) {
                    c->cow_frozen = 1;
                    c->refcount++;
                    job->cut[idx].chunks[j] = c;
                    if (c->dirty) dirty_total++;
                }
            }
        }
        idx++;
    }
    kernel_mutex_unlock(&fs->lock);

    // Hash dirty chunks, pin locally, build manifest, and collect upload list.
    size_t mcap = 4096 + nlive * 384;
    for (size_t i = 0; i < nlive; ++i) mcap += job->cut[i].chunk_count * 96;
    job->manifest = malloc(mcap);
    if (!job->manifest) { kernel_cloudfs_job_free(job); return -LINUX_ENOMEM; }
    job->manifest_len = (size_t)snprintf(job->manifest, mcap, "VMIAWS01\n");

    if (dirty_total > 0) {
        job->uploads = calloc(dirty_total, sizeof(*job->uploads));
        if (!job->uploads) { kernel_cloudfs_job_free(job); return -LINUX_ENOMEM; }
    }

    for (size_t i = 0; i < nlive; ++i) {
        job->manifest_len += (size_t)snprintf(job->manifest + job->manifest_len, mcap - job->manifest_len,
                                              "F %llu %zu %s\n", (unsigned long long)job->cut[i].size,
                                              job->cut[i].chunk_count, job->cut[i].path);
        for (size_t j = 0; j < job->cut[i].chunk_count; ++j) {
            CloudChunk *c = job->cut[i].chunks[j];
            if (!c) continue;
            if (!c->has_key) {
                kernel_cloudfs_blob_key(fs->salt, fs->salt_len, c->data, c->len, c->key);
                c->has_key = 1;
            }
            if (c->dirty) {
                if (fs->has_cache && fs->cache.put)
                    fs->cache.put(fs->cache.ctx, c->key, c->data, c->len, 1 /* pinned_dirty */);
                job->uploads[job->nuploads++].chunk = c;
                job->total_bytes += c->len;
            }
            job->manifest_len += (size_t)snprintf(job->manifest + job->manifest_len, mcap - job->manifest_len,
                                                  "  %s %zu\n", c->key, c->len);
        }
    }
    kernel_cloudfs_blob_key(fs->salt, fs->salt_len, job->manifest, job->manifest_len, job->manifest_key);

    // Optional rsync-style batch dedup probe (POST /api/blobs/have): skip blobs R2 already holds!
    if (job->nuploads > 0 && fs->transport.blobs_have) {
        const char **keys = malloc(job->nuploads * sizeof(*keys));
        uint8_t *have = calloc(job->nuploads, 1);
        if (keys && have) {
            for (size_t i = 0; i < job->nuploads; ++i) keys[i] = job->uploads[i].chunk->key;
            if (fs->transport.blobs_have(fs->transport.ctx, keys, job->nuploads, have) == 0) {
                for (size_t i = 0; i < job->nuploads; ++i) {
                    if (have[i]) {
                        job->uploads[i].uploaded = 1;
                        job->uploaded_chunks++;
                        job->uploaded_bytes += job->uploads[i].chunk->len;
                    }
                }
            }
        }
        free(keys);
        free(have);
    }

    *out_job = job;
    return 0;
}

int kernel_cloudfs_push_step(KernelCloudFs *fs, CloudCommitJob *job, size_t max_chunks,
                             char *conflict_ws_out, size_t conflict_ws_cap) {
    if (!fs || !job || !fs->has_transport) return -LINUX_EINVAL;

    size_t sent = 0;
    for (size_t i = 0; i < job->nuploads; ++i) {
        if (job->uploads[i].uploaded) continue;
        if (max_chunks > 0 && sent >= max_chunks) return 2; // more chunks remain
        CloudChunk *c = job->uploads[i].chunk;
        int err = fs->transport.blob_put(fs->transport.ctx, c->key, c->data, c->len);
        if (err < 0) return err; // resumable: previously uploaded chunks stay marked uploaded=1!
        job->uploads[i].uploaded = 1;
        job->uploaded_chunks++;
        job->uploaded_bytes += c->len;
        sent++;
    }

    if (!job->manifest_uploaded) {
        int err = fs->transport.blob_put(fs->transport.ctx, job->manifest_key, job->manifest, job->manifest_len);
        if (err < 0) return err;
        job->manifest_uploaded = 1;
    }

    // Stage 3: Single atomic pointer flip in D1 (with 409 Conflict auto-fork protection).
    uint64_t new_rev = 0;
    int result_code = 0;
    const char *mem = job->memory_blob[0] ? job->memory_blob : NULL;
    int err = fs->transport.manifest_commit(fs->transport.ctx, job->ws_id, job->base_rev, job->lease,
                                            job->manifest_key, mem, &new_rev);
    if (err == -LINUX_EEXIST && fs->transport.workspace_fork) {
        char fork_ws[CLOUDFS_ID_MAX];
        char fork_lease[CLOUDFS_ID_MAX];
        memset(fork_ws, 0, sizeof(fork_ws));
        memset(fork_lease, 0, sizeof(fork_lease));
        int ferr = fs->transport.workspace_fork(fs->transport.ctx, job->ws_id, job->base_rev,
                                                fork_ws, sizeof(fork_ws), fork_lease, sizeof(fork_lease));
        if (ferr < 0) return ferr;
        err = fs->transport.manifest_commit(fs->transport.ctx, fork_ws, job->base_rev, fork_lease,
                                            job->manifest_key, mem, &new_rev);
        if (err < 0) return err;
        kernel_mutex_lock(&fs->lock);
        snprintf(fs->ws_id, sizeof(fs->ws_id), "%s", fork_ws);
        snprintf(fs->lease, sizeof(fs->lease), "%s", fork_lease);
        kernel_mutex_unlock(&fs->lock);
        if (conflict_ws_out && conflict_ws_cap) snprintf(conflict_ws_out, conflict_ws_cap, "%s", fork_ws);
        result_code = 1;
    } else if (err < 0) {
        return err;
    }

    // Commit succeeded: update head_rev, clear dirty flags, unpin local cache, recompute dirty_bytes.
    kernel_mutex_lock(&fs->lock);
    fs->head_rev = new_rev;
    if (mem) snprintf(fs->memory_blob, sizeof(fs->memory_blob), "%s", mem);
    for (size_t i = 0; i < job->nuploads; ++i) {
        CloudChunk *c = job->uploads[i].chunk;
        if (c && c->dirty) {
            c->dirty = 0;
            if (fs->dirty_bytes >= c->len) fs->dirty_bytes -= c->len;
            else fs->dirty_bytes = 0;
            if (c->has_data) fs->clean_mem_bytes += c->len;
            if (fs->has_cache && fs->cache.unpin) fs->cache.unpin(fs->cache.ctx, c->key);
        }
    }
    // Temporarily release job's extra refcount eligibility by running eviction after job_free,
    // or evict any other clean chunks already at refcount == 1.
    evict_clean_chunks_locked(fs);
    kernel_mutex_unlock(&fs->lock);
    return result_code;
}

int kernel_cloudfs_commit(KernelCloudFs *fs, const char *memory_blob,
                          char *conflict_ws_out, size_t conflict_ws_cap) {
    CloudCommitJob *job = NULL;
    int err = kernel_cloudfs_cut_commit(fs, memory_blob, &job);
    if (err < 0) return err;
    err = kernel_cloudfs_push_step(fs, job, 0 /* all chunks */, conflict_ws_out, conflict_ws_cap);
    kernel_cloudfs_job_free(job);
    if (err >= 0) {
        kernel_mutex_lock(&fs->lock);
        evict_clean_chunks_locked(fs);
        kernel_mutex_unlock(&fs->lock);
    }
    return err;
}
