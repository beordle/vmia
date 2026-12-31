#include "core/snapshot/lazy.h"

#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/util/sha256.h"
#include "core/util/zstd_decompress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Built-in in-memory SnapshotSource ----------------------------------------------------------

static int memory_source_read(void *context, uint64_t offset, size_t length, void *out) {
    const SnapshotMemorySource *src = context;
    if (!src || offset > src->size || length > src->size - offset) return -LINUX_EINVAL;
    if (length) memcpy(out, src->data + offset, length);
    return 0;
}

void snapshot_source_memory_init(SnapshotSource *source, SnapshotMemorySource *backing,
                                 const void *data, size_t size) {
    backing->data = (const unsigned char *)data;
    backing->size = size;
    source->size = size;
    source->read = memory_source_read;
    source->context = backing;
}

static int sub_source_read(void *ctx, uint64_t offset, size_t length, void *out) {
    const SnapshotSubSource *s = ctx;
    if (!s || !s->parent || !s->parent->read) return -LINUX_EINVAL;
    if (offset > s->size || length > s->size - offset) return -LINUX_EINVAL;
    return s->parent->read(s->parent->context, s->base + offset, length, out);
}

void snapshot_source_sub_init(SnapshotSource *source, SnapshotSubSource *backing,
                              const SnapshotSource *parent, uint64_t base, uint64_t size) {
    backing->parent = parent;
    backing->base = base;
    backing->size = size;
    source->size = size;
    source->read = sub_source_read;
    source->context = backing;
}

// ---- Locking helpers ----------------------------------------------------------------------------

static inline void lazy_lock(SnapshotLazy *lazy) {
    if (lazy->ops && lazy->ops->lock) lazy->ops->lock(lazy->host);
}

static inline void lazy_unlock(SnapshotLazy *lazy) {
    if (lazy->ops && lazy->ops->unlock) lazy->ops->unlock(lazy->host);
}

static inline void lazy_wait(SnapshotLazy *lazy) {
    if (lazy->ops && lazy->ops->wait) {
        lazy->ops->wait(lazy->host);
    } else {
        // Single-threaded fallback: release and re-acquire (should never spin on single-threaded host).
        lazy_unlock(lazy);
        lazy_lock(lazy);
    }
}

static inline void lazy_wake(SnapshotLazy *lazy) {
    if (lazy->ops && lazy->ops->wake) lazy->ops->wake(lazy->host);
}

static void update_missing_count(SnapshotLazy *lazy, int delta) {
    size_t cur = atomic_load_explicit(&lazy->missing_count, memory_order_relaxed);
    if (delta > 0) cur += (size_t)delta;
    else if (cur >= (size_t)(-delta)) cur -= (size_t)(-delta);
    else cur = 0;
    atomic_store_explicit(&lazy->missing_count, cur, memory_order_release);
}

static void maybe_notify_drained(SnapshotLazy *lazy) {
    if (!lazy || !lazy->on_drained || !lazy->armed) return;
    if (atomic_load_explicit(&lazy->missing_count, memory_order_acquire) != 0) return;
    if (atomic_exchange_explicit(&lazy->drained_notified, 1, memory_order_acq_rel) == 0)
        lazy->on_drained(lazy->on_drained_ctx);
}

void snapshot_lazy_set_on_drained(SnapshotLazy *lazy, void (*callback)(void *context), void *context) {
    if (!lazy) return;
    lazy_lock(lazy);
    lazy->on_drained = callback;
    lazy->on_drained_ctx = context;
    atomic_store_explicit(&lazy->drained_notified, 0, memory_order_release);
    lazy_unlock(lazy);
    maybe_notify_drained(lazy);
}

// ---- Lifecycle ----------------------------------------------------------------------------------

void snapshot_lazy_init(SnapshotLazy *lazy, const GuestMemory *memory,
                        const SnapshotSource *source, const SnapshotLazyOps *ops, void *host,
                        size_t chunk_size) {
    memset(lazy, 0, sizeof(*lazy));
    lazy->source = source;
    lazy->ops = ops;
    lazy->host = host;
    lazy->memory = memory;
    size_t page = (memory && memory->page_size) ? memory->page_size : 4096u;
    if (!chunk_size) chunk_size = SNAPSHOT_LAZY_DEFAULT_CHUNK;
    if (chunk_size < page) chunk_size = page;
    // Align chunk_size down to a multiple of page_size.
    chunk_size = (chunk_size / page) * page;
    lazy->chunk_size = chunk_size;
    atomic_store_explicit(&lazy->missing_count, 0, memory_order_relaxed);
}

static void base_release(SnapshotLazyBaseSource *base) {
    if (atomic_fetch_sub_explicit(&base->references, 1, memory_order_acq_rel) != 1) return;
    if (base->close) base->close(base->handle);
    free(base->url);
    free(base->etag);
    free(base);
}

void snapshot_lazy_destroy(SnapshotLazy *lazy) {
    if (!lazy) return;
    free(lazy->chunks);
    lazy->chunks = NULL;
    lazy->count = 0;
    lazy->capacity = 0;
    free(lazy->primary_url);
    free(lazy->primary_etag);
    lazy->primary_url = NULL;
    lazy->primary_etag = NULL;
    for (unsigned i = 0; i < lazy->base_count; ++i) {
        base_release(lazy->bases[i]);
        lazy->bases[i] = NULL;
    }
    lazy->base_count = 0;
    atomic_store_explicit(&lazy->missing_count, 0, memory_order_release);
}

static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *copy = malloc(n + 1);
    if (copy) memcpy(copy, s, n + 1);
    return copy;
}

int snapshot_lazy_set_primary_ref(SnapshotLazy *lazy, const char *url, const char *etag) {
    if (!lazy || !url || !*url) return -LINUX_EINVAL;
    char *u = dup_str(url);
    char *e = etag ? dup_str(etag) : dup_str("");
    if (!u || !e) {
        free(u);
        free(e);
        return -LINUX_ENOMEM;
    }
    lazy_lock(lazy);
    free(lazy->primary_url);
    free(lazy->primary_etag);
    lazy->primary_url = u;
    lazy->primary_etag = e;
    lazy_unlock(lazy);
    return 0;
}

static int add_base(SnapshotLazy *lazy, const char *url, const char *etag, const SnapshotSource *source, void *handle,
                    void (*close)(void *handle), int local) {
    if (!lazy || !url || !*url || !source || !source->read) return -LINUX_EINVAL;
    lazy_lock(lazy);
    for (unsigned i = 0; i < lazy->base_count; ++i) {
        if (!strcmp(lazy->bases[i]->url, url) && (!etag || !*etag || !strcmp(lazy->bases[i]->etag, etag))) {
            lazy_unlock(lazy);
            if (close) close(handle);
            return (int)(i + 1);
        }
    }
    if (lazy->base_count >= SNAPSHOT_LAZY_MAX_BASES) {
        lazy_unlock(lazy);
        return -LINUX_ENOSPC;
    }
    char *u = dup_str(url);
    char *e = etag ? dup_str(etag) : dup_str("");
    SnapshotLazyBaseSource *base = malloc(sizeof(*base));
    if (!u || !e || !base) {
        free(u);
        free(e);
        free(base);
        lazy_unlock(lazy);
        return -LINUX_ENOMEM;
    }
    *base = (SnapshotLazyBaseSource){
        .url = u, .etag = e, .source = *source, .handle = handle, .close = close, .local = local != 0};
    atomic_init(&base->references, 1);
    unsigned idx = lazy->base_count++;
    lazy->bases[idx] = base;
    lazy_unlock(lazy);
    return (int)(idx + 1);
}

int snapshot_lazy_add_base(SnapshotLazy *lazy, const char *url, const char *etag,
                           const SnapshotSource *source, void *handle, void (*close)(void *handle)) {
    return add_base(lazy, url, etag, source, handle, close, 0);
}

