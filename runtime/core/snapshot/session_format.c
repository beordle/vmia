#include "format.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/pool.h"
#include "core/linux_errno.h"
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

static uint64_t get_le(const unsigned char *p, int bytes) {
    uint64_t value = 0;
    for (int i = 0; i < bytes; ++i) value |= (uint64_t)p[i] << (8 * i);
    return value;
}

static void put_le(unsigned char *p, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) p[i] = (unsigned char)(value >> (8 * i));
}

// Moves the memory of a process's image into the session's pool: its table then says where it is there, and its own
// pool, the image's last section, is gone. An image whose memory was put into that pool as it was made has none.
static int take_memory(SnapshotBuffer *image, SnapshotPool *pool) {
    SnapshotReader stream, record;
    int error = snapshot_reader_init(&stream, image->data, image->size);
    uint32_t type, flags;
    unsigned char *table = NULL;
    size_t table_size = 0;
    while (!error && snapshot_next(&stream, &type, &flags, &record) > 0) {
        if (type == SNAPSHOT_COLD_PAGES) {
            if (flags != SNAPSHOT_REQUIRED || record.size < 4) return -LINUX_EINVAL;
            table = image->data + (record.data - image->data) + 4;
            table_size = record.size - 4;
        }
        if (type != SNAPSHOT_POOL) continue;
        enum { SECTION_HEADER = 16 };
        uint64_t base;
        if ((error = snapshot_pool_adopt(pool, record.data, record.size, &base))) return error;
        for (size_t at = 0; at + SNAPSHOT_COLD_ENTRY <= table_size; at += SNAPSHOT_COLD_ENTRY) {
            unsigned char *offset = table + at + 12;
            if (!(offset[8] & SNAPSHOT_COLD_PACK)) put_le(offset, get_le(offset, 8) + base, 8);
        }
        unsigned char *end = image->data + (record.data - image->data) - SECTION_HEADER;
        put_le(end, SNAPSHOT_END, 4);
        put_le(end + 4, SNAPSHOT_REQUIRED, 4);
        put_le(end + 8, 0, 8);
        image->size = (size_t)(end - image->data) + SECTION_HEADER;
        unsigned char *smaller = realloc(image->data, image->size);
        if (smaller) image->data = smaller, image->capacity = image->size;
        return 0;
    }
    return error;
}

// Writes the session of images whose memory is in `pool`.
static int session_write(SnapshotWriter *writer, const uint32_t *pids, const SnapshotBuffer *images, unsigned count,
                         SnapshotPool *pool) {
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
    writer->pack = 1;
    for (unsigned i = 0; !error && i < count; ++i) {
        SnapshotReader stream, record;
        error = snapshot_reader_init(&stream, images[i].data, images[i].size);
        uint32_t type, flags;
        int next = 0;
        if (!error) memset(named, 0, GUEST_FD_BITMAP_WORDS * sizeof(*named));
        while (!error && (next = snapshot_next(&stream, &type, &flags, &record)) > 0) {
            if (flags & SNAPSHOT_PACKED) { error = -LINUX_EINVAL; break; } // an image that is no member's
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
        for (unsigned i = 0; i < count && !writer->error && !error; ++i) {
            SnapshotBuffer buffer = {0};
            SnapshotWriter member;
            snapshot_writer_init(&member, snapshot_collect, &buffer);
            member.pack = 1;
            SnapshotReader stream, record;
            snapshot_reader_init(&stream, images[i].data, images[i].size);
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
                } else {
                    snapshot_section(&member, type, flags, record.data, record.size);
                }
            }
            if (!error) error = snapshot_writer_finish(&member);
            snapshot_writer_release(&member);
            if (!error) {
                unsigned char pid[4];
                put_le(pid, pids[i], sizeof(pid));
                snapshot_section_header(writer, SNAPSHOT_SESSION_MEMBER, SNAPSHOT_REQUIRED, sizeof(pid) + buffer.size);
                snapshot_section_chunk(writer, pid, sizeof(pid));
                snapshot_section_chunk(writer, buffer.data, buffer.size);
            }
            free(buffer.data);
            if (error) break;
        }
        if (!error && !snapshot_pool_empty(pool)) error = snapshot_pool_emit(pool, writer);
        if (!error) error = snapshot_writer_finish(writer);
    }
    free(objects);
    for (unsigned i = 0; references && i < count; ++i) free(references[i].object);
    free(references);
    free(named);
    return error;
}

int snapshot_session_write(SnapshotWriter *writer, const uint32_t *pids, SnapshotBuffer *images, unsigned count) {
    if (!count || count > SNAPSHOT_SESSION_LIMIT) return -LINUX_EINVAL;
    SnapshotPool *pool = snapshot_pool_create(NULL);
    int error = pool ? 0 : -LINUX_ENOMEM;
    for (unsigned i = 0; i < count && !error; ++i) error = take_memory(&images[i], pool);
    if (!error) error = session_write(writer, pids, images, count, pool);
    snapshot_pool_destroy(pool);
    return error;
}

