// A FUSE connection (core/fs/fuse/conn.h).

#include "conn.h"
#include "../../linux_errno.h"
#include "core/instance/instance.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum {
    // Linux numbers requests in steps of two; an INTERRUPT carries its request's unique with the
    // low bit set.
    UNIQUE_STEP = 2,
    INTERRUPT_BIT = 1,
    PRIORITY_REQUEST = 0,
    PRIORITY_FORGET = 1,
    PRIORITY_INTERRUPT = 2,
    // The oldest protocol minor we speak: 7.12 has every reply layout fusefs reads.
    OLDEST_MINOR = 12,
};

// What we offer in INIT (refactor/12-fuse.md, section 6). FUSE_PASSTHROUGH is added when the
// instance can import the daemon's backing files. Not FUSE_DO_READDIRPLUS: listings are READDIR,
// whose entries count no lookups that would have to be forgotten.
static const uint64_t offered = FUSE_ASYNC_READ | FUSE_ATOMIC_O_TRUNC | FUSE_BIG_WRITES | FUSE_PARALLEL_DIROPS | FUSE_CACHE_SYMLINKS | FUSE_NO_OPENDIR_SUPPORT |
                                FUSE_NO_OPEN_SUPPORT | FUSE_EXPLICIT_INVAL_DATA | FUSE_SETXATTR_EXT | FUSE_INIT_EXT;

int kernel_fuse_conn_view(struct Instance *instance, uint32_t channel, KernelFuseConn *out) {
    if (!instance || !instance->channels || !instance->fuse) return -LINUX_ENODEV;
    *out = (KernelFuseConn){.instance = instance, .channels = instance->channels, .shared = instance->fuse,
                            .channel = channel};
    return 0;
}

static KernelFuseConnRecord *record_of(KernelFuseConn *conn) {
    return kernel_channel_user(conn->channels, conn->channel);
}

static int32_t self_pid(KernelFuseConn *conn) { return conn->channels->table->self; }

// Passthrough needs the broker's holds of handles (Instance.hold_handle and the rest).
static int passthrough_possible(const KernelFuseConn *conn) {
    const Instance *instance = conn->instance;
    return instance->hold_handle && instance->fetch_handle && instance->release_handle;
}

static int64_t self_host(KernelFuseConn *conn) {
    KernelPidRecord record;
    return kernel_ptable_get(conn->channels->table, self_pid(conn), &record) ? 0 : record.host;
}

// ---- The daemon side ----------------------------------------------------------------------------

int64_t kernel_fuse_conn_open(struct Instance *instance) {
    KernelFuseConn conn;
    int error = kernel_fuse_conn_view(instance, 0, &conn);
    if (error) return error;
    int64_t channel = kernel_channel_open(conn.channels, self_pid(&conn), self_host(&conn));
    if (channel < 0) return channel;
    conn.channel = (uint32_t)channel;
    kernel_channel_lock(conn.channels);
    KernelFuseConnRecord *record = record_of(&conn);
    memset(record, 0, sizeof(*record));
    record->next_unique = UNIQUE_STEP;
    kernel_channel_unlock(conn.channels);
    return channel;
}

int kernel_fuse_conn_hold(KernelFuseConn *conn) {
    return kernel_channel_hold(conn->channels, conn->channel, self_pid(conn), self_host(conn));
}

// The backing files of the connections that ended (their channel is aborted, or free) go: the
// broker's holds are released, as Linux drops a connection's backing files with it. The holds
// are taken out of the records under the lock and released after it, since a release asks the
// broker, which may be waiting for the same lock (kernel_instance_process_gone).
static void sweep_backing(KernelFuseConn *conn) {
    Instance *instance = conn->instance;
    if (!instance->release_handle) return;
    for (unsigned index = 0; index < KERNEL_CHANNEL_USER_SLOTS; ++index) {
        int64_t holds[KERNEL_FUSE_BACKING];
        unsigned count = 0;
        kernel_channel_lock(conn->channels);
        KernelChannel *channel = &conn->channels->area->channels[index];
        if (channel->state != KERNEL_CHANNEL_OPEN) {
            KernelFuseConnRecord *record = (KernelFuseConnRecord *)conn->channels->area->users[index];
            for (unsigned i = 0; i < KERNEL_FUSE_BACKING; ++i)
                if (record->backing[i].id) {
                    holds[count++] = record->backing[i].hold;
                    record->backing[i] = (KernelFuseBacking){0};
                }
        }
        kernel_channel_unlock(conn->channels);
        while (count) instance->release_handle(instance, holds[--count]);
    }
}