int snapshot_lazy_add_local(SnapshotLazy *lazy, const char *name, const SnapshotSource *source) {
    return add_base(lazy, name, "", source, NULL, NULL, 1);
}

static const SnapshotSource *lazy_chunk_source(const SnapshotLazy *lazy, uint8_t source_index) {
    if (source_index == 0) return lazy->source;
    unsigned idx = (unsigned)source_index - 1u;
    if (idx < lazy->base_count) return &lazy->bases[idx]->source;
    return NULL;
}

static void lazy_source_ref(const SnapshotLazy *lazy, uint8_t source_index,
                            const char **url, const char **etag) {
    *url = NULL;
    *etag = NULL;
    if (source_index == 0) {
        *url = lazy->primary_url;
        *etag = lazy->primary_etag ? lazy->primary_etag : "";
    } else if ((unsigned)(source_index - 1u) < lazy->base_count) {
        *url = lazy->bases[source_index - 1u]->url;
        *etag = lazy->bases[source_index - 1u]->etag;
    }
}

static size_t lower_bound_chunk(const SnapshotLazy *lazy, uint64_t address);

int snapshot_lazy_missing(SnapshotLazy *lazy, SnapshotLazyMissing **missing, size_t *count) {
    *missing = NULL, *count = 0;
    if (!lazy || !snapshot_lazy_active(lazy)) return 0;
    lazy_lock(lazy);
    size_t found = 0;
    for (size_t i = 0; i < lazy->count;) {
        uint8_t state = lazy->chunks[i].state;
        if (state == SNAPSHOT_CHUNK_FETCHING) {
            lazy_wait(lazy);
            found = i = 0; // the table may have changed meanwhile
            continue;
        }
        found += state == SNAPSHOT_CHUNK_MISSING;
        ++i;
    }
    SnapshotLazyMissing *list = found ? calloc(found, sizeof(*list)) : NULL;
    int error = found && !list ? -LINUX_ENOMEM : 0;
    for (size_t i = 0; i < lazy->count && *count < found && !error; ++i) {
        const SnapshotLazyChunk *c = &lazy->chunks[i];
        if (c->state != SNAPSHOT_CHUNK_MISSING) continue;
        const SnapshotSource *source = lazy_chunk_source(lazy, c->source_index);
        if (!source) {
            error = -LINUX_EIO;
            break;
        }
        SnapshotLazyMissing *m = &list[(*count)++];
        *m = (SnapshotLazyMissing){.chunk = *c, .source = *source};
        m->local = c->source_index && lazy->bases[c->source_index - 1u]->local;
        if (!m->local) lazy_source_ref(lazy, c->source_index, &m->url, &m->etag);
    }
    lazy_unlock(lazy);
    if (error) free(list), list = NULL, *count = 0;
    *missing = list;
    return error;
}

void snapshot_lazy_stop(SnapshotLazy *lazy) {
    if (!lazy) return;
    lazy_lock(lazy);
    lazy->stopped = 1;
    lazy_wake(lazy);
    lazy_unlock(lazy);
}

// ---- Chunk table helpers (caller holds lazy_lock) -----------------------------------------------