void snapshot_session_source_release(SnapshotSessionSource *out) {
    if (!out) return;
    for (unsigned i = 0; i < SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
        free(out->object_bufs[i]);
        out->object_bufs[i] = NULL;
    }
    snapshot_pool_release(out->session.pool);
    *out = (SnapshotSessionSource){0};
}

// The header of the section at *position, whose payload it then is at.
static int section_at(const SnapshotSource *source, uint64_t *position, uint32_t *type, uint32_t *flags, uint64_t *size) {
    unsigned char header[16];
    if (*position > source->size || source->size - *position < sizeof(header)) return -LINUX_EINVAL;
    int error = source->read(source->context, *position, sizeof(header), header);
    if (error) return error;
    *type = (uint32_t)get_le(header, 4);
    *flags = (uint32_t)get_le(header + 4, 4);
    *size = get_le(header + 8, 8);
    *position += sizeof(header);
    return *size > source->size - *position ? -LINUX_EINVAL : 0;
}

// How much of a session is wanted. NAMES: of files, but not what files and pipes hold, nor the memory.
enum { ALL, NAMES, MEMBERS };

static int read_session(const SnapshotSource *source, SnapshotSessionSource *out, int wanted) {
    if (!source || !source->read || source->size < 32) return -LINUX_EINVAL;
    unsigned char head[16];
    SnapshotReader in;
    int error = source->read(source->context, 0, sizeof(head), head);
    if (!error) error = snapshot_reader_init(&in, head, sizeof(head));
    uint64_t at = sizeof(head), size;
    uint32_t type, flags;
    if (!error) error = section_at(source, &at, &type, &flags, &size);
    if (error) return error;
    if (type == SNAPSHOT_HEADER) return 0; // of one process
    unsigned char counts[8];
    if (type != SNAPSHOT_SESSION || flags != SNAPSHOT_REQUIRED || size != sizeof(counts)) return -LINUX_EINVAL;
    if ((error = source->read(source->context, at, sizeof(counts), counts))) return error;
    at += size;
    unsigned members = (unsigned)get_le(counts, 4), objects = (unsigned)get_le(counts + 4, 4);
    if (!members || members > SNAPSHOT_SESSION_LIMIT || objects > SNAPSHOT_SESSION_OBJECT_LIMIT) return -LINUX_EINVAL;
    out->session.members = members;
    out->session.objects = objects;
    size_t most = wanted == NAMES ? KERNEL_PATH_MAX + 64 : SIZE_MAX;
    for (unsigned i = 0; i < objects; ++i, at += size) {
        if ((error = section_at(source, &at, &type, &flags, &size))) return error;
        if (type != SNAPSHOT_SESSION_OBJECT || (flags & ~(uint32_t)SNAPSHOT_PACKED) != SNAPSHOT_REQUIRED) return -LINUX_EINVAL;
        if (wanted == MEMBERS) continue;
        if ((error = snapshot_section_read(source, flags, at, size, most, &in, &out->object_bufs[i]))) return error;
        uint32_t kind = snapshot_get_u32(&in);
        if ((kind != SNAPSHOT_FILE && kind != SNAPSHOT_TMPFS && kind != SNAPSHOT_OBJECT_PIPE) || in.error ||
            in.size - in.position < 4)
            return -LINUX_EINVAL;
        out->session.object[i] = (SnapshotSessionObject){kind, in};
    }
    for (unsigned i = 0; i < members; ++i, at += size) {
        unsigned char number[4];
        if ((error = section_at(source, &at, &type, &flags, &size))) return error;
        if (type != SNAPSHOT_SESSION_MEMBER || flags != SNAPSHOT_REQUIRED || size < sizeof(number) + sizeof(head))
            return -LINUX_EINVAL;
        if ((error = source->read(source->context, at, sizeof(number), number))) return error;
        uint32_t pid = (uint32_t)get_le(number, 4);
        if (!pid || pid > INT32_MAX) return -LINUX_EINVAL;
        for (unsigned j = 0; j < i; ++j)
            if (out->member_span[j].pid == pid) return -LINUX_EINVAL;
        out->member_span[i] = (SnapshotSessionMemberSpan){pid, at + sizeof(number), size - sizeof(number)};
        out->session.member[i].pid = pid;
    }
    if ((error = section_at(source, &at, &type, &flags, &size))) return error;
    if (type == SNAPSHOT_POOL) {
        if (flags != SNAPSHOT_REQUIRED) return -LINUX_EINVAL;
        if (wanted == ALL && (error = snapshot_pool_open(source, at, size, &out->session.pool))) return error;
        at += size;
        if ((error = section_at(source, &at, &type, &flags, &size))) return error;
    }
    return type == SNAPSHOT_END && !size && at == source->size ? 1 : -LINUX_EINVAL;
}

static int read_session_into(const SnapshotSource *source, SnapshotSessionSource *out, int wanted) {
    *out = (SnapshotSessionSource){0};
    int found = read_session(source, out, wanted);
    if (found <= 0) snapshot_session_source_release(out);
    return found;
}

