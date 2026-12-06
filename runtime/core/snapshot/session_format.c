#include "snapshot.h"
#include "core/errno_map.h"

#include <stdlib.h>
#include <string.h>

int snapshot_collect(void *context, const void *data, size_t size) {
    SnapshotBuffer *buffer = context;
    if (size > SIZE_MAX - buffer->size) return -LINUX_EFBIG;
    size_t needed = buffer->size + size;
    if (needed > buffer->capacity) {
        size_t capacity = buffer->capacity <= SIZE_MAX / 2 ? buffer->capacity * 2 : needed;
        if (capacity < needed) capacity = needed;
        void *grown = realloc(buffer->data, capacity);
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

int snapshot_session_write(SnapshotWriter *writer, const SnapshotMember *members, unsigned count) {
    if (!count || count > SNAPSHOT_SESSION_LIMIT) return -LINUX_EINVAL;
    Object *objects = calloc(SNAPSHOT_SESSION_OBJECT_LIMIT, sizeof(*objects));
    uint16_t (*references)[GUEST_FD_LIMIT] = calloc(count, sizeof(*references));
    int error = objects && references ? 0 : -LINUX_ENOMEM;
    unsigned object_count = 0;
    for (unsigned i = 0; !error && i < count; ++i) {
        SnapshotReader stream, record;
        error = snapshot_reader_init(&stream, members[i].image.data, members[i].image.size);
        uint32_t type, flags;
        int next = 0;
        while (!error && (next = snapshot_next(&stream, &type, &flags, &record)) > 0) {
            if (type == SNAPSHOT_TMPFS) {
                if (i || object_count == SNAPSHOT_SESSION_OBJECT_LIMIT) { error = -LINUX_EINVAL; break; }
                objects[object_count++].object = (SnapshotSessionObject){type, record};
                continue;
            }
            if (type != SNAPSHOT_FILE) continue;
            unsigned fd = snapshot_get_u32(&record);
            uint64_t key = snapshot_get_u64(&record);
            if (record.error || fd >= GUEST_FD_LIMIT || references[i][fd] || record.size - record.position < 4) {
                error = -LINUX_EINVAL;
                break;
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
            }
            references[i][fd] = (uint16_t)(object + 1);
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
                // The end as it was, but for the pipe it names (the session's) and the bytes the pipe
                // held, which that pipe's object has now.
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
        for (unsigned i = 0; i < count && !writer->error; ++i) {
            SnapshotBuffer buffer = {0};
            SnapshotWriter member;
            snapshot_writer_init(&member, snapshot_collect, &buffer);
            SnapshotReader stream, record;
            snapshot_reader_init(&stream, members[i].image.data, members[i].image.size);
            uint32_t type, flags;
            unsigned tmpfs = 0;
            while (snapshot_next(&stream, &type, &flags, &record) > 0 && !member.error) {
                if (type == SNAPSHOT_FILE) {
                    unsigned fd = snapshot_get_u32(&record);
                    snapshot_begin(&member, SNAPSHOT_FILE_REFERENCE, SNAPSHOT_REQUIRED);
                    snapshot_put_u32(&member, fd);
                    snapshot_put_u32(&member, references[i][fd]);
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
            error = snapshot_writer_finish(&member);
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
        if (!error) error = snapshot_writer_finish(writer);
    }
    free(objects);
    free(references);
    return error;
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
    return snapshot_next(&stream, &type, &flags, &record) == 0 && !snapshot_more(&stream) ? 1 : -LINUX_EINVAL;
}
