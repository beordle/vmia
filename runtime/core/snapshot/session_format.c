#include "format.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/snapshot/lazy.h"
#include "core/linux_errno.h"
#include "core/util/zstd_decompress.h"

enum { SNAPSHOT_SESSION_FLAG_ZSTD = 0x100u };

#include <assert.h>
#include <stdlib.h>
#include <string.h>

int snapshot_collect(void *context, const void *data, size_t size) {
    if (!size) return 0;
    SnapshotBuffer *buffer = context;
    if (size > SIZE_MAX - buffer->size) return -LINUX_EFBIG;
    size_t needed = buffer->size + size;
    if (needed > buffer->capacity) {
        size_t step = buffer->capacity < (16u << 20) ? buffer->capacity : (16u << 20);
        size_t capacity = buffer->capacity <= SIZE_MAX - step ? buffer->capacity + step : needed;
        if (capacity < needed) capacity = needed;
        void *grown = realloc(buffer->data, capacity);
        if (!grown && capacity > needed) { capacity = needed; grown = realloc(buffer->data, capacity); }
        if (!grown) return -LINUX_ENOMEM;
        buffer->data = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->size, data, size);
    buffer->size = needed;
    return 0;
}

typedef struct {
    uint64_t key;
    SnapshotSessionObject object;
    KernelSnapshotHostPipe pipe;
    unsigned pipe_id;
} Object;

static int add_pipe(Object *objects, unsigned *count, KernelSnapshotHostPipe *end, unsigned *id) {
    unsigned slot = 0;
    while (slot < *count && (objects[slot].object.type != SNAPSHOT_OBJECT_PIPE || objects[slot].key != end->pipe)) ++slot;
    if (slot == *count) {
        if (slot == SNAPSHOT_SESSION_OBJECT_LIMIT) return -LINUX_ENOSPC;
        objects[slot] = (Object){.key = end->pipe, .object.type = SNAPSHOT_OBJECT_PIPE};
        ++*count;
    }
    if (!end->write_end) objects[slot].pipe = *end;
    *id = slot + 1;
    return 0;
}

enum { COLD_POOL_CHUNK_SIZE = 1u << 20 }; // 1 MiB fixed chunks: zero giant realloc on wasm32

typedef struct {
    uint64_t hash;
    uint64_t pool_off;
    uint32_t chunk_idx;
    uint32_t chunk_off;
    uint32_t comp_len;
} ColdPoolSlot;

// What the members' cold pages are stored as, each content once, in chunks. With a spool only the last chunk is in
// memory; the others are its parts, chunk n part n.
typedef struct {
    unsigned char **chunks; // NULL: in the spool
    uint32_t *chunk_used;
    size_t chunk_count, chunk_cap;
    uint64_t total_size;
    ColdPoolSlot *slots;
    size_t mask;
    size_t count;
    const SnapshotSpool *spool;
    unsigned char *back; // a chunk's room, for what is read back
} ColdPool;

static void cold_pool_destroy(ColdPool *p) {
    if (!p) return;
    for (size_t i = 0; i < p->chunk_count; ++i) free(p->chunks[i]);
    free(p->chunks);
    free(p->chunk_used);
    free(p->slots);
    free(p->back);
    *p = (ColdPool){0};
}

// `size` bytes of chunk `chunk` from `offset`, of a slot or the whole: until the next call. NULL, and why in `*error`.
static const unsigned char *cold_pool_bytes(ColdPool *p, size_t chunk, uint32_t offset, uint32_t size, int *error) {
    if (p->chunks[chunk]) return p->chunks[chunk] + offset;
    if (!p->back && !(p->back = malloc(COLD_POOL_CHUNK_SIZE))) {
        *error = -LINUX_ENOMEM;
        return NULL;
    }
    *error = p->spool->read(p->spool->context, (uint32_t)chunk, offset, p->back, size);
    return *error ? NULL : p->back;
}

// Hands the last chunk to the spool, before another is begun. Its room goes to the next one: NULL without a spool.
static int cold_pool_spill(ColdPool *p, unsigned char **room) {
    *room = NULL;
    if (!p->spool || !p->chunk_count) return 0;
    size_t last = p->chunk_count - 1;
    int error = p->spool->keep(p->spool->context, p->chunks[last], p->chunk_used[last]);
    if (error) return error;
    *room = p->chunks[last];
    p->chunks[last] = NULL;
    return 0;
}

static uint64_t cold_pool_hash(const unsigned char *data, uint32_t len) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (uint32_t i = 0; i < len; ++i) h = (h ^ data[i]) * UINT64_C(0x100000001b3);
    return h ? h : 1;
}

static int cold_pool_grow(ColdPool *p) {
    size_t ncap = p->slots ? (p->mask + 1) * 2 : 16384;
    ColdPoolSlot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    size_t nmask = ncap - 1;
    if (p->slots) {
        size_t ocap = p->mask + 1;
        for (size_t i = 0; i < ocap; ++i) {
            if (!p->slots[i].hash) continue;
            size_t j = (size_t)p->slots[i].hash & nmask;
            while (ns[j].hash) j = (j + 1) & nmask;
            ns[j] = p->slots[i];
        }
        free(p->slots);
    }
    p->slots = ns;
    p->mask = nmask;
    return 0;
}