int snapshot_session_read_source(const SnapshotSource *source, SnapshotSessionSource *out) {
    return read_session_into(source, out, ALL);
}

int snapshot_session_read_metadata(const SnapshotSource *source, SnapshotSessionSource *out) {
    return read_session_into(source, out, NAMES);
}

int snapshot_session_read_members(const SnapshotSource *source, SnapshotSessionSource *out) {
    return read_session_into(source, out, MEMBERS);
}

// The process of a snapshot of one: its section comes after those of the mappings, which are many and small.
static int only_pid(const SnapshotSource *source, uint32_t *pid) {
    uint64_t at = 16, size;
    uint32_t type, flags;
    int error;
    for (int first = 1; !(error = section_at(source, &at, &type, &flags, &size)) && type != SNAPSHOT_END; first = 0) {
        if (first && type != SNAPSHOT_HEADER) return -LINUX_EINVAL;
        if (type == SNAPSHOT_PROCESS) {
            SnapshotReader in;
            unsigned char *owned;
            if ((error = snapshot_section_read(source, flags, at, size, 4, &in, &owned))) return error;
            *pid = snapshot_get_u32(&in);
            error = in.error || !*pid || *pid > INT32_MAX;
            free(owned);
            return error ? -LINUX_EINVAL : 1;
        }
        at += size;
    }
    return error ? error : -LINUX_EINVAL;
}

int snapshot_pids(const SnapshotSource *source, uint32_t pids[SNAPSHOT_SESSION_LIMIT]) {
    SnapshotSessionSource *session = calloc(1, sizeof(*session));
    if (!session) return -LINUX_ENOMEM;
    int found = snapshot_session_read_members(source, session);
    int count = found == 1 ? (int)session->session.members : found;
    for (int i = 0; i < count; ++i) pids[i] = session->member_span[i].pid;
    if (found == 1) snapshot_session_source_release(session);
    free(session);
    if (found) return count;
    SnapshotSource few;
    SnapshotWindowSource window;
    snapshot_source_window_init(&few, &window, source, 1 << 16, 1 << 16);
    count = only_pid(&few, pids);
    snapshot_source_window_destroy(&window);
    return count;
}

int snapshot_session_read(const void *data, size_t size, SnapshotSessionSource *out) {
    SnapshotMemorySource memory;
    SnapshotSource source;
    snapshot_source_memory_init(&source, &memory, data, size);
    int found = read_session_into(&source, out, ALL);
    for (unsigned i = 0; found == 1 && i < out->session.members; ++i)
        out->session.member[i].image = (SnapshotReader){.data = (const unsigned char *)data + out->member_span[i].offset,
                                                        .size = (size_t)out->member_span[i].size};
    return found;
}

int kernel_snapshot_session_save(int (*emit)(void *context, const void *data, size_t size), void *emit_ctx,
                                 const uint32_t *pids, unsigned count,
                                 const KernelSnapshotSessionSaveOps *ops, void *host,
                                 char *err_msg, size_t err_cap) {
    if (!emit || !pids || !count || count > SNAPSHOT_SESSION_LIMIT || !ops || !ops->capture_member)
        return -LINUX_EINVAL;
    if (err_msg && err_cap) err_msg[0] = 0;

    SnapshotBuffer images[SNAPSHOT_SESSION_LIMIT] = {0};
    SnapshotPool *pool = snapshot_pool_create(ops->spool);
    int err = pool ? 0 : -LINUX_ENOMEM;
    if (!err && ops->set_pool) ops->set_pool(host, pool);
    if (!err && count == 1) err = ops->capture_member(host, 0, pids[0], SNAPSHOT_STANDALONE, emit, emit_ctx, err_msg, err_cap);
    for (unsigned i = 0; i < count && count > 1 && !err; ++i) {
        err = ops->capture_member(host, i, pids[i], i ? SNAPSHOT_SESSION_PEER : SNAPSHOT_SESSION_LEADER, snapshot_collect,
                                  &images[i], err_msg, err_cap);
        // What a process of its own took has its memory in it: moved now, it waits in the spool.
        if (!err) err = take_memory(&images[i], pool);
    }
    if (pool && ops->set_pool) ops->set_pool(host, NULL);
    if (!err && count > 1) {
        SnapshotWriter sw;
        snapshot_writer_init(&sw, emit, emit_ctx);
        err = session_write(&sw, pids, images, count, pool);
        if (!err) err = sw.error;
        snapshot_writer_release(&sw);
        if (err && err_msg && err_cap && !err_msg[0])
            kernel_snapshot_fail(err_msg, err_cap, err, "cannot assemble the snapshot");
    }
    snapshot_pool_destroy(pool);
    for (unsigned i = 0; i < count; ++i) free(images[i].data);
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
        if (err_msg && err_cap) kernel_snapshot_fail(err_msg, err_cap, is_session,
                                                     is_session == -LINUX_ENOTSUP ? "unsupported snapshot format" : "invalid snapshot stream");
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