void kernel_fuse_conn_release(KernelFuseConn *conn) {
    kernel_channel_release(conn->channels, conn->channel, self_pid(conn));
    sweep_backing(conn);
}

int64_t kernel_fuse_conn_read(KernelFuseConn *conn, void *buffer, size_t capacity, int nonblock,
                              struct KernelTask *task) {
    // As Linux: the buffer must hold the largest request the daemon agreed to.
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    size_t needed = FUSE_MIN_READ_BUFFER;
    if (record && record->state == KERNEL_FUSE_CONN_READY &&
        sizeof(FuseInHeader) + sizeof(FuseWriteIn) + record->max_write > needed)
        needed = sizeof(FuseInHeader) + sizeof(FuseWriteIn) + record->max_write;
    kernel_channel_unlock(conn->channels);
    if (capacity < needed) return -LINUX_EINVAL;
    return kernel_channel_receive(conn->channels, conn->channel, buffer, capacity, nonblock, task);
}

int kernel_fuse_conn_ready(KernelFuseConn *conn) { return kernel_channel_ready(conn->channels, conn->channel); }

// The next unique id, under the lock.
static uint64_t next_unique(KernelFuseConnRecord *record) {
    uint64_t unique = record->next_unique;
    record->next_unique += UNIQUE_STEP;
    return unique;
}

static void send_interrupt(KernelFuseConn *conn, uint64_t unique) {
    FuseInterruptIn body = {.unique = unique};
    FuseInHeader header = {.len = sizeof(header) + sizeof(body), .opcode = FUSE_INTERRUPT,
                           .unique = unique | INTERRUPT_BIT};
    KernelChannelPart parts[] = {{&header, sizeof(header)}, {&body, sizeof(body)}};
    kernel_channel_send(conn->channels, conn->channel, header.unique, PRIORITY_INTERRUPT, parts, 2);
}

// INIT's reply: what the daemon agreed to.
static void take_init(KernelFuseConn *conn, KernelFuseConnRecord *record, int32_t error, const void *body,
                      size_t length) {
    FuseInitOut out = {0};
    memcpy(&out, body, length < sizeof(out) ? length : sizeof(out));
    if (error || length < FUSE_COMPAT_INIT_OUT_SIZE || out.major != FUSE_KERNEL_VERSION || out.minor < OLDEST_MINOR) {
        record->state = KERNEL_FUSE_CONN_FAILED;
        return;
    }
    uint64_t flags = out.flags;
    if (out.flags & FUSE_INIT_EXT) flags |= (uint64_t)out.flags2 << 32;
    uint64_t ours = offered | (passthrough_possible(conn) ? FUSE_PASSTHROUGH : 0);
    record->flags = flags & ours;
    record->minor = out.minor;
    record->max_readahead = out.max_readahead;
    uint32_t max_write = length >= FUSE_COMPAT_22_INIT_OUT_SIZE ? out.max_write : 4096;
    if (max_write < 4096) max_write = 4096;
    if (max_write > KERNEL_CHANNEL_DATA) max_write = KERNEL_CHANNEL_DATA;
    record->max_write = max_write;
    record->time_gran = length >= FUSE_COMPAT_22_INIT_OUT_SIZE ? out.time_gran : 0;
    record->passthrough = (record->flags & FUSE_PASSTHROUGH) != 0;
    record->max_stack_depth = out.max_stack_depth;
    record->state = KERNEL_FUSE_CONN_READY;
}

// A notification (unique 0): the daemon's invalidations move the generation that caches check.
static int64_t take_notification(KernelFuseConn *conn, int32_t code, size_t length) {
    switch (code) {
    case FUSE_NOTIFY_INVAL_INODE:
        kernel_fuse_conn_changed(conn, 0);
        return (int64_t)length;
    case FUSE_NOTIFY_INVAL_ENTRY:
    case FUSE_NOTIFY_DELETE:
        kernel_fuse_conn_changed(conn, 1);
        return (int64_t)length;
    case FUSE_NOTIFY_POLL: return (int64_t)length; // nothing polls through FUSE_POLL
    default: return -LINUX_ENOSYS;                 // STORE, RETRIEVE: there is no page cache
    }
}