static int cold_pool_intern(ColdPool *p, const unsigned char *data, uint32_t len, uint64_t *out_off) {
    if (!p->slots || (p->count + 1) * 2 > p->mask + 1) {
        int err = cold_pool_grow(p);
        if (err) return err;
    }
    uint64_t h = cold_pool_hash(data, len);
    size_t j = (size_t)h & p->mask;
    while (p->slots[j].hash) {
        if (p->slots[j].hash == h && p->slots[j].comp_len == len) {
            int error = 0;
            const unsigned char *had = len ? cold_pool_bytes(p, p->slots[j].chunk_idx, p->slots[j].chunk_off, len, &error) : NULL;
            if (error) return error;
            if (!len || !memcmp(had, data, len)) {
                *out_off = p->slots[j].pool_off;
                return 0;
            }
        }
        j = (j + 1) & p->mask;
    }
    if (len > COLD_POOL_CHUNK_SIZE) return -LINUX_EINVAL; // a run of pages is 64 KiB
    if (!p->chunk_count || COLD_POOL_CHUNK_SIZE - p->chunk_used[p->chunk_count - 1] < len) {
        if (p->chunk_count == p->chunk_cap) {
            size_t ncap = p->chunk_cap ? p->chunk_cap * 2 : 64;
            unsigned char **nc = realloc(p->chunks, ncap * sizeof(*nc));
            if (!nc) return -LINUX_ENOMEM;
            p->chunks = nc;
            uint32_t *nu = realloc(p->chunk_used, ncap * sizeof(*nu));
            if (!nu) return -LINUX_ENOMEM;
            p->chunk_used = nu;
            p->chunk_cap = ncap;
        }
        unsigned char *chunk;
        int error = cold_pool_spill(p, &chunk);
        if (error) return error;
        if (!chunk && !(chunk = malloc(COLD_POOL_CHUNK_SIZE))) return -LINUX_ENOMEM;
        p->chunks[p->chunk_count] = chunk;
        p->chunk_used[p->chunk_count] = 0;
        p->chunk_count++;
    }
    uint32_t cidx = (uint32_t)(p->chunk_count - 1);
    uint32_t coff = p->chunk_used[cidx];
    uint64_t off = p->total_size;
    if (len) memcpy(p->chunks[cidx] + coff, data, len);
    p->chunk_used[cidx] += len;
    p->total_size += len;
    p->slots[j] = (ColdPoolSlot){
        .hash = h, .pool_off = off, .chunk_idx = cidx, .chunk_off = coff, .comp_len = len,
    };
    p->count++;
    *out_off = off;
    return 0;
}

static int cold_pool_intern_cb(void *context, const unsigned char *data, uint32_t len, uint64_t *out_off) {
    return cold_pool_intern((ColdPool *)context, data, len, out_off);
}