// Returns the first index whose end (start + length) > address, or lazy->count.
static size_t lower_bound_chunk(const SnapshotLazy *lazy, uint64_t address) {
    size_t lo = 0, hi = lazy->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t end = lazy->chunks[mid].start + lazy->chunks[mid].length;
        if (end <= address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static int ensure_capacity(SnapshotLazy *lazy, size_t need) {
    if (need <= lazy->capacity) return 0;
    size_t next = lazy->capacity ? lazy->capacity * 2 : 64;
    while (next < need) next *= 2;
    SnapshotLazyChunk *grown = realloc(lazy->chunks, next * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    lazy->chunks = grown;
    lazy->capacity = next;
    return 0;
}

static int insert_chunk_locked(SnapshotLazy *lazy, const SnapshotLazyChunk *chunk) {
    size_t pos = lower_bound_chunk(lazy, chunk->start);
    // Reject overlap with existing active chunks.
    if (pos < lazy->count && lazy->chunks[pos].start < chunk->start + chunk->length) {
        return -LINUX_EEXIST;
    }
    int err = ensure_capacity(lazy, lazy->count + 1);
    if (err) return err;
    if (pos < lazy->count) {
        memmove(&lazy->chunks[pos + 1], &lazy->chunks[pos],
                (lazy->count - pos) * sizeof(SnapshotLazyChunk));
    }
    lazy->chunks[pos] = *chunk;
    lazy->count++;
    lazy->stats.chunks_total++;
    update_missing_count(lazy, +1);
    return 0;
}

int snapshot_lazy_add_from(SnapshotLazy *lazy, uint8_t source_index, uint64_t start, uint64_t length,
                           uint64_t source_offset, uint64_t stored_length,
                           uint8_t codec, int shared, const uint8_t sha256[32]) {
    if (!lazy || !length) return -LINUX_EINVAL;
    const SnapshotSource *src = lazy_chunk_source(lazy, source_index);
    if (!src) return -LINUX_EINVAL;
    if (codec != SNAPSHOT_LAZY_CODEC_RAW) {
        if (!stored_length) return -LINUX_EINVAL;
        if (codec != SNAPSHOT_LAZY_CODEC_LZ4 && codec != SNAPSHOT_LAZY_CODEC_ZSTD && (!lazy->ops || !lazy->ops->decompress)) return -LINUX_ENOTSUP;
    } else if (stored_length != length) {
        return -LINUX_EINVAL;
    }
    if (start > UINT64_MAX - length) return -LINUX_EINVAL;
    if (source_offset > src->size || stored_length > src->size - source_offset)
        return -LINUX_EINVAL;

    size_t page = (lazy->memory && lazy->memory->page_size) ? lazy->memory->page_size : 4096u;
    if ((start % page) || (length % page)) return -LINUX_EINVAL;

    lazy_lock(lazy);
    int err = 0;
    if (sha256 || codec != SNAPSHOT_LAZY_CODEC_RAW) {
        // Verified or compressed chunks cannot be split because the digest/frame covers the whole chunk.
        SnapshotLazyChunk c;
        memset(&c, 0, sizeof(c));
        c.start = start;
        c.length = length;
        c.source_offset = source_offset;
        c.stored_length = stored_length;
        c.codec = codec;
        c.shared = shared ? 1 : 0;
        c.source_index = source_index;
        if (sha256) {
            c.has_sha256 = 1;
            memcpy(c.sha256, sha256, 32);
        }
        c.state = SNAPSHOT_CHUNK_MISSING;
        err = insert_chunk_locked(lazy, &c);
    } else {
        uint64_t off = 0;
        while (off < length) {
            uint64_t piece = length - off;
            if (piece > lazy->chunk_size) piece = lazy->chunk_size;
            SnapshotLazyChunk c;
            memset(&c, 0, sizeof(c));
            c.start = start + off;
            c.length = piece;
            c.source_offset = source_offset + off;
            c.stored_length = piece;
            c.codec = codec;
            c.shared = shared ? 1 : 0;
            c.source_index = source_index;
            c.has_sha256 = 0;
            c.state = SNAPSHOT_CHUNK_MISSING;
            err = insert_chunk_locked(lazy, &c);
            if (err) break;
            off += piece;
        }
    }
    lazy_unlock(lazy);
    return err;
}

int snapshot_lazy_add(SnapshotLazy *lazy, uint64_t start, uint64_t length,
                      uint64_t source_offset, uint64_t stored_length,
                      uint8_t codec, int shared, const uint8_t sha256[32]) {
    return snapshot_lazy_add_from(lazy, 0, start, length, source_offset, stored_length, codec, shared, sha256);
}

static int fetch_and_fill_locked(SnapshotLazy *lazy, size_t idx, int reason, int report_fatal);

// Whether the mapping at `address` holds a read-only image's bytes, which no process can change.
static int immutable_at(const GuestMemory *memory, uint64_t address) {
    size_t i = 0;
    return memory && mm_find_region(memory, address, &i) &&
           (guest_region_at(memory, i)->permissions & GUEST_IMAGE_COPY);
}

int snapshot_lazy_arm_all(SnapshotLazy *lazy) {
    if (!lazy || !lazy->ops || !lazy->ops->arm) return 0;
    lazy_lock(lazy);
    int err = 0;
    for (size_t i = 0; i < lazy->count; ++i) {
        SnapshotLazyChunk *c = &lazy->chunks[i];
        if (c->state != SNAPSHOT_CHUNK_MISSING) continue;
        err = lazy->ops->arm(lazy->host, c->start, (size_t)c->length, c->shared);
        if (err) break;
    }
    // Shared mappings (MAP_SHARED: e.g. libdispatch/logd firehose buffers, IOSurfaces)
    // must be hydrated eagerly before the restore barrier opens so a later-faulting
    // process cannot overwrite live writes made by an earlier process with stale bytes.
    // Of a file of a read-only root nobody writes them: where the host can serve that (lazy_images), they
    // come when they are read, as private memory does.
    for (size_t i = 0; !err && i < lazy->count; ++i) {
        if (lazy->chunks[i].state == SNAPSHOT_CHUNK_MISSING && lazy->chunks[i].shared &&
            !(lazy->ops->lazy_images && immutable_at(lazy->memory, lazy->chunks[i].start)))
            err = fetch_and_fill_locked(lazy, i, 1 /* FILL_REASON_READY */, 0);
    }
    if (!err) lazy->armed = 1;
    lazy_unlock(lazy);
    if (!err) maybe_notify_drained(lazy);
    return err;
}

// ---- Current permission lookup from GuestMemory -------------------------------------------------

// Looks up the current access permissions for [start, start + length) in GuestMemory.
// Because mprotect(2) may have split a chunk into subranges with different permissions after
// restore, fill_chunk_apply() iterates subranges matching current GuestRegion boundaries.
static int current_perms_at(const GuestMemory *memory, uint64_t addr, unsigned *perms, uint64_t *end_out) {
    if (!memory) {
        *perms = GUEST_READ | GUEST_WRITE;
        *end_out = UINT64_MAX;
        return 1;
    }
    size_t idx = 0;
    if (mm_find_region(memory, addr, &idx)) {
        const GuestRegion *r = guest_region_at(memory, idx);
        *perms = r->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
        *end_out = r->start.value + r->size;
        return 1;
    }
    if (memory->stack.size && addr >= memory->stack.start.value &&
        addr - memory->stack.start.value < memory->stack.size) {
        *perms = memory->stack.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
        *end_out = memory->stack.start.value + memory->stack.size;
        return 1;
    }
    return 0;
}

// ---- Core chunk fill engine (caller holds lazy_lock; lock is dropped during I/O) ----------------

enum {
    FILL_REASON_FAULT = 0,
    FILL_REASON_READY = 1,
    FILL_REASON_PREFETCH = 2,
    FILL_REASON_BG = 3,
};

// Fetches and installs chunk at `idx` (which MUST be in SNAPSHOT_CHUNK_MISSING state).
// Drops `lazy_lock` during source->read + SHA-256 verification, re-acquires it before fill.
// Returns 0 on success (or if chunk was dropped concurrently), or negative Linux errno.
static int fetch_and_fill_locked(SnapshotLazy *lazy, size_t idx, int reason, int report_fatal) {
    SnapshotLazyChunk snap = lazy->chunks[idx];
    uint64_t target_start = snap.start;
    lazy->chunks[idx].state = SNAPSHOT_CHUNK_FETCHING;
    lazy_unlock(lazy);

    unsigned char *buf = malloc((size_t)snap.length);
    unsigned char *raw = (snap.codec != SNAPSHOT_LAZY_CODEC_RAW) ? malloc((size_t)snap.stored_length) : NULL;
    int err = 0;
    int retries = 0;
    const char *why = "out of memory";
    if (!buf || (snap.codec != SNAPSHOT_LAZY_CODEC_RAW && !raw)) {
        err = -LINUX_ENOMEM;
    } else {
        const SnapshotSource *chunk_src = lazy_chunk_source(lazy, snap.source_index);
        if (!chunk_src || !chunk_src->read) {
            err = -LINUX_EIO;
            why = "missing base snapshot source";
        } else for (int attempt = 0; attempt <= SNAPSHOT_LAZY_RETRIES; ++attempt) {
            if (snap.codec == SNAPSHOT_LAZY_CODEC_RAW) {
                err = chunk_src->read(chunk_src->context, snap.source_offset, (size_t)snap.stored_length, buf);
            } else {
                err = chunk_src->read(chunk_src->context, snap.source_offset, (size_t)snap.stored_length, raw);
                if (!err) {
                    if (snap.codec == SNAPSHOT_LAZY_CODEC_LZ4) {
                        err = snapshot_lz4_decompress(raw, (size_t)snap.stored_length, buf, (size_t)snap.length);
                        if (err) why = "decompression failed";
                    } else if (snap.codec == SNAPSHOT_LAZY_CODEC_ZSTD) {
                        err = snapshot_zstd_decompress(raw, (size_t)snap.stored_length, buf, (size_t)snap.length);
                        if (err) why = "decompression failed";
                    } else if (!lazy->ops || !lazy->ops->decompress) {
                        err = -LINUX_ENOTSUP;
                        why = "no decompressor";
                    } else {
                        err = lazy->ops->decompress(lazy->host, snap.codec, raw, (size_t)snap.stored_length,
                                                    buf, (size_t)snap.length);
                        if (err) why = "decompression failed";
                    }
                }
            }
            if (!err && snap.has_sha256) {
                uint8_t digest[32];
                sha256(buf, (size_t)snap.length, digest);
                if (memcmp(digest, snap.sha256, 32) != 0) {
                    err = -LINUX_EIO;
                    why = "checksum mismatch";
                }
            } else if (err && strcmp(why, "decompression failed") != 0 && strcmp(why, "no decompressor") != 0) {
                why = "source read failed";
            }
            if (!err) break;
            if (err == -LINUX_EAGAIN || err == -LINUX_ESTALE || err == -LINUX_ENOTSUP || err == -LINUX_EINVAL) break;
            if (attempt < SNAPSHOT_LAZY_RETRIES) ++retries;
        }
    }
    free(raw);

    lazy_lock(lazy);
    lazy->stats.source_reads += (uint64_t)(retries + (buf ? 1 : 0));
    lazy->stats.retries += (uint64_t)retries;
    if (!err) lazy->stats.source_bytes += snap.stored_length;

    // Re-locate the chunk by address (the array may have been modified by drop/split while unlocked).
    size_t cur_idx = lower_bound_chunk(lazy, target_start);
    if (cur_idx >= lazy->count || lazy->chunks[cur_idx].start != target_start ||
        lazy->chunks[cur_idx].state != SNAPSHOT_CHUNK_FETCHING) {
        // Chunk was dropped or replaced while we were fetching.
        free(buf);
        lazy_wake(lazy);
        return 0;
    }

    if (err) {
        lazy->chunks[cur_idx].state = SNAPSHOT_CHUNK_MISSING;
        if (err != -LINUX_EAGAIN) lazy->stats.errors++;
        free(buf);
        lazy_wake(lazy);
        if (err != -LINUX_EAGAIN && report_fatal && lazy->ops && lazy->ops->fatal) {
            char msg[128];
            snprintf(msg, sizeof(msg), "lost the snapshot's memory at 0x%llx: %s",
                     (unsigned long long)target_start, why);
            lazy->ops->fatal(lazy->host, target_start, msg);
        }
        return err;
    }

    // Apply filled bytes, respecting any subrange permission changes made by mprotect(2).
    uint64_t cur_start = lazy->chunks[cur_idx].start;
    uint64_t cur_len = lazy->chunks[cur_idx].length;
    uint64_t cur_end = cur_start + cur_len;
    // Account for possible left-trim while unlocked (rare, since drop skips FETCHING, handled below).
    uint64_t buf_base = cur_start - snap.start;

    int fill_err = 0;
    if (lazy->ops && lazy->ops->fill) {
        for (uint64_t at = cur_start; at < cur_end;) {
            unsigned perms = GUEST_READ | GUEST_WRITE;
            uint64_t reg_end = cur_end;
            if (!current_perms_at(lazy->memory, at, &perms, &reg_end)) {
                // Subrange was unmapped; advance by one page.
                size_t page = (lazy->memory && lazy->memory->page_size) ? lazy->memory->page_size : 4096u;
                at += page;
                continue;
            }
            if (reg_end > cur_end) reg_end = cur_end;
            uint64_t span = reg_end - at;
            fill_err = lazy->ops->fill(lazy->host, at, (size_t)span,
                                       buf + buf_base + (at - cur_start), perms, snap.shared);
            if (fill_err) break;
            at = reg_end;
        }
    }

    free(buf);

    if (fill_err) {
        lazy->chunks[cur_idx].state = SNAPSHOT_CHUNK_MISSING;
        lazy->stats.errors++;
        lazy_wake(lazy);
        if (report_fatal && lazy->ops && lazy->ops->fatal) {
            char msg[128];
            snprintf(msg, sizeof(msg), "cannot install snapshot memory at 0x%llx",
                     (unsigned long long)cur_start);
            lazy->ops->fatal(lazy->host, cur_start, msg);
        }
        return fill_err;
    }

    lazy->chunks[cur_idx].state = SNAPSHOT_CHUNK_READY;
    lazy->stats.chunks_filled++;
    if (reason == FILL_REASON_FAULT) lazy->stats.fault_fills++;
    else if (reason == FILL_REASON_READY) lazy->stats.ready_fills++;
    else if (reason == FILL_REASON_PREFETCH) lazy->stats.prefetch_fills++;
    else lazy->stats.bg_fills++;
    update_missing_count(lazy, -1);
    lazy_wake(lazy);
    return 0;
}

// Ensures chunk covering `address` is filled. Caller holds lazy_lock.
// Returns 1 if address belonged to a missing/fetching chunk (now filled), 0 if not found/already ready, <0 on error.
static int ensure_address_locked(SnapshotLazy *lazy, uint64_t address, int reason, int report_fatal) {
    int waited = 0;
    for (;;) {
        size_t idx = lower_bound_chunk(lazy, address);
        if (idx >= lazy->count) return 0;
        SnapshotLazyChunk *c = &lazy->chunks[idx];
        if (address < c->start || address >= c->start + c->length) return 0;
        if (c->state == SNAPSHOT_CHUNK_DROPPED) return 0;
        if (c->state == SNAPSHOT_CHUNK_READY) return waited ? 1 : 0;
        if (c->state == SNAPSHOT_CHUNK_FETCHING) {
            c->priority = 1;
            waited = 1;
            lazy_wait(lazy);
            continue;
        }
        c->priority = 1;
        int err = fetch_and_fill_locked(lazy, idx, reason, report_fatal);
        return err ? err : 1;
    }
}

// ---- Public operations --------------------------------------------------------------------------

int snapshot_lazy_chunk_ready(SnapshotLazy *lazy, uint64_t address) {
    if (!lazy) return 0;
    lazy_lock(lazy);
    size_t idx = lower_bound_chunk(lazy, address);
    int ready = (idx < lazy->count && address >= lazy->chunks[idx].start &&
                 address < lazy->chunks[idx].start + lazy->chunks[idx].length &&
                 lazy->chunks[idx].state == SNAPSHOT_CHUNK_READY);
    lazy_unlock(lazy);
    return ready;
}

int snapshot_lazy_fault(SnapshotLazy *lazy, uint64_t address) {
    if (!snapshot_lazy_active(lazy)) return 0;
    lazy_lock(lazy);
    int r = ensure_address_locked(lazy, address, FILL_REASON_FAULT, 1);
    uint64_t run_src_start = 0, run_src_end = 0;
    if (r == 1 && lazy->prefetch && lazy->prefetch->on_fault) {
        size_t idx = lower_bound_chunk(lazy, address);
        if (idx < lazy->count) {
            uint64_t f_start = lazy->chunks[idx].start;
            uint64_t f_end = f_start + lazy->chunks[idx].length;
            uint64_t extra = lazy->prefetch->on_fault(lazy->prefetch->context, f_start, f_end, &lazy->stats);
            if (extra > 0 && (!lazy->budget || !lazy->budget->allow_prefetch ||
                              lazy->budget->allow_prefetch(lazy->budget->context, extra, &lazy->stats))) {
                uint64_t gathered = 0;
                for (size_t j = idx + 1; j < lazy->count && gathered < extra; ++j) {
                    const SnapshotLazyChunk *c = &lazy->chunks[j];
                    if (c->state != SNAPSHOT_CHUNK_MISSING || c->codec != SNAPSHOT_LAZY_CODEC_RAW ||
                        c->source_index != 0)
                        break;
                    if (gathered == 0) {
                        run_src_start = c->source_offset;
                        run_src_end = c->source_offset + c->stored_length;
                    } else {
                        if (c->source_offset != run_src_end) break;
                        run_src_end += c->stored_length;
                    }
                    gathered += c->length;
                }
            }
        }
    }
    lazy_unlock(lazy);
    if (r == 1 && run_src_end > run_src_start)
        (void)snapshot_lazy_prefetch_source_range(lazy, run_src_start, run_src_end);
    if (r == 1) maybe_notify_drained(lazy);
    return r;
}

int snapshot_lazy_ready(SnapshotLazy *lazy, uint64_t start, size_t size) {
    if (!size || !snapshot_lazy_active(lazy)) return 0;
    if (lazy->ops && lazy->ops->loaded && lazy->armed && lazy->ops->loaded(lazy->host, start, size)) return 0;
    uint64_t end = (start > UINT64_MAX - size) ? UINT64_MAX : start + size;
    lazy_lock(lazy);
    int err = 0;
    uint64_t cursor = start;
    while (cursor < end) {
        size_t idx = lower_bound_chunk(lazy, cursor);
        if (idx >= lazy->count) break;
        SnapshotLazyChunk *c = &lazy->chunks[idx];
        if (c->start >= end) break;
        uint64_t next_cursor = c->start + c->length;
        if (c->state == SNAPSHOT_CHUNK_MISSING) {
            c->priority = 1;
            err = fetch_and_fill_locked(lazy, idx, FILL_REASON_READY, 1);
            if (err) break;
            // Re-check from cursor in case array shifted.
            continue;
        } else if (c->state == SNAPSHOT_CHUNK_FETCHING) {
            c->priority = 1;
            lazy_wait(lazy);
            continue;
        }
        cursor = next_cursor;
    }
    lazy_unlock(lazy);
    return err;
}

int snapshot_lazy_prefetch(SnapshotLazy *lazy, const uint64_t *addresses, size_t count) {
    if (!lazy || !addresses || !count || !snapshot_lazy_active(lazy)) return 0;
    lazy_lock(lazy);
    int err = 0;
    for (size_t i = 0; i < count; ++i) {
        int r = ensure_address_locked(lazy, addresses[i], FILL_REASON_PREFETCH, 0);
        if (r < 0) {
            err = r;
            break;
        }
    }
    lazy_unlock(lazy);
    return err;
}

int snapshot_lazy_fill_from_buffer(SnapshotLazy *lazy, const unsigned char *buf,
                                   uint64_t buf_start, uint64_t buf_end,
                                   uint64_t range_start, uint64_t range_end) {
    if (!lazy || !buf || buf_end <= buf_start || range_end <= range_start || !snapshot_lazy_active(lazy))
        return 0;
    if (range_start < buf_start) range_start = buf_start;
    if (range_end > buf_end) range_end = buf_end;
    if (range_end <= range_start) return 0;
    int filled = 0, err = 0;
    lazy_lock(lazy);
    for (size_t i = 0; i < lazy->count; ++i) {
        SnapshotLazyChunk *c = &lazy->chunks[i];
        if (c->state != SNAPSHOT_CHUNK_MISSING || c->source_index != 0) continue;
        if (c->codec != SNAPSHOT_LAZY_CODEC_RAW && c->codec != SNAPSHOT_LAZY_CODEC_LZ4 &&
            c->codec != SNAPSHOT_LAZY_CODEC_ZSTD && (!lazy->ops || !lazy->ops->decompress)) continue;
        if (c->source_offset < range_start || c->source_offset >= range_end ||
            c->stored_length > range_end - c->source_offset) continue;
        const unsigned char *raw_payload = buf + (c->source_offset - buf_start);
        unsigned char *decoded = NULL;
        const unsigned char *payload = raw_payload;
        if (c->codec != SNAPSHOT_LAZY_CODEC_RAW) {
            decoded = malloc((size_t)c->length);
            if (!decoded) continue;
            int derr = (c->codec == SNAPSHOT_LAZY_CODEC_LZ4)
                           ? snapshot_lz4_decompress(raw_payload, (size_t)c->stored_length, decoded, (size_t)c->length)
                           : (c->codec == SNAPSHOT_LAZY_CODEC_ZSTD)
                                 ? snapshot_zstd_decompress(raw_payload, (size_t)c->stored_length, decoded,
                                                            (size_t)c->length)
                                 : lazy->ops->decompress(lazy->host, c->codec, raw_payload, (size_t)c->stored_length,
                                                         decoded, (size_t)c->length);
            if (derr) {
                free(decoded);
                continue;
            }
            payload = decoded;
        }
        if (c->has_sha256) {
            uint8_t digest[SHA256_DIGEST_BYTES];
            Sha256 hash;
            sha256_init(&hash);
            sha256_update(&hash, payload, (size_t)c->length);
            sha256_final(&hash, digest);
            if (memcmp(digest, c->sha256, SHA256_DIGEST_BYTES) != 0) {
                free(decoded);
                continue;
            }
        }
        if (lazy->ops && lazy->ops->fill) {
            uint64_t cur_end = c->start + c->length;
            for (uint64_t at = c->start; at < cur_end;) {
                unsigned perms = GUEST_READ | GUEST_WRITE;
                uint64_t reg_end = cur_end;
                if (!current_perms_at(lazy->memory, at, &perms, &reg_end)) {
                    size_t page = (lazy->memory && lazy->memory->page_size) ? lazy->memory->page_size : 4096u;
                    at += page;
                    continue;
                }
                if (reg_end > cur_end) reg_end = cur_end;
                int fill_err = lazy->ops->fill(lazy->host, at, (size_t)(reg_end - at),
                                               payload + (at - c->start), perms, c->shared);
                if (fill_err < 0) {
                    err = fill_err;
                    break;
                }
                at = reg_end;
            }
        }
        free(decoded);
        if (err < 0) break;
        c->state = SNAPSHOT_CHUNK_READY;
        lazy->stats.chunks_filled++;
        lazy->stats.prefetch_fills++;
        update_missing_count(lazy, -1);
        ++filled;
    }
    lazy_unlock(lazy);
    return err < 0 ? err : filled;
}

int snapshot_lazy_prefetch_source_range(SnapshotLazy *lazy, uint64_t file_start, uint64_t file_end) {
    if (!lazy || !lazy->source || !lazy->source->read || file_end <= file_start || !snapshot_lazy_active(lazy))
        return 0;
    uint64_t span = file_end - file_start;
    if (span > (UINT64_C(16) << 20)) return 0; // cap single hot-bundle prefetch at 16 MiB
    unsigned char *buf = malloc((size_t)span);
    if (!buf) return -LINUX_ENOMEM;
    int err = lazy->source->read(lazy->source->context, file_start, (size_t)span, buf);
    if (err < 0) {
        free(buf);
        return err;
    }
    lazy_lock(lazy);
    lazy->stats.source_reads++;
    lazy->stats.source_bytes += span;
    lazy_unlock(lazy);
    int filled = snapshot_lazy_fill_from_buffer(lazy, buf, file_start, file_end, file_start, file_end);
    free(buf);
    return filled;
}

// ---- Pluggable prefetch and budget policies -----------------------------------------------------

void snapshot_lazy_set_policies(SnapshotLazy *lazy, const SnapshotPrefetchPolicy *prefetch,
                                const SnapshotBudgetPolicy *budget) {
    if (!lazy) return;
    lazy_lock(lazy);
    lazy->prefetch = prefetch;
    lazy->budget = budget;
    lazy_unlock(lazy);
}

static uint64_t seq_prefetch_on_fault(void *context, uint64_t fault_start, uint64_t fault_end,
                                      const SnapshotLazyStats *stats) {
    (void)stats;
    SnapshotSequentialPrefetch *s = context;
    if (!s || !s->max_window) return 0;
    uint64_t chunk_len = fault_end > fault_start ? fault_end - fault_start : SNAPSHOT_LAZY_DEFAULT_CHUNK;
    if (s->last_end && fault_start >= s->last_end && fault_start - s->last_end <= s->max_window) {
        // Sequential access detected: double prefetch window up to max_window.
        uint64_t next = s->current_window ? s->current_window * 2 : chunk_len * 2;
        s->current_window = next > s->max_window ? s->max_window : next;
    } else {
        // Random jump: keep prefetch conservative (1–2 neighbor chunks).
        s->current_window = chunk_len * 2 < s->max_window ? chunk_len * 2 : s->max_window;
    }
    s->last_end = fault_end;
    return s->current_window;
}

void snapshot_prefetch_sequential_init(SnapshotSequentialPrefetch *state, uint64_t max_window,
                                       SnapshotPrefetchPolicy *out_policy) {
    memset(state, 0, sizeof(*state));
    state->max_window = max_window ? max_window : (UINT64_C(1) << 20);
    out_policy->on_fault = seq_prefetch_on_fault;
    out_policy->context = state;
}

static int byte_budget_allow(void *context, uint64_t bytes, const SnapshotLazyStats *stats) {
    const SnapshotByteBudget *b = context;
    if (!b || !b->max_bytes) return 1;
    uint64_t used = stats ? stats->source_bytes : 0;
    return used <= b->max_bytes && bytes <= b->max_bytes - used;
}

void snapshot_budget_bytes_init(SnapshotByteBudget *state, uint64_t max_bytes,
                                SnapshotBudgetPolicy *out_policy) {
    state->max_bytes = max_bytes;
    out_policy->allow_prefetch = byte_budget_allow;
    out_policy->context = state;
}

int snapshot_lazy_step(SnapshotLazy *lazy) {
    if (!lazy) return 0;
    if (!snapshot_lazy_active(lazy)) {
        maybe_notify_drained(lazy);
        return 0;
    }
    lazy_lock(lazy);
    if (lazy->stopped) {
        lazy_unlock(lazy);
        return 0;
    }
    size_t pick = lazy->count;
    for (size_t i = 0; i < lazy->count; ++i) {
        if (lazy->chunks[i].state != SNAPSHOT_CHUNK_MISSING) continue;
        if (lazy->chunks[i].priority) {
            pick = i;
            break;
        }
        if (pick == lazy->count) pick = i;
    }
    if (pick == lazy->count) {
        lazy_unlock(lazy);
        maybe_notify_drained(lazy);
        return 0;
    }
    int reason = lazy->chunks[pick].priority ? FILL_REASON_FAULT : FILL_REASON_BG;
    if (reason == FILL_REASON_BG && lazy->budget && lazy->budget->allow_prefetch &&
        !lazy->budget->allow_prefetch(lazy->budget->context, lazy->chunks[pick].length, &lazy->stats)) {
        lazy_unlock(lazy);
        return 0;
    }
    int err = fetch_and_fill_locked(lazy, pick, reason, 1);
    lazy_unlock(lazy);
    if (!err) maybe_notify_drained(lazy);
    return err ? err : 1;
}

int snapshot_lazy_drain(SnapshotLazy *lazy) {
    if (!lazy || !snapshot_lazy_active(lazy)) return 0;
    lazy_lock(lazy);
    int err = 0;
    for (;;) {
        size_t missing_idx = lazy->count;
        int has_fetching = 0;
        for (size_t i = 0; i < lazy->count; ++i) {
            if (lazy->chunks[i].state == SNAPSHOT_CHUNK_MISSING) {
                missing_idx = i;
                break;
            }
            if (lazy->chunks[i].state == SNAPSHOT_CHUNK_FETCHING) has_fetching = 1;
        }
        if (missing_idx < lazy->count) {
            err = fetch_and_fill_locked(lazy, missing_idx, FILL_REASON_READY, 1);
            if (err) break;
            continue;
        }
        if (has_fetching) {
            lazy_wait(lazy);
            continue;
        }
        break;
    }
    lazy_unlock(lazy);
    return err;
}

void snapshot_lazy_drop(SnapshotLazy *lazy, uint64_t start, uint64_t size) {
    if (!size || !snapshot_lazy_active(lazy)) return;
    uint64_t end = (start > UINT64_MAX - size) ? UINT64_MAX : start + size;
    lazy_lock(lazy);
    for (size_t i = lower_bound_chunk(lazy, start); i < lazy->count;) {
        SnapshotLazyChunk *c = &lazy->chunks[i];
        if (c->start >= end) break;
        uint64_t c_start = c->start;
        uint64_t c_end = c_start + c->length;
        if (c->state == SNAPSHOT_CHUNK_READY || c->state == SNAPSHOT_CHUNK_DROPPED) {
            ++i;
            continue;
        }
        if (c->state == SNAPSHOT_CHUNK_FETCHING) {
            // Wait for in-flight fetch to finish before dropping so it doesn't race with unmap.
            lazy_wait(lazy);
            i = lower_bound_chunk(lazy, start);
            continue;
        }
        // Chunk is MISSING and overlaps [start, end).
        uint64_t ov_start = start > c_start ? start : c_start;
        uint64_t ov_end = end < c_end ? end : c_end;
        int full_drop = (ov_start <= c_start && ov_end >= c_end);
        // Compressed chunks cannot be byte-trimmed at uncompressed offsets: materialize first
        // on partial drop so the surviving subrange keeps valid bytes.
        if (!full_drop && c->codec != SNAPSHOT_LAZY_CODEC_RAW) {
            (void)fetch_and_fill_locked(lazy, i, FILL_REASON_READY, 1);
            i = lower_bound_chunk(lazy, ov_end);
            continue;
        }
        int shared_flag = c->shared;
        if (full_drop) {
            // Full drop.
            c->state = SNAPSHOT_CHUNK_DROPPED;
            lazy->stats.chunks_dropped++;
            update_missing_count(lazy, -1);
            ++i;
        } else if (ov_start <= c_start && ov_end < c_end) {
            // Left trim: keep [ov_end, c_end).
            uint64_t trimmed = ov_end - c_start;
            c->start = ov_end;
            c->length -= trimmed;
            c->source_offset += trimmed;
            c->stored_length -= trimmed;
            c->has_sha256 = 0; // digest no longer covers trimmed slice
            ++i;
        } else if (ov_start > c_start && ov_end >= c_end) {
            // Right trim: keep [c_start, ov_start).
            uint64_t keep = ov_start - c_start;
            c->length = keep;
            c->stored_length = keep;
            c->has_sha256 = 0;
            ++i;
        } else {
            // Middle split: keep [c_start, ov_start) and [ov_end, c_end).
            SnapshotLazyChunk right = *c;
            uint64_t right_shift = ov_end - c_start;
            right.start = ov_end;
            right.length = c_end - ov_end;
            right.source_offset = c->source_offset + right_shift;
            right.stored_length = right.length;
            right.has_sha256 = 0;
            right.state = SNAPSHOT_CHUNK_MISSING;

            c->length = ov_start - c_start;
            c->stored_length = c->length;
            c->has_sha256 = 0;

            if (!ensure_capacity(lazy, lazy->count + 1)) {
                if (i + 1 < lazy->count) {
                    memmove(&lazy->chunks[i + 2], &lazy->chunks[i + 1],
                            (lazy->count - (i + 1)) * sizeof(SnapshotLazyChunk));
                }
                lazy->chunks[i + 1] = right;
                lazy->count++;
                lazy->stats.chunks_total++;
                update_missing_count(lazy, +1);
            }
            i += 2;
        }
        // Unarm any still-mapped subrange of [ov_start, ov_end) (e.g. MADV_DONTNEED) so future
        // accesses do not fault on a dropped PROT_NONE / GUEST_WINDOW_PAGE_LAZY page.
        if (lazy->armed && lazy->ops && lazy->ops->unarm) {
            for (uint64_t at = ov_start; at < ov_end;) {
                unsigned perms = 0;
                uint64_t reg_end = ov_end;
                if (!current_perms_at(lazy->memory, at, &perms, &reg_end)) {
                    size_t page = (lazy->memory && lazy->memory->page_size) ? lazy->memory->page_size : 4096u;
                    at += page;
                    continue;
                }
                if (reg_end > ov_end) reg_end = ov_end;
                lazy->ops->unarm(lazy->host, at, (size_t)(reg_end - at), perms, shared_flag);
                at = reg_end;
            }
        }
    }
    lazy_wake(lazy);
    lazy_unlock(lazy);
}

void snapshot_lazy_drop_all(SnapshotLazy *lazy) {
    if (!lazy || !snapshot_lazy_active(lazy)) return;
    lazy_lock(lazy);
    for (size_t i = 0; i < lazy->count; ++i) {
        if (lazy->chunks[i].state == SNAPSHOT_CHUNK_MISSING ||
            lazy->chunks[i].state == SNAPSHOT_CHUNK_FETCHING) {
            lazy->chunks[i].state = SNAPSHOT_CHUNK_DROPPED;
            lazy->stats.chunks_dropped++;
        }
    }
    atomic_store_explicit(&lazy->missing_count, 0, memory_order_release);
    lazy_wake(lazy);
    lazy_unlock(lazy);
}

int snapshot_lazy_fork(SnapshotLazy *dst, SnapshotLazy *src, const GuestMemory *child_memory,
                       const SnapshotLazyOps *ops, void *host) {
    if (!dst || !src || !child_memory || !snapshot_lazy_active(src)) return 0;
    snapshot_lazy_init(dst, child_memory, src->source, ops, host, src->chunk_size);
    lazy_lock(src);
    int err = 0;
    // The chunks name their sources by index, and a save of the child names the primary by its address.
    for (unsigned i = 0; i < src->base_count; ++i) {
        atomic_fetch_add_explicit(&src->bases[i]->references, 1, memory_order_relaxed);
        dst->bases[dst->base_count++] = src->bases[i];
    }
    if ((src->primary_url && !(dst->primary_url = dup_str(src->primary_url))) ||
        (src->primary_etag && !(dst->primary_etag = dup_str(src->primary_etag)))) err = -LINUX_ENOMEM;
    for (size_t i = 0; !err && i < src->count; ++i) {
        const SnapshotLazyChunk *c = &src->chunks[i];
        if (c->state != SNAPSHOT_CHUNK_MISSING && c->state != SNAPSHOT_CHUNK_FETCHING) continue;
        size_t ridx = 0;
        if (mm_find_region(child_memory, c->start, &ridx)) {
            if (guest_region_at(child_memory, ridx)->permissions & GUEST_WIPEONFORK) continue;
        } else if (!child_memory->stack.size || c->start < child_memory->stack.start.value ||
                   c->start - child_memory->stack.start.value >= child_memory->stack.size) {
            continue;
        }
        err = ensure_capacity(dst, dst->count + 1);
        if (err) break;
        SnapshotLazyChunk copy = *c;
        copy.state = SNAPSHOT_CHUNK_MISSING;
        copy.priority = 0;
        dst->chunks[dst->count++] = copy;
        dst->stats.chunks_total++;
        update_missing_count(dst, +1);
    }
    dst->armed = 0;
    lazy_unlock(src);
    if (!err && dst->count) {
        for (size_t i = 0; i < child_memory->region_count; ++i) {
            if (guest_region_at(child_memory, i)->permissions & GUEST_WIPEONFORK)
                snapshot_lazy_drop(dst, guest_region_at(child_memory, i)->start.value, guest_region_at(child_memory, i)->size);
        }
    }
    if (err || !snapshot_lazy_active(dst)) {
        snapshot_lazy_destroy(dst);
        return err;
    }
    return 1;
}

void snapshot_lazy_rearm(SnapshotLazy *lazy, uint64_t start, uint64_t size) {
    if (!size || !snapshot_lazy_active(lazy) || !lazy->ops || !lazy->ops->arm) return;
    uint64_t end = (start > UINT64_MAX - size) ? UINT64_MAX : start + size;
    lazy_lock(lazy);
    if (lazy->armed) {
        for (size_t i = lower_bound_chunk(lazy, start); i < lazy->count; ++i) {
            SnapshotLazyChunk *c = &lazy->chunks[i];
            if (c->start >= end) break;
            if (c->state != SNAPSHOT_CHUNK_MISSING) continue;
            uint64_t ov_start = start > c->start ? start : c->start;
            uint64_t ov_end = end < c->start + c->length ? end : c->start + c->length;
            if (ov_start < ov_end) {
                (void)lazy->ops->arm(lazy->host, ov_start, (size_t)(ov_end - ov_start), c->shared);
            }
        }
    }
    lazy_unlock(lazy);
}

// ---- GuestMemory convenience hooks declared in core/guest.h -------------------------------------

int guest_memory_ready_slow(const GuestMemory *memory, uint64_t start, size_t size) {
    if (!memory || !memory->lazy) return 0;
    return snapshot_lazy_ready(memory->lazy, start, size);
}

void guest_memory_lazy_drop_slow(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!memory || !memory->lazy) return;
    snapshot_lazy_drop(memory->lazy, start, size);
}

void guest_memory_lazy_drop_all_slow(GuestMemory *memory) {
    if (!memory || !memory->lazy) return;
    snapshot_lazy_drop_all(memory->lazy);
    memory->lazy = NULL;
}

void guest_memory_lazy_rearm_slow(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!memory || !memory->lazy) return;
    snapshot_lazy_rearm(memory->lazy, start, size);
}

// ---- Shared SnapshotSource block cache ----------------------------------------------------------

// The slot that holds block `index`, or NULL; `victim`, when wanted, is the one to put a block in.
static SnapshotBlockCacheSlot *block_cache_find(SnapshotBlockCache *cache, uint64_t index,
                                                SnapshotBlockCacheSlot **victim) {
    SnapshotBlockCacheSlot *oldest = &cache->slots[0];
    for (size_t i = 0; i < cache->max_slots; ++i) {
        SnapshotBlockCacheSlot *slot = &cache->slots[i];
        if (slot->data && slot->block_idx == index) return slot;
        if (oldest->data && (!slot->data || slot->stamp < oldest->stamp)) oldest = slot;
    }
    if (victim) *victim = oldest;
    return NULL;
}

// Copies [offset, offset + length) of block `index` from its slot. Zero: no slot has it.
static int block_cache_hit(SnapshotBlockCache *cache, uint64_t index, size_t offset, size_t length, void *out) {
    kernel_mutex_lock(&cache->lock);
    SnapshotBlockCacheSlot *slot = block_cache_find(cache, index, NULL);
    if (slot) {
        ++cache->hits;
        slot->stamp = ++cache->clock;
        memcpy(out, slot->data + offset, length);
    } else {
        ++cache->misses;
    }
    kernel_mutex_unlock(&cache->lock);
    return slot != NULL;
}

// Gives the cache a block just read, `data`, which is the cache's from now on.
static void block_cache_put(SnapshotBlockCache *cache, uint64_t index, unsigned char *data, size_t valid) {
    kernel_mutex_lock(&cache->lock);
    SnapshotBlockCacheSlot *slot = NULL;
    if (!block_cache_find(cache, index, &slot)) { // unless another thread read it meanwhile
        unsigned char *old = slot->data;
        *slot = (SnapshotBlockCacheSlot){.block_idx = index, .data = data, .valid = valid, .stamp = ++cache->clock};
        data = old;
    }
    kernel_mutex_unlock(&cache->lock);
    free(data);
}

static int block_cache_read(void *context, uint64_t offset, size_t length, void *out) {
    SnapshotBlockCache *cache = context;
    if (!cache || !cache->backing || !cache->backing->read) return -LINUX_EINVAL;
    const SnapshotSource *backing = cache->backing;
    if (offset > backing->size || length > backing->size - offset) return -LINUX_EINVAL;
    if (length > cache->block_size * 2) return backing->read(backing->context, offset, length, out);

    unsigned char *dst = out;
    for (size_t done = 0; done < length;) {
        uint64_t pos = offset + done, index = pos / cache->block_size, start = index * cache->block_size;
        size_t within = (size_t)(pos - start), take = cache->block_size - within;
        if (take > length - done) take = length - done;
        if (!block_cache_hit(cache, index, within, take, dst + done)) {
            size_t valid = cache->block_size;
            if (valid > backing->size - start) valid = (size_t)(backing->size - start);
            unsigned char *block = malloc(cache->block_size);
            if (!block) return backing->read(backing->context, pos, length - done, dst + done);
            int err = backing->read(backing->context, start, valid, block);
            if (err) {
                free(block);
                return err;
            }
            memcpy(dst + done, block + within, take);
            block_cache_put(cache, index, block, valid);
        }
        done += take;
    }
    return 0;
}

int snapshot_block_cache_init(SnapshotBlockCache *cache, const SnapshotSource *backing,
                              size_t block_size, size_t max_slots) {
    if (!cache || !backing || !backing->read) return -LINUX_EINVAL;
    memset(cache, 0, sizeof(*cache));
    cache->backing = backing;
    cache->block_size = block_size ? block_size : SNAPSHOT_BLOCK_CACHE_DEFAULT_BLOCK;
    cache->max_slots = max_slots ? max_slots : SNAPSHOT_BLOCK_CACHE_DEFAULT_SLOTS;
    cache->slots = calloc(cache->max_slots, sizeof(*cache->slots));
    if (!cache->slots) return -LINUX_ENOMEM;
    kernel_mutex_init(&cache->lock);
    cache->source = (SnapshotSource){
        .size = backing->size,
        .read = block_cache_read,
        .context = cache,
    };
    return 0;
}

void snapshot_block_cache_destroy(SnapshotBlockCache *cache) {
    if (!cache) return;
    if (cache->slots) {
        for (size_t i = 0; i < cache->max_slots; ++i) free(cache->slots[i].data);
        free(cache->slots);
        kernel_mutex_destroy(&cache->lock);
    }
    memset(cache, 0, sizeof(*cache));
}

// ---- The order a source is read in ----------------------------------------------------------------

static int trace_read(void *context, uint64_t offset, size_t length, void *out) {
    SnapshotSourceTrace *trace = context;
    kernel_mutex_lock(&trace->lock);
    if (trace->count == trace->capacity && trace->capacity < SNAPSHOT_TRACE_MOST) {
        size_t capacity = trace->capacity ? trace->capacity * 2 : 1024;
        SnapshotTraceRead *reads = realloc(trace->reads, capacity * sizeof(*reads));
        if (reads) trace->reads = reads, trace->capacity = capacity;
    }
    if (trace->count < trace->capacity) trace->reads[trace->count++] = (SnapshotTraceRead){offset, length};
    kernel_mutex_unlock(&trace->lock);
    return trace->backing->read(trace->backing->context, offset, length, out);
}

void snapshot_source_trace_init(SnapshotSourceTrace *trace, const SnapshotSource *backing) {
    *trace = (SnapshotSourceTrace){
        .backing = backing,
        .source = {.size = backing->size, .read = trace_read, .context = trace},
    };
    kernel_mutex_init(&trace->lock);
}

size_t snapshot_source_trace_reads(SnapshotSourceTrace *trace, size_t from, SnapshotTraceRead *reads, size_t most) {
    kernel_mutex_lock(&trace->lock);
    size_t count = from < trace->count ? trace->count - from : 0;
    if (count > most) count = most;
    if (count) memcpy(reads, trace->reads + from, count * sizeof(*reads));
    kernel_mutex_unlock(&trace->lock);
    return count;
}

void snapshot_source_trace_destroy(SnapshotSourceTrace *trace) {
    free(trace->reads);
    kernel_mutex_destroy(&trace->lock);
    *trace = (SnapshotSourceTrace){0};
}

// ---- Built-in zero-dependency LZ4 raw block codec (SNAPSHOT_LAZY_CODEC_LZ4) ---------------------

static uint32_t lz4_read32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static size_t lz4_write_len(unsigned char *out, size_t out_pos, size_t out_cap, size_t len) {
    while (len >= 255) {
        if (out_pos >= out_cap) return (size_t)-1;
        out[out_pos++] = 255;
        len -= 255;
    }
    if (out_pos >= out_cap) return (size_t)-1;
    out[out_pos++] = (unsigned char)len;
    return out_pos;
}

int snapshot_lz4_compress(const void *src_ptr, size_t src_len, void *dst_ptr, size_t dst_cap, size_t *out_len) {
    if (!src_ptr || !dst_ptr || !out_len) return -LINUX_EINVAL;
    const unsigned char *src = src_ptr;
    unsigned char *dst = dst_ptr;
    if (!src_len) {
        *out_len = 0;
        return 0;
    }
    enum { HASH_BITS = 12, HASH_SIZE = 1 << HASH_BITS, MIN_MATCH = 4, MFLIMIT = 12, LAST_LITERALS = 5 };
    uint32_t *table = calloc(HASH_SIZE, sizeof(*table));
    if (!table) return -LINUX_ENOMEM;

    size_t ip = 0, anchor = 0, op = 0;
    size_t match_limit = src_len > LAST_LITERALS ? src_len - LAST_LITERALS : 0;
    size_t mf_limit = src_len > MFLIMIT ? src_len - MFLIMIT : 0;

    if (src_len >= MFLIMIT) {
        table[(lz4_read32(src) * 2654435761u) >> (32 - HASH_BITS)] = 0;
        ip = 1;
        while (ip <= mf_limit) {
            uint32_t h = (lz4_read32(src + ip) * 2654435761u) >> (32 - HASH_BITS);
            uint32_t ref = table[h];
            table[h] = (uint32_t)ip;
            if (ip > ref && ip - ref <= 65535u && lz4_read32(src + ref) == lz4_read32(src + ip)) {
                size_t lit_len = ip - anchor;
                if (op >= dst_cap) {
                    free(table);
                    return -LINUX_ENOSPC;
                }
                size_t token_pos = op++;
                if (lit_len >= 15) {
                    dst[token_pos] = 0xf0;
                    op = lz4_write_len(dst, op, dst_cap, lit_len - 15);
                    if (op == (size_t)-1) {
                        free(table);
                        return -LINUX_ENOSPC;
                    }
                } else {
                    dst[token_pos] = (unsigned char)(lit_len << 4);
                }
                if (op + lit_len + 2 > dst_cap) {
                    free(table);
                    return -LINUX_ENOSPC;
                }
                if (lit_len) memcpy(dst + op, src + anchor, lit_len);
                op += lit_len;
                uint16_t offset = (uint16_t)(ip - ref);
                dst[op++] = (unsigned char)(offset & 0xffu);
                dst[op++] = (unsigned char)(offset >> 8);

                size_t mlen = MIN_MATCH;
                while (ip + mlen < match_limit && src[ref + mlen] == src[ip + mlen]) ++mlen;
                size_t extra = mlen - MIN_MATCH;
                if (extra >= 15) {
                    dst[token_pos] |= 0x0f;
                    op = lz4_write_len(dst, op, dst_cap, extra - 15);
                    if (op == (size_t)-1) {
                        free(table);
                        return -LINUX_ENOSPC;
                    }
                } else {
                    dst[token_pos] |= (unsigned char)extra;
                }
                ip += mlen;
                anchor = ip;
                if (ip <= mf_limit) {
                    table[(lz4_read32(src + ip - 2) * 2654435761u) >> (32 - HASH_BITS)] = (uint32_t)(ip - 2);
                }
                continue;
            }
            // After 1 KiB without a match, probe every eighth byte. Skipped
            // bytes remain literals. Any match advances anchor and immediately
            // restores the dense search, including in mixed page runs.
            if (__builtin_expect(ip - anchor >= 1024, 0)) ip += 8;
            else ++ip;
        }
    }

    // Emit final literals.
    size_t last_lit = src_len - anchor;
    if (op >= dst_cap) {
        free(table);
        return -LINUX_ENOSPC;
    }
    if (last_lit >= 15) {
        dst[op++] = 0xf0;
        op = lz4_write_len(dst, op, dst_cap, last_lit - 15);
        if (op == (size_t)-1) {
            free(table);
            return -LINUX_ENOSPC;
        }
    } else {
        dst[op++] = (unsigned char)(last_lit << 4);
    }
    if (op + last_lit > dst_cap) {
        free(table);
        return -LINUX_ENOSPC;
    }
    if (last_lit) memcpy(dst + op, src + anchor, last_lit);
    op += last_lit;

    free(table);
    *out_len = op;
    return 0;
}

int snapshot_lz4_decompress(const void *src_ptr, size_t src_len, void *dst_ptr, size_t dst_len) {
    if (!src_ptr || !dst_ptr) return -LINUX_EINVAL;
    const unsigned char *src = src_ptr;
    unsigned char *dst = dst_ptr;
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        unsigned token = src[ip++];
        size_t lit_len = token >> 4;
        if (lit_len == 15) {
            unsigned b;
            do {
                if (ip >= src_len) return -LINUX_EINVAL;
                b = src[ip++];
                lit_len += b;
            } while (b == 255);
        }
        if (lit_len > src_len - ip || lit_len > dst_len - op) return -LINUX_EINVAL;
        if (lit_len) {
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= src_len) break; // end of block after last literals
        if (src_len - ip < 2) return -LINUX_EINVAL;
        size_t offset = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (!offset || offset > op) return -LINUX_EINVAL;
        size_t match_len = (token & 0x0f) + 4;
        if ((token & 0x0f) == 15) {
            unsigned b;
            do {
                if (ip >= src_len) return -LINUX_EINVAL;
                b = src[ip++];
                match_len += b;
            } while (b == 255);
        }
        if (match_len > dst_len - op) return -LINUX_EINVAL;
        // Byte-by-byte copy handles overlapping RLE matches (offset < match_len) safely.
        size_t ref = op - offset;
        for (size_t k = 0; k < match_len; ++k) dst[op++] = dst[ref + k];
    }
    return op == dst_len ? 0 : -LINUX_EINVAL;
}

int snapshot_zstd_decompress(const void *src, size_t src_len, void *dst, size_t dst_len) {
    if (!src || !dst || !src_len || !dst_len) return -LINUX_EINVAL;
    return kernel_zstd_decompress(src, src_len, dst, dst_len) ? -LINUX_EIO : 0;
}