int64_t kernel_fuse_conn_write(KernelFuseConn *conn, const void *buffer, size_t length) {
    FuseOutHeader header;
    if (length < sizeof(header)) return -LINUX_EINVAL;
    memcpy(&header, buffer, sizeof(header));
    if (header.len != length) return -LINUX_EINVAL;
    if (!header.unique) return take_notification(conn, header.error, length);
    if (header.error > 0 || header.error <= -512) return -LINUX_EINVAL;
    const unsigned char *body = (const unsigned char *)buffer + sizeof(header);
    size_t body_length = length - sizeof(header);

    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    if (!record) {
        kernel_channel_unlock(conn->channels);
        return -LINUX_ENODEV;
    }
    if (header.unique & INTERRUPT_BIT) {
        // A reply to an INTERRUPT: ENOSYS means no more of them, EAGAIN to send it again.
        if (header.error == -LINUX_ENOSYS) record->no_interrupt = 1;
        kernel_channel_unlock(conn->channels);
        if (header.error == -LINUX_EAGAIN) send_interrupt(conn, header.unique & ~(uint64_t)INTERRUPT_BIT);
        return (int64_t)length;
    }
    if (record->state == KERNEL_FUSE_CONN_NEW && header.unique == record->init_unique) {
        take_init(conn, record, header.error, body, body_length);
        kernel_channel_user_changed(conn->channels); // unlocks
        return (int64_t)length;
    }
    kernel_channel_unlock(conn->channels);
    KernelChannelPart part = {buffer, length};
    int error = kernel_channel_reply(conn->channels, conn->channel, header.unique, &part, 1);
    return error ? error : (int64_t)length;
}

// Whether the connection agreed on passthrough.
static int passthrough_agreed(KernelFuseConn *conn) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int agreed = record && record->passthrough;
    kernel_channel_unlock(conn->channels);
    return agreed;
}

// The hold is taken first, with no lock held (it asks the broker), and released again when the
// table has no room.
int kernel_fuse_backing_open(KernelFuseConn *conn, int64_t handle) {
    Instance *instance = conn->instance;
    if (!passthrough_possible(conn)) return -LINUX_EOPNOTSUPP;
    if (!passthrough_agreed(conn)) return -LINUX_EPERM;
    int64_t hold;
    int result = instance->hold_handle(instance, handle, &hold);
    if (result) return result;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    result = record ? -LINUX_ENOMEM : -LINUX_EPERM;
    for (unsigned i = 0; record && i < KERNEL_FUSE_BACKING; ++i) {
        if (record->backing[i].id) continue;
        if (++record->last_backing <= 0) record->last_backing = 1;
        record->backing[i] = (KernelFuseBacking){.id = record->last_backing, .owner = self_pid(conn), .hold = hold};
        result = record->last_backing;
        break;
    }
    kernel_channel_unlock(conn->channels);
    if (result < 0) instance->release_handle(instance, hold);
    return result;
}

int kernel_fuse_backing_close(KernelFuseConn *conn, int32_t id) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int result = record && record->passthrough ? -LINUX_ENOENT : -LINUX_EPERM;
    int64_t hold = 0;
    for (unsigned i = 0; record && record->passthrough && id > 0 && i < KERNEL_FUSE_BACKING; ++i)
        if (record->backing[i].id == id) {
            hold = record->backing[i].hold;
            record->backing[i] = (KernelFuseBacking){0};
            result = 0;
        }
    kernel_channel_unlock(conn->channels);
    if (!result && conn->instance->release_handle) conn->instance->release_handle(conn->instance, hold);
    return result;
}

int kernel_fuse_backing_get(KernelFuseConn *conn, int32_t id, KernelFuseBacking *out) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int result = -LINUX_ENOENT;
    for (unsigned i = 0; record && id > 0 && i < KERNEL_FUSE_BACKING; ++i)
        if (record->backing[i].id == id) {
            *out = record->backing[i];
            result = 0;
        }
    kernel_channel_unlock(conn->channels);
    return result;
}

// ---- The mount ----------------------------------------------------------------------------------