static int dedup_member_cold_pages(SnapshotBuffer *buf, ColdPool *cold_pool) {
    if (!buf || !buf->data || !buf->size || !cold_pool) return 0;
    const unsigned char *cold_data = NULL;
    size_t cold_size = 0;
    {
        SnapshotReader scan, srec;
        if (snapshot_reader_init(&scan, buf->data, buf->size)) return 0;
        uint32_t st, sf;
        while (snapshot_next(&scan, &st, &sf, &srec) > 0) {
            if (st == SNAPSHOT_COLD_BLOB) { cold_data = srec.data; cold_size = srec.size; break; }
        }
    }
    if (!cold_data || !cold_size) return 0;

    SnapshotBuffer stripped = {0};
    SnapshotWriter out;
    snapshot_writer_init(&out, snapshot_collect, &stripped);
    SnapshotReader stream, record;
    int error = snapshot_reader_init(&stream, buf->data, buf->size);
    int deduped_cold = 0;
    uint32_t type, flags;
    while (!error && !out.error && snapshot_next(&stream, &type, &flags, &record) > 0) {
        if (type == SNAPSHOT_LAZY_TOC && snapshot_version_of(flags) == 0) {
            uint32_t toc_count = snapshot_get_u32(&record);
            if (!record.error && toc_count <= (record.size - record.position) / 26) {
                snapshot_begin(&out, SNAPSHOT_LAZY_TOC, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
                snapshot_put_u32(&out, toc_count);
                for (uint32_t e = 0; e < toc_count; ++e) {
                    uint64_t estart = snapshot_get_u64(&record);
                    uint32_t eraw = snapshot_get_u32(&record);
                    uint32_t ecomp = snapshot_get_u32(&record);
                    uint64_t erel = snapshot_get_u64(&record);
                    uint8_t ecodec = snapshot_get_u8(&record);
                    uint8_t eshared = snapshot_get_u8(&record);
                    if (record.error || erel > cold_size || ecomp > cold_size - erel) {
                        error = -LINUX_EINVAL;
                        break;
                    }
                    uint64_t pool_off = 0;
                    error = cold_pool_intern(cold_pool, cold_data + erel, ecomp, &pool_off);
                    if (error) break;
                    snapshot_put_u64(&out, estart);
                    snapshot_put_u32(&out, eraw);
                    snapshot_put_u32(&out, ecomp);
                    snapshot_put_u64(&out, pool_off);
                    snapshot_put_u8(&out, ecodec);
                    snapshot_put_u8(&out, eshared);
                }
                snapshot_end(&out);
                if (!error) deduped_cold = 1;
            } else {
                snapshot_section(&out, type, flags, record.data, record.size);
            }
        } else if (type == SNAPSHOT_COLD_BLOB && deduped_cold) {
            // Moved into the session ColdPool.
        } else {
            snapshot_section(&out, type, flags, record.data, record.size);
        }
    }
    if (!error) error = snapshot_writer_finish(&out);
    snapshot_writer_release(&out);
    if (error) {
        free(stripped.data);
        return error;
    }
    free(buf->data);
    *buf = stripped;
    return 0;
}

static int snapshot_session_write_with_pool(SnapshotWriter *writer, const SnapshotMember *members, unsigned count,
                                            ColdPool *pre_pool) {
    if (!count || count > SNAPSHOT_SESSION_LIMIT) return -LINUX_EINVAL;
    Object *objects = calloc(SNAPSHOT_SESSION_OBJECT_LIMIT, sizeof(*objects));
    // Each member's file records, in their order: the session object each names. A bitmap of the
    // descriptor numbers a member has named refuses one named twice.
    struct References {
        uint16_t *object;
        size_t count, capacity;
    } *references = calloc(count, sizeof(*references));
    uint64_t *named = calloc(GUEST_FD_BITMAP_WORDS, sizeof(*named));
    int error = objects && references && named ? 0 : -LINUX_ENOMEM;
    unsigned object_count = 0;
    for (unsigned i = 0; !error && i < count; ++i) {
        SnapshotReader stream, record;
        error = snapshot_reader_init(&stream, members[i].image.data, members[i].image.size);
        uint32_t type, flags;
        int next = 0;
        if (!error) memset(named, 0, GUEST_FD_BITMAP_WORDS * sizeof(*named));
        while (!error && (next = snapshot_next(&stream, &type, &flags, &record)) > 0) {
            if (type == SNAPSHOT_TMPFS) {
                if (i || object_count == SNAPSHOT_SESSION_OBJECT_LIMIT) { error = -LINUX_EINVAL; break; }
                objects[object_count++].object = (SnapshotSessionObject){type, record};
                continue;
            }
            if (type != SNAPSHOT_FILE) continue;
            unsigned fd = snapshot_get_u32(&record);
            uint64_t key = snapshot_get_u64(&record);
            if (record.error || fd >= GUEST_FD_LIMIT || (named[fd / 64] & (UINT64_C(1) << (fd % 64))) ||
                record.size - record.position < 4) {
                error = -LINUX_EINVAL;
                break;
            }
            named[fd / 64] |= UINT64_C(1) << (fd % 64);
            struct References *own = &references[i];
            if (own->count == own->capacity) {
                size_t capacity = own->capacity ? own->capacity * 2 : 64;
                uint16_t *grown = realloc(own->object, capacity * sizeof(*grown));
                if (!grown) { error = -LINUX_ENOMEM; break; }
                own->object = grown;
                own->capacity = capacity;
            }
            unsigned object = 0;
            while (key && object < object_count &&
                   (objects[object].object.type != SNAPSHOT_FILE || objects[object].key != key)) ++object;
            if (!key) object = object_count;
            if (object == object_count) {
                if (object_count == SNAPSHOT_SESSION_OBJECT_LIMIT) { error = -LINUX_ENOSPC; break; }
                Object *entry = &objects[object_count++];
                *entry = (Object){.key = key, .object = {type, record}};
                uint32_t kind = snapshot_get_u32(&record); // KERNEL_SNAPSHOT_KIND: an id and a version
                if (kernel_snapshot_kind_id(kind) == KERNEL_SNAPSHOT_FILE_HOST_PIPE) {
                    error = kernel_snapshot_get_host_pipe(&record, kernel_snapshot_kind_version(kind), &entry->pipe);
                    if (!error) error = add_pipe(objects, &object_count, &entry->pipe, &entry->pipe_id);
                }
            } else {
                SnapshotReader saved = objects[object].object.record;
                SnapshotReader a = saved, b = record;
                if ((snapshot_get_u32(&a) == KERNEL_SNAPSHOT_FILE_IMAGE ||
                     snapshot_get_u32(&b) == KERNEL_SNAPSHOT_FILE_IMAGE) &&
                    (saved.size - saved.position != record.size - record.position ||
                     memcmp(saved.data + saved.position, record.data + record.position, record.size - record.position))) {
                    error = -LINUX_EINVAL;
                    break;
                }
            }
            references[i].object[references[i].count++] = (uint16_t)(object + 1);
        }
        if (!error && (next < 0 || snapshot_more(&stream))) error = -LINUX_EINVAL;
    }
    if (!error) {
        snapshot_begin(writer, SNAPSHOT_SESSION, SNAPSHOT_REQUIRED);
        snapshot_put_u32(writer, count);
        snapshot_put_u32(writer, object_count);
        snapshot_end(writer);
        for (unsigned i = 0; i < object_count; ++i) {
            Object *entry = &objects[i];
            SnapshotReader record = entry->object.record;
            snapshot_begin(writer, SNAPSHOT_SESSION_OBJECT, SNAPSHOT_REQUIRED);
            snapshot_put_u32(writer, entry->object.type);
            if (entry->object.type == SNAPSHOT_OBJECT_PIPE) {
                snapshot_put_u32(writer, entry->pipe.size);
                if (entry->pipe.size) snapshot_put_bytes(writer, entry->pipe.held, entry->pipe.size);
            } else if (entry->pipe_id) {
                // The end as the member saved it (flags, capacity, owner), naming the session's pipe;
                // the bytes it held are the pipe's.
                KernelSnapshotHostPipe end = entry->pipe;
                end.pipe = entry->pipe_id;
                end.size = 0;
                end.held = NULL;
                kernel_snapshot_put_host_pipe(writer, &end);
            } else {
                snapshot_put_bytes(writer, record.data + record.position, record.size - record.position);
            }
            snapshot_end(writer);
        }
        ColdPool local_pool = {0};
        ColdPool *pool = pre_pool ? pre_pool : &local_pool;
        for (unsigned i = 0; i < count && !writer->error && !error; ++i) {
            const unsigned char *cold_data = NULL;
            size_t cold_size = 0;
            if (count >= 2 && !pre_pool) {
                SnapshotReader scan, srec;
                snapshot_reader_init(&scan, members[i].image.data, members[i].image.size);
                uint32_t st, sf;
                while (snapshot_next(&scan, &st, &sf, &srec) > 0) {
                    if (st == SNAPSHOT_COLD_BLOB) { cold_data = srec.data; cold_size = srec.size; break; }
                }
            }
            int deduped_cold = 0;
            SnapshotBuffer buffer = {0};
            SnapshotWriter member;
            snapshot_writer_init(&member, snapshot_collect, &buffer);
            SnapshotReader stream, record;
            snapshot_reader_init(&stream, members[i].image.data, members[i].image.size);
            uint32_t type, flags;
            unsigned tmpfs = 0;
            size_t reference = 0;
            while (snapshot_next(&stream, &type, &flags, &record) > 0 && !member.error && !error) {
                if (type == SNAPSHOT_FILE) {
                    unsigned fd = snapshot_get_u32(&record);
                    snapshot_begin(&member, SNAPSHOT_FILE_REFERENCE, SNAPSHOT_REQUIRED);
                    snapshot_put_u32(&member, fd);
                    // The image is the one the first pass read: a reference for each of its files.
                    assert(reference < references[i].count);
                    snapshot_put_u32(&member, references[i].object[reference++]);
                    snapshot_end(&member);
                } else if (type == SNAPSHOT_TMPFS) {
                    while (objects[tmpfs].object.type != SNAPSHOT_TMPFS) ++tmpfs;
                    snapshot_begin(&member, SNAPSHOT_TMPFS_REFERENCE, SNAPSHOT_REQUIRED);
                    snapshot_put_u32(&member, ++tmpfs);
                    snapshot_end(&member);
                } else if (type == SNAPSHOT_LAZY_TOC && snapshot_version_of(flags) == 0 && cold_data && cold_size > 0) {
                    uint32_t toc_count = snapshot_get_u32(&record);
                    if (!record.error && toc_count <= (record.size - record.position) / 26) {
                        snapshot_begin(&member, SNAPSHOT_LAZY_TOC, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
                        snapshot_put_u32(&member, toc_count);
                        for (uint32_t e = 0; e < toc_count; ++e) {
                            uint64_t estart = snapshot_get_u64(&record);
                            uint32_t eraw = snapshot_get_u32(&record);
                            uint32_t ecomp = snapshot_get_u32(&record);
                            uint64_t erel = snapshot_get_u64(&record);
                            uint8_t ecodec = snapshot_get_u8(&record);
                            uint8_t eshared = snapshot_get_u8(&record);
                            if (record.error || erel > cold_size || ecomp > cold_size - erel) {
                                error = -LINUX_EINVAL;
                                break;
                            }
                            uint64_t pool_off = 0;
                            error = cold_pool_intern(pool, cold_data + erel, ecomp, &pool_off);
                            if (error) break;
                            snapshot_put_u64(&member, estart);
                            snapshot_put_u32(&member, eraw);
                            snapshot_put_u32(&member, ecomp);
                            snapshot_put_u64(&member, pool_off);
                            snapshot_put_u8(&member, ecodec);
                            snapshot_put_u8(&member, eshared);
                        }
                        snapshot_end(&member);
                        if (!error) deduped_cold = 1;
                    } else {
                        snapshot_section(&member, type, flags, record.data, record.size);
                    }
                } else if (type == SNAPSHOT_COLD_BLOB && deduped_cold) {
                    // Deduplicated into SNAPSHOT_SESSION_COLD_POOL.
                } else {
                    snapshot_section(&member, type, flags, record.data, record.size);
                }
            }
            if (!error) error = snapshot_writer_finish(&member);
            snapshot_writer_release(&member);
            if (!error) {
                snapshot_begin(writer, SNAPSHOT_SESSION_MEMBER, SNAPSHOT_REQUIRED);
                snapshot_put_u32(writer, members[i].pid);
                snapshot_put_bytes(writer, buffer.data, buffer.size);
                snapshot_end(writer);
            }
            free(buffer.data);
            if (error) break;
        }
        if (!error && pool->total_size > 0) {
            snapshot_section_header(writer, SNAPSHOT_SESSION_COLD_POOL, SNAPSHOT_REQUIRED, pool->total_size);
            for (size_t c = 0; c < pool->chunk_count && !writer->error && !error; ++c) {
                const unsigned char *bytes = cold_pool_bytes(pool, c, 0, pool->chunk_used[c], &error);
                if (!bytes) break;
                if (!pool->chunks[c]) pool->spool->drop(pool->spool->context, (uint32_t)c);
                snapshot_section_chunk(writer, bytes, pool->chunk_used[c]);
            }
        }
        cold_pool_destroy(&local_pool);
        if (!error) error = snapshot_writer_finish(writer);
    }
    free(objects);
    for (unsigned i = 0; references && i < count; ++i) free(references[i].object);
    free(references);
    free(named);
    return error;
}

int snapshot_session_write(SnapshotWriter *writer, const SnapshotMember *members, unsigned count) {
    return snapshot_session_write_with_pool(writer, members, count, NULL);
}

static int member_matches(const SnapshotMember *member, const SnapshotSession *session, unsigned index) {
    SnapshotReader stream, record;
    if (snapshot_reader_init(&stream, member->image.data, member->image.size)) return 0;
    uint32_t type, flags;
    unsigned processes = 0;
    int next;
    while ((next = snapshot_next(&stream, &type, &flags, &record)) > 0) {
        if (type == SNAPSHOT_PROCESS) {
            if (++processes != 1 || snapshot_get_u32(&record) != member->pid) return 0;
        } else if (type == SNAPSHOT_FILE_REFERENCE || type == SNAPSHOT_TMPFS_REFERENCE) {
            if (type == SNAPSHOT_FILE_REFERENCE) (void)snapshot_get_u32(&record);
            uint32_t id = snapshot_get_u32(&record);
            if (!id || id > session->objects || record.error || snapshot_more(&record)) return 0;
            uint32_t target = session->object[id - 1].type;
            if (type == SNAPSHOT_FILE_REFERENCE ? target != SNAPSHOT_FILE : index || target != SNAPSHOT_TMPFS) return 0;
        } else if (type == SNAPSHOT_FILE || type == SNAPSHOT_TMPFS || (index && type == SNAPSHOT_PROCESS_TABLE)) {
            return 0;
        }
    }
    return !next && !snapshot_more(&stream) && processes == 1;
}

int snapshot_session_read(const void *data, size_t size, SnapshotSession *session) {
    *session = (SnapshotSession){0};
    SnapshotReader stream, record;
    int error = snapshot_reader_init(&stream, data, size);
    if (error) return error;
    uint32_t type, flags;
    if (snapshot_next(&stream, &type, &flags, &record) != 1) return -LINUX_EINVAL;
    if (type == SNAPSHOT_HEADER) return 0;
    if (type != SNAPSHOT_SESSION || flags != SNAPSHOT_REQUIRED) return -LINUX_EINVAL;
    session->members = snapshot_get_u32(&record);
    session->objects = snapshot_get_u32(&record);
    if (record.error || snapshot_more(&record) || !session->members || session->members > SNAPSHOT_SESSION_LIMIT ||
        session->objects > SNAPSHOT_SESSION_OBJECT_LIMIT) return -LINUX_EINVAL;
    for (unsigned i = 0; i < session->objects; ++i) {
        if (snapshot_next(&stream, &type, &flags, &record) != 1 || type != SNAPSHOT_SESSION_OBJECT ||
            flags != SNAPSHOT_REQUIRED || record.size < 4) return -LINUX_EINVAL;
        uint32_t kind = snapshot_get_u32(&record);
        if ((kind != SNAPSHOT_FILE && kind != SNAPSHOT_TMPFS && kind != SNAPSHOT_OBJECT_PIPE) ||
            record.size - record.position < 4)
            return -LINUX_EINVAL;
        session->object[i] = (SnapshotSessionObject){kind, record};
    }
    for (unsigned i = 0; i < session->members; ++i) {
        if (snapshot_next(&stream, &type, &flags, &record) != 1 || type != SNAPSHOT_SESSION_MEMBER ||
            flags != SNAPSHOT_REQUIRED) return -LINUX_EINVAL;
        SnapshotMember *member = &session->member[i];
        member->pid = snapshot_get_u32(&record);
        if (!member->pid || member->pid > INT32_MAX || record.error) return -LINUX_EINVAL;
        member->image = (SnapshotReader){.data = record.data + record.position, .size = record.size - record.position};
        for (unsigned j = 0; j < i; ++j) if (session->member[j].pid == member->pid) return -LINUX_EINVAL;
        if (!member_matches(member, session, i)) return -LINUX_EINVAL;
    }
    int tail = snapshot_next(&stream, &type, &flags, &record);
    if (tail == 1 && type == SNAPSHOT_SESSION_COLD_POOL) {
        session->cold_pool_data = record.data;
        session->cold_pool_size = record.size;
        tail = snapshot_next(&stream, &type, &flags, &record);
    }
    return tail == 0 && !snapshot_more(&stream) ? 1 : -LINUX_EINVAL;
}

static uint32_t session_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t session_le64(const unsigned char *p) {
    return (uint64_t)session_le32(p) | ((uint64_t)session_le32(p + 4) << 32);
}

void snapshot_session_source_release(SnapshotSessionSource *out) {
    if (!out) return;
    for (unsigned i = 0; i < SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
        free(out->object_bufs[i]);
        out->object_bufs[i] = NULL;
    }
    *out = (SnapshotSessionSource){0};
}

static int read_session(const SnapshotSource *source, SnapshotSessionSource *out, int metadata);

int snapshot_session_read_source(const SnapshotSource *source, SnapshotSessionSource *out) {
    return read_session(source, out, 0);
}

int snapshot_session_read_metadata(const SnapshotSource *source, SnapshotSessionSource *out) {
    return read_session(source, out, 1);
}

static int read_session(const SnapshotSource *source, SnapshotSessionSource *out, int metadata) {
    if (!out) return -LINUX_EINVAL;
    *out = (SnapshotSessionSource){0};
    if (!source || !source->read || source->size < 32) return -LINUX_EINVAL;

    unsigned char hdr[32];
    int err = source->read(source->context, 0, sizeof(hdr), hdr);
    if (err) return err;

    SnapshotReader check;
    err = snapshot_reader_init(&check, hdr, 16);
    if (err) return err;

    uint32_t first_type = session_le32(hdr + 16);
    uint32_t first_flags = session_le32(hdr + 20);
    uint64_t first_len = session_le64(hdr + 24);
    if (first_type == SNAPSHOT_HEADER) return 0; // standalone single-process snapshot
    if (first_type != SNAPSHOT_SESSION || first_flags != SNAPSHOT_REQUIRED || first_len != 8 ||
        source->size - 32 < first_len)
        return -LINUX_EINVAL;

    unsigned char counts[8];
    err = source->read(source->context, 32, sizeof(counts), counts);
    if (err) return err;
    uint32_t members = session_le32(counts);
    uint32_t objects = session_le32(counts + 4);
    if (!members || members > SNAPSHOT_SESSION_LIMIT || objects > SNAPSHOT_SESSION_OBJECT_LIMIT)
        return -LINUX_EINVAL;

    out->session.members = members;
    out->session.objects = objects;
    uint64_t pos = 40;

    for (unsigned i = 0; i < objects; ++i) {
        if (pos > source->size || source->size - pos < 16) { err = -LINUX_EINVAL; goto fail; }
        unsigned char shdr[16];
        if ((err = source->read(source->context, pos, sizeof(shdr), shdr))) goto fail;
        uint32_t type = session_le32(shdr);
        uint32_t flags = session_le32(shdr + 4);
        uint64_t len = session_le64(shdr + 8);
        pos += 16;
        int zstd_obj = (flags == (SNAPSHOT_REQUIRED | SNAPSHOT_SESSION_FLAG_ZSTD));
        if (type != SNAPSHOT_SESSION_OBJECT || (!zstd_obj && flags != SNAPSHOT_REQUIRED) ||
            len < (zstd_obj ? 16u : 8u) || len > source->size - pos || len > (UINT64_C(64) << 20)) {
            err = -LINUX_EINVAL;
            goto fail;
        }
        size_t take = (size_t)len;
        unsigned char *buf = NULL;
        if (zstd_obj) {
            unsigned char *comp = malloc((size_t)len);
            if (!comp) { err = -LINUX_ENOMEM; goto fail; }
            if ((err = source->read(source->context, pos, (size_t)len, comp))) { free(comp); goto fail; }
            uint64_t raw_size = session_le64(comp);
            if (raw_size < 8 || raw_size > (UINT64_C(64) << 20)) { free(comp); err = -LINUX_EINVAL; goto fail; }
            buf = malloc((size_t)raw_size);
            if (!buf) { free(comp); err = -LINUX_ENOMEM; goto fail; }
            err = kernel_zstd_decompress(comp + 8, (size_t)len - 8, buf, (size_t)raw_size);
            free(comp);
            if (err) { free(buf); err = -LINUX_EINVAL; goto fail; }
            take = (size_t)raw_size;
            out->object_bufs[i] = buf;
            pos += len;
        } else {
            // Session objects can contain entire tmpfs images or unlinked files. Inspection
            // only needs the object type, file kind and (for PATH) the name and identity.
            if (metadata) {
                unsigned char prefix[8];
                if ((err = source->read(source->context, pos, sizeof(prefix), prefix))) goto fail;
                uint32_t file_kind = session_le32(prefix + 4);
                if (session_le32(prefix) != SNAPSHOT_FILE ||
                    (kernel_snapshot_kind_id(file_kind) != KERNEL_SNAPSHOT_FILE_PATH && file_kind != KERNEL_SNAPSHOT_FILE_IMAGE))
                    take = sizeof(prefix);
                else if (take > KERNEL_PATH_MAX + 64) { err = -LINUX_EINVAL; goto fail; }
            }
            buf = malloc(take);
            if (!buf) { err = -LINUX_ENOMEM; goto fail; }
            out->object_bufs[i] = buf;
            if ((err = source->read(source->context, pos, take, buf))) goto fail;
            pos += len;
        }

        SnapshotReader rec = {.data = buf, .size = take, .position = 0};
        uint32_t kind = snapshot_get_u32(&rec);
        if ((kind != SNAPSHOT_FILE && kind != SNAPSHOT_TMPFS && kind != SNAPSHOT_OBJECT_PIPE) ||
            rec.size - rec.position < 4) {
            err = -LINUX_EINVAL;
            goto fail;
        }
        out->session.object[i] = (SnapshotSessionObject){kind, rec};
    }

    for (unsigned i = 0; i < members; ++i) {
        if (pos > source->size || source->size - pos < 16) { err = -LINUX_EINVAL; goto fail; }
        unsigned char shdr[16];
        if ((err = source->read(source->context, pos, sizeof(shdr), shdr))) goto fail;
        uint32_t type = session_le32(shdr);
        uint32_t flags = session_le32(shdr + 4);
        uint64_t len = session_le64(shdr + 8);
        pos += 16;
        if (type != SNAPSHOT_SESSION_MEMBER || flags != SNAPSHOT_REQUIRED || len < 20 ||
            len > source->size - pos) {
            err = -LINUX_EINVAL;
            goto fail;
        }
        unsigned char pid_buf[4];
        if ((err = source->read(source->context, pos, sizeof(pid_buf), pid_buf))) goto fail;
        uint32_t pid = session_le32(pid_buf);
        if (!pid || pid > INT32_MAX) { err = -LINUX_EINVAL; goto fail; }
        for (unsigned j = 0; j < i; ++j)
            if (out->member_span[j].pid == pid) { err = -LINUX_EINVAL; goto fail; }
        out->member_span[i] = (SnapshotSessionMemberSpan){
            .pid = pid,
            .offset = pos + 4,
            .size = len - 4,
        };
        out->session.member[i].pid = pid;
        pos += len;
    }

    if (pos > source->size || source->size - pos < 16) { err = -LINUX_EINVAL; goto fail; }
    unsigned char end_hdr[16];
    if ((err = source->read(source->context, pos, sizeof(end_hdr), end_hdr))) goto fail;
    if (session_le32(end_hdr) == SNAPSHOT_SESSION_COLD_POOL) {
        uint64_t plen = session_le64(end_hdr + 8);
        pos += 16;
        if (plen > source->size - pos) { err = -LINUX_EINVAL; goto fail; }
        out->session.cold_pool_source = source;
        out->session.cold_pool_offset = pos;
        out->session.cold_pool_size = plen;
        pos += plen;
        if (pos > source->size || source->size - pos < 16) { err = -LINUX_EINVAL; goto fail; }
        if ((err = source->read(source->context, pos, sizeof(end_hdr), end_hdr))) goto fail;
    }
    if ((metadata && source->size - pos != 16) || session_le32(end_hdr) != SNAPSHOT_END || session_le64(end_hdr + 8) != 0) {
        err = -LINUX_EINVAL;
        goto fail;
    }
    return 1;

fail:
    snapshot_session_source_release(out);
    return err;
}

int kernel_snapshot_session_save(int (*emit)(void *context, const void *data, size_t size), void *emit_ctx,
                                 const uint32_t *pids, unsigned count,
                                 const KernelSnapshotSessionSaveOps *ops, void *host,
                                 char *err_msg, size_t err_cap) {
    if (!emit || !pids || !count || count > SNAPSHOT_SESSION_LIMIT || !ops || !ops->capture_member)
        return -LINUX_EINVAL;
    if (err_msg && err_cap) err_msg[0] = 0;

    if (count == 1) {
        SnapshotBuffer buf = {0};
        int err = ops->capture_member(host, 0, pids[0], SNAPSHOT_STANDALONE, &buf, err_msg, err_cap);
        if (!err && buf.size) err = emit(emit_ctx, buf.data, buf.size);
        free(buf.data);
        return err;
    }

    SnapshotBuffer member_bufs[SNAPSHOT_SESSION_LIMIT] = {0};
    SnapshotMember members[SNAPSHOT_SESSION_LIMIT] = {0};
    ColdPool cold_pool = {.spool = ops->spool};
    if (ops->set_cold_pool) ops->set_cold_pool(host, cold_pool_intern_cb, &cold_pool);
    int err = 0;
    for (unsigned i = 0; i < count; ++i) {
        SnapshotMemberRole role = i == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER;
        err = ops->capture_member(host, i, pids[i], role, &member_bufs[i], err_msg, err_cap);
        if (err) break;
        // Fallback for hosts that do not wire set_cold_pool: deduplicate SNAPSHOT_COLD_BLOB now.
        err = dedup_member_cold_pages(&member_bufs[i], &cold_pool);
        if (err) break;
        members[i] = (SnapshotMember){
            .pid = pids[i],
            .image = {.data = member_bufs[i].data, .size = member_bufs[i].size},
        };
    }
    if (ops->set_cold_pool) ops->set_cold_pool(host, NULL, NULL);
    if (!err) {
        SnapshotWriter sw;
        snapshot_writer_init(&sw, emit, emit_ctx);
        err = snapshot_session_write_with_pool(&sw, members, count, &cold_pool);
        snapshot_writer_release(&sw);
        if (err && err_msg && err_cap && !err_msg[0])
            kernel_snapshot_fail(err_msg, err_cap, err, "cannot assemble multi-process session snapshot");
    }
    cold_pool_destroy(&cold_pool);
    for (unsigned i = 0; i < count; ++i) free(member_bufs[i].data);
    return err;
}

typedef struct {
    GuestFileDescription *shared_files[SNAPSHOT_SESSION_OBJECT_LIMIT + 1];
    struct KernelSnapshotObject *shared_objects;
} CoreSessionRestoreState;

static int core_inprocess_share_file(KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file) {
    CoreSessionRestoreState *ss = restore->session_share_ctx;
    if (!ss || !id || id > SNAPSHOT_SESSION_OBJECT_LIMIT) return -LINUX_EINVAL;
    if (!*file) {
        if (ss->shared_files[id]) {
            *file = guest_file_retain(ss->shared_files[id]);
            return 1;
        }
        return 0;
    }
    if (!ss->shared_files[id]) ss->shared_files[id] = guest_file_retain(*file);
    return 0;
}

int kernel_snapshot_session_restore(const SnapshotSource *source,
                                    const KernelSnapshotSessionRestoreOps *ops, void *host,
                                    char *err_msg, size_t err_cap) {
    if (!source || !ops || !ops->prepare_member || !ops->finish_member) return -LINUX_EINVAL;
    if (err_msg && err_cap) err_msg[0] = 0;

    SnapshotSessionSource *sess_src = calloc(1, sizeof(*sess_src));
    if (!sess_src) return -LINUX_ENOMEM;
    int is_session = snapshot_session_read_source(source, sess_src);
    if (is_session < 0) {
        free(sess_src);
        if (err_msg && err_cap) kernel_snapshot_fail(err_msg, err_cap, is_session, "invalid snapshot stream");
        return is_session;
    }

    if (is_session == 0) {
        free(sess_src);
        KernelSnapshotRestore restore = {0};
        int err = ops->prepare_member(host, 0, 0, 1, source, 0, &restore, err_msg, err_cap);
        if (!err) err = kernel_snapshot_restore_source(&restore, source);
        if (err && err_msg && err_cap && !err_msg[0])
            kernel_snapshot_fail(err_msg, err_cap, err, "%s", restore.message[0] ? restore.message : "restore failed");
        if (!err) err = ops->finish_member(host, 0, 0, 1, &restore, err_msg, err_cap);
        if (!err && ops->after_all) err = ops->after_all(host, &restore.objects, err_msg, err_cap);
        kernel_snapshot_restore_release(&restore);
        return err;
    }

    CoreSessionRestoreState *sstate = calloc(1, sizeof(*sstate));
    if (!sstate) {
        snapshot_session_source_release(sess_src);
        free(sess_src);
        return -LINUX_ENOMEM;
    }

    const KernelFiles *leader_files = NULL;
    struct Instance *instance = NULL;
    int err = 0;
    for (unsigned i = 0; i < sess_src->session.members; ++i) {
        KernelSnapshotRestore restore = {0};
        uint32_t pid = sess_src->member_span[i].pid;
        uint64_t offset = sess_src->member_span[i].offset;
        uint64_t size = sess_src->member_span[i].size;
        err = ops->prepare_member(host, i, pid, i == 0, source, offset, &restore, err_msg, err_cap);
        if (err) break;
        restore.session = &sess_src->session;
        restore.shared_objects = &sstate->shared_objects;
        restore.session_share_ctx = sstate;
        restore.share_file = ops->share_file ? ops->share_file : core_inprocess_share_file;
        restore.required_pid = (int32_t)pid;
        restore.source_base = offset;
        if (i == 0) {
            leader_files = restore.files;
            instance = restore.process->instance;
        }

        SnapshotSubSource sub;
        SnapshotSource member_source;
        snapshot_source_sub_init(&member_source, &sub, source, offset, size);
        err = kernel_snapshot_restore_source(&restore, &member_source);
        if (err) {
            if (err_msg && err_cap && !err_msg[0])
                kernel_snapshot_fail(err_msg, err_cap, err, "%s", restore.message[0] ? restore.message : "restore failed");
            kernel_snapshot_restore_release(&restore);
            break;
        }
        err = ops->finish_member(host, i, pid, i == 0, &restore, err_msg, err_cap);
        kernel_snapshot_restore_release(&restore);
        if (err) break;
    }

    if (!err && instance) err = kernel_virtgpu_restore_finish(instance->gpu, err_msg, err_cap);
    if (!err) {
        if (ops->after_all) err = ops->after_all(host, &sstate->shared_objects, err_msg, err_cap);
        if (leader_files) kernel_snapshot_finish_session(instance, leader_files);
    }

    kernel_snapshot_objects_release(&sstate->shared_objects);
    for (unsigned i = 1; i <= SNAPSHOT_SESSION_OBJECT_LIMIT; ++i)
        if (sstate->shared_files[i]) guest_file_release(sstate->shared_files[i]);
    free(sstate);
    snapshot_session_source_release(sess_src);
    free(sess_src);
    return err;
}