int kernel_fuse_conn_mount(KernelFuseConn *conn, uint32_t max_read) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    if (!record || record->mounts || record->state != KERNEL_FUSE_CONN_NEW) {
        kernel_channel_unlock(conn->channels);
        return -LINUX_EINVAL;
    }
    record->mounts = 1;
    record->max_read = max_read && max_read < KERNEL_CHANNEL_DATA ? max_read : KERNEL_CHANNEL_DATA;
    record->init_unique = next_unique(record);
    uint64_t unique = record->init_unique;
    kernel_channel_unlock(conn->channels);
    if (kernel_channel_aborted(conn->channels, conn->channel) || kernel_channel_reference(conn->channels, conn->channel))
        return -LINUX_EINVAL;

    uint64_t flags = offered | (passthrough_possible(conn) ? FUSE_PASSTHROUGH : 0);
    FuseInitIn body = {.major = FUSE_KERNEL_VERSION, .minor = FUSE_KERNEL_MINOR_VERSION,
                       .max_readahead = KERNEL_CHANNEL_DATA, .flags = (uint32_t)flags, .flags2 = (uint32_t)(flags >> 32)};
    FuseInHeader header = {.len = sizeof(header) + sizeof(body), .opcode = FUSE_INIT, .unique = unique,
                           .pid = (uint32_t)self_pid(conn)};
    KernelChannelPart parts[] = {{&header, sizeof(header)}, {&body, sizeof(body)}};
    int error = kernel_channel_send(conn->channels, conn->channel, unique, PRIORITY_REQUEST, parts, 2);
    if (error) kernel_channel_unreference(conn->channels, conn->channel);
    return error;
}

int kernel_fuse_conn_bind(KernelFuseConn *conn) {
    if (kernel_channel_reference(conn->channels, conn->channel)) return -LINUX_ENODEV;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int valid = record && record->mounts;
    if (valid) ++record->mounts;
    kernel_channel_unlock(conn->channels);
    if (!valid) kernel_channel_unreference(conn->channels, conn->channel);
    return valid ? 0 : -LINUX_ENODEV;
}

void kernel_fuse_conn_unmount(KernelFuseConn *conn) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int mounted = record && record->mounts;
    int last = mounted && !--record->mounts;
    int ready = last && record->state == KERNEL_FUSE_CONN_READY;
    kernel_channel_unlock(conn->channels);
    if (ready && !kernel_channel_aborted(conn->channels, conn->channel))
        kernel_fuse_request(conn, FUSE_DESTROY, 0, NULL, 0, NULL, 0);
    if (last) kernel_channel_shut(conn->channels, conn->channel, -LINUX_ENODEV);
    if (mounted) kernel_channel_unreference(conn->channels, conn->channel);
}

void kernel_fuse_conn_abort(KernelFuseConn *conn) { kernel_channel_abort(conn->channels, conn->channel, -LINUX_ENODEV); }

// ---- Clients ------------------------------------------------------------------------------------

static int initialized(const void *user) { return ((const KernelFuseConnRecord *)user)->state != KERNEL_FUSE_CONN_NEW; }

int kernel_fuse_conn_record(KernelFuseConn *conn, KernelFuseConnRecord *out) {
    int error = kernel_channel_wait_user(conn->channels, conn->channel, initialized, kernel_current);
    if (error) return error == -LINUX_EBADF ? -LINUX_ENOTCONN : error;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    if (record) *out = *record;
    kernel_channel_unlock(conn->channels);
    if (!record) return -LINUX_ENOTCONN;
    return out->state == KERNEL_FUSE_CONN_FAILED ? -LINUX_ECONNREFUSED : 0;
}

int kernel_fuse_conn_generation(KernelFuseConn *conn, uint32_t *names, uint32_t *attributes) {
    if (kernel_channel_aborted(conn->channels, conn->channel)) return -LINUX_ENOTCONN;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    if (record) {
        *names = record->names;
        *attributes = record->attributes;
    }
    kernel_channel_unlock(conn->channels);
    return record ? 0 : -LINUX_ENOTCONN;
}

void kernel_fuse_conn_changed(KernelFuseConn *conn, int names) {
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    if (record) {
        ++record->attributes;
        if (names) ++record->names;
    }
    kernel_channel_unlock(conn->channels);
}

typedef struct {
    KernelFuseConn *conn;
} InterruptContext;

static void interrupted(void *context, uint64_t unique) {
    KernelFuseConn *conn = ((InterruptContext *)context)->conn;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    int wanted = record && !record->no_interrupt;
    kernel_channel_unlock(conn->channels);
    if (wanted) send_interrupt(conn, unique);
}

int64_t kernel_fuse_request(KernelFuseConn *conn, uint32_t opcode, uint64_t nodeid, const KernelChannelPart *parts,
                            size_t count, void *out, size_t capacity) {
    KernelFuseConnRecord state;
    int error = kernel_fuse_conn_record(conn, &state);
    if (error) return error;
    if (opcode < 64 && (state.enosys & (1ull << opcode))) return -LINUX_ENOSYS;

    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    uint64_t unique = record ? next_unique(record) : 0;
    kernel_channel_unlock(conn->channels);
    if (!record) return -LINUX_ENOTCONN;

    KernelChannelPart all[8];
    if (count > sizeof(all) / sizeof(all[0]) - 1) return -LINUX_EINVAL;
    size_t length = sizeof(FuseInHeader);
    for (size_t i = 0; i < count; ++i) {
        all[i + 1] = parts[i];
        length += parts[i].length;
    }
    KernelTask *task = kernel_current;
    FuseInHeader header = {.len = (uint32_t)length, .opcode = opcode, .unique = unique, .nodeid = nodeid,
                           .uid = kernel_cred_current()->fsuid, .gid = kernel_cred_current()->fsgid,
                           .pid = task && task->process ? (uint32_t)task->process->pid : 0};
    all[0] = (KernelChannelPart){&header, sizeof(header)};

    unsigned char *reply = malloc(sizeof(FuseOutHeader) + capacity);
    if (!reply) return -LINUX_ENOMEM;
    InterruptContext context = {conn};
    KernelChannelCall call = {.interrupted = interrupted, .context = &context};
    if (task && task->record.log)
        record_ipc(task, REC_FUSE, conn->channel, unique, 0, 0, 0, opcode, 0, 0);
    int64_t result = kernel_channel_call(conn->channels, conn->channel, unique, PRIORITY_REQUEST, all, count + 1, reply,
                                         sizeof(FuseOutHeader) + capacity, task, &call);
    if (result >= 0) {
        FuseOutHeader answer;
        if ((size_t)result < sizeof(answer)) {
            result = -LINUX_EIO;
        } else {
            memcpy(&answer, reply, sizeof(answer));
            if (answer.error) {
                result = answer.error;
                if (answer.error == -LINUX_ENOSYS && opcode < 64) {
                    kernel_channel_lock(conn->channels);
                    if ((record = record_of(conn))) record->enosys |= 1ull << opcode;
                    kernel_channel_unlock(conn->channels);
                }
            } else {
                size_t body = (size_t)result - sizeof(answer);
                if (out && body) memcpy(out, reply + sizeof(answer), body < capacity ? body : capacity);
                result = (int64_t)body;
            }
        }
    }
    free(reply);
    return result;
}

void kernel_fuse_forget(KernelFuseConn *conn, uint64_t nodeid, uint64_t nlookup) {
    if (!nodeid || !nlookup) return;
    kernel_channel_lock(conn->channels);
    KernelFuseConnRecord *record = record_of(conn);
    uint64_t unique = record ? next_unique(record) : 0;
    kernel_channel_unlock(conn->channels);
    if (!record) return;
    FuseForgetIn body = {.nlookup = nlookup};
    FuseInHeader header = {.len = sizeof(header) + sizeof(body), .opcode = FUSE_FORGET, .unique = unique,
                           .nodeid = nodeid};
    KernelChannelPart parts[] = {{&header, sizeof(header)}, {&body, sizeof(body)}};
    kernel_channel_send(conn->channels, conn->channel, unique, PRIORITY_FORGET, parts, 2);
}

// ---- Open file records --------------------------------------------------------------------------

int kernel_fuse_file_new(KernelFuseConn *conn, const KernelFuseFile *file) {
    kernel_channel_lock(conn->channels);
    int result = -LINUX_ENFILE;
    for (unsigned i = 0; i < KERNEL_FUSE_FILES; ++i) {
        KernelFuseFile *record = &conn->shared->files[i];
        if (record->channel) continue;
        *record = *file;
        record->channel = conn->channel;
        memset(record->holders, 0, sizeof(record->holders));
        record->holders[0].pid = self_pid(conn);
        record->holders[0].count = 1;
        result = (int)i + 1;
        break;
    }
    kernel_channel_unlock(conn->channels);
    return result;
}

int kernel_fuse_file_hold(KernelFuseConn *conn, int file) {
    int32_t self = self_pid(conn);
    kernel_channel_lock(conn->channels);
    KernelFuseFile *record = &conn->shared->files[file - 1];
    int result = -LINUX_ENFILE;
    for (unsigned i = 0; i < KERNEL_FUSE_FILE_HOLDERS && result; ++i)
        if (record->holders[i].count && record->holders[i].pid == self) {
            ++record->holders[i].count;
            result = 0;
        }
    for (unsigned i = 0; i < KERNEL_FUSE_FILE_HOLDERS && result; ++i)
        if (!record->holders[i].count) {
            record->holders[i].pid = self;
            record->holders[i].count = 1;
            result = 0;
        }
    kernel_channel_unlock(conn->channels);
    return result;
}

static int held(const KernelFuseFile *record) {
    for (unsigned i = 0; i < KERNEL_FUSE_FILE_HOLDERS; ++i)
        if (record->holders[i].count) return 1;
    return 0;
}

// The last hold of `file` went: RELEASE, which nobody waits for, as Linux sends it in the
// background, and the FORGET of the open file's lookup.
static void released(KernelFuseConn *conn, const KernelFuseFile *file) {
    if (!file->no_release) {
        kernel_channel_lock(conn->channels);
        KernelFuseConnRecord *record = record_of(conn);
        uint64_t unique = record ? next_unique(record) : 0;
        kernel_channel_unlock(conn->channels);
        if (record) {
            FuseReleaseIn body = {.fh = file->fh, .flags = file->daemon_flags};
            FuseInHeader header = {.len = sizeof(header) + sizeof(body),
                                   .opcode = file->directory ? FUSE_RELEASEDIR : FUSE_RELEASE, .unique = unique,
                                   .nodeid = file->nodeid};
            KernelChannelPart parts[] = {{&header, sizeof(header)}, {&body, sizeof(body)}};
            kernel_channel_post(conn->channels, conn->channel, unique, PRIORITY_REQUEST, parts, 2);
        }
    }
    if (file->nodeid != FUSE_ROOT_ID) kernel_fuse_forget(conn, file->nodeid, 1);
}

// Gives back one hold of `pid` (all of them with `all`), under the lock: whether that was the
// last, with the record copied to `out` and freed.
static int let_go_locked(KernelFuseFile *record, int32_t pid, int all, KernelFuseFile *out) {
    int found = 0;
    for (unsigned i = 0; i < KERNEL_FUSE_FILE_HOLDERS; ++i)
        if (record->holders[i].count && record->holders[i].pid == pid) {
            record->holders[i].count = all ? 0 : record->holders[i].count - 1;
            found = 1;
            break;
        }
    if (!found || held(record)) return 0;
    *out = *record;
    *record = (KernelFuseFile){0};
    return 1;
}

void kernel_fuse_file_release(KernelFuseConn *conn, int file) {
    KernelFuseFile gone;
    kernel_channel_lock(conn->channels);
    int last = let_go_locked(&conn->shared->files[file - 1], self_pid(conn), 0, &gone);
    kernel_channel_unlock(conn->channels);
    if (last) released(conn, &gone);
}

KernelFuseFile kernel_fuse_file_get(KernelFuseConn *conn, int file) {
    kernel_channel_lock(conn->channels);
    KernelFuseFile record = conn->shared->files[file - 1];
    kernel_channel_unlock(conn->channels);
    return record;
}

void kernel_fuse_file_set_offset(KernelFuseConn *conn, int file, int64_t offset) {
    kernel_channel_lock(conn->channels);
    conn->shared->files[file - 1].offset = offset;
    kernel_channel_unlock(conn->channels);
}

void kernel_fuse_process_gone(struct Instance *instance, int32_t pid) {
    KernelFuseConn conn;
    if (pid <= 0 || kernel_fuse_conn_view(instance, 0, &conn)) return;
    for (unsigned i = 0; i < KERNEL_FUSE_FILES; ++i) {
        KernelFuseFile gone;
        kernel_channel_lock(conn.channels);
        KernelFuseFile *record = &conn.shared->files[i];
        int last = record->channel && let_go_locked(record, pid, 1, &gone);
        kernel_channel_unlock(conn.channels);
        if (!last) continue;
        conn.channel = gone.channel;
        released(&conn, &gone);
    }
    sweep_backing(&conn); // a daemon that ended without closing /dev/fuse
}
