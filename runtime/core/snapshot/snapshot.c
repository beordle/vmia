// Snapshots of a guest process, and restoring one (core/snapshot/snapshot.h, refactor/11-snapshot.md).

#include "core/host_memory.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/format.h"
#include "core/snapshot/preflight.h"
#include "core/snapshot/lazy.h"
#include "core/personality.h"
#include "core/task/darwin_state.h"
#include "core/util/sha256.h"
#include "core/task/seccomp.h"
#include "core/fs/dcache.h"
#include "core/fs/imagefs.h"
#include "core/net/unix_socket.h"
#include "core/net/netlink.h"
#include "abi/guest_abi.h"
#include "core/task/clock.h"
#include "core/event/epoll.h"
#include "core/event/shared_pipe.h"
#include "core/tty/pty.h"
#include "core/linux_errno.h"
#include "core/fs/kernfs.h"
#include "core/fs/overlayfs.h"
#include "core/instance/instance.h"
#include "core/ipc/mqueue.h"
#include "core/event/kernel_lock.h"
#include "core/fs/mount_space.h"
#include "core/task/pidfd.h"
#include "core/task/signalfd.h"
#include "core/snapshot/snapshot_process_table.h"
#include "core/task/sys_cred.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_process.h"
#include "core/tty/pty.h"
#include "core/gpu/virtgpu.h"
#include "core/fs/isa_dev.h"
#include "core/task/sys_task.h"
#include "core/task/sys_signal.h"
#include "core/task/vdso.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char magic[8] = {'V', 'M', 'I', 'A', 'S', 'N', 'A', 'P'};

enum {
    PAGES_PER_SECTION = 64,     // a PAGES section's most pages: its buffer stays small
    UNTOUCHED_CHUNK = 1 << 16,  // pages asked about at a time (KernelSnapshotSave.untouched)
    LINUX_SEEK_SET = 0, LINUX_SEEK_CUR = 1,
    STAT_TYPE = 0170000, STAT_SOCKET = 0140000,
};

int kernel_snapshot_fail(char *message, size_t capacity, int error, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, capacity, format, arguments);
    va_end(arguments);
    return error;
}

#define FAIL(context, error, ...) kernel_snapshot_fail((context)->message, sizeof((context)->message), error, __VA_ARGS__)

// ---- The stream ----------------------------------------------------------------------------------

static void put_le(unsigned char *out, uint64_t value, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static uint64_t get_le(const unsigned char *in, size_t bytes) {
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; ++i) value |= (uint64_t)in[i] << (8 * i);
    return value;
}

static void emit(SnapshotWriter *writer, const void *data, size_t size) {
    if (!writer->error && size) writer->error = writer->emit(writer->context, data, size);
}

void snapshot_writer_init(SnapshotWriter *writer, int (*emit_fn)(void *context, const void *data, size_t size),
                          void *context) {
    *writer = (SnapshotWriter){.emit = emit_fn, .context = context};
    unsigned char header[16];
    memcpy(header, magic, sizeof(magic));
    put_le(header + 8, SNAPSHOT_FORMAT, 4);
    put_le(header + 12, 0, 4);
    emit(writer, header, sizeof(header));
}

void snapshot_begin(SnapshotWriter *writer, uint32_t type, uint32_t flags) {
    if (writer->open && !writer->error) writer->error = -LINUX_EINVAL;
    writer->type = type;
    writer->flags = flags;
    writer->used = 0;
    writer->open = 1;
}

static void reserve(SnapshotWriter *writer, size_t size) {
    if (writer->error || writer->used + size <= writer->capacity) return;
    size_t capacity = writer->capacity ? writer->capacity : 4096;
    while (capacity < writer->used + size) capacity *= 2;
    unsigned char *buffer = realloc(writer->buffer, capacity);
    if (!buffer) {
        buffer = malloc(capacity);
        if (!buffer) {
            writer->error = -LINUX_ENOMEM;
            return;
        }
        if (writer->used) memcpy(buffer, writer->buffer, writer->used);
        free(writer->buffer);
    }
    writer->buffer = buffer;
    writer->capacity = capacity;
}

void snapshot_put_bytes(SnapshotWriter *writer, const void *data, size_t size) {
    reserve(writer, size);
    if (writer->error || !size) return;
    memcpy(writer->buffer + writer->used, data, size);
    writer->used += size;
}

static void put_number(SnapshotWriter *writer, uint64_t value, size_t bytes) {
    unsigned char encoded[8];
    put_le(encoded, value, bytes);
    snapshot_put_bytes(writer, encoded, bytes);
}

void snapshot_put_u8(SnapshotWriter *writer, uint8_t value) { put_number(writer, value, 1); }
void snapshot_put_u16(SnapshotWriter *writer, uint16_t value) { put_number(writer, value, 2); }
void snapshot_put_u32(SnapshotWriter *writer, uint32_t value) { put_number(writer, value, 4); }
void snapshot_put_u64(SnapshotWriter *writer, uint64_t value) { put_number(writer, value, 8); }

void snapshot_put_string(SnapshotWriter *writer, const char *text) {
    size_t length = strlen(text);
    snapshot_put_u32(writer, (uint32_t)length);
    snapshot_put_bytes(writer, text, length);
}

size_t snapshot_open_record(SnapshotWriter *writer) {
    snapshot_put_u32(writer, 0); // its size, once it is known
    return writer->used;
}

void snapshot_close_record(SnapshotWriter *writer, size_t opened) {
    if (writer->error || opened < 4 || opened > writer->used) return;
    put_le(writer->buffer + opened - 4, writer->used - opened, 4);
}

void snapshot_section_header(SnapshotWriter *writer, uint32_t type, uint32_t flags, uint64_t size) {
    unsigned char header[16];
    put_le(header, type, 4);
    put_le(header + 4, flags, 4);
    put_le(header + 8, size, 8);
    emit(writer, header, sizeof(header));
}

void snapshot_section_chunk(SnapshotWriter *writer, const void *data, size_t size) {
    emit(writer, data, size);
}

void snapshot_section(SnapshotWriter *writer, uint32_t type, uint32_t flags, const void *data, size_t size) {
    snapshot_section_header(writer, type, flags, (uint64_t)size);
    emit(writer, data, size);
}

void snapshot_end(SnapshotWriter *writer) {
    if (!writer->open) return;
    writer->open = 0;
    snapshot_section(writer, writer->type, writer->flags, writer->buffer, writer->used);
    writer->used = 0;
}

void snapshot_cancel(SnapshotWriter *writer) {
    writer->open = 0;
    writer->used = 0;
}

int snapshot_writer_finish(SnapshotWriter *writer) {
    snapshot_end(writer);
    snapshot_begin(writer, SNAPSHOT_END, SNAPSHOT_REQUIRED);
    snapshot_end(writer);
    return writer->error;
}

void snapshot_writer_release(SnapshotWriter *writer) {
    free(writer->buffer);
    writer->buffer = NULL;
    writer->capacity = writer->used = 0;
}

int snapshot_reader_init(SnapshotReader *reader, const void *data, size_t size) {
    *reader = (SnapshotReader){.data = data, .size = size};
    if (size < 16 || memcmp(data, magic, sizeof(magic))) return -LINUX_EINVAL;
    if (get_le(reader->data + 8, 4) != SNAPSHOT_FORMAT) return -LINUX_ENOTSUP;
    reader->position = 16;
    return 0;
}

const void *snapshot_get_view(SnapshotReader *reader, size_t size) {
    if (reader->error || size > reader->size - reader->position) {
        reader->error = -LINUX_EINVAL;
        return NULL;
    }
    // An empty view of a reader over no bytes (an empty section's payload) is still a view: NULL
    // means damage, and NULL plus nothing is not a pointer C defines.
    static const unsigned char empty[1];
    if (!reader->data) return empty;
    const void *view = reader->data + reader->position;
    reader->position += size;
    return view;
}

static uint64_t get_number(SnapshotReader *reader, size_t bytes) {
    const unsigned char *view = snapshot_get_view(reader, bytes);
    return view ? get_le(view, bytes) : 0;
}

uint8_t snapshot_get_u8(SnapshotReader *reader) { return (uint8_t)get_number(reader, 1); }
uint16_t snapshot_get_u16(SnapshotReader *reader) { return (uint16_t)get_number(reader, 2); }
uint32_t snapshot_get_u32(SnapshotReader *reader) { return (uint32_t)get_number(reader, 4); }
uint64_t snapshot_get_u64(SnapshotReader *reader) { return get_number(reader, 8); }

void snapshot_get_bytes(SnapshotReader *reader, void *out, size_t size) {
    const void *view = snapshot_get_view(reader, size);
    if (view) memcpy(out, view, size);
    else memset(out, 0, size);
}

void snapshot_get_string(SnapshotReader *reader, char *out, size_t capacity) {
    uint32_t length = snapshot_get_u32(reader);
    const void *view = snapshot_get_view(reader, length);
    if (!view || length >= capacity) {
        reader->error = -LINUX_EINVAL;
        if (capacity) out[0] = 0;
        return;
    }
    memcpy(out, view, length);
    out[length] = 0;
}

int snapshot_get_record(SnapshotReader *reader, SnapshotReader *record) {
    uint32_t size = snapshot_get_u32(reader);
    const void *view = snapshot_get_view(reader, size);
    *record = (SnapshotReader){.data = view, .size = view ? size : 0, .error = view ? 0 : -LINUX_EINVAL};
    return view ? 0 : -LINUX_EINVAL;
}

int snapshot_next(SnapshotReader *reader, uint32_t *type, uint32_t *flags, SnapshotReader *payload) {
    *type = snapshot_get_u32(reader);
    *flags = snapshot_get_u32(reader);
    uint64_t length = snapshot_get_u64(reader);
    const void *view = reader->error || length > reader->size - reader->position ? NULL
                                                                                 : snapshot_get_view(reader, (size_t)length);
    if (!view) return -LINUX_EINVAL;
    *payload = (SnapshotReader){.data = view, .size = (size_t)length};
    return *type != SNAPSHOT_END;
}

// ---- What both directions share ------------------------------------------------------------------

// A siginfo as signalfd's 128-byte record lays it out, field by field, little-endian.
static void put_siginfo(SnapshotWriter *out, const LinuxSignalfdSiginfo *info) {
    const uint32_t words[] = {info->ssi_signo, (uint32_t)info->ssi_errno, (uint32_t)info->ssi_code, info->ssi_pid,
                              info->ssi_uid, (uint32_t)info->ssi_fd, info->ssi_tid, info->ssi_band,
                              info->ssi_overrun, info->ssi_trapno, (uint32_t)info->ssi_status, (uint32_t)info->ssi_int};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) snapshot_put_u32(out, words[i]);
    snapshot_put_u64(out, info->ssi_ptr);
    snapshot_put_u64(out, info->ssi_utime);
    snapshot_put_u64(out, info->ssi_stime);
    snapshot_put_u64(out, info->ssi_addr);
    snapshot_put_u16(out, info->ssi_addr_lsb);
    snapshot_put_u16(out, 0);
    snapshot_put_u32(out, (uint32_t)info->ssi_syscall);
    snapshot_put_u64(out, info->ssi_call_addr);
    snapshot_put_u32(out, info->ssi_arch);
    snapshot_put_u8(out, info->child_event);
    static const unsigned char pad[27];
    snapshot_put_bytes(out, pad, sizeof(pad));
}

static void get_siginfo(SnapshotReader *in, LinuxSignalfdSiginfo *info) {
    *info = (LinuxSignalfdSiginfo){0};
    info->ssi_signo = snapshot_get_u32(in);
    info->ssi_errno = (int32_t)snapshot_get_u32(in);
    info->ssi_code = (int32_t)snapshot_get_u32(in);
    info->ssi_pid = snapshot_get_u32(in);
    info->ssi_uid = snapshot_get_u32(in);
    info->ssi_fd = (int32_t)snapshot_get_u32(in);
    info->ssi_tid = snapshot_get_u32(in);
    info->ssi_band = snapshot_get_u32(in);
    info->ssi_overrun = snapshot_get_u32(in);
    info->ssi_trapno = snapshot_get_u32(in);
    info->ssi_status = (int32_t)snapshot_get_u32(in);
    info->ssi_int = (int32_t)snapshot_get_u32(in);
    info->ssi_ptr = snapshot_get_u64(in);
    info->ssi_utime = snapshot_get_u64(in);
    info->ssi_stime = snapshot_get_u64(in);
    info->ssi_addr = snapshot_get_u64(in);
    info->ssi_addr_lsb = snapshot_get_u16(in);
    (void)snapshot_get_u16(in);
    info->ssi_syscall = (int32_t)snapshot_get_u32(in);
    info->ssi_call_addr = snapshot_get_u64(in);
    info->ssi_arch = snapshot_get_u32(in);
    info->child_event = snapshot_get_u8(in) == 1;
    (void)snapshot_get_view(in, 27);
}

static void put_signal_entry(void *context, uint64_t order, const LinuxSignalfdSiginfo *info) {
    SnapshotWriter *out = context;
    snapshot_put_u64(out, order);
    put_siginfo(out, info);
}

static void count_signal_entry(void *context, uint64_t order, const LinuxSignalfdSiginfo *info) {
    (void)order, (void)info;
    ++*(uint32_t *)context;
}

// A queue of pending signals: u32 count, then each with its order and siginfo.
static void put_signal_queue(SnapshotWriter *out, const KernelSignalQueue *queue) {
    uint32_t count = 0;
    kernel_signal_queue_each(queue, count_signal_entry, &count);
    snapshot_put_u32(out, count);
    kernel_signal_queue_each(queue, put_signal_entry, out);
}

static uint32_t read_le32(const unsigned char *p);
static uint64_t read_le64(const unsigned char *p);

typedef struct {
    uint64_t order;
    LinuxSignalfdSiginfo info;
} PendingSignal;

static int by_order(const void *left, const void *right) {
    const PendingSignal *a = left, *b = right;
    return a->order < b->order ? -1 : a->order > b->order;
}

// Posts the queue's signals again, the oldest first, so that each number keeps its order.
static int get_signal_queue(SnapshotReader *in, KernelSignalQueue *queue) {
    uint32_t count = snapshot_get_u32(in);
    if (in->error || count > 64 + KERNEL_SIGNAL_QUEUE_EXTRA) return -LINUX_EINVAL;
    PendingSignal entries[64 + KERNEL_SIGNAL_QUEUE_EXTRA];
    for (uint32_t i = 0; i < count; ++i) {
        entries[i].order = snapshot_get_u64(in);
        get_siginfo(in, &entries[i].info);
    }
    if (in->error) return in->error;
    qsort(entries, count, sizeof(entries[0]), by_order);
    kernel_signal_queue_clear(queue);
    for (uint32_t i = 0; i < count; ++i) {
        if (entries[i].info.ssi_signo < 1 || entries[i].info.ssi_signo > 64) return -LINUX_EINVAL;
        kernel_signal_queue_post(queue, &entries[i].info);
    }
    return 0;
}

// The CPU model: since HEADER's version 1 its feature words are counted, so that a build with more
// of them reads an older model (the words it lacks are zero: no such feature); version 0 had the
// six words of abi/cpu_model.h then. Version 2 adds the vendor after the words; an older model's is
// Intel's, whose results every engine gave a guest before (abi/cpu_model.h, GuestCpuVendor).
// Version 3 adds the signature (CPUID leaf 1's EAX) after the vendor; an older model has none, and
// its guest is shown the host's.
enum { HEADER_V0_CPU_WORDS = 6 };
_Static_assert((int)GUEST_CPU_WORDS >= (int)HEADER_V0_CPU_WORDS, "a model holds at least the words version 0 recorded");

static void put_cpu(SnapshotWriter *out, const GuestCpuModel *cpu) {
    snapshot_put_u32(out, cpu->format);
    snapshot_put_u16(out, cpu->machine);
    snapshot_put_u16(out, cpu->baseline);
    snapshot_put_u32(out, GUEST_CPU_WORDS);
    for (int i = 0; i < GUEST_CPU_WORDS; ++i) snapshot_put_u64(out, cpu->words[i]);
    snapshot_put_u32(out, cpu->vendor);
    snapshot_put_u32(out, cpu->signature);
}

// 0, or -LINUX_ENOTSUP for a model with features in words this build does not have.
static int get_cpu(SnapshotReader *in, uint32_t version, GuestCpuModel *cpu) {
    *cpu = (GuestCpuModel){.format = snapshot_get_u32(in)};
    cpu->machine = snapshot_get_u16(in);
    cpu->baseline = snapshot_get_u16(in);
    uint32_t words = version >= 1 ? snapshot_get_u32(in) : HEADER_V0_CPU_WORDS;
    int unknown = 0;
    for (uint32_t i = 0; i < words && !in->error; ++i) {
        uint64_t word = snapshot_get_u64(in);
        if (i < GUEST_CPU_WORDS) cpu->words[i] = word;
        else unknown |= word != 0;
    }
    if (version >= 2) {
        cpu->vendor = snapshot_get_u32(in);
        unknown |= cpu->vendor > GUEST_CPU_VENDOR_AMD;
    }
    if (version >= 3) cpu->signature = snapshot_get_u32(in);
    return unknown ? -LINUX_ENOTSUP : 0;
}

// ---- A closed socket -------------------------------------------------------------------------------
//
// What a socket is after a restore: connections do not survive one, so the descriptor stays (the
// guest's numbering does not change under it) and everything it does fails as on a connection the
// peer reset. Polls report it ready with an error, so that a guest waiting on it finds out.

typedef struct {
    unsigned open_flags;
} ClosedSocket;

static int64_t closed_transfer(void *obj, void *buf, size_t len, unsigned flags) {
    (void)obj, (void)buf, (void)len, (void)flags;
    return -LINUX_ECONNRESET;
}

static int64_t closed_write(void *obj, const void *buf, size_t len, unsigned flags) {
    (void)obj, (void)buf, (void)len, (void)flags;
    return -LINUX_ECONNRESET;
}

static uint32_t closed_poll(void *obj) {
    (void)obj;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
}

static int closed_sendto(void *obj, const void *buf, size_t len, uint32_t flags, const void *addr, uint32_t addrlen) {
    (void)obj, (void)buf, (void)len, (void)flags, (void)addr, (void)addrlen;
    return -LINUX_ECONNRESET;
}

static int64_t closed_recvfrom(void *obj, void *buf, size_t len, uint32_t flags, void *addr, uint32_t *addrlen) {
    (void)obj, (void)buf, (void)len, (void)flags, (void)addr, (void)addrlen;
    return -LINUX_ECONNRESET;
}

static int closed_not_connected(void *obj, const void *addr, uint32_t addrlen) {
    (void)obj, (void)addr, (void)addrlen;
    return -LINUX_ECONNRESET;
}

static int closed_getsockname(void *obj, void *addr, uint32_t *addrlen) {
    (void)obj, (void)addr, (void)addrlen;
    return -LINUX_ECONNRESET;
}

static int closed_shutdown(void *obj, int how) {
    (void)obj, (void)how;
    return -LINUX_ENOTCONN;
}

static int closed_stat(void *obj, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = (uint64_t)(uintptr_t)obj;
    out->mode = STAT_SOCKET | 0777;
    out->nlink = 1;
    out->blksize = 4096;
    return 0;
}

static int closed_get_flags(void *obj) { return (int)((ClosedSocket *)obj)->open_flags; }

static int closed_set_flags(void *obj, unsigned open_flags) {
    ClosedSocket *socket = obj;
    socket->open_flags = (socket->open_flags & KOPEN_ACCMODE) | (open_flags & ~(unsigned)KOPEN_ACCMODE);
    return 0;
}

static int closed_describe(void *obj, char *out, size_t cap) { return kernel_file_inode_name(closed_stat, obj, out, cap); }

static int closed_snapshot(void *obj, SnapshotWriter *out) {
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_CLOSED);
    snapshot_put_u32(out, ((ClosedSocket *)obj)->open_flags);
    return 0;
}

static void closed_close(void *obj) { free(obj); }

static const KernelFileOps closed_socket_ops = {
    .scope = KSCOPE_DESCRIPTION,
    .snapshot = closed_snapshot,
    .read = closed_transfer,
    .write = closed_write,
    .poll_mask = closed_poll,
    .sendto = closed_sendto,
    .recvfrom = closed_recvfrom,
    .connect = closed_not_connected,
    .bind = closed_not_connected,
    .getsockname = closed_getsockname,
    .shutdown = closed_shutdown,
    .stat = closed_stat,
    .get_flags = closed_get_flags,
    .set_flags = closed_set_flags,
    .describe = closed_describe,
    .close = closed_close,
};

static int closed_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)restore, (void)version;
    ClosedSocket *socket = malloc(sizeof(*socket));
    if (!socket) return -LINUX_ENOMEM;
    socket->open_flags = snapshot_get_u32(in);
    *out = (GuestFdResource){.metadata = socket, .kind = GUEST_FILE_KERNEL, .ops = &closed_socket_ops};
    return in->error;
}

static const KernelSnapshotFileKind closed_kind = {KERNEL_SNAPSHOT_FILE_CLOSED, 0, closed_restore, NULL};

// ---- The host kinds ------------------------------------------------------------------------------

void kernel_snapshot_put_host_stream(SnapshotWriter *out, const KernelSnapshotHostStream *stream) {
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_HOST_STREAM);
    snapshot_put_u32(out, stream->stream);
    snapshot_put_u32(out, stream->flags);
}

int kernel_snapshot_get_host_stream(SnapshotReader *in, uint32_t version, KernelSnapshotHostStream *stream) {
    (void)version; // only version 0 so far
    stream->stream = snapshot_get_u32(in);
    stream->flags = snapshot_get_u32(in);
    return in->error || stream->stream > 2 ? -LINUX_EINVAL : 0;
}

enum { PIPE_END_READ = 0, PIPE_END_WRITE = 1 };

void kernel_snapshot_put_host_pipe(SnapshotWriter *out, const KernelSnapshotHostPipe *pipe) {
    // The oldest version that holds what the end has, so that an end read from any version is
    // written back as valid (a version 0 end has no capacity, which version 1 requires).
    unsigned version = pipe->has_owner ? KERNEL_SNAPSHOT_HOST_PIPE_VERSION
                       : pipe->capacity ? KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY : 0;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_HOST_PIPE, version));
    snapshot_put_u64(out, pipe->pipe);
    snapshot_put_u8(out, pipe->write_end ? PIPE_END_WRITE : PIPE_END_READ);
    snapshot_put_u32(out, pipe->flags);
    snapshot_put_u32(out, pipe->size);
    snapshot_put_bytes(out, pipe->held, pipe->size);
    if (version >= KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY) snapshot_put_u32(out, pipe->capacity);
    if (pipe->has_owner) {
        snapshot_put_u32(out, pipe->uid);
        snapshot_put_u32(out, pipe->gid);
    }
}

int kernel_snapshot_get_host_pipe(SnapshotReader *in, uint32_t version, KernelSnapshotHostPipe *pipe) {
    pipe->pipe = snapshot_get_u64(in) | UINT64_C(1) << 63;
    unsigned end = snapshot_get_u8(in);
    pipe->write_end = end == PIPE_END_WRITE;
    pipe->flags = snapshot_get_u32(in);
    pipe->size = snapshot_get_u32(in);
    pipe->held = snapshot_get_view(in, pipe->size);
    pipe->capacity = version >= KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY ? snapshot_get_u32(in) : 0;
    pipe->has_owner = version >= KERNEL_SNAPSHOT_HOST_PIPE_VERSION;
    pipe->uid = pipe->has_owner ? snapshot_get_u32(in) : 0;
    pipe->gid = pipe->has_owner ? snapshot_get_u32(in) : 0;
    unsigned access = pipe->flags & KOPEN_ACCMODE;
    if (end > PIPE_END_WRITE || (pipe->write_end && pipe->size) || access == KOPEN_ACCMODE ||
        pipe->write_end != (access == KOPEN_WRONLY))
        return -LINUX_EINVAL;
    if (version >= KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY &&
        (!pipe->capacity || pipe->capacity > INT32_MAX || pipe->size > pipe->capacity))
        return -LINUX_EINVAL;
    return in->error ? -LINUX_EINVAL : 0;
}

// ---- Taking a snapshot ---------------------------------------------------------------------------

static uint32_t section_version(uint32_t type);


static uint64_t snapshot_identity_sign(uint64_t target, uint64_t modifier, int data_key) {
    (void)modifier;
    (void)data_key;
    return target;
}

// Steps through [cur, region.start + region.size) splitting at DarwinCacheBacking boundaries so
// coalesced dyld_shared_cache regions (read-only OR writable __DATA) emit zero-copy
// REGION_RO_FILE / REGION_RO_FILE_REBASED / REGION_RW_FILE_REBASED records.
static const DarwinCacheBacking *find_darwin_cache_piece(const KernelProcess *process, GuestRegion region,
                                                         uint64_t cur, uint64_t *piece_end,
                                                         uint64_t *out_offset) {
    uint64_t reg_end = region.start.value + region.size;
    if (!process || cur >= reg_end) {
        *piece_end = reg_end;
        return NULL;
    }
    int want_writable = (region.permissions & GUEST_WRITE) ? 1 : 0;
    uint64_t next_start = reg_end;
    uint32_t count;
    const DarwinCacheBacking *b = kernel_darwin_cache_backings(process, &count);
    for (const DarwinCacheBacking *end = b + count; b < end; ++b) {
        if (b->path[0] != '/' || !b->size || (int)b->writable != want_writable) continue;
        uint64_t b_end = b->guest_start + b->size;
        if (cur >= b->guest_start && cur < b_end) {
            // Rebased segments must match full segment bounds so v5 slide_info applies cleanly.
            if (!b->slide_info_size || (cur == b->guest_start && b_end <= reg_end)) {
                *piece_end = b_end < reg_end ? b_end : reg_end;
                if (out_offset) *out_offset = b->file_offset + (cur - b->guest_start);
                return b;
            }
        }
        if (b->guest_start > cur && b->guest_start < next_start) next_start = b->guest_start;
    }
    *piece_end = next_start;
    return NULL;
}

static int darwin_region_overlaps_cache(const KernelProcess *process, GuestRegion region) {
    uint32_t count = 0;
    const DarwinCacheBacking *b = process ? kernel_darwin_cache_backings(process, &count) : NULL;
    if (!count) return 0;
    int want_writable = (region.permissions & GUEST_WRITE) ? 1 : 0;
    uint64_t reg_start = region.start.value, reg_end = reg_start + region.size;
    for (const DarwinCacheBacking *end = b + count; b < end; ++b) {
        if (b->path[0] == '/' && b->size && (int)b->writable == want_writable &&
            b->guest_start < reg_end && b->guest_start + b->size > reg_start)
            return 1;
    }
    return 0;
}

// Every section this build writes is required, and of the version it reads (sections[]).
static void begin_section(SnapshotWriter *out, uint32_t type) {
    snapshot_begin(out, type, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(section_version(type)));
}

static void put_header(KernelSnapshotSave *save, SnapshotWriter *out) {
    assert(save->memory && save->memory->memory); // a process to save has its memory
    begin_section(out, SNAPSHOT_HEADER);
    snapshot_put_u16(out, (uint16_t)save->process->machine);
    snapshot_put_u32(out, (uint32_t)save->memory->memory->page_size);
    put_cpu(out, save->cpu);
    snapshot_put_u8(out, (uint8_t)(save->isa && save->isa->enforced));
    snapshot_end(out);

    begin_section(out, SNAPSHOT_CLOCK);
    snapshot_put_u64(out, (uint64_t)kernel_clock_monotonic_ns());
    snapshot_put_u64(out, (uint64_t)kernel_clock_realtime_ns());
    // The instance's wall clock as its guests set it (core/task/clock.h, KernelClockWall), grown
    // at the record's end: an older reader stops before it.
    KernelClockWall *wall = kernel_clock_wall();
    snapshot_put_u64(out, (uint64_t)atomic_load(&wall->realtime_offset));
    snapshot_put_u64(out, (uint64_t)atomic_load(&wall->rtc_offset));
    snapshot_put_u32(out, (uint32_t)atomic_load(&wall->tz_minuteswest));
    snapshot_put_u32(out, (uint32_t)atomic_load(&wall->tz_dsttime));
    snapshot_put_u8(out, (uint8_t)atomic_load(&wall->tz_set));
    snapshot_end(out);
}

// ---- tmpfs ----------------------------------------------------------------------------------------
//
// A tmpfs's files are part of the snapshot: one SNAPSHOT_TMPFS section per tmpfs the process has
// mounted (by itself, or as an overlay's upper layer), by the name it was attached by
// (kernel_tmpfs_attach), which a restore fills the restoring process's tmpfs of that name with
// (core/fs/tmpfs.h). Its open files and its shared mappings are recorded by the inode they are of.

// The tmpfs mount `index` of `files` is, itself or as its overlay's upper layer; NULL for another.
static KernelTmpFs *tmpfs_of(const KernelFiles *files, unsigned index) {
    const KernelMount *mount = &files->fs->mounts[index];
    if (mount->ops == &kernel_tmpfs_ops) return mount->fs;
    if (mount->ops == &kernel_devfs_ops) return ((KernelDevFs *)mount->fs)->storage;
    if (mount->ops == &kernel_overlayfs_ops) {
        const KernelOverlayFs *overlay = mount->fs;
        if (overlay->count && overlay->layers[0].ops == &kernel_tmpfs_ops) return overlay->layers[0].fs;
    }
    return NULL;
}

// The mount of the tmpfs called `name`, or NULL.
static const KernelMount *tmpfs_mount_named(const KernelFiles *files, const char *name) {
    for (unsigned index = 0; index < files->fs->mount_count; ++index) {
        KernelTmpFs *fs = tmpfs_of(files, index);
        if (fs && !strcmp(kernel_tmpfs_name(fs), name)) return &files->fs->mounts[index];
    }
    return NULL;
}

// (core/snapshot/snapshot.h)
struct KernelTmpFs *kernel_snapshot_tmpfs_named(const KernelFiles *files, const char *name) {
    const KernelMount *mount = tmpfs_mount_named(files, name);
    return mount ? tmpfs_of(files, (unsigned)(mount - files->fs->mounts)) : NULL;
}

void kernel_snapshot_finish_session_tmpfs(const KernelFiles *files) {
    for (unsigned index = 0; index < files->fs->mount_count; ++index) {
        KernelTmpFs *fs = tmpfs_of(files, index);
        if (fs && fs->restored_count) kernel_tmpfs_snapshot_finish(fs);
    }
}

void kernel_snapshot_finish_darwin_backings(Instance *inst, GuestMemory *memory) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !memory || !coord->darwin_backing_count) return;
    uint32_t count = coord->darwin_backing_count;
    if (count > SNAPSHOT_DARWIN_BACKINGS_MAX) count = SNAPSHOT_DARWIN_BACKINGS_MAX;
    for (uint32_t i = 0; i < count; ++i)
        kernel_objects_unlisted(memory, coord->darwin_backings[i].new_id);
    coord->darwin_backing_count = 0;
    kernel_instance_reap_darwin_backings(inst);
}

// The tmpfs a shared mapping's object (GuestRegion.object, core/instance/object.h) is a file of, with its
// inode; NULL for an object of another kind.
static KernelTmpFs *tmpfs_of_object(const KernelFiles *files, const GuestMemory *memory, KernelObjectId object,
                                    uint64_t *ino) {
    KernelObjectKey key;
    if (!kernel_object_valid(object) || !memory->objects || kernel_object_key(memory->objects, object, &key) ||
        key.kind != KERNEL_OBJECT_TMPFS_NODE)
        return NULL;
    for (unsigned index = 0; index < files->fs->mount_count; ++index) {
        KernelTmpFs *fs = tmpfs_of(files, index);
        if (fs && !kernel_tmpfs_identity_ino(fs, key.key[0], ino)) return fs;
    }
    return NULL;
}

static int put_tmpfs(KernelSnapshotSave *save, SnapshotWriter *out) {
    const KernelFiles *files = save->files;
    for (unsigned index = 0; index < files->fs->mount_count; ++index) {
        KernelTmpFs *fs = tmpfs_of(files, index);
        int seen = 0; // one tmpfs mounted twice is saved once
        for (unsigned before = 0; fs && before < index; ++before) seen |= tmpfs_of(files, before) == fs;
        if (!fs || seen || kernel_tmpfs_supplied(fs)) continue; // the runtime's files are not saved
        begin_section(out, SNAPSHOT_TMPFS);
        int error = kernel_tmpfs_snapshot_save(fs, out);
        if (error) {
            snapshot_cancel(out);
            return FAIL(save, error, "cannot save the tmpfs %s", kernel_tmpfs_name(fs));
        }
        snapshot_end(out);
    }
    return out->error;
}

static int all_zero(const unsigned char *page, size_t size) {
    for (size_t i = 0; i < size; i += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, page + i, sizeof(word));
        if (word) return 0;
    }
    return 1;
}

void snapshot_heat_static_add(SnapshotStaticHeat *h, uint64_t addr, uint64_t radius) {
    if (!h || !addr || h->hot_count >= sizeof(h->hot_ranges) / sizeof(h->hot_ranges[0])) return;
    uint64_t lo = addr > radius ? addr - radius : 0;
    uint64_t hi = UINT64_MAX - addr > radius ? addr + radius : UINT64_MAX;
    h->hot_ranges[h->hot_count][0] = lo;
    h->hot_ranges[h->hot_count][1] = hi;
    h->hot_count++;
}

static uint32_t static_heat_tier(void *context, uint64_t address, const GuestRegion *region) {
    const SnapshotStaticHeat *h = context;
    for (size_t i = 0; i < h->hot_count; ++i) {
        if (address >= h->hot_ranges[i][0] && address < h->hot_ranges[i][1]) return 0;
    }
    return (region && (region->permissions & GUEST_WRITE)) ? 1 : 2;
}

void snapshot_heat_static_init(SnapshotStaticHeat *heat, const KernelSnapshotSave *save,
                               SnapshotHeatPolicy *policy) {
    memset(heat, 0, sizeof(*heat));
    if (save) {
        if (save->memory && save->memory->memory && save->memory->memory->stack.size) {
            uint64_t stack_top = save->memory->memory->stack.start.value + save->memory->memory->stack.size;
            snapshot_heat_static_add(heat, stack_top, UINT64_C(64) << 10);
        }
        if (save->brk) snapshot_heat_static_add(heat, save->brk, UINT64_C(32) << 10);
        const GuestAbi *abi = save->process ? save->process->abi : NULL;
        for (size_t i = 0; i < save->thread_count; ++i) {
            snapshot_heat_static_add(heat, save->threads[i].tls, UINT64_C(8) << 10);
            if (abi && save->threads[i].regs) {
                if (abi->program_counter)
                    snapshot_heat_static_add(heat, abi->program_counter(save->threads[i].regs), UINT64_C(64) << 10);
                if (abi->stack_pointer)
                    snapshot_heat_static_add(heat, abi->stack_pointer(save->threads[i].regs), UINT64_C(64) << 10);
            }
        }
        if (save->process && save->process->vdso_sigreturn)
            snapshot_heat_static_add(heat, save->process->vdso_sigreturn, UINT64_C(8) << 10);
    }
    policy->tier = static_heat_tier;
    policy->context = heat;
}

typedef struct {
    const char *urls[SNAPSHOT_LAZY_MAX_BASES];
    const char *etags[SNAPSHOT_LAZY_MAX_BASES];
    unsigned count;
} SaveBaseRefTable;

static int save_base_ref_intern(SaveBaseRefTable *table, SnapshotWriter *out,
                                const char *url, const char *etag, uint32_t *out_id) {
    for (unsigned i = 0; i < table->count; ++i) {
        if (!strcmp(table->urls[i], url) && !strcmp(table->etags[i], etag)) {
            *out_id = i;
            return 0;
        }
    }
    if (table->count >= SNAPSHOT_LAZY_MAX_BASES) return -LINUX_ENOSPC;
    uint32_t id = table->count++;
    table->urls[id] = url;
    table->etags[id] = etag;
    begin_section(out, SNAPSHOT_BASE_REF);
    snapshot_put_u32(out, id);
    snapshot_put_string(out, url);
    snapshot_put_string(out, etag);
    snapshot_end(out);
    *out_id = id;
    return out->error;
}

// A mapping that allows nothing: PROT_NONE.
static int inaccessible(GuestRegion region) { return !(region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)); }

// A section of a mapping's bytes (PAGES, PAGES_COMPRESSED, PACK_PAGES): of version PAGES_HIDDEN where
// the mapping allows no access (put_pages_tier_delta), else 0. A reader of version 0 finds no bytes
// in such a mapping and would write them there as into any (guest_memory_write, a fault on the
// worker's own access), so a snapshot that has them is one it must refuse; every other snapshot it
// still reads (sections[]).
enum { PAGES_HIDDEN = 1 };
static void begin_pages(SnapshotWriter *out, uint32_t type, GuestRegion region) {
    snapshot_begin(out, type, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(inaccessible(region) ? PAGES_HIDDEN : 0));
}

static void put_pack_run(SnapshotWriter *out, GuestRegion region, uint64_t start, uint64_t offset, uint64_t length) {
    begin_pages(out, SNAPSHOT_PACK_PAGES, region);
    snapshot_put_u64(out, start);
    snapshot_put_u64(out, offset);
    snapshot_put_u64(out, length);
    snapshot_end(out);
}

// The contents of one mapping, or of a run of its pages, as runs of pages that are not zero. Pages
// the host says were never touched are not read at all; an unreadable mapping (the run) is made
// readable meanwhile. When `filter_tier` >= 0 and `save->heat` is set, only pages whose heat tier
// equals `filter_tier` are emitted.
static int put_pages_range(KernelSnapshotSave *save, SnapshotWriter *out, SnapshotWriter *main_stream,
                           GuestRegion region, int filter_tier,
                           uint64_t *emitted_pages, SaveBaseRefTable *base_refs,
                           const DarwinCacheBacking *rw_cache) {
    unsigned access = region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
    const MmSpace *space = save->memory;
    const GuestMemory *memory = space->memory;
    size_t page = memory->page_size;
    uint64_t pages = region.size / page;
    unsigned char *untouched = NULL;
    unsigned char *staging = save->read_file_page && !(region.permissions & GUEST_ANONYMOUS) ? malloc(page) : NULL;
    if (save->read_file_page && !(region.permissions & GUEST_ANONYMOUS) && !staging) return -LINUX_ENOMEM;
    int has_untouched = (save->untouched != NULL) || (space->host && space->host->untouched != NULL);
    if (has_untouched && (region.permissions & GUEST_ANONYMOUS) && !(region.permissions & GUEST_SHARED)) {
        untouched = malloc(UNTOUCHED_CHUNK);
        if (!untouched) { free(staging); return -LINUX_ENOMEM; }
    }
    GuestFileDescription *rw_desc = NULL;
    const GuestFdResource *rw_file = NULL;
    unsigned char *clean_buf = NULL, *slide_buf = NULL;
    int rw_init_done = 0;
    int unreadable = !(access & GUEST_READ) && !memory->paged, opened = 0, error = 0;
    unsigned char *run_buf = NULL, *comp_buf = NULL;
    size_t run_cap_pages = save->compress_blocks ? (65536u / page) : 0;
    if (run_cap_pages) {
        if (run_cap_pages > PAGES_PER_SECTION) run_cap_pages = PAGES_PER_SECTION;
        run_buf = malloc(run_cap_pages * page);
        comp_buf = malloc(run_cap_pages * page);
        if (!run_buf || !comp_buf) {
            free(run_buf);
            free(comp_buf);
            run_buf = comp_buf = NULL;
            run_cap_pages = 0;
        }
    }
    const KernelImageFs *image = save->process->instance ? save->process->instance->root_image : NULL;
    uint64_t *origins = NULL;
    if (run_cap_pages && image && image->pinned && image->source.bytes && space->host && space->host->clean_pack &&
        !rw_cache && !staging && !memory->swap && !base_refs && !(region.permissions & (GUEST_WRITE | GUEST_SHARED)))
        origins = malloc((pages < UNTOUCHED_CHUNK ? pages : UNTOUCHED_CHUNK) * sizeof(*origins));
    uint64_t pack_start = 0, pack_offset = 0, pack_length = 0;
    uint64_t run_start = 0;
    uint64_t run_pages = 0;
    for (uint64_t chunk = 0; chunk < pages && !error; chunk += UNTOUCHED_CHUNK) {
        uint64_t count = pages - chunk < UNTOUCHED_CHUNK ? pages - chunk : UNTOUCHED_CHUNK;
        uint64_t chunk_start = region.start.value + chunk * page;
        if (origins) {
            memset(origins, 0, count * sizeof(*origins));
            space->host->clean_pack(space, image->source.bytes, chunk_start, count * page, origins);
        }
        int known = untouched &&
                    !(save->untouched ? save->untouched(save->host, chunk_start, count * page, untouched)
                                      : space->host->untouched(space, chunk_start, count * page, untouched));
        for (uint64_t i = 0; i < count && !error; ++i) {
            uint64_t address = chunk_start + i * page;
            // Zero-drain incremental snapshot: if this page belongs to an untouched MISSING chunk
            // backed by a remote base snapshot URL, never touch/fault it; emit SNAPSHOT_PAGE_REF once.
            SnapshotLazyChunk ref_chunk;
            const char *ref_url = NULL, *ref_etag = NULL;
            int is_remote_missing = base_refs && memory->lazy &&
                                    snapshot_lazy_find_missing_ref(memory->lazy, address, &ref_chunk,
                                                                   &ref_url, &ref_etag);
            if (is_remote_missing && address == ref_chunk.start && (filter_tier < 0 || filter_tier == 2)) {
                if (!run_cap_pages && run_pages) {
                    snapshot_end(out);
                    run_pages = 0;
                }
                uint32_t base_id = 0;
                error = save_base_ref_intern(base_refs, out, ref_url, ref_etag ? ref_etag : "", &base_id);
                if (!error) {
                    begin_section(out, SNAPSHOT_PAGE_REF);
                    snapshot_put_u32(out, base_id);
                    snapshot_put_u64(out, ref_chunk.start);
                    snapshot_put_u64(out, ref_chunk.length);
                    snapshot_put_u64(out, ref_chunk.source_offset);
                    snapshot_put_u64(out, ref_chunk.stored_length);
                    snapshot_put_u8(out, ref_chunk.codec);
                    snapshot_put_u8(out, ref_chunk.shared);
                    snapshot_put_u8(out, ref_chunk.has_sha256);
                    if (ref_chunk.has_sha256) snapshot_put_bytes(out, ref_chunk.sha256, 32);
                    snapshot_end(out);
                    if (out->error) error = out->error;
                }
            }
            int skip_tier = is_remote_missing;
            if (!skip_tier && filter_tier >= 0 && save->heat && save->heat->tier) {
                uint32_t t = save->heat->tier(save->heat->context, address, &region);
                if (t > 2) t = 2; // clamp custom policy tiers to [0, 2] so pages are never silently dropped
                skip_tier = (int)t != filter_tier;
            }
            int zero = skip_tier || (known && untouched[i]);
            if (!zero && memory->swap && memory->swap->ready) {
                error = memory->swap->ready(memory->swap_context, address, page);
                if (error) break;
            }
            uint64_t offset = !zero && origins ? origins[i] : 0;
            if (offset && (offset > image->size || page > image->size - offset)) offset = 0;
            const void *contents = NULL;
            if (!zero && !offset) {
                if (unreadable && !opened) {
                    if ((error = space->host->protect(space, region.start.value, region.size, GUEST_READ))) break;
                    opened = 1;
                }
                contents = guest_memory_data(memory, address);
                if (!contents) {
                    zero = 1;
                } else {
                    if (staging) {
                        error = save->read_file_page(save->host, contents, staging, page);
                        if (error) break;
                        contents = staging;
                    }
                    if (rw_cache && !rw_init_done) {
                        rw_init_done = 1;
                        clean_buf = malloc(page);
                        if (clean_buf && save->files &&
                            !kernel_files_open(save->files, rw_cache->path, KOPEN_RDONLY | KOPEN_NONBLOCK, &rw_desc)) {
                            rw_file = guest_file_resource(rw_desc);
                            if (rw_cache->slide_info_size && rw_cache->slide_info_size <= (64u << 20)) {
                                GuestFileDescription *sdesc = NULL;
                                if (!kernel_files_open(save->files, rw_cache->slide_info_path,
                                                       KOPEN_RDONLY | KOPEN_NONBLOCK, &sdesc)) {
                                    const GuestFdResource *sf = guest_file_resource(sdesc);
                                    slide_buf = malloc((size_t)rw_cache->slide_info_size);
                                    size_t sdone = 0;
                                    while (slide_buf && sdone < (size_t)rw_cache->slide_info_size) {
                                        int64_t g = sf->ops && sf->ops->pread
                                                        ? sf->ops->pread(sf->metadata, slide_buf + sdone,
                                                                         (size_t)rw_cache->slide_info_size - sdone,
                                                                         (int64_t)(rw_cache->slide_info_offset + sdone))
                                                        : -LINUX_EIO;
                                        if (g <= 0) { free(slide_buf); slide_buf = NULL; break; }
                                        sdone += (size_t)g;
                                    }
                                    guest_file_release(sdesc);
                                }
                            }
                        }
                    }
                    if (rw_cache && rw_file && clean_buf && (!rw_cache->slide_info_size || slide_buf)) {
                        uint64_t pidx = (address - rw_cache->guest_start) / page;
                        uint64_t foff = rw_cache->file_offset + pidx * page;
                        size_t gdone = 0;
                        while (gdone < page) {
                            int64_t g = rw_file->ops && rw_file->ops->pread
                                            ? rw_file->ops->pread(rw_file->metadata, clean_buf + gdone,
                                                                  page - gdone, (int64_t)(foff + gdone))
                                            : -LINUX_EIO;
                            if (g <= 0) break;
                            gdone += (size_t)g;
                        }
                        if (gdone == page &&
                            (!slide_buf ||
                             save->darwin->rebase_page(clean_buf, page, (uint32_t)pidx, slide_buf,
                                                         (size_t)rw_cache->slide_info_size, rw_cache->cache_first,
                                                         (uintptr_t)rw_cache->cache_guest_base, rw_cache->cache_span,
                                                         snapshot_identity_sign) == 0)) {
                            zero = (memcmp(contents, clean_buf, page) == 0);
                        } else {
                            zero = 0;
                        }
                    } else {
                        zero = all_zero(contents, page);
                    }
                }
            }
            // Keep pack runs outside the optional cold blob. Lazy readers skip that blob
            // using its TOC, but must install these local bytes before protecting memory.
#ifdef VMIA_HANDOFF_PROFILE
            if (offset) save->reused_bytes += page;
            long long matching = !zero && !offset && run_cap_pages ? host_clock_monotonic_ns() : 0;
#endif
            if (!zero && !offset && run_cap_pages) offset = kernel_imagefs_match_page(image, contents, page);
#ifdef VMIA_HANDOFF_PROFILE
            if (matching) save->match_ns += host_clock_monotonic_ns() - matching;
            if (offset) save->matched_bytes += page;
#endif
            if (pack_length && (!offset || offset != pack_offset + pack_length)) {
                put_pack_run(main_stream, region, pack_start, pack_offset, pack_length);
                pack_length = 0;
            }
            if (offset) {
                if (!pack_length) {
                    pack_start = address;
                    pack_offset = offset;
                }
                pack_length += page;
                zero = 1; // flush any preceding literal run
            }
            if (run_cap_pages) {
                if (!zero) {
                    if (!run_pages) run_start = address;
                    memcpy(run_buf + run_pages * page, contents, page);
                    ++run_pages;
                    if (emitted_pages) ++(*emitted_pages);
                }
                if (run_pages && (zero || run_pages == run_cap_pages || address + page == region.start.value + region.size)) {
                    size_t raw_len = (size_t)(run_pages * page);
                    size_t comp_len = 0;
#ifdef VMIA_HANDOFF_PROFILE
                    long long compressing = host_clock_monotonic_ns();
#endif
                    int encoded = snapshot_lz4_compress(run_buf, raw_len, comp_buf, raw_len, &comp_len);
#ifdef VMIA_HANDOFF_PROFILE
                    save->compress_ns += host_clock_monotonic_ns() - compressing;
                    save->compressed_input += raw_len;
#endif
                    if (encoded == 0 && comp_len + 16 < raw_len) {
                        begin_pages(out, SNAPSHOT_PAGES_COMPRESSED, region);
                        snapshot_put_u64(out, run_start);
                        snapshot_put_u32(out, (uint32_t)raw_len);
                        snapshot_put_u8(out, SNAPSHOT_LAZY_CODEC_LZ4);
                        snapshot_put_u8(out, 0);
                        snapshot_put_u8(out, 0);
                        snapshot_put_u8(out, 0);
                        snapshot_put_bytes(out, comp_buf, comp_len);
                        snapshot_end(out);
                    } else {
                        begin_pages(out, SNAPSHOT_PAGES, region);
                        snapshot_put_u64(out, run_start);
                        snapshot_put_bytes(out, run_buf, raw_len);
                        snapshot_end(out);
                    }
                    run_pages = 0;
                }
            } else {
                if (!zero) {
                    if (!run_pages) {
                        begin_pages(out, SNAPSHOT_PAGES, region);
                        snapshot_put_u64(out, address);
                    }
                    snapshot_put_bytes(out, contents, page);
                    ++run_pages;
                    if (emitted_pages) ++(*emitted_pages);
                }
                if (run_pages && (zero || run_pages == PAGES_PER_SECTION || address + page == region.start.value + region.size)) {
                    // u64 start, then the pages; their number is the payload's size.
                    snapshot_end(out);
                    run_pages = 0;
                }
            }
        }
    }
    if (!error && pack_length) put_pack_run(main_stream, region, pack_start, pack_offset, pack_length);
    if (!error) error = main_stream->error;
    if (opened) {
        int restored = space->host->protect(space, region.start.value, region.size, access);
        if (!error) error = restored;
    }
    free(origins);
    free(clean_buf);
    free(slide_buf);
    if (rw_desc) guest_file_release(rw_desc);
    free(run_buf);
    free(comp_buf);
    free(untouched);
    free(staging);
    return error ? error : out->error;
}


// The first run of pages of [start, start + size), part of a mapping that allows no access, that hold
// bytes: *length 0 where there is none, or where the host cannot say. From MmHost.held, else (or where
// it fails) from what `untouched` does not mark (`map` holds UNTOUCHED_CHUNK bytes). A host that can
// say neither saves nothing there, as before either was asked, rather than fail the snapshot: a
// Linux worker forked under Landlock may not open its own /proc/self/pagemap (sandbox.c allows the
// first process's; 90-known-defects.md), and its `untouched` fails the same way.
static int held_run(const KernelSnapshotSave *save, uint64_t start, uint64_t size, unsigned char *map,
                    uint64_t *first, uint64_t *length) {
    const MmSpace *space = save->memory;
    *first = start;
    *length = 0;
    if (space->host && space->host->held && !space->host->held(space, start, size, first, length)) return 0;
    *first = start;
    *length = 0;
    if (!save->untouched && !(space->host && space->host->untouched)) return 0;
    uint64_t page = space->memory->page_size, pages = size / page, begun = pages;
    for (uint64_t chunk = 0; chunk < pages; chunk += UNTOUCHED_CHUNK) {
        uint64_t count = pages - chunk < UNTOUCHED_CHUNK ? pages - chunk : UNTOUCHED_CHUNK, at = start + chunk * page;
        // A host that cannot say what was touched: as before there was a question, nothing.
        if (save->untouched ? save->untouched(save->host, at, count * page, map)
                            : space->host->untouched(space, at, count * page, map)) return 0;
        for (uint64_t i = 0; i < count; ++i) {
            if (!map[i] && begun == pages) begun = chunk + i;
            if (map[i] && begun != pages) {
                *first = start + begun * page;
                *length = (chunk + i - begun) * page;
                return 0;
            }
        }
    }
    if (begun != pages) *first = start + begun * page, *length = (pages - begun) * page;
    return 0;
}

// The contents of one mapping (put_pages_range). One that allows no access (a guard, a reservation:
// V8's terabyte, xzone_malloc's 24 GiB ranges, dyld_shared_cache's gaps) is not read page by page:
// only the runs of it that hold bytes (held_run) are, those that a reservation used and then made
// PROT_NONE again holds, which Linux keeps (and CRIU saves).
static int put_pages_tier_delta(KernelSnapshotSave *save, SnapshotWriter *out, SnapshotWriter *main_stream,
                                GuestRegion region, int filter_tier,
                                uint64_t *emitted_pages, SaveBaseRefTable *base_refs,
                                const DarwinCacheBacking *rw_cache) {
    if (!inaccessible(region))
        return put_pages_range(save, out, main_stream, region, filter_tier, emitted_pages, base_refs, rw_cache);
    unsigned char *map = malloc(UNTOUCHED_CHUNK);
    if (!map) return -LINUX_ENOMEM;
    int error = 0;
    for (uint64_t at = region.start.value, end = at + region.size; at < end && !error;) {
        uint64_t first, length;
        if ((error = held_run(save, at, end - at, map, &first, &length)) || !length) break;
        GuestRegion run = region;
        run.start.value = first;
        run.size = length;
        error = put_pages_range(save, out, main_stream, run, filter_tier, emitted_pages, base_refs, rw_cache);
        at = first + length;
    }
    free(map);
    return error;
}

static int mapped_file_digest(const GuestFdResource *file, uint64_t size, uint64_t offset, uint64_t length,
                              unsigned char digest[SHA256_DIGEST_BYTES]) {
    if (!file->ops->pread) return -LINUX_ENOTSUP;
    if (offset < size && length > size - offset) length = size - offset;
    if (offset >= size) length = 0;
    Sha256 hash;
    sha256_init(&hash);
    unsigned char buffer[16384];
    while (length) {
        size_t count = length < sizeof(buffer) ? (size_t)length : sizeof(buffer);
        int64_t received = file->ops->pread(file->metadata, buffer, count, (int64_t)offset);
        if (received < 0) return (int)received;
        if (!received) return -LINUX_EIO;
        sha256_update(&hash, buffer, (size_t)received);
        offset += (uint64_t)received;
        length -= (uint64_t)received;
    }
    sha256_final(&hash, digest);
    return 0;
}

typedef struct {
    uint64_t start;
    uint32_t raw_len;
    uint32_t comp_len;
    uint64_t rel_off;
    uint8_t codec;
    uint8_t shared;
} LazyTocEntry;

static int region_is_shared_for_addr(const GuestMemory *memory, uint64_t addr) {
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = *guest_region_at(memory, i);
        if (addr >= r.start.value && addr < r.start.value + r.size) return (r.permissions & GUEST_SHARED) != 0;
    }
    return 0;
}

static int emit_lazy_toc_and_cold(KernelSnapshotSave *save, SnapshotWriter *out, const SnapshotBuffer *cold) {
    if (cold->size <= 16) return 0;
    const GuestMemory *memory = save->memory->memory;
    size_t count = 0, cap = 64;
    LazyTocEntry *entries = malloc(cap * sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    size_t pos = 16;
    while (pos + 16 <= cold->size) {
        const unsigned char *hdr = cold->data + pos;
        uint32_t type = read_le32(hdr);
        uint64_t len = read_le64(hdr + 8);
        pos += 16;
        if (len > cold->size - pos) {
            free(entries);
            return -LINUX_EINVAL;
        }
        const unsigned char *body = cold->data + pos;
        if ((type == SNAPSHOT_PAGES_COMPRESSED && len >= 16) || (type == SNAPSHOT_PAGES && len >= 8)) {
            if (count == cap) {
                size_t ncap = cap * 2;
                LazyTocEntry *grown = realloc(entries, ncap * sizeof(*grown));
                if (!grown) {
                    free(entries);
                    return -LINUX_ENOMEM;
                }
                entries = grown;
                cap = ncap;
            }
            LazyTocEntry e = {0};
            e.start = read_le64(body);
            e.shared = (uint8_t)region_is_shared_for_addr(memory, e.start);
            if (type == SNAPSHOT_PAGES_COMPRESSED) {
                e.raw_len = read_le32(body + 8);
                e.codec = body[12];
                e.comp_len = (uint32_t)(len - 16);
                e.rel_off = (uint64_t)pos + 16;
            } else {
                e.raw_len = (uint32_t)(len - 8);
                e.comp_len = e.raw_len;
                e.codec = SNAPSHOT_LAZY_CODEC_RAW;
                e.rel_off = (uint64_t)pos + 8;
            }
            entries[count++] = e;
        }
        pos += (size_t)len;
    }
    if (count > 0) {
        snapshot_begin(out, SNAPSHOT_LAZY_TOC, 0);
        snapshot_put_u32(out, (uint32_t)count);
        for (size_t i = 0; i < count; ++i) {
            snapshot_put_u64(out, entries[i].start);
            snapshot_put_u32(out, entries[i].raw_len);
            snapshot_put_u32(out, entries[i].comp_len);
            snapshot_put_u64(out, entries[i].rel_off);
            snapshot_put_u8(out, entries[i].codec);
            snapshot_put_u8(out, entries[i].shared);
        }
        snapshot_end(out);
    }
    free(entries);
    // The TOC fixes the size and offsets. Emit the existing blob directly
    // instead of copying it through the writer's growable record buffer.
    snapshot_section(out, SNAPSHOT_COLD_BLOB, 0, cold->data, cold->size);
    return out->error;
}

// How the guest's pages are written: the save they are read through, with the heat policy that
// orders them into tiers, and that policy's state when the caller gave none. The regions are
// written before the other records and their pages after them, so the plan, and the policy it
// points to, belong to the caller and outlive both phases.
typedef struct {
    GuestRegion region;
    uint8_t kind;      // REGION_*
    uint8_t stack;
    uint8_t has_pages; // 1 iff page contents are emitted (REGION_MEMORY or REGION_RW_FILE_REBASED)
    const DarwinCacheBacking *ro_cache;
    uint64_t ro_cache_offset;
    KernelTmpFs *tmpfs;
    uint64_t ino;
    char *path; // owned copy for REGION_PATH_FILE only
    KernelStat file;
    unsigned char digest[SHA256_DIGEST_BYTES];
} PlannedRegion;

typedef struct {
    KernelSnapshotSave tier_save;
    SnapshotStaticHeat default_heat;
    SnapshotHeatPolicy default_policy;
    PlannedRegion *items;
    size_t item_count, item_capacity;
} MemoryPlan;

static int memory_plan_push(MemoryPlan *plan, const PlannedRegion *item) {
    if (plan->item_count == plan->item_capacity) {
        size_t next = plan->item_capacity ? plan->item_capacity * 2 : 64;
        PlannedRegion *grown = realloc(plan->items, next * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        plan->items = grown;
        plan->item_capacity = next;
    }
    plan->items[plan->item_count++] = *item;
    return 0;
}

static void memory_plan_destroy(MemoryPlan *plan) {
    for (size_t i = 0; i < plan->item_count; ++i) free(plan->items[i].path);
    free(plan->items);
    plan->items = NULL;
    plan->item_count = plan->item_capacity = 0;
}

// Classifies and splits all guest memory regions once so put_memory_regions() and
// put_memory_pages() operate on the exact same PlannedRegion list.
static int memory_plan_build(MemoryPlan *plan, KernelSnapshotSave *save) {
    memset(plan, 0, sizeof(*plan));
    plan->tier_save = *save;
    if (save->compress_blocks && !save->heat && !save->stream_direct) {
        snapshot_heat_static_init(&plan->default_heat, save, &plan->default_policy);
        plan->tier_save.heat = &plan->default_policy;
    }
    const GuestMemory *memory = save->memory->memory;
    bool darwin_proc = save->process && kernel_darwin_in_use(save->process);
    for (size_t i = 0; i <= memory->region_count; ++i) {
        int stack = i == memory->region_count;
        GuestRegion region = stack ? memory->stack : *guest_region_at(memory, i);
        if (!region.size) continue;
        uint64_t address = region.start.value;
        if ((address | region.size) % memory->page_size || address < save->memory->low ||
            address >= save->memory->high || region.size > save->memory->high - address)
            return FAIL(save, -LINUX_ENOTSUP, "a mapping at 0x%llx lies outside the checkpoint window",
                        (unsigned long long)address);
        uint64_t ino = 0;
        KernelTmpFs *tmpfs = tmpfs_of_object(save->files, memory, region.object, &ino);
        if (!stack && !tmpfs && darwin_region_overlaps_cache(save->process, region)) {
            uint64_t cur = region.start.value, reg_end = cur + region.size;
            while (cur < reg_end) {
                uint64_t piece_end = reg_end, ro_cache_offset = 0;
                const DarwinCacheBacking *ro_cache =
                    find_darwin_cache_piece(save->process, region, cur, &piece_end, &ro_cache_offset);
                PlannedRegion item = {0};
                item.region = region;
                item.region.start.value = cur;
                item.region.size = piece_end - cur;
                item.ro_cache = ro_cache;
                item.ro_cache_offset = ro_cache_offset;
                if (ro_cache && (ro_cache->writable || ro_cache->slide_info_size)) {
                    item.kind = ro_cache->writable ? REGION_RW_FILE_REBASED : REGION_RO_FILE_REBASED;
                    item.has_pages = ro_cache->writable ? 1 : 0;
                } else if (ro_cache) {
                    item.kind = REGION_RO_FILE;
                } else {
                    item.kind = REGION_MEMORY;
                    item.has_pages = 1;
                }
                int err = memory_plan_push(plan, &item);
                if (err) return FAIL(save, err, "out of memory planning snapshot regions");
                cur = piece_end;
            }
            continue;
        }
        KernelObjectKey obj_key = {0};
        if (!stack && !tmpfs && (region.permissions & GUEST_SHARED) &&
            kernel_object_valid(region.object) && memory->objects &&
            !kernel_object_key(memory->objects, region.object, &obj_key) &&
            (obj_key.kind == KERNEL_OBJECT_DARWIN_MEMORY || obj_key.kind == KERNEL_OBJECT_DARWIN_SURFACE) &&
            save->process && save->process->instance && save->process->instance->fetch_handle) {
            PlannedRegion item = {.region = region, .kind = REGION_DARWIN_BACKING};
            int err = memory_plan_push(plan, &item);
            if (err) return FAIL(save, err, "out of memory planning snapshot regions");
            continue;
        }
        if (!stack && !tmpfs && (region.permissions & GUEST_SHARED) &&
            kernel_object_valid(region.object) && memory->objects &&
            !kernel_object_key(memory->objects, region.object, &obj_key) &&
            obj_key.kind == KERNEL_OBJECT_TMPFS_NODE && (obj_key.key[0] >> 48) == 0xfffeU) {
            // Virtio-GPU GEM/dma-buf backing (core/gpu/virtgpu.c BACKING_IDENTITY):
            // preserve res_id + offset so restore can live-rebind it to the target GPU's resource
            // backing (or gracefully fall back to private memory on headless hosts).
            PlannedRegion item = {
                .region = region,
                .kind = REGION_GPU_BACKING,
                .stack = 0,
                .has_pages = 1,
                .ino = obj_key.key[0] & 0xffffffffULL,
            };
            int err = memory_plan_push(plan, &item);
            if (err) return FAIL(save, err, "out of memory planning snapshot regions");
            continue;
        }
        if (tmpfs && kernel_tmpfs_supplied(tmpfs)) {
            if (!(region.permissions & GUEST_SHARED)) {
                // Private mapping of a runtime-supplied library (e.g. /usr/lib/vmia/libGLESv2.so):
                // save its pages as private memory so GPU-accelerated processes can snapshot cleanly.
                region.permissions |= GUEST_ANONYMOUS;
                region.object = (KernelObjectId){0};
                PlannedRegion item = {.region = region, .kind = REGION_MEMORY, .stack = (uint8_t)stack,
                                      .has_pages = 1};
                int err = memory_plan_push(plan, &item);
                if (err) return FAIL(save, err, "out of memory planning snapshot regions");
                continue;
            }
            return FAIL(save, -LINUX_ENOTSUP,
                        "a mapping at 0x%llx is of a file of %s, which the runtime supplies with the GPU and a "
                        "snapshot does not hold",
                        (unsigned long long)region.start.value, kernel_tmpfs_name(tmpfs));
        }
        if (tmpfs) {
            PlannedRegion item = {.region = region, .kind = REGION_TMPFS_FILE, .stack = (uint8_t)stack,
                                  .tmpfs = tmpfs, .ino = ino};
            int err = memory_plan_push(plan, &item);
            if (err) return FAIL(save, err, "out of memory planning snapshot regions");
            continue;
        }
        bool image = (region.permissions & GUEST_IMAGE_COPY) && !region.object.generation &&
                     (region.permissions & (GUEST_WRITE | GUEST_SHARED_NO_WRITE)) == GUEST_SHARED_NO_WRITE;
        bool external = !image && (region.permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) == GUEST_SHARED &&
                        (save->mapped_file || (region.permissions & GUEST_WRITE) || region.object.generation);
        if ((region.permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) == (GUEST_SHARED | GUEST_ANONYMOUS) &&
            !external && !darwin_proc && save->session_member != SNAPSHOT_STANDALONE)
            return FAIL(save, -LINUX_ENOTSUP, "a shared anonymous mapping at 0x%llx has no snapshot backing",
                        (unsigned long long)region.start.value);
        char path[KERNEL_PATH_MAX];
        KernelStat file = {0};
        unsigned char digest[SHA256_DIGEST_BYTES];
        if (external && !save->mapped_file) {
            if (darwin_proc) external = false;
            else return FAIL(save, -LINUX_ENOTSUP,
                             "a shared file mapping at 0x%llx: only shared mappings of tmpfs files are saved",
                             (unsigned long long)region.start.value);
        }
        if (external) {
            int err = save->mapped_file(save->host, &region, path, sizeof(path), &file);
            if (err) {
                if (darwin_proc) external = false;
                else if (err == -LINUX_ENOTSUP && !(region.permissions & GUEST_SHARED_NO_WRITE))
                    return FAIL(save, -LINUX_ENOTSUP,
                                "a shared file mapping at 0x%llx: only shared mappings of tmpfs files are saved",
                                (unsigned long long)region.start.value);
                else return FAIL(save, err, "cannot identify the shared file mapping at 0x%llx",
                                 (unsigned long long)region.start.value);
            }
        }
        if (external) {
            GuestFileDescription *mapping;
            int err = kernel_files_open(save->files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &mapping);
            if (err) return FAIL(save, err, "cannot reopen mapped file %s", path);
            KernelStat current;
            const GuestFdResource *resource = guest_file_resource(mapping);
            if (!resource->ops->stat || resource->ops->stat(resource->metadata, &current) ||
                (current.mode & STAT_TYPE) != 0100000 || current.dev != file.dev || current.ino != file.ino ||
                current.size < 0 || current.size != file.size) err = -LINUX_ESTALE;
            else err = mapped_file_digest(resource, (uint64_t)file.size, region.offset, region.size, digest);
            guest_file_release(mapping);
            if (err) return FAIL(save, err, "cannot verify mapped file %s", path);
            PlannedRegion item = {.region = region, .kind = REGION_PATH_FILE, .stack = (uint8_t)stack, .file = file};
            memcpy(item.digest, digest, sizeof(digest));
            size_t plen = strlen(path) + 1;
            item.path = malloc(plen);
            if (!item.path) return FAIL(save, -LINUX_ENOMEM, "out of memory planning snapshot regions");
            memcpy(item.path, path, plen);
            err = memory_plan_push(plan, &item);
            if (err) {
                free(item.path);
                return FAIL(save, err, "out of memory planning snapshot regions");
            }
            continue;
        }
        PlannedRegion item = {.region = region, .kind = REGION_MEMORY, .stack = (uint8_t)stack, .has_pages = 1};
        int err = memory_plan_push(plan, &item);
        if (err) return FAIL(save, err, "out of memory planning snapshot regions");
    }
    return 0;
}

static int put_darwin_backings(KernelSnapshotSave *save, SnapshotWriter *out) {
    Instance *inst = save->process ? save->process->instance : NULL;
    if (!inst || !inst->objects || !inst->objects->table || !inst->fetch_handle) return 0;
    const KernelObjectTable *table = inst->objects->table;
    uint32_t limit = table->records_used;
    if (limit > KERNEL_OBJECTS) limit = KERNEL_OBJECTS;
    uint32_t count = 0;
    for (uint32_t i = 1; i < limit; ++i) {
        const KernelObjectRecord *r = &table->records[i];
        if ((r->kind != KERNEL_OBJECT_DARWIN_MEMORY && r->kind != KERNEL_OBJECT_DARWIN_SURFACE) ||
            (!r->holds && !r->inflight) || !r->key[1])
            continue;
        if (count < SNAPSHOT_DARWIN_BACKINGS_MAX) ++count;
    }
    if (!count) return 0;
    unsigned char *comp_buf = malloc(65536);
    if (!comp_buf) return FAIL(save, -LINUX_ENOMEM, "out of memory saving Darwin shared backings");
    snapshot_begin(out, SNAPSHOT_DARWIN_BACKINGS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
    snapshot_put_u32(out, count);
    uint32_t emitted = 0;
    int error = 0;
    for (uint32_t i = 1; i < limit && emitted < count; ++i) {
        const KernelObjectRecord *r = &table->records[i];
        if ((r->kind != KERNEL_OBJECT_DARWIN_MEMORY && r->kind != KERNEL_OBJECT_DARWIN_SURFACE) ||
            (!r->holds && !r->inflight) || !r->key[1])
            continue;
        uint64_t size = r->key[1];
        snapshot_put_u32(out, i);
        snapshot_put_u32(out, r->generation);
        snapshot_put_u32(out, r->kind);
        snapshot_put_u64(out, size);
        int64_t fd = -1;
        if (inst->fetch_handle(inst, (int64_t)r->key[0], 0, &fd) == 0 && fd >= 0) {
            uint64_t file_size = host_memory_size(fd);
            uint64_t scan_size = size < file_size ? size : file_size;
            uint64_t first = scan_size ? host_memory_next_data(fd, 0, scan_size) : scan_size;
            if (first < scan_size) {
                const unsigned char *view = host_memory_map(fd, scan_size);
                if (view) {
                    for (uint64_t off = first & ~(uint64_t)65535u; off < scan_size; ) {
                        uint64_t next_data = host_memory_next_data(fd, off, scan_size);
                        if (next_data >= scan_size) break;
                        if (next_data > off) off = next_data & ~(uint64_t)65535u;
                        uint32_t chunk = (scan_size - off > 65536u) ? 65536u : (uint32_t)(scan_size - off);
                        if (!all_zero(view + off, chunk)) {
                            size_t comp_len = 0;
                            uint8_t codec = SNAPSHOT_LAZY_CODEC_RAW;
                            const void *payload = view + off;
                            uint32_t stored_len = chunk;
                            if (snapshot_lz4_compress(view + off, chunk, comp_buf, chunk, &comp_len) == 0 &&
                                comp_len > 0 && comp_len < chunk) {
                                codec = SNAPSHOT_LAZY_CODEC_LZ4;
                                payload = comp_buf;
                                stored_len = (uint32_t)comp_len;
                            }
                            snapshot_put_u64(out, off);
                            snapshot_put_u32(out, chunk);
                            snapshot_put_u32(out, stored_len);
                            snapshot_put_u8(out, codec);
                            snapshot_put_bytes(out, payload, stored_len);
                        }
                        off += chunk;
                    }
                    host_memory_unmap((void *)view, scan_size);
                }
            }
            host_memory_close(fd);
        }
        snapshot_put_u64(out, 0);
        snapshot_put_u32(out, 0); // end-of-backing chunk sentinel
        ++emitted;
        if (out->error) {
            error = out->error;
            break;
        }
    }
    free(comp_buf);
    if (!error) snapshot_end(out);
    else snapshot_cancel(out);
    return error;
}


static int put_private_tmpfs_dirty_pages(KernelSnapshotSave *save, SnapshotWriter *out, const PlannedRegion *item) {
    GuestRegion region = item->region;
    unsigned access = region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
    if (!access) return 0;
    const MmSpace *space = save->memory;
    const GuestMemory *memory = space->memory;
    size_t page = memory->page_size;
    unsigned char *file_buf = malloc(page);
    if (!file_buf) return -LINUX_ENOMEM;
    int unreadable = !(access & GUEST_READ) && !memory->paged, opened = 0, error = 0;
    if (unreadable && space->host->protect) {
        error = space->host->protect(space, region.start.value, region.size, access | GUEST_READ);
        if (!error) opened = 1;
    }
    for (uint64_t off = 0; off < region.size && !error; off += page) {
        uint64_t addr = region.start.value + off;
        const void *contents = guest_memory_data(memory, addr);
        if (!contents) continue;
        error = kernel_tmpfs_node_read(item->tmpfs, item->ino, region.offset + off, file_buf, page);
        if (error) break;
        if (memcmp(contents, file_buf, page) != 0) {
            snapshot_begin(out, SNAPSHOT_PAGES, 0);
            snapshot_put_u64(out, addr);
            snapshot_put_bytes(out, contents, page);
            snapshot_end(out);
            if (out->error) error = out->error;
        }
    }
    if (opened) space->host->protect(space, region.start.value, region.size, access);
    free(file_buf);
    return error;
}

static int put_memory_regions(KernelSnapshotSave *save, SnapshotWriter *out, const MemoryPlan *plan,
                              SaveBaseRefTable *base_refs_ptr) {
    const KernelSnapshotSave *tier_save = &plan->tier_save;
    for (size_t i = 0; i < plan->item_count; ++i) {
        const PlannedRegion *item = &plan->items[i];
        const GuestRegion region = item->region;
        begin_section(out, SNAPSHOT_REGION);
        snapshot_put_u64(out, region.start.value);
        snapshot_put_u64(out, region.size);
        snapshot_put_u32(out, region.permissions & ~(unsigned)GUEST_FILE_PAGES); // how this host maps it
        snapshot_put_u8(out, item->stack);
        switch (item->kind) {
        case REGION_RO_FILE_REBASED:
        case REGION_RW_FILE_REBASED:
            snapshot_put_u8(out, item->kind);
            snapshot_put_string(out, item->ro_cache->path);
            snapshot_put_u64(out, item->ro_cache_offset);
            snapshot_put_string(out, item->ro_cache->slide_info_path);
            snapshot_put_u64(out, item->ro_cache->slide_info_offset);
            snapshot_put_u64(out, item->ro_cache->slide_info_size);
            snapshot_put_u64(out, item->ro_cache->cache_first);
            snapshot_put_u64(out, item->ro_cache->cache_guest_base);
            snapshot_put_u64(out, item->ro_cache->cache_span);
            break;
        case REGION_RO_FILE:
            snapshot_put_u8(out, REGION_RO_FILE);
            snapshot_put_string(out, item->ro_cache->path);
            snapshot_put_u64(out, item->ro_cache_offset);
            break;
        case REGION_DARWIN_BACKING:
            snapshot_put_u8(out, REGION_DARWIN_BACKING);
            snapshot_put_u32(out, region.object.index);
            snapshot_put_u32(out, region.object.generation);
            snapshot_put_u64(out, region.offset);
            break;
        case REGION_GPU_BACKING:
            snapshot_put_u8(out, REGION_GPU_BACKING);
            snapshot_put_u32(out, (uint32_t)item->ino);
            snapshot_put_u64(out, region.offset);
            break;
        case REGION_TMPFS_FILE:
            snapshot_put_u8(out, REGION_TMPFS_FILE);
            snapshot_put_string(out, kernel_tmpfs_name(item->tmpfs));
            snapshot_put_u64(out, item->ino);
            snapshot_put_u64(out, region.offset);
            break;
        case REGION_PATH_FILE:
            snapshot_put_u8(out, REGION_PATH_FILE);
            snapshot_put_string(out, item->path);
            snapshot_put_u64(out, region.offset);
            snapshot_put_u64(out, item->file.dev);
            snapshot_put_u64(out, item->file.ino);
            snapshot_put_u64(out, (uint64_t)item->file.size);
            snapshot_put_bytes(out, item->digest, sizeof(item->digest));
            break;
        case REGION_MEMORY:
        default:
            break;
        }
        snapshot_end(out);
        if (item->kind == REGION_TMPFS_FILE && !(region.permissions & GUEST_SHARED)) {
            int error = put_private_tmpfs_dirty_pages(save, out, item);
            if (error) return FAIL(save, error, "cannot read private tmpfs mapping at 0x%llx",
                                   (unsigned long long)region.start.value);
        }
        if (item->has_pages && !tier_save->heat) {
            int error = put_pages_tier_delta(save, out, out, region, -1, NULL, base_refs_ptr,
                                             item->kind == REGION_RW_FILE_REBASED ? item->ro_cache : NULL);
            if (error) return FAIL(save, error, "cannot read guest memory at 0x%llx (size=0x%llx perm=0x%x err=%d out=%d)",
                                   (unsigned long long)region.start.value, (unsigned long long)region.size,
                                   region.permissions, error, out->error);
        }
    }
    return 0;
}

// The default policy assigns only its explicit hot ranges to tier 0.
// An entire region outside them belongs to exactly one other tier. Avoid
// querying the host for untouched pages (potentially a broker round trip)
// and scanning the region again on passes that cannot emit anything.
static int overlaps_hot_range(const SnapshotStaticHeat *heat, GuestRegion region) {
    for (size_t i = 0; i < heat->hot_count; ++i)
        if (heat->hot_ranges[i][0] < region.start.value + region.size &&
            region.start.value < heat->hot_ranges[i][1]) return 1;
    return 0;
}

typedef struct {
    const GuestMemory *memory;
    SnapshotColdPoolInternFn intern;
    void *intern_ctx;
    LazyTocEntry *entries;
    size_t count, cap;
    unsigned char *sec;
    size_t sec_used, sec_cap;
    uint64_t sec_need;
    size_t skip_header;
} StreamingColdCollector;

static int streaming_cold_emit(void *ctx, const void *data, size_t size) {
    StreamingColdCollector *c = ctx;
    const unsigned char *p = data;
    if (c->skip_header > 0 && size > 0) {
        size_t take = size < c->skip_header ? size : c->skip_header;
        p += take;
        size -= take;
        c->skip_header -= take;
    }
    while (size > 0) {
        if (c->sec_need == 0) {
            size_t want = 16 - c->sec_used;
            size_t take = size < want ? size : want;
            if (c->sec_cap < 16) {
                unsigned char *ns = realloc(c->sec, 65536 + 64);
                if (!ns) return -LINUX_ENOMEM;
                c->sec = ns;
                c->sec_cap = 65536 + 64;
            }
            memcpy(c->sec + c->sec_used, p, take);
            c->sec_used += take;
            p += take;
            size -= take;
            if (c->sec_used == 16) {
                uint64_t len = read_le64(c->sec + 8);
                if (len > (UINT64_C(64) << 20)) return -LINUX_EINVAL;
                c->sec_need = 16 + len;
                if (c->sec_need > c->sec_cap) {
                    size_t ncap = (size_t)c->sec_need;
                    unsigned char *ns = realloc(c->sec, ncap);
                    if (!ns) return -LINUX_ENOMEM;
                    c->sec = ns;
                    c->sec_cap = ncap;
                }
            }
            continue;
        }
        size_t want = (size_t)(c->sec_need - c->sec_used);
        size_t take = size < want ? size : want;
        memcpy(c->sec + c->sec_used, p, take);
        c->sec_used += take;
        p += take;
        size -= take;
        if (c->sec_used == c->sec_need) {
            uint32_t type = read_le32(c->sec);
            uint64_t len = c->sec_need - 16;
            const unsigned char *body = c->sec + 16;
            if ((type == SNAPSHOT_PAGES_COMPRESSED && len >= 16) || (type == SNAPSHOT_PAGES && len >= 8)) {
                if (c->count == c->cap) {
                    size_t ncap = c->cap ? c->cap * 2 : 64;
                    LazyTocEntry *grown = realloc(c->entries, ncap * sizeof(*grown));
                    if (!grown) return -LINUX_ENOMEM;
                    c->entries = grown;
                    c->cap = ncap;
                }
                LazyTocEntry e = {0};
                e.start = read_le64(body);
                e.shared = (uint8_t)region_is_shared_for_addr(c->memory, e.start);
                const unsigned char *payload;
                if (type == SNAPSHOT_PAGES_COMPRESSED) {
                    e.raw_len = read_le32(body + 8);
                    e.codec = body[12];
                    e.comp_len = (uint32_t)(len - 16);
                    payload = body + 16;
                } else {
                    e.raw_len = (uint32_t)(len - 8);
                    e.comp_len = e.raw_len;
                    e.codec = SNAPSHOT_LAZY_CODEC_RAW;
                    payload = body + 8;
                }
                uint64_t pool_off = 0;
                int err = c->intern(c->intern_ctx, payload, e.comp_len, &pool_off);
                if (err) return err;
                e.rel_off = pool_off;
                c->entries[c->count++] = e;
            }
            c->sec_used = 0;
            c->sec_need = 0;
        }
    }
    return 0;
}

static int put_memory_pages(KernelSnapshotSave *save, SnapshotWriter *out, MemoryPlan *plan,
                            SaveBaseRefTable *base_refs_ptr) {
    KernelSnapshotSave *tier_save = &plan->tier_save;
    if (!tier_save->heat) return 0;
    int direct_pool = (save->cold_pool_intern != NULL && !base_refs_ptr);
    SnapshotBuffer cold_buf = {0};
    StreamingColdCollector stream_cold = {
        .memory = save->memory->memory,
        .intern = save->cold_pool_intern,
        .intern_ctx = save->cold_pool_context,
        .skip_header = 16,
    };
    SnapshotWriter cold_writer;
    if (direct_pool) snapshot_writer_init(&cold_writer, streaming_cold_emit, &stream_cold);
    else snapshot_writer_init(&cold_writer, snapshot_collect, &cold_buf);
    int error = 0;
    // Physically reorder SNAPSHOT_PAGES by heat tier: Tier 0 (Hot Bundle) at head, Tier 1 & 2 in SNAPSHOT_COLD_BLOB at tail.
    for (int tier = 0; tier <= 2; ++tier) {
        uint64_t tier_pages = 0;
        for (size_t i = 0; i < plan->item_count; ++i) {
            const PlannedRegion *item = &plan->items[i];
            if (!item->has_pages) continue;
            // What a mapping that allows no access holds is restored at once, never lazily
            // (open_inaccessible): not in the cold blob, whose pages a lazy restore only registers.
            SnapshotWriter *dst = tier == 0 || inaccessible(item->region) ? out : &cold_writer;
            int filter = tier;
            // Remote references always travel in tier 2, even for writable
            // regions. Leave that path and custom heat policies unchanged.
            if (tier_save->heat == &plan->default_policy && !base_refs_ptr) {
                int ordinary = (item->region.permissions & GUEST_WRITE) ? 1 : 2;
                if (tier && tier != ordinary) continue;
                if (!overlaps_hot_range(&plan->default_heat, item->region)) {
                    if (!tier) continue;
                    filter = -1;
                }
            }
            error = put_pages_tier_delta(tier_save, dst, out, item->region, filter, &tier_pages, base_refs_ptr,
                                         item->kind == REGION_RW_FILE_REBASED ? item->ro_cache : NULL);
            if (error) {
                FAIL(save, error, "cannot read guest memory at 0x%llx (size=0x%llx perm=0x%x tier=%d err=%d out=%d cold=%d)",
                     (unsigned long long)item->region.start.value, (unsigned long long)item->region.size,
                     item->region.permissions, tier, error, out->error, cold_writer.error);
                goto done;
            }
        }
        if (tier == 0 && tier_pages > 0) {
            // Optional (non-required) marker so lazy restorers can prefetch Tier 0 in 1 Range RTT.
            snapshot_begin(out, SNAPSHOT_HOT_BOUNDARY, 0);
            snapshot_put_u64(out, tier_pages);
            snapshot_end(out);
        }
    }
    if (!error) {
        if (direct_pool) {
            if (stream_cold.count > 0) {
                snapshot_begin(out, SNAPSHOT_LAZY_TOC, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
                snapshot_put_u32(out, (uint32_t)stream_cold.count);
                for (size_t i = 0; i < stream_cold.count; ++i) {
                    snapshot_put_u64(out, stream_cold.entries[i].start);
                    snapshot_put_u32(out, stream_cold.entries[i].raw_len);
                    snapshot_put_u32(out, stream_cold.entries[i].comp_len);
                    snapshot_put_u64(out, stream_cold.entries[i].rel_off);
                    snapshot_put_u8(out, stream_cold.entries[i].codec);
                    snapshot_put_u8(out, stream_cold.entries[i].shared);
                }
                snapshot_end(out);
                error = out->error;
            }
        } else if (cold_buf.size) {
            error = emit_lazy_toc_and_cold(save, out, &cold_buf);
        }
    }
done:
    snapshot_writer_release(&cold_writer);
    free(cold_buf.data);
    free(stream_cold.entries);
    free(stream_cold.sec);
    return error;
}

static int put_process(KernelSnapshotSave *save, SnapshotWriter *out) {
    KernelProcess *process = save->process;
    KernelFiles *files = save->files;
    char root_path[KERNEL_PATH_MAX] = "";
    if (files->fs->root.mount) {
        if (!files->fs->root_file ||
            kernel_files_describe_file(files, guest_file_resource(files->fs->root_file), root_path, sizeof(root_path)))
            return FAIL(save, -LINUX_ENOTSUP, "the changed filesystem root cannot be named for snapshot");
    }
    begin_section(out, SNAPSHOT_PROCESS);
    snapshot_put_u32(out, (uint32_t)process->pid);
    snapshot_put_u64(out, process->vdso_sigreturn);
    for (int signal = 0; signal < 64; ++signal) {
        const LinuxSigAction *action = kernel_signal_action(process, signal + 1);
        snapshot_put_u64(out, action->handler);
        snapshot_put_u64(out, action->flags);
        snapshot_put_u64(out, action->restorer);
        snapshot_put_u64(out, action->mask);
    }
    put_signal_queue(out, &process->shared_pending);
    snapshot_put_u32(out, files->fs->umask);
    snapshot_put_string(out, files->fs->cwd.path);
    snapshot_put_u64(out, save->brk_start);
    snapshot_put_u64(out, save->brk);
    // The process's name: its first thread's (each thread's own is in the process table).
    const KernelTask *first = process->tasks;
    for (const KernelTask *task = process->tasks; task; task = task->next_task)
        if (task->tid == process->pid) first = task;
    snapshot_put_string(out, first ? first->comm : "");
    snapshot_put_string(out, save->proc ? save->proc->exe_path : "");
    size_t cmdline = save->proc ? save->proc->cmdline_len : 0;
    snapshot_put_u32(out, (uint32_t)cmdline);
    if (cmdline) snapshot_put_bytes(out, save->proc->cmdline, cmdline);
    // A change of its RLIMIT_NOFILE another process made (prlimit) that no thread of it has taken
    // yet (it waits in one call) is taken now, as its next call would: the soft limit written is the
    // record's then, and the restore keeps it (finish_nofile).
    kernel_process_take_nofile(process, files->table);
    snapshot_put_u32(out, (uint32_t)files->table->soft_limit);
    // Grown: the vDSO page the worker keeps (core/task/vdso.h) and its version, for a restore to keep
    // it again; none (0) where the worker keeps no page. The page itself is in the memory, off.
    uint32_t vdso_version;
    GuestAddress vdso = guest_vdso_clock_page(&vdso_version);
    snapshot_put_u64(out, vdso.value);
    snapshot_put_u32(out, vdso_version);
    // Grown: the permissions every later mapping gets (GuestMemory.default_flags: GUEST_LOCKED after
    // mlockall(MCL_FUTURE)); a writer without it had none.
    snapshot_put_u32(out, save->memory->memory->default_flags);
    // Grown: chroot directory path in the unchrooted mount table (empty when not chrooted).
    snapshot_put_string(out, root_path);
    snapshot_end(out);
    // The hard RLIMIT_NOFILE the process has (its record's, else the instance's), which a process
    // table of version 9 does not carry (snapshot_process_table.c), in a section a reader that does
    // not know it passes over: it gives the process its own caller's hard limit then.
    uint64_t nofile[2];
    KernelProcessTable *processes = kernel_process_table(process);
    if (processes && !kernel_ptable_process_nofile(processes, process->pid, nofile)) {
        snapshot_begin(out, SNAPSHOT_LIMITS, 0);
        snapshot_put_u64(out, nofile[1]);
        snapshot_end(out);
    }
    return out->error;
}

// The process table (core/snapshot/snapshot_process_table.h): its processes and threads, record by record.
// The host identities in it are the old host's and stay out; a restore gives the process and its
// threads new ones. A standalone snapshot holds one live process; a zombie has no worker to freeze,
// but its parent still owns its wait status, so the record is kept whole, as the leader of a
// multi-process session keeps it.
// Whether the table can be saved as it is: no PID namespace the format cannot hold and, for a
// standalone snapshot, no other live process. Checked before anything is written, as what the
// instance is decides first whether a snapshot can be taken at all.
static int check_process_table(KernelSnapshotSave *save) {
    KernelProcessTable *table = kernel_process_table(save->process);
    if (!table || save->session_member == SNAPSHOT_SESSION_PEER) return 0;
    int allow_darwin_pidns = (table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) != 0;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) {
        const KernelPidRecord *record = &table->records->records[i];
        if (record->state != KERNEL_PID_FREE && record->pid_namespace && !allow_darwin_pidns)
            return FAIL(save, -LINUX_ENOTSUP, "the snapshot format cannot save PID namespaces");
        if (save->session_member == SNAPSHOT_STANDALONE && record->state != KERNEL_PID_FREE &&
            record->state != KERNEL_PID_ZOMBIE && record->kind == KERNEL_PID_PROCESS &&
            record->id != save->process->pid)
            return FAIL(save, -LINUX_ENOTSUP,
                        "the instance has another process (pid %d): a snapshot holds one process, alone", record->id);
    }
    return 0;
}

static int put_process_table(KernelSnapshotSave *save, SnapshotWriter *out) {
    KernelProcessTable *table = kernel_process_table(save->process);
    // A host without one: the process's pid is in SNAPSHOT_PROCESS. A session's peer: the leader's.
    if (!table || save->session_member == SNAPSHOT_SESSION_PEER) return 0;
    snapshot_begin(out, SNAPSHOT_PROCESS_TABLE,
                   SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(kernel_snapshot_process_table_version(table->records)));
    kernel_snapshot_put_process_table(out, table->records);
    snapshot_end(out);
    return out->error;
}

// The instance's fake-ip names (core/net/dns_map.h), when it has given any out: the addresses the
// guest holds stand for them, so a restore must have them back at the same addresses. Each pool:
// u8 configured, u8 ipv6, u8 prefix, 16 bytes of base; then each name: u32 index, string; then
// index 0.
static void put_dns_pool(SnapshotWriter *out, const KernelDnsPool *pool) {
    snapshot_put_u8(out, pool->configured);
    snapshot_put_u8(out, pool->ipv6);
    snapshot_put_u8(out, pool->prefix);
    snapshot_put_bytes(out, pool->base.bytes, sizeof(pool->base.bytes));
}

static int put_dns_map(KernelSnapshotSave *save, SnapshotWriter *out) {
    const KernelDnsMapAccess *map = save->process->instance->dns_map;
    KernelDnsMapping mapping = {0};
    if (map->apply(map, KERNEL_DNS_MAP_POOLS, &mapping)) return 0;
    begin_section(out, SNAPSHOT_DNS_MAP);
    for (int i = 0; i < 2; ++i) put_dns_pool(out, &mapping.pools[i]);
    while (!map->apply(map, KERNEL_DNS_MAP_NEXT, &mapping)) {
        snapshot_put_u32(out, mapping.index);
        snapshot_put_string(out, mapping.name);
    }
    snapshot_put_u32(out, 0);
    snapshot_end(out);
    return out->error;
}

static int put_mounts(KernelSnapshotSave *save, SnapshotWriter *out) {
    // A mount made at run time (mount(2)) is the instance's, whether this process looked at it
    // yet or not. Neither the mount namespace nor what serves it (a FUSE daemon's connection,
    // core/instance/channel.h, whose message bytes are never saved) is part of a snapshot.
    if (kernel_mount_space_has_namespaces(save->process->instance))
        return FAIL(save, -LINUX_ENOTSUP, "additional mount namespaces are not saved");
    KernelMountRecord record;
    if (!kernel_mount_space_any(save->process->instance, &record)) {
        const KernelFsType *type = kernel_fs_type_at(record.type);
        return FAIL(save, -LINUX_ENOTSUP,
                    "a %s file system is mounted at %s: mounts made at run time, and the daemons that serve "
                    "them, are not saved; unmount it first",
                    type ? type->name : "runtime", record.prefix);
    }
    const KernelFiles *files = save->files;
    KernelMountPeer peers[KERNEL_MOUNT_MAX];
    kernel_mount_space_peers(save->process->instance, files, peers);
    for (unsigned i = 0; i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (peers[i].group || peers[i].master) return FAIL(save, -LINUX_ENOTSUP, "mount propagation on %s is not saved", mount->prefix);
        if (mount->detached) return FAIL(save, -LINUX_ENOTSUP, "detached mounts are not saved");
        KernelFsSnapshot what = {0};
        if (!mount->ops->snapshot)
            return FAIL(save, -LINUX_ENOTSUP, "the file system mounted at %s cannot be saved: its kind has no snapshot",
                        mount->prefix);
        int error = mount->ops->snapshot(mount->fs, &what);
        if (error && what.identity[0])
            return FAIL(save, error, "the file system mounted at %s cannot be saved: %s", mount->prefix, what.identity);
        if (error)
            return FAIL(save, error, "the file system mounted at %s cannot be saved: %s%s%s", mount->prefix,
                        what.kind[0] ? "a " : "its state cannot be recorded", what.kind,
                        what.kind[0] ? " file system's state cannot be recorded" : "");
        begin_section(out, SNAPSHOT_MOUNT);
        snapshot_put_string(out, mount->prefix);
        snapshot_put_u32(out, mount->flags);
        snapshot_put_string(out, what.kind);
        snapshot_put_string(out, what.identity);
        // Bit 0: it may be bound anew; bit 1: supplied (snapshot_read_mount).
        snapshot_put_u8(out, (uint8_t)((what.rebind ? 1 : 0) | (what.supplied ? 2 : 0)));
        snapshot_put_u8(out, (uint8_t)what.pack);
        snapshot_end(out);
        if (what.source[0]) {
            // Not required: a reader that does not know it, every restore, goes on without it.
            snapshot_begin(out, SNAPSHOT_ROOT_SOURCE, 0);
            snapshot_put_string(out, mount->prefix);
            snapshot_put_string(out, what.source);
            snapshot_end(out);
        }
    }
    return 0;
}

static const char deleted_suffix[] = " (deleted)";

static int put_unlinked_file(KernelSnapshotSave *save, SnapshotWriter *out, const GuestFdResource *file,
                             const KernelStat *identity) {
    const KernelFileOps *ops = file->ops;
    if (!ops || !ops->pread || identity->size < 0) return -LINUX_ENOTSUP;
    int64_t flags = ops->get_flags ? ops->get_flags(file->metadata) : KOPEN_RDWR;
    int64_t offset = ops->lseek ? ops->lseek(file->metadata, 0, LINUX_SEEK_CUR) : 0;
    uint64_t total = (uint64_t)identity->size;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_UNLINKED);
    snapshot_put_u64(out, flags < 0 ? KOPEN_RDWR : (uint64_t)flags);
    snapshot_put_u64(out, (uint64_t)(offset < 0 ? 0 : offset));
    snapshot_put_u32(out, identity->mode);
    snapshot_put_u64(out, total);
    unsigned char chunk[16384];
    uint64_t pos = 0;
    while (pos < total) {
        size_t want = total - pos > sizeof(chunk) ? sizeof(chunk) : (size_t)(total - pos);
        int64_t got = ops->pread(file->metadata, chunk, want, pos);
        if (got < 0) return (int)got;
        if (got == 0) {
            memset(chunk, 0, want);
            snapshot_put_bytes(out, chunk, want);
            pos += want;
            continue;
        }
        snapshot_put_bytes(out, chunk, (size_t)got);
        pos += (uint64_t)got;
    }
    (void)save;
    return out->error;
}

// A file a mount names: its path, open flags and offset (-1 where it has none).
static int put_path_file(KernelSnapshotSave *save, SnapshotWriter *out, const GuestFdResource *file) {
    char path[KERNEL_PATH_MAX];
    if (kernel_files_describe_file(save->files, file, path, sizeof(path))) return -LINUX_ENOENT;
    const KernelFileOps *ops = file->ops;
    KernelStat identity;
    if (!ops || !ops->stat || ops->stat(file->metadata, &identity))
        return FAIL(save, -LINUX_ENOTSUP, "cannot identify the open file %s", path);
    size_t length = strlen(path);
    int deleted = (length >= sizeof(deleted_suffix) - 1 &&
                   !strcmp(path + length - (sizeof(deleted_suffix) - 1), deleted_suffix)) ||
                  ((identity.mode & STAT_TYPE) == 0100000 && identity.nlink == 0);
    if (deleted) {
        if ((identity.mode & STAT_TYPE) == 0100000 && !put_unlinked_file(save, out, file, &identity))
            return 0;
        return FAIL(save, -LINUX_ENOTSUP, "%s is open but no longer has a name", path);
    }
    int64_t flags = ops->get_flags ? ops->get_flags(file->metadata) : KOPEN_RDONLY;
    int64_t offset = ops->lseek ? ops->lseek(file->metadata, 0, LINUX_SEEK_CUR) : -1;
    uint64_t record, key;
    int image = kernel_imagefs_description(file, &record, &key);
    // An overlay's merged directory past its first name is at a name's cookie, which version 0
    // read as the number of an entry: version 1 says so (path_kind), and a build that reads
    // version 0 alone refuses it. Elsewhere the two are one, and the record stays version 0.
    KernelNodeId merged;
    unsigned version = offset > 2 && kernel_overlayfs_directory_id(file, &merged) ? 1 : 0;
    snapshot_put_u32(out, image ? KERNEL_SNAPSHOT_FILE_IMAGE : KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_PATH, version));
    snapshot_put_string(out, path);
    snapshot_put_u64(out, flags < 0 ? KOPEN_RDONLY : (uint64_t)flags);
    snapshot_put_u64(out, (uint64_t)(offset < 0 ? -1 : offset));
    snapshot_put_u32(out, identity.mode & STAT_TYPE);
    snapshot_put_u64(out, identity.dev);
    snapshot_put_u64(out, identity.ino);
    if (image) snapshot_put_u64(out, record);
    return 0;
}

static int is_socket(const GuestFdResource *file) {
    KernelStat status;
    return file->ops && file->ops->stat && !file->ops->stat(file->metadata, &status) &&
           (status.mode & STAT_TYPE) == STAT_SOCKET;
}

// One open file description: by its path, by its own record, or as a closed socket.
static int put_file(KernelSnapshotSave *save, SnapshotWriter *out, uint32_t index, int fd, const GuestFdResource *file) {
    // What a thread runs through it (core/fs/isa_dev.h) has no record, and neither has the device
    // (refactor/60-native-bridge.md, section 5.11).
    if (kernel_isa_file(file))
        return FAIL(save, -LINUX_ENOTSUP, "a process has the ISA bridge open, which a snapshot does not save yet");
    begin_section(out, SNAPSHOT_FILE);
    snapshot_put_u32(out, index);
    uint64_t record, key;
    int image = kernel_imagefs_description(file, &record, &key);
    snapshot_put_u64(out, image ? key : save->description_key ? save->description_key(file) : 0);
    size_t start = out->used;
    char tmpfs[KERNEL_TMPFS_MOUNT_NAME];
    uint64_t ino;
    KernelObjectId pipe;
    int64_t offset;
    unsigned open_flags;
    // Reopening a core pipe or PTY by path cannot reconstruct its queue/termios, even when devfs/tmpfs names it.
    int of_tmpfs = !kernel_tmpfs_file_identity(file, tmpfs, sizeof(tmpfs), &ino, &offset, &open_flags);
    const KernelTmpFs *named = of_tmpfs ? kernel_snapshot_tmpfs_named(save->files, tmpfs) : NULL;
    // A descriptor of the GPU's drivers is refused: reopening it by its path on restore did not
    // give the restored process its descriptor back (check H), so a snapshot does not hold one.
    // dlopen keeps only the mapping, which the memory plan holds as private memory.
    if (named && kernel_tmpfs_supplied(named)) {
        snapshot_cancel(out);
        return FAIL(save, -LINUX_ENOTSUP,
                    "descriptor %d is a file of %s, which the runtime supplies with the GPU and a snapshot does not hold",
                    fd, tmpfs);
    }
    int by_object = of_tmpfs || kernel_fifo_inode(file) || kernel_shared_fifo_file_id(file, &pipe) || kernel_pty_file(file);
    int error = by_object ? (file->ops->snapshot ? file->ops->snapshot(file->metadata, out) : -LINUX_ENOTSUP)
                          : put_path_file(save, out, file);
    bool darwin_proc = save->process && kernel_darwin_in_use(save->process);
    if (error == -LINUX_ENOENT && !save->message[0]) { // no mount names it
        out->used = start;
        if (file->ops && file->ops->snapshot) {
            error = file->ops->snapshot(file->metadata, out);
        } else if (is_socket(file)) {
            snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_CLOSED);
            int64_t flags = file->ops->get_flags ? file->ops->get_flags(file->metadata) : KOPEN_RDWR;
            snapshot_put_u32(out, flags < 0 ? KOPEN_RDWR : (uint32_t)flags);
            error = 0;
        }
    }
    if (error && darwin_proc && !save->message[0]) {
        // Darwin daemons keep AF_UNIX, kqueue, PF_SYSTEM, and special Mach-backed FDs open;
        // preserve their exact FD slot as a closed placeholder so whole-system snapshots succeed.
        out->used = start;
        snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_CLOSED);
        int64_t flags = (file->ops && file->ops->get_flags) ? file->ops->get_flags(file->metadata) : KOPEN_RDWR;
        snapshot_put_u32(out, flags < 0 ? KOPEN_RDWR : (uint32_t)flags);
        error = 0;
    }
    if (error) {
        snapshot_cancel(out);
        if (save->message[0]) return error;
        char name[128] = "an open file";
        if (file->ops && file->ops->describe) file->ops->describe(file->metadata, name, sizeof(name));
        // Its queues and peers are the instance's (refactor/14-unix-sockets.md, section 10): one its
        // record cannot carry is refused, as saving it closed would lose what is queued.
        if (kernel_unix_file(file, NULL, NULL))
            return FAIL(save, -LINUX_ENOTSUP,
                        "descriptor %d (%s) is an AF_UNIX socket a snapshot cannot carry (descriptors in flight in "
                        "it, connections not yet accepted)",
                        fd, name);
        return FAIL(save, error == -LINUX_ENOENT ? -LINUX_ENOTSUP : error, "descriptor %d (%s) cannot be saved", fd, name);
    }
    snapshot_end(out);
    return out->error;
}

// The advisory locks that description `index` holds, and the process's POSIX locks taken
// through it (kernel_files_locks_held), when there are any.
static int put_file_locks(KernelSnapshotSave *save, SnapshotWriter *out, uint32_t index, int fd,
                          const GuestFileDescription *file) {
    KernelHeldLock some[16], *held = some;
    int count = kernel_files_locks_held(save->files, save->process, file, held, 16);
    if (count > 16) {
        if (!(held = malloc((size_t)count * sizeof(*held)))) return -LINUX_ENOMEM;
        int again = kernel_files_locks_held(save->files, save->process, file, held, (size_t)count);
        count = again > count ? -LINUX_EAGAIN : again; // taken meanwhile: the process runs no more
    }
    if (count < 0) {
        if (held != some) free(held);
        return FAIL(save, count, "cannot list the locks of descriptor %d", fd);
    }
    if (count) {
        begin_section(out, SNAPSHOT_FILE_LOCK);
        snapshot_put_u32(out, index);
        snapshot_put_u32(out, (uint32_t)count);
        for (int i = 0; i < count; ++i) {
            snapshot_put_u8(out, held[i].kind);
            snapshot_put_u8(out, held[i].write);
            snapshot_put_u64(out, (uint64_t)held[i].start);
            snapshot_put_u64(out, (uint64_t)held[i].end);
        }
        snapshot_end(out);
    }
    if (held != some) free(held);
    return out->error;
}

static int put_files(KernelSnapshotSave *save, SnapshotWriter *out) {
    GuestFdTable *table = save->files->table;
    const GuestFileDescription **seen = NULL;
    uint32_t count = 0, capacity = 0;
    int error = 0;
    for (int fd = guest_fd_next(table, 0); fd >= 0 && !error; fd = guest_fd_next(table, fd + 1)) {
        const GuestFileDescription *file = guest_fd_file(table, fd);
        if (!file) continue;
        uint32_t index = 0;
        while (index < count && seen[index] != file) ++index;
        if (index == count) {
            if (count == capacity) {
                uint32_t grown_capacity = capacity ? capacity * 2 : 64;
                const GuestFileDescription **grown = realloc(seen, grown_capacity * sizeof(*grown));
                if (!grown) {
                    error = -LINUX_ENOMEM;
                    break;
                }
                seen = grown;
                capacity = grown_capacity;
            }
            seen[count++] = file;
            if ((error = put_file(save, out, index, fd, guest_file_resource(file))) ||
                (error = put_file_locks(save, out, index, fd, file)))
                break;
        }
        begin_section(out, SNAPSHOT_DESCRIPTOR);
        snapshot_put_u32(out, (uint32_t)fd);
        snapshot_put_u32(out, index);
        snapshot_put_u32(out, (uint32_t)guest_fd_get_flags(table, fd));
        snapshot_put_u64(out, guest_file_guard(file));
        snapshot_put_u32(out, (uint32_t)guest_file_guard_flags(file));
        snapshot_end(out);
    }
    free(seen);
    return error;
}

static int put_threads(KernelSnapshotSave *save, SnapshotWriter *out) {
    const GuestAbi *abi = save->process->abi;
    unsigned char regs[GUEST_CONTEXT_RECORD_MAX];
    for (size_t i = 0; i < save->thread_count; ++i) {
        const KernelSnapshotThread *thread = &save->threads[i];
        const KernelTask *task = thread->task;
        size_t size = abi->context_encode(thread->regs, regs, sizeof(regs));
        if (size > sizeof(regs)) return FAIL(save, -LINUX_E2BIG, "a thread's registers do not fit in a record");
        begin_section(out, SNAPSHOT_THREAD);
        snapshot_put_u32(out, (uint32_t)task->tid);
        snapshot_put_u64(out, thread->tls);
        snapshot_put_u64(out, thread->clear_child_tid);
        snapshot_put_u64(out, task->signal_mask);
        snapshot_put_u64(out, task->saved_mask);
        snapshot_put_u8(out, (uint8_t)task->has_saved_mask);
        snapshot_put_u64(out, task->altstack.ss_sp);
        snapshot_put_u32(out, (uint32_t)task->altstack.ss_flags);
        snapshot_put_u64(out, task->altstack.ss_size);
        put_signal_queue(out, &task->pending);
        snapshot_put_u32(out, (uint32_t)size);
        snapshot_put_bytes(out, regs, size);
        snapshot_put_u64(out, thread->gs_base); // version 1
        // version 2: parked relative-timeout deadline (guest monotonic ns), so a restored
        // parked sleep/poll/futex resumes with only its remaining duration.
        uint8_t has_park_timeout =
            (task->park.has_timeout && task->park.timeout_ns > 0 &&
             kernel_clock_monotonic_ns() < task->park.timeout_ns) ? 1 : 0;
        snapshot_put_u8(out, has_park_timeout);
        if (has_park_timeout) snapshot_put_u64(out, (uint64_t)task->park.timeout_ns);
        // Grown: per-thread seccomp-BPF filter chain (u32 count + filters oldest -> newest).
        kernel_seccomp_snapshot_save(task, out);
        snapshot_end(out);
    }
    return out->error;
}

int kernel_snapshot_save(KernelSnapshotSave *save, SnapshotWriter *out) {
    save->message[0] = 0;
    KernelProcess *process = save->process;
    const DarwinAbiState *darwin = kernel_darwin_state(process);
    KernelChannels *channels = darwin ? darwin->channels : NULL;
    bool darwin_state = darwin && (darwin->shared_cache_base || darwin->port_slots || darwin->workqueue.opened);
    if (!save->darwin && (kernel_process_personality(process) != KERNEL_PERSONALITY_LINUX || darwin_state || channels || (darwin && darwin->cache_backing_count)))
        return FAIL(save, -LINUX_ENOTSUP, "this worker cannot save Darwin state");
    if (!process->abi || !process->abi->context_encode)
        return FAIL(save, -LINUX_ENOTSUP, "this worker cannot save a guest's registers");
    if (save->memory && save->memory->memory && snapshot_lazy_active(save->memory->memory->lazy) &&
        !snapshot_lazy_has_remote_ref(save->memory->memory->lazy)) {
        int drain_err = snapshot_lazy_drain(save->memory->memory->lazy);
        if (drain_err) return FAIL(save, drain_err, "cannot drain lazy snapshot memory before saving");
    }
    if (process->vfork) return FAIL(save, -LINUX_EBUSY, "a vfork child is running in the process");
    // An IA-32 program's state (its ABI, its threads' TLS descriptors) has no record in the format
    // yet (refactor/57-ia32.md).
    if (process->abi->machine == GUEST_I386)
        return FAIL(save, -LINUX_ENOTSUP, "an IA-32 program runs in the instance, which a snapshot does not save yet");
    if (process->abi->machine == GUEST_AARCH32)
        return FAIL(save, -LINUX_ENOTSUP, "an AArch32 program runs in the instance, which a snapshot does not save yet");
    // A perf event counts and samples live tasks into host memory: nothing a restore could make
    // again (refactor/perf-events.md).
    if (kernel_perf_busy(process))
        return FAIL(save, -LINUX_EBUSY, "perf events are open in the instance: close them before taking a snapshot");
    const KernelFsContext *context = save->files ? save->files->fs : NULL;
    if (context && context->root_unavailable)
        return FAIL(save, -LINUX_ENOTSUP, "the process's changed filesystem root is unavailable");
    if (!save->cpu || (save->cpu->baseline == GUEST_CPU_HOST && !save->same_cpu_only))
        return FAIL(save, -LINUX_ENOTSUP,
                    "the guest sees the host's own CPU: start it with a named CPU baseline, or allow a snapshot that "
                    "restores only on the same CPU");
    unsigned char camera[DEVICE_SLOT_RECORD_SIZE];
    bool has_camera_record = false;
    uint64_t event_head = 0;
    int hold_camera = save->session_member != SNAPSHOT_SESSION_PEER;
    // What the instance is: checked before anything is taken or written.
    int error = check_process_table(save);
    if (error) return error;
    error = hold_camera ? kernel_camera_checkpoint_begin(process->instance, camera, &has_camera_record, &event_head) : 0;
    if (error) return FAIL(save, error, "unplug the camera before taking a snapshot");
    put_header(save, out);
    error = put_mounts(save, out);
    if (has_camera_record) {
        begin_section(out, SNAPSHOT_CAMERA);
        snapshot_put_bytes(out, camera, sizeof(camera));
        snapshot_put_u64(out, event_head);
        snapshot_end(out);
    }
    // The files first: the shared mappings and open files of tmpfs files name them.
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER) error = put_tmpfs(save, out);
    // POSIX message queues (core/ipc/mqueue.h) are not saved yet: their records, messages and
    // registrations would need a section of their own. Refused while any queue exists.
    if (!error && kernel_mqueue_in_use(process->instance))
        error = FAIL(save, -LINUX_ENOTSUP, "POSIX message queues are not saved");
    // The System V records after the files: a segment's bytes are a tmpfs file.
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER) {
        begin_section(out, SNAPSHOT_SYSV_IPC);
        error = kernel_sysv_snapshot_save(process->instance, out);
        if (error || !out->used) snapshot_cancel(out);
        else snapshot_end(out);
        if (error) FAIL(save, error, "cannot save the System V IPC namespace");
    }
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER) error = put_darwin_backings(save, out);
    SaveBaseRefTable base_refs = {0};
    SaveBaseRefTable *base_refs_ptr = snapshot_lazy_has_remote_ref(save->memory->memory->lazy) ? &base_refs : NULL;
    MemoryPlan memory_plan = {0};
    if (!error) error = memory_plan_build(&memory_plan, save);
    if (!error) error = put_memory_regions(save, out, &memory_plan, base_refs_ptr);
    if (!error) error = put_process(save, out);
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER) error = put_process_table(save, out);
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER) error = put_dns_map(save, out);
    if (!error) error = put_files(save, out);
    if (!error) error = put_threads(save, out);
    if (!error && save->session_member != SNAPSHOT_SESSION_PEER && channels) kernel_channels_snapshot_save(out, channels);
    if (!error && darwin_state) save->darwin->save(out, process);
    if (!error && save->extra_save) {
        error = save->extra_save(save->host, out);
        if (error && !save->message[0]) FAIL(save, error, "cannot save extra worker state");
    }
#ifdef VMIA_HANDOFF_PROFILE
    long long page_start = host_clock_monotonic_ns();
#endif
    if (!error) error = put_memory_pages(save, out, &memory_plan, base_refs_ptr);
#ifdef VMIA_HANDOFF_PROFILE
    const KernelSnapshotSave *metrics = &memory_plan.tier_save;
    fprintf(stderr, "handoff pages %lld %lld\n", page_start, (long long)host_clock_monotonic_ns());
    fprintf(stderr, "handoff encoding %lld %lld %lld %lld %lld\n", page_start, metrics->match_ns,
            metrics->compress_ns, metrics->matched_bytes, metrics->compressed_input);
    fprintf(stderr, "handoff reused %lld %lld\n", page_start, metrics->reused_bytes);
#endif
    memory_plan_destroy(&memory_plan);
    if (!error) error = snapshot_writer_finish(out);
    if (hold_camera) kernel_camera_checkpoint_end(process->instance);
    if (error && !save->message[0]) FAIL(save, error, "cannot write the snapshot: %s", out->error ? "output failed" : "error");
    return error;
}

void kernel_snapshot_freeze(KernelTask *control) {
    // The descriptor table and the file state (FD), then the thread list (SIGNAL), in the order
    // of the hierarchy.
    kernel_lock_acquire(control, KSYS_LOCK_FD);
    kernel_lock_acquire(control, KSYS_LOCK_SIGNAL);
    kernel_signal_freeze(control);
}

int kernel_snapshot_take(KernelTask *control, KernelSnapshotSave *save, SnapshotWriter *out) {
    kernel_snapshot_freeze(control);
    return kernel_snapshot_capture(control, save, out);
}

int kernel_snapshot_capture(KernelTask *control, KernelSnapshotSave *save, SnapshotWriter *out) {
    KernelProcess *process = control->process;
    size_t count = 0;
    for (KernelTask *task = process->tasks; task; task = task->next_task) ++count;
    KernelSnapshotThread *threads = calloc(count ? count : 1, sizeof(*threads));
    if (!threads) return FAIL(save, -LINUX_ENOMEM, "out of memory");
    size_t parked = 0;
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        if (!task->regs) continue; // ending: it never parked
        assert(parked < count); // the process is frozen: its tasks are those counted above
        KernelSnapshotThread *thread = &threads[parked++];
        *thread = (KernelSnapshotThread){.task = task, .regs = task->regs};
        if (save->thread_state) save->thread_state(save->host, task, thread);
        if (task->tid == process->pid && thread != threads) { // the first thread first
            KernelSnapshotThread first = threads[0];
            threads[0] = *thread;
            *thread = first;
        }
    }
    save->threads = threads;
    save->thread_count = parked;
    // The clock page goes into the snapshot off: whatever restores it, on whatever host, reads
    // time by system calls until it keeps the page again (core/task/vdso.h).
    guest_vdso_clock_suspend();
    int error = parked ? kernel_snapshot_save(save, out) : FAIL(save, -LINUX_ESRCH, "the process has no thread left");
    save->threads = NULL;
    save->thread_count = 0;
    free(threads);
    return error;
}

void kernel_snapshot_resume(KernelTask *control) {
    guest_vdso_clock_resume();
    kernel_signal_thaw(control->process);
    kernel_lock_release(control);
}

// ---- Restoring one -------------------------------------------------------------------------------

struct KernelSnapshotObject {
    struct KernelSnapshotObject *next;
    uint64_t key;
    void *object;
    void (*release)(void *object);
};

static struct KernelSnapshotObject **objects_head(KernelSnapshotRestore *restore) {
    return restore->shared_objects ? restore->shared_objects : &restore->objects;
}

void *kernel_snapshot_object(KernelSnapshotRestore *restore, uint64_t key) {
    for (struct KernelSnapshotObject *entry = *objects_head(restore); entry; entry = entry->next)
        if (entry->key == key) return entry->object;
    return NULL;
}

int kernel_snapshot_keep(KernelSnapshotRestore *restore, uint64_t key, void *object, void (*release)(void *object)) {
    struct KernelSnapshotObject *entry = malloc(sizeof(*entry));
    if (!entry) return -LINUX_ENOMEM;
    struct KernelSnapshotObject **head = objects_head(restore);
    *entry = (struct KernelSnapshotObject){*head, key, object, release};
    *head = entry;
    return 0;
}

void kernel_snapshot_drop(KernelSnapshotRestore *restore, uint64_t key) {
    struct KernelSnapshotObject **link = objects_head(restore);
    while (*link && (*link)->key != key) link = &(*link)->next;
    if (!*link) return;
    struct KernelSnapshotObject *entry = *link;
    *link = entry->next;
    if (entry->release) entry->release(entry->object);
    free(entry);
}

int kernel_snapshot_threads_add(KernelSnapshotRestoredThreads *list, void *thread,
                                const KernelSnapshotThreadRecord *record) {
    KernelSnapshotRestoredThread *threads = realloc(list->threads, (list->count + 1) * sizeof(*threads));
    if (!threads) return -LINUX_ENOMEM;
    list->threads = threads;
    unsigned char *regs = malloc(record->regs_size ? record->regs_size : 1);
    if (!regs) return -LINUX_ENOMEM;
    memcpy(regs, record->regs, record->regs_size);
    threads[list->count++] = (KernelSnapshotRestoredThread){thread, regs, record->regs_size, record->gs_base};
    return 0;
}

void kernel_snapshot_threads_release(KernelSnapshotRestoredThreads *list) {
    for (size_t i = 0; i < list->count; ++i) free(list->threads[i].regs);
    free(list->threads);
    *list = (KernelSnapshotRestoredThreads){0};
}

void kernel_snapshot_objects_release(struct KernelSnapshotObject **objects) {
    if (!objects) return;
    while (*objects) {
        struct KernelSnapshotObject *entry = *objects;
        *objects = entry->next;
        if (entry->release) entry->release(entry->object);
        free(entry);
    }
}

void kernel_snapshot_restore_release(KernelSnapshotRestore *restore) {
    kernel_snapshot_objects_release(&restore->objects);
}

// What a restore keeps while it reads: the descriptions made so far, with their records for the
// second pass (KernelSnapshotFileKind.link), and the mappings, whose protection comes last.
typedef struct {
    GuestFileDescription *file;
    const KernelSnapshotFileKind *kind;
    uint32_t version;      // its record's
    SnapshotReader record; // after the kind id
    unsigned char *owned_record; // streamed section held until the second pass
    KernelHeldLock *locks; // what it held (SNAPSHOT_FILE_LOCK), taken again once every file is in
    size_t lock_count;
} RestoredFile;

typedef struct {
    RestoredFile *files;
    size_t file_count, file_capacity;
    GuestRegion *regions;
    size_t region_count, region_capacity;
    // The run of shared mappings that one host mapping holds (restore_region): it is mapped up to
    // `shared_end`, and its next region may start at `shared_next`. Within it, the gaps between
    // its regions, which go once every region is in (finish_memory). The run is one object of
    // shared anonymous memory (core/instance/object.h), from `shared_start` on.
    uint64_t shared_start, shared_end, shared_next;
    KernelObjectId shared_object;
    uint64_t (*gaps)[2];
    size_t gap_count, gap_capacity;
    const SnapshotReader *stream; // the stream, read ahead to find a run's end
    int header; // it has been read
    bool camera_held;
    KernelTmpFs **tmpfs; // the tmpfs the snapshot filled, to finish (kernel_tmpfs_snapshot_finish)
    size_t tmpfs_count, tmpfs_capacity;
    char comm[16]; // the process's name (its first thread's), for threads the process table does not name
    // The mounts (by their index in the mount table) whose file system is another than the
    // snapshot's: a host directory bound anew (restore_mount), such as the same directory as
    // another host sees it. Their files' device and inode numbers are another file system's.
    // Zero-drain incremental base snapshot references (SNAPSHOT_BASE_REF / SNAPSHOT_PAGE_REF).
    uint8_t base_lazy_index[SNAPSHOT_LAZY_MAX_BASES];
    struct {
        int active;
        SnapshotSource source;
        void *handle;
        void (*close)(void *handle);
    } eager_bases[SNAPSHOT_LAZY_MAX_BASES];
    bool pinned_root;
    bool rebound[KERNEL_MOUNT_MAX];
    char root_path[KERNEL_PATH_MAX]; // deferred chroot path, applied after all files are reopened
    uint64_t nofile_hard; // the LIMITS section's hard RLIMIT_NOFILE (0 is a limit), where has_limits
    bool has_limits;      // there was a LIMITS section (finish_nofile)
    LazyTocEntry *lazy_toc;
    size_t lazy_toc_count;
    KernelTask **tasks;
    size_t task_count, task_capacity;
} RestoreState;

static int grow(void **array, size_t *capacity, size_t count, size_t element) {
    if (count < *capacity) return 0;
    size_t next = *capacity ? *capacity * 2 : 16;
    void *grown = realloc(*array, next * element);
    if (!grown) return -LINUX_ENOMEM;
    *array = grown;
    *capacity = next;
    return 0;
}

static int restore_header(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    state->header = 1;
    uint16_t machine = snapshot_get_u16(in);
    uint32_t page_size = snapshot_get_u32(in);
    int unknown = get_cpu(in, version, &restore->cpu);
    int enforced = snapshot_get_u8(in) != 0;
    if (in->error) return FAIL(restore, in->error, "the snapshot's header is damaged");
    if (unknown) return FAIL(restore, unknown, "the guest's CPU model has features this worker does not know");
    if (machine != (uint16_t)restore->process->machine)
        return FAIL(restore, -LINUX_ENOEXEC, "the snapshot is of another guest architecture");
    if (page_size != restore->memory->memory->page_size)
        return FAIL(restore, -LINUX_EINVAL, "the snapshot's guest page size is %u bytes, this worker's %zu", page_size,
                    restore->memory->memory->page_size);
    // Darwin images run with unenforced host ISA (fixed_native.c); normalize baseline on restore
    // so snapshots saved with a named baseline + enforced=0 match guest_isa_restore().
    if (!enforced && restore->process && restore->process->instance && restore->process->instance->processes &&
        restore->process->instance->processes->records &&
        (restore->process->instance->processes->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT))
        restore->cpu.baseline = GUEST_CPU_HOST;
    GuestCpuShortfall shortfall = {0};
    const char *message =
        guest_isa_restore(&restore->cpu, enforced, restore->host_cpu, restore->translator, &restore->isa, &shortfall);
    if (message)
        return FAIL(restore, -LINUX_ENOTSUP, "the guest cannot run on this CPU: %s%s%s%s", message,
                    shortfall.fatal ? ": " : "", shortfall.fatal ? shortfall.fatal : "",
                    // What a snapshot more hosts restore is taken from: a lower named baseline.
                    // x86-64-v2 is what the browser page runs (it has no AVX).
                    restore->cpu.machine == GUEST_X86_64 && restore->cpu.baseline != GUEST_CPU_HOST
                        ? " (a snapshot of a guest run with a lower baseline, such as --cpu x86-64-v2, restores on more "
                          "hosts)"
                        : "");
    // Its signal frames, the ones on its stacks now among them, are laid out as on the CPU it was
    // shown, which a named baseline fixes whatever the host (abi/signal_layout.h).
    if (kernel_signal_set_cpu(restore->process, &restore->cpu))
        return FAIL(restore, -LINUX_ENOTSUP, "the guest's CPU model has signal frames this worker cannot lay out");
    return 0;
}

// The guest's monotonic clock goes on from where the snapshot left it, and that is the instance's
// (core/task/clock.h, kernel_clock_restore).
static int restore_clock(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)state, (void)version;
    int64_t guest = (int64_t)snapshot_get_u64(in);
    if (in->error) return FAIL(restore, in->error, "the snapshot's clock is damaged");
    KernelProcess *process = restore->process;
    kernel_clock_restore(process && process->instance ? process->instance->clock : NULL, guest);
    (void)snapshot_get_u64(in); // the realtime then, for the reader's information
    if (in->position < in->size) {
        // A writer that recorded the wall clock: it is the instance's again, as far from the host's
        // as the guest set it (an older one's had never been set).
        int64_t realtime_offset = (int64_t)snapshot_get_u64(in), rtc_offset = (int64_t)snapshot_get_u64(in);
        int32_t minuteswest = (int32_t)snapshot_get_u32(in), dsttime = (int32_t)snapshot_get_u32(in);
        uint8_t tz_set = snapshot_get_u8(in);
        if (in->error) return FAIL(restore, in->error, "the snapshot's wall clock is damaged");
        KernelClockWall *wall = kernel_clock_wall();
        atomic_store(&wall->realtime_offset, realtime_offset);
        atomic_store(&wall->rtc_offset, rtc_offset);
        atomic_store(&wall->tz_minuteswest, minuteswest);
        atomic_store(&wall->tz_dsttime, dsttime);
        atomic_store(&wall->tz_set, tz_set != 0);
        atomic_fetch_add(&wall->generation, 1);
    }
    return 0;
}

static uint64_t granule_up(uint64_t address) { return (address + MM_GRANULE - 1) & ~(MM_GRANULE - 1); }

// Where the run of shared mappings that starts with one ending at `end` ends: the regions that
// follow it in the stream (with their pages between them) while each is shared and starts in a
// granule the run touches. One shared mapping that the guest split (mprotect, munmap of a page in
// its middle) is several regions in the same granules, which a host that maps shared memory a
// granule at a time (host/win32/memory.h) can only map again as one; for a single process, that the
// pieces share one object or not makes no difference.
static uint64_t shared_run_end(const SnapshotReader *stream, uint64_t end) {
    if (!stream) return end;
    SnapshotReader ahead = *stream, in;
    uint32_t type, flags;
    while (snapshot_next(&ahead, &type, &flags, &in) > 0) {
        if (type == SNAPSHOT_PAGES || type == SNAPSHOT_PAGES_COMPRESSED || type == SNAPSHOT_PACK_PAGES) continue;
        if (type != SNAPSHOT_REGION) break;
        uint64_t start = snapshot_get_u64(&in), size = snapshot_get_u64(&in);
        uint32_t permissions = snapshot_get_u32(&in);
        int stack = snapshot_get_u8(&in) != 0;
        if (in.error || stack || in.position < in.size || !(permissions & GUEST_SHARED) || start < end || start >= granule_up(end) ||
            size > UINT64_MAX - start)
            break;
        end = start + size;
    }
    return end;
}

// A shared mapping of a tmpfs file (after the fields of every region: kind 1, then the mount's
// name, the inode, the offset), mapped as the file's again, from its restored tmpfs.
static int restore_object_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                                 GuestRegion region, uint8_t kind) {
    char name[KERNEL_TMPFS_MOUNT_NAME];
    snapshot_get_string(in, name, sizeof(name));
    uint64_t ino = snapshot_get_u64(in), offset = snapshot_get_u64(in);
    if (in->error || kind != REGION_TMPFS_FILE || offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a mapping of the snapshot is damaged");
    int shared = (region.permissions & GUEST_SHARED) != 0;
    KernelTmpFs *fs = kernel_snapshot_tmpfs_named(restore->files, name);
    if (!fs) return FAIL(restore, -LINUX_ENODEV, "the snapshot maps a file of the tmpfs %s, which is not mounted here", name);
    MmSource source = {.writable = 1};
    uint64_t identity;
    int error = kernel_tmpfs_node_object(fs, ino, offset + region.size, &source.host_file, &source.length, &identity);
    if (error) return FAIL(restore, error, "the snapshot maps a file of the tmpfs %s that it does not hold", name);
    source.object = kernel_object_tmpfs_key(identity);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    region.offset = offset;
    if (memory->objects && (error = kernel_object_get(memory->objects, &source.object, &region.object)))
        return FAIL(restore, error, "cannot keep the tmpfs file the snapshot maps");
    error = space->host->map(space, region.start.value, region.size, GUEST_READ | GUEST_WRITE,
                             shared ? MM_SHARED : 0, &source, offset);
    if (!error) error = mm_record_map_object(memory, region.start.value, region.size, region.permissions, region.object,
                                             region.offset);
    if (error) {
        kernel_objects_unlisted(memory, region.object);
        return FAIL(restore, error, "cannot map the tmpfs file at 0x%llx on this host", (unsigned long long)region.start.value);
    }
    kernel_tmpfs_note_mapping(fs, ino, region.object);
    if ((error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion))))
        return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

static int restore_path_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                               GuestRegion region) {
    char path[KERNEL_PATH_MAX];
    snapshot_get_string(in, path, sizeof(path));
    region.offset = snapshot_get_u64(in);
    uint64_t dev = snapshot_get_u64(in), ino = snapshot_get_u64(in), size = snapshot_get_u64(in);
    unsigned char saved_digest[SHA256_DIGEST_BYTES], digest[SHA256_DIGEST_BYTES];
    snapshot_get_bytes(in, saved_digest, sizeof(saved_digest));
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || path[0] != '/' || region.offset % memory->page_size ||
        region.offset > UINT64_MAX - region.size || size > INT64_MAX ||
        (region.permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_SHARED ||
        (region.permissions & (GUEST_WRITE | GUEST_SHARED_NO_WRITE)) == (GUEST_WRITE | GUEST_SHARED_NO_WRITE))
        return FAIL(restore, -LINUX_EINVAL, "a shared file mapping in the snapshot is damaged");
    if (!restore->mapped_file_handle) return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot reopen a shared file mapping");
    int read_only = !!(region.permissions & GUEST_SHARED_NO_WRITE);
    GuestFileDescription *description;
    int error = kernel_files_open(restore->files, path, (read_only ? KOPEN_RDONLY : KOPEN_RDWR) | KOPEN_NONBLOCK,
                                  &description);
    if (error) return FAIL(restore, error, "cannot reopen mapped file %s", path);
    const GuestFdResource *file = guest_file_resource(description);
    KernelStat status;
    if (!file->ops->stat || (error = file->ops->stat(file->metadata, &status)) ||
        (status.mode & STAT_TYPE) != 0100000 || status.dev != dev || status.ino != ino ||
        status.size < 0 || (uint64_t)status.size != size ||
        mapped_file_digest(file, size, region.offset, region.size, digest) ||
        memcmp(saved_digest, digest, sizeof(digest))) {
        guest_file_release(description);
        return FAIL(restore, -LINUX_ESTALE, "mapped file %s changed since capture", path);
    }
    MmSource source = {.writable = !read_only, .shared_no_write = read_only,
                       .object = kernel_object_host_file_key(&status)};
    if (!error && memory->objects) error = kernel_object_get(memory->objects, &source.object, &region.object);
    if (!error) {
        source.host_file = restore->mapped_file_handle(file, region.object);
        if (source.host_file < 0) error = (int)source.host_file;
    }
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                        mm_host_access(region.permissions), MM_SHARED, &source, region.offset);
    guest_file_release(description);
    if (!error) error = mm_record_map_object(memory, region.start.value, region.size, region.permissions,
                                             region.object, region.offset);
    if (error) {
        kernel_objects_unlisted(memory, region.object);
        return FAIL(restore, error, "cannot map %s back at 0x%llx", path, (unsigned long long)region.start.value);
    }
    error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion));
    if (error) return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

// An attach of a version 0 snapshot (restore_sysv): its segment's file, now a tmpfs file, by where
// the attach was.
static int restore_sysv_region(KernelSnapshotRestore *restore, RestoreState *state, GuestRegion region) {
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    unsigned shared = GUEST_SYSV_SHARED | GUEST_SHARED | GUEST_ANONYMOUS;
    if ((region.permissions & shared) != (GUEST_SYSV_SHARED | GUEST_SHARED) ||
        (region.permissions & (GUEST_WRITE | GUEST_SHARED_NO_WRITE)) == (GUEST_WRITE | GUEST_SHARED_NO_WRITE))
        return FAIL(restore, -LINUX_EINVAL, "a System V shared mapping is damaged");
    region.permissions &= ~(unsigned)GUEST_SYSV_SHARED;
    MmSource source;
    int error = kernel_sysv_snapshot_legacy_source(restore->process->instance, &region, &source, &region.offset);
    if (error) return FAIL(restore, error, "the snapshot's System V attachment was not restored");
    if (memory->objects) error = kernel_object_get(memory->objects, &source.object, &region.object);
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                         mm_host_access(region.permissions), MM_SHARED, &source, region.offset);
    if (!error) error = mm_record_map_object(memory, region.start.value, region.size, region.permissions,
                                             region.object, region.offset);
    if (error) {
        kernel_objects_unlisted(memory, region.object);
        return FAIL(restore, error, "cannot restore the System V shared mapping");
    }
    kernel_sysv_snapshot_legacy_attached(restore->process->instance, &region);
    error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion));
    if (error) return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

static int restore_ro_file_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                                  GuestRegion region) {
    char path[sizeof(((DarwinCacheBacking *)0)->path)];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t file_offset = snapshot_get_u64(in);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || path[0] != '/' || file_offset % memory->page_size || file_offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a read-only file mapping in the snapshot is damaged");
    if (!restore->mapped_file_handle)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot reopen a read-only file mapping");
    GuestFileDescription *description = NULL;
    int error = kernel_files_open(restore->files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return FAIL(restore, error, "cannot reopen read-only mapped file %s", path);
    const GuestFdResource *file = guest_file_resource(description);
    MmSource source = {.writable = 0, .shared_no_write = 1};
    source.host_file = restore->mapped_file_handle(file, (KernelObjectId){0, 0});
    if (source.host_file < 0) error = (int)source.host_file;
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                         mm_host_access(region.permissions), 0, &source, file_offset);
    guest_file_release(description);
    if (!error) error = mm_record_map(memory, region.start.value, region.size, region.permissions);
    if (error) return FAIL(restore, error, "cannot map %s back at 0x%llx", path, (unsigned long long)region.start.value);
    DarwinCacheBacking *b = restore->process ? kernel_darwin_cache_backing_new(restore->process) : NULL;
    if (b) {
        b->guest_start = region.start.value;
        b->size = region.size;
        b->file_offset = file_offset;
        snprintf(b->path, sizeof(b->path), "%.*s", (int)sizeof(b->path) - 1, path);
    }
    error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion));
    if (error) return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

typedef struct {
    const GuestMemory *memory;
    uint64_t start;
} RebaseGuestCtx;

static unsigned char *rebase_guest_page_at(void *ctx, uint64_t byte_offset) {
    const RebaseGuestCtx *rc = ctx;
    return (unsigned char *)guest_memory_data(rc->memory, rc->start + byte_offset);
}

static int restore_ro_file_rebased_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                                          GuestRegion region, int writable) {
    if (!restore->darwin) return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore a Darwin cache");
    char path[sizeof(((DarwinCacheBacking *)0)->path)], slide_path[sizeof(((DarwinCacheBacking *)0)->slide_info_path)];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t file_offset = snapshot_get_u64(in);
    snapshot_get_string(in, slide_path, sizeof(slide_path));
    uint64_t slide_offset = snapshot_get_u64(in);
    uint64_t slide_size = snapshot_get_u64(in);
    uint64_t cache_first = snapshot_get_u64(in);
    uint64_t cache_guest_base = snapshot_get_u64(in);
    uint64_t cache_span = snapshot_get_u64(in);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || path[0] != '/' || (!writable && !slide_size) || (slide_size && slide_path[0] != '/') ||
        slide_size > (64u << 20) || file_offset % memory->page_size || file_offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a rebased file mapping in the snapshot is damaged");
    if (!restore->mapped_file_handle)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot reopen a file mapping");
    GuestFileDescription *description = NULL;
    int error = kernel_files_open(restore->files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return FAIL(restore, error, "cannot reopen mapped file %s", path);
    const GuestFdResource *file = guest_file_resource(description);
    MmSource source = {.writable = 0, .shared_no_write = 1};
    source.host_file = restore->mapped_file_handle(file, (KernelObjectId){0, 0});
    if (source.host_file < 0) error = (int)source.host_file;
    // Map RW first so we can apply v5 slide rebase in place (and overlay dirty pages if writable).
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                         GUEST_READ | GUEST_WRITE, 0, &source, file_offset);
    guest_file_release(description);
    if (error) return FAIL(restore, error, "cannot map %s back at 0x%llx", path, (unsigned long long)region.start.value);

    if (slide_size) {
        unsigned char *info_buf = malloc((size_t)slide_size);
        if (!info_buf) return FAIL(restore, -LINUX_ENOMEM, "out of memory reading slide info");
        GuestFileDescription *info_desc = NULL;
        error = kernel_files_open(restore->files, slide_path, KOPEN_RDONLY | KOPEN_NONBLOCK, &info_desc);
        if (!error) {
            const GuestFdResource *info_file = guest_file_resource(info_desc);
            size_t done = 0;
            while (done < (size_t)slide_size) {
                int64_t got = info_file->ops && info_file->ops->pread
                                  ? info_file->ops->pread(info_file->metadata, info_buf + done,
                                                          (size_t)slide_size - done, (int64_t)(slide_offset + done))
                                  : -LINUX_EIO;
                if (got <= 0) {
                    error = got < 0 ? (int)got : -LINUX_EIO;
                    break;
                }
                done += (size_t)got;
            }
            guest_file_release(info_desc);
        }
        if (!error) {
            RebaseGuestCtx rctx = {.memory = memory, .start = region.start.value};
            error = restore->darwin->rebase_pages(rebase_guest_page_at, &rctx, (size_t)region.size,
                                                 info_buf, (size_t)slide_size,
                                                 cache_first, (uintptr_t)cache_guest_base, cache_span,
                                                 snapshot_identity_sign);
        }
        free(info_buf);
    }
    if (!error && !writable)
        error = space->host->protect(space, region.start.value, region.size, mm_host_access(region.permissions));
    if (!error) error = mm_record_map(memory, region.start.value, region.size, region.permissions);
    if (error) return FAIL(restore, error, "cannot rebase %s at 0x%llx", path, (unsigned long long)region.start.value);
    DarwinCacheBacking *b = restore->process ? kernel_darwin_cache_backing_new(restore->process) : NULL;
    if (b) {
        memset(b, 0, sizeof(*b));
        b->guest_start = region.start.value;
        b->size = region.size;
        b->file_offset = file_offset;
        b->slide_info_offset = slide_offset;
        b->slide_info_size = slide_size;
        b->cache_first = cache_first;
        b->cache_guest_base = cache_guest_base;
        b->cache_span = cache_span;
        b->writable = (uint8_t)(writable ? 1 : 0);
        snprintf(b->path, sizeof(b->path), "%.*s", (int)sizeof(b->path) - 1, path);
        snprintf(b->slide_info_path, sizeof(b->slide_info_path), "%.*s", (int)sizeof(b->slide_info_path) - 1, slide_path);
    }
    error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion));
    if (error) return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

static int restore_darwin_backing_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                                         GuestRegion region) {
    uint32_t old_index = snapshot_get_u32(in);
    uint32_t old_gen = snapshot_get_u32(in);
    uint64_t offset = snapshot_get_u64(in);
    Instance *inst = restore->process ? restore->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (in->error || !(region.permissions & GUEST_SHARED) || offset > UINT64_MAX - region.size ||
        !inst || !inst->fetch_handle || !coord)
        return FAIL(restore, -LINUX_EINVAL, "a Darwin shared backing mapping in the snapshot is damaged");
    const KernelSnapshotDarwinBacking *found = snapshot_coord_find_darwin_backing(coord, old_index, old_gen);
    if (!found || offset > found->size || region.size > found->size - offset)
        return FAIL(restore, -LINUX_EINVAL, "the snapshot references an unknown Darwin shared backing (%u:%u)",
                    old_index, old_gen);
    int64_t fd = -1;
    int error = inst->fetch_handle(inst, found->handle_id, 0, &fd);
    if (error || fd < 0)
        return FAIL(restore, error ? error : -LINUX_EIO, "cannot fetch restored Darwin shared backing");
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    int read_only = !!(region.permissions & GUEST_SHARED_NO_WRITE);
    MmSource source = {
        .host_file = fd,
        .writable = !read_only,
        .shared_no_write = read_only,
        .length = found->size,
        .object = {.kind = found->kind, .key = {(uint64_t)found->handle_id, found->size}},
    };
    region.offset = offset;
    if (memory->objects) error = kernel_object_get(memory->objects, &source.object, &region.object);
    if (!error)
        error = space->host->map(space, region.start.value, region.size,
                                 mm_host_access(region.permissions), MM_SHARED, &source, offset);
    host_memory_close(fd);
    if (!error)
        error = mm_record_map_object(memory, region.start.value, region.size, region.permissions,
                                     region.object, region.offset);
    if (error) {
        kernel_objects_unlisted(memory, region.object);
        return FAIL(restore, error, "cannot map Darwin shared backing at 0x%llx",
                    (unsigned long long)region.start.value);
    }
    if ((error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion))))
        return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

static int restore_gpu_backing_region(KernelSnapshotRestore *restore, RestoreState *state, SnapshotReader *in,
                                      GuestRegion region) {
    uint32_t res_id = snapshot_get_u32(in);
    uint64_t offset = snapshot_get_u64(in);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || !res_id || offset % memory->page_size || offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a GPU backing mapping in the snapshot is damaged");
    int error = 0;
    KernelGpu *gpu = (restore->process && restore->process->instance &&
                      kernel_gpu_online(restore->process->instance->gpu))
                         ? restore->process->instance->gpu : NULL;
    int64_t handle = -1;
    if (gpu && kernel_gpu_restore_backing(gpu, res_id, offset + region.size, &handle) == 0 && handle >= 0) {
        MmSource source = {
            .host_file = handle,
            .writable = 1,
            .length = offset + region.size,
            .object = kernel_object_tmpfs_key((UINT64_C(0xfffe) << 48) | res_id),
        };
        region.offset = offset;
        if (memory->objects) error = kernel_object_get(memory->objects, &source.object, &region.object);
        if (!error)
            error = space->host->map(space, region.start.value, region.size,
                                     mm_host_access(region.permissions), MM_SHARED, &source, offset);
        if (!error)
            error = mm_record_map_object(memory, region.start.value, region.size, region.permissions,
                                         region.object, offset);
    } else {
        region.permissions = (region.permissions & ~GUEST_SHARED) | GUEST_ANONYMOUS;
        region.object = (KernelObjectId){0, 0};
        error = space->host->map(space, region.start.value, region.size, GUEST_READ | GUEST_WRITE, 0, NULL, 0);
        if (!error) error = mm_record_map(memory, region.start.value, region.size, region.permissions);
    }
    if (error) return FAIL(restore, error, "cannot restore GPU backing mapping at 0x%llx", (unsigned long long)region.start.value);
    if ((error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion))))
        return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

static int restore_region(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    GuestRegion region = {0};
    // One field at a time: the stream's order.
    region.start.value = snapshot_get_u64(in);
    region.size = snapshot_get_u64(in);
    region.permissions = snapshot_get_u32(in) & ~(uint32_t)GUEST_FILE_PAGES; // the restore's own (guest.h)
    int stack = snapshot_get_u8(in) != 0;
    const MmSpace *space = restore->memory;
    size_t page = space->memory->page_size;
    if (in->error || !region.size || (region.start.value | region.size) % page)
        return FAIL(restore, -LINUX_EINVAL, "a mapping of the snapshot is damaged");
    // A snapshot records guest addresses: it restores where this worker's guest address space holds
    // them (a guest window of another size or kind, macOS's checkpoint reservation, may not).
    if (region.start.value < space->low || region.start.value >= space->high ||
        region.size > space->high - region.start.value)
        return FAIL(restore, -LINUX_EINVAL,
                    "a mapping of the snapshot lies outside the guest's window: 0x%llx (%llu bytes), where this "
                    "worker's guest addresses are [0x%llx, 0x%llx)", (unsigned long long)region.start.value,
                    (unsigned long long)region.size, (unsigned long long)space->low, (unsigned long long)space->high);
    // What the region maps, where the record goes on (REGION_*): absent in older snapshots.
    uint8_t kind = in->position < in->size ? snapshot_get_u8(in) : REGION_MEMORY;
    if ((region.permissions & GUEST_IMAGE_COPY) &&
        (stack || kind != REGION_MEMORY ||
         (region.permissions & (GUEST_SHARED | GUEST_SHARED_NO_WRITE | GUEST_WRITE | GUEST_ANONYMOUS)) !=
             (GUEST_SHARED | GUEST_SHARED_NO_WRITE)))
        return FAIL(restore, -LINUX_EINVAL, "invalid immutable image mapping");
    if (!stack && kind == REGION_PATH_FILE) return restore_path_region(restore, state, in, region);
    if (!stack && kind == REGION_RO_FILE) return restore_ro_file_region(restore, state, in, region);
    if (!stack && kind == REGION_RO_FILE_REBASED) return restore_ro_file_rebased_region(restore, state, in, region, 0);
    if (!stack && kind == REGION_RW_FILE_REBASED) return restore_ro_file_rebased_region(restore, state, in, region, 1);
    if (!stack && kind == REGION_DARWIN_BACKING) return restore_darwin_backing_region(restore, state, in, region);
    if (!stack && kind == REGION_GPU_BACKING) return restore_gpu_backing_region(restore, state, in, region);
    if (!stack && kind == REGION_SYSV_SHM) return restore_sysv_region(restore, state, region);
    if (!stack && kind != REGION_MEMORY) return restore_object_region(restore, state, in, region, kind);
    // Filled read-write first (unless PROT_NONE guard reservation, which stays unbacked);
    // its own protection comes once every page is in (finish_memory).
    uint64_t start = region.start.value, end = start + region.size;
    int shared = !stack && (region.permissions & GUEST_SHARED), error = 0;
    unsigned init_access = (region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))
                               ? (GUEST_READ | GUEST_WRITE) : 0;
    GuestMemory *memory = space->memory;
    if (shared && start >= state->shared_next && start < state->shared_end && end <= state->shared_end) {
        if (start > state->shared_next) {
            if ((error = grow((void **)&state->gaps, &state->gap_capacity, state->gap_count, sizeof(*state->gaps))))
                return FAIL(restore, error, "out of memory");
            state->gaps[state->gap_count][0] = state->shared_next;
            state->gaps[state->gap_count++][1] = start;
        }
    } else {
        if (shared) end = state->stream ? shared_run_end(state->stream, end) : end;
        error = space->host->map(space, start, end - start, init_access, shared ? MM_SHARED : 0, NULL, 0);
        if (error)
            return FAIL(restore, error, "cannot map guest memory at 0x%llx (%llu bytes) on this host: %s",
                        (unsigned long long)start, (unsigned long long)(end - start),
                        error == -LINUX_EEXIST || error == -LINUX_EINVAL
                            ? "its address is taken, or this host cannot place it there" : "out of memory");
        if (shared) {
            state->shared_start = start;
            state->shared_end = end;
            state->shared_object = (KernelObjectId){0, 0};
            KernelObjectKey anonymous = {.kind = KERNEL_OBJECT_ANONYMOUS};
            // REGION_MEMORY carries copied image bytes inline. A read-only
            // image has no object ID on the source. Inventing one here would
            // reclassify it as an external file on the next snapshot.
            if (!(region.permissions & GUEST_IMAGE_COPY) && memory->objects &&
                (error = kernel_object_get(memory->objects, &anonymous, &state->shared_object)))
                return FAIL(restore, error, "cannot keep the shared memory at 0x%llx", (unsigned long long)start);
        }
    }
    if (shared) state->shared_next = region.start.value + region.size;
    if (stack) {
        memory->stack = region;
    } else if ((error = shared ? mm_record_map_object(memory, start, region.size, region.permissions, state->shared_object,
                                                      start - state->shared_start)
                               : mm_record_map(memory, start, region.size, region.permissions))) {
        if (shared) kernel_objects_unlisted(memory, state->shared_object);
        return FAIL(restore, error, "cannot record a mapping");
    }
    if ((error = grow((void **)&state->regions, &state->region_capacity, state->region_count, sizeof(GuestRegion))))
        return FAIL(restore, error, "out of memory");
    state->regions[state->region_count++] = region;
    return 0;
}

// Whether [start, start + length) lies in the region. The offset into it is checked before the
// length is set against what is left: a start past the region's end would make that wrap and pass.
static int region_holds(GuestRegion region, uint64_t start, uint64_t length) {
    if (start < region.start.value) return 0;
    uint64_t offset = start - region.start.value;
    return offset <= region.size && length <= region.size - offset;
}

// The bytes of a mapping that allows no access (put_pages_tier_delta: a reservation used and made
// PROT_NONE again) are written while their run allows reading and writing, and never lazily: a fault
// there is the guest's own. finish_memory takes the access back; the host keeps the pages, as Linux
// does (a host without an MMU: in its tables, inaccessible). 0 for a mapping that allows access.
static int open_inaccessible(KernelSnapshotRestore *restore, GuestRegion region, uint64_t start, uint64_t size) {
    if (!inaccessible(region)) return 0;
    const MmSpace *space = restore->memory;
    int error = space->host->protect(space, start, size, GUEST_READ | GUEST_WRITE);
    return error ? FAIL(restore, error, "cannot open the inaccessible memory at 0x%llx for its bytes",
                        (unsigned long long)start) : 0;
}

// A later record can overlap previously installed pack bytes. Lazy fills
// are excluded separately before the pager is armed.
static void forget_origin(KernelSnapshotRestore *restore, uint64_t start, uint64_t size) {
    const MmSpace *space = restore->memory;
    if (space->host->forget_pack) space->host->forget_pack(space, start, size);
}

static int restore_pack_pages(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version,
                              SnapshotReader *in) {
    (void)version;
    uint64_t start = snapshot_get_u64(in), offset = snapshot_get_u64(in), length = snapshot_get_u64(in);
    GuestMemory *memory = restore->memory->memory;
    const Instance *instance = restore->process->instance;
    const KernelImageFs *image = instance ? instance->root_image : NULL;
    if (in->error || snapshot_more(in) || !state->pinned_root || !image || !image->pinned ||
        !image->source.bytes || !length || start % memory->page_size || length % memory->page_size ||
        offset > image->size || length > image->size - offset)
        return FAIL(restore, -LINUX_EINVAL, "invalid pinned pack page reference");
    for (size_t i = 0; i < state->region_count; ++i) {
        GuestRegion region = state->regions[i];
        if (start < region.start.value || length > region.size || start - region.start.value > region.size - length)
            continue;
        // MADV_WIPEONFORK regions stay zeroed on restore so cloned snapshots reseed user-space PRNGs.
        if (region.permissions & GUEST_WIPEONFORK) return 0;
        int error = open_inaccessible(restore, region, start, length);
        if (error) return error;
        forget_origin(restore, start, length);
        guest_memory_write(memory, start, image->source.bytes + offset, (size_t)length);
        const MmSpace *space = restore->memory;
        if (!(region.permissions & (GUEST_WRITE | GUEST_SHARED)) && space->host->remember_pack &&
            space->host->forget_pack)
            space->host->remember_pack(space, image->source.bytes, start, length, offset);
        return 0;
    }
    return FAIL(restore, -LINUX_EINVAL, "pack pages outside restored memory");
}

static int restore_pages(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    uint64_t start = snapshot_get_u64(in);
    size_t page = restore->memory->memory->page_size;
    size_t bytes = in->size - in->position;
    if (in->error || bytes % page) return FAIL(restore, -LINUX_EINVAL, "the snapshot's memory is damaged");
    // The run lies in a mapping that the snapshot restored before it.
    for (size_t i = 0; i < state->region_count; ++i) {
        GuestRegion region = state->regions[i];
        if (region_holds(region, start, bytes)) {
            // MADV_WIPEONFORK regions stay zeroed on restore so cloned snapshots reseed user-space PRNGs.
            if (region.permissions & GUEST_WIPEONFORK) return 0;
            if (restore->lazy && !inaccessible(region)) {
                uint64_t payload_offset = restore->source_base +
                    (uint64_t)((in->data + in->position) - state->stream->data);
                int shared = (region.permissions & GUEST_SHARED) != 0;
                int err = snapshot_lazy_add(restore->lazy, start, bytes, payload_offset, bytes,
                                            SNAPSHOT_LAZY_CODEC_RAW, shared, NULL);
                if (err) return FAIL(restore, err, "cannot register lazy snapshot memory at 0x%llx",
                                     (unsigned long long)start);
                return 0;
            }
            int error = open_inaccessible(restore, region, start, bytes);
            if (error) return error;
            forget_origin(restore, start, bytes);
            guest_memory_write(restore->memory->memory, start, snapshot_get_view(in, bytes), bytes);
            return 0;
        }
    }
    return FAIL(restore, -LINUX_EINVAL, "the snapshot has memory at 0x%llx outside its mappings",
                (unsigned long long)start);
}

static int restore_pages_compressed(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version,
                                    SnapshotReader *in) {
    (void)version;
    uint64_t start = snapshot_get_u64(in);
    uint32_t raw_len = snapshot_get_u32(in);
    uint8_t codec = snapshot_get_u8(in);
    (void)snapshot_get_u8(in);
    (void)snapshot_get_u8(in);
    (void)snapshot_get_u8(in);
    size_t page = restore->memory->memory->page_size;
    size_t comp_len = in->size - in->position;
    if (in->error || !raw_len || (raw_len % page) || !comp_len)
        return FAIL(restore, -LINUX_EINVAL, "the snapshot's compressed memory is damaged");
    for (size_t i = 0; i < state->region_count; ++i) {
        GuestRegion region = state->regions[i];
        if (region_holds(region, start, raw_len)) {
            // MADV_WIPEONFORK regions stay zeroed on restore so cloned snapshots reseed user-space PRNGs.
            if (region.permissions & GUEST_WIPEONFORK) return 0;
            if (restore->lazy && !inaccessible(region)) {
                uint64_t payload_offset = restore->source_base +
                    (uint64_t)((in->data + in->position) - state->stream->data);
                int shared = (region.permissions & GUEST_SHARED) != 0;
                int err = snapshot_lazy_add(restore->lazy, start, raw_len, payload_offset, comp_len,
                                            codec, shared, NULL);
                if (err) return FAIL(restore, err, "cannot register lazy compressed memory at 0x%llx",
                                     (unsigned long long)start);
                return 0;
            }
            const void *comp = snapshot_get_view(in, comp_len);
            unsigned char *buf = malloc(raw_len);
            if (!buf) return FAIL(restore, -LINUX_ENOMEM, "out of memory");
            int err = (codec == SNAPSHOT_LAZY_CODEC_LZ4)
                          ? snapshot_lz4_decompress(comp, comp_len, buf, raw_len)
                          : (codec == SNAPSHOT_LAZY_CODEC_ZSTD)
                                ? snapshot_zstd_decompress(comp, comp_len, buf, raw_len)
                                : -LINUX_ENOTSUP;
            if (!err && (err = open_inaccessible(restore, region, start, raw_len))) {
                free(buf);
                return err;
            }
            if (!err) {
                forget_origin(restore, start, raw_len);
                guest_memory_write(restore->memory->memory, start, buf, raw_len);
            }
            free(buf);
            if (err) return FAIL(restore, err, "cannot decompress snapshot memory at 0x%llx",
                                 (unsigned long long)start);
            return 0;
        }
    }
    return FAIL(restore, -LINUX_EINVAL, "the snapshot has memory at 0x%llx outside its mappings",
                (unsigned long long)start);
}

static int finish_memory(KernelSnapshotRestore *restore, const RestoreState *state) {
    const MmSpace *space = restore->memory;
    // What a run of shared mappings held between its regions was not the guest's.
    for (size_t i = 0; i < state->gap_count; ++i) {
        int error = space->host->unmap(space, state->gaps[i][0], state->gaps[i][1] - state->gaps[i][0]);
        if (error) return FAIL(restore, error, "cannot unmap guest memory at 0x%llx", (unsigned long long)state->gaps[i][0]);
    }
    for (size_t i = 0; i < state->region_count; ++i) {
        GuestRegion region = state->regions[i];
        unsigned access = region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
        if (access == (GUEST_READ | GUEST_WRITE)) continue;
        int error = space->host->protect(space, region.start.value, region.size, access);
        if (error) return FAIL(restore, error, "cannot protect guest memory at 0x%llx", (unsigned long long)region.start.value);
    }
    if (restore->lazy) {
        if (space->host->forget_pack && state->pinned_root) {
            for (size_t i = 0; i < restore->lazy->count; ++i) {
                const SnapshotLazyChunk *chunk = &restore->lazy->chunks[i];
                forget_origin(restore, chunk->start, chunk->length);
            }
        }
        space->memory->lazy = restore->lazy;
        int error = snapshot_lazy_arm_all(restore->lazy);
        if (error) return FAIL(restore, error, "cannot arm lazy snapshot memory");
        // Several threads can immediately enter the same translated code and
        // access each other's stacks, futexes and allocator state. Install
        // those pages under the restore barrier. Cold read-only data can
        // still fault in later. Only chunks with saved bytes are touched.
        if (restore->prefault_threads && state->task_count > 1) {
            for (size_t i = 0; i < state->region_count; ++i) {
                GuestRegion region = state->regions[i];
                if (!(region.permissions & (GUEST_EXEC | GUEST_WRITE))) continue;
                error = snapshot_lazy_ready(restore->lazy, region.start.value, region.size);
                if (error) return FAIL(restore, error, "cannot prepare multithreaded memory at 0x%llx",
                                       (unsigned long long)region.start.value);
            }
        }
    }
    return 0;
}

static int restore_process(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)state, (void)version;
    KernelProcess *process = restore->process;
    KernelFiles *files = restore->files;
    // The pid it had, which the process table's section gives back (restore_process_table).
    int32_t pid = (int32_t)snapshot_get_u32(in);
    if (restore->required_pid && pid != restore->required_pid)
        return FAIL(restore, -LINUX_EINVAL, "the instance reserved a different guest process ID");
    process->pid = pid;
    process->vdso_sigreturn = snapshot_get_u64(in);
    for (int signal = 0; signal < 64; ++signal) {
        LinuxSigAction *action = &process->actions[signal];
        action->handler = snapshot_get_u64(in);
        action->flags = snapshot_get_u64(in);
        action->restorer = snapshot_get_u64(in);
        action->mask = snapshot_get_u64(in);
    }
    int error = get_signal_queue(in, &process->shared_pending);
    files->fs->umask = snapshot_get_u32(in) & 0777;
    char path[KERNEL_PATH_MAX];
    snapshot_get_string(in, path, sizeof(path));
    restore->brk_start = snapshot_get_u64(in);
    restore->brk = snapshot_get_u64(in);
    snapshot_get_string(in, state->comm, sizeof(state->comm));
    char exe[KERNEL_PATH_MAX];
    snapshot_get_string(in, exe, sizeof(exe));
    uint32_t cmdline = snapshot_get_u32(in);
    const void *arguments = snapshot_get_view(in, cmdline);
    uint32_t limit = snapshot_get_u32(in);
    uint64_t vdso = 0;
    uint32_t vdso_version = 0;
    unsigned default_flags = 0;
    if (snapshot_more(in)) { // a vDSO page the writer kept
        vdso = snapshot_get_u64(in);
        vdso_version = snapshot_get_u32(in);
    }
    if (snapshot_more(in)) default_flags = snapshot_get_u32(in) & GUEST_LOCKED;
    state->root_path[0] = 0;
    if (snapshot_more(in)) snapshot_get_string(in, state->root_path, sizeof(state->root_path));
    if (error || in->error) return FAIL(restore, error ? error : in->error, "the snapshot's process record is damaged");
    if (restore->memory) restore->memory->memory->default_flags = default_flags;
    // The memory is back: a page of a version this build keeps is kept again (it is off until then).
    if (vdso && restore->memory)
        guest_vdso_clock_attach(restore->memory, &process->locks.mm, (GuestAddress){vdso}, vdso_version);
    // The host routes each signal as the guest's dispositions say.
    kernel_signal_route_all(process);
    if ((error = kernel_files_chdir(files, path)))
        return FAIL(restore, error, "the working directory %s is not there", path);
    guest_fd_set_limit(files->table, (int)limit);
    if (restore->proc && cmdline <= sizeof(restore->proc->cmdline)) {
        snprintf(restore->proc->exe_path, sizeof(restore->proc->exe_path), "%s", exe);
        memcpy(restore->proc->cmdline, arguments, cmdline);
        restore->proc->cmdline_len = cmdline;
        GuestFileDescription *program;
        if (*exe && !kernel_files_open(files, exe, KOPEN_RDONLY, &program)) {
            kernel_procfs_set_executable(restore->proc, program);
            guest_file_release(program);
        }
    }
    return 0;
}

// The instance's process table, as it was: the process keeps its pid and its threads their tids.
// Whatever form the snapshot has it in, it becomes this build's table (core/snapshot/snapshot_process_table.h),
// which then takes the place of the one the worker started with. The host gives each process and
// thread its new host identity as it starts it (kernel_ptable_set_host).
// The RLIMIT_NOFILE of restored table `saved`, the instance's and each process's, at most `here`'s
// hard limit, a soft limit at most its hard; `here` where the table has none.
static void clamp_limit(uint64_t limit[2], uint64_t hard) {
    if (limit[1] > hard) limit[1] = hard;
    if (limit[0] > limit[1]) limit[0] = limit[1];
}

static void clamp_nofile(KernelPidTable *saved, const uint64_t here[2]) {
    if (!saved->nofile_given) {
        memcpy(saved->nofile, here, sizeof(saved->nofile));
        saved->nofile_given = 1;
    }
    clamp_limit(saved->nofile, here[1]);
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (saved->records[i].state != KERNEL_PID_FREE && (saved->records[i].rlimits_set & (1u << 7)))
            clamp_limit(saved->records[i].rlimits[7], here[1]);
}

static int restore_process_table(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)state;
    KernelProcess *process = restore->process;
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return 0; // a host without one goes on with the pid it gave the process
    KernelPidTable *saved = kernel_snapshot_process_table_new(table->records);
    if (!saved) return FAIL(restore, -LINUX_ENOMEM, "out of memory");
    const char *why = "";
    int error = kernel_snapshot_get_process_table(in, version, saved, &why);
    if (!error) {
        // RLIMIT_NOFILE as this worker's caller gives it (kernel_ptable_set_nofile), or Linux's
        // defaults: what the restored processes may have at most, since this worker's host gives
        // the descriptors. The snapshot's limits above it come down to it, and a table that had
        // none (version 9 and before) takes it, as a new instance's processes would.
        uint64_t here[2];
        kernel_ptable_nofile(table, here);
        clamp_nofile(saved, here);
        kernel_snapshot_process_table_take(table->records, saved);
        // The mappings restored so far hold their objects under the pid the worker had (none yet):
        // they are the snapshot's process's.
        kernel_objects_rename_holder(restore->memory->memory->objects, table->self, process->pid);
        table->self = process->pid;
        KernelPidRecord record;
        if (kernel_ptable_get(table, process->pid, &record) || record.kind != KERNEL_PID_PROCESS)
            error = -LINUX_EINVAL, why = "the process is not in it";
        else if (restore->process_host && kernel_ptable_set_host(table, process->pid, restore->process_host, 0))
            error = -LINUX_EINVAL, why = "cannot associate the worker with its guest process";
    }
    free(saved);
    if (error) return FAIL(restore, error, "the snapshot's process table (version %u) is damaged: %s", version, why);
    return 0;
}

// The process's hard RLIMIT_NOFILE (SNAPSHOT_LIMITS), which finish_nofile gives it.
static int restore_limits(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    // 0 is a hard limit like any other (OpenSSH's preauth child sets {0, 0}).
    state->nofile_hard = snapshot_get_u64(in);
    if (in->error) return FAIL(restore, -LINUX_EINVAL, "the snapshot's resource limits are damaged");
    state->has_limits = true;
    return 0;
}

// Whether `prefix` is in the comma-separated list `remap`.
static int remapped(const char *remap, const char *prefix) {
    size_t length = strlen(prefix);
    for (const char *at = remap; at && *at;) {
        const char *end = strchr(at, ',');
        size_t item = end ? (size_t)(end - at) : strlen(at);
        if (item == length && !memcmp(at, prefix, length)) return 1;
        at = end ? end + 1 : NULL;
    }
    return 0;
}

// The instance's fake-ip names, back at their indexes: this worker's DNS setting must give the
// instance the same pools.
static int restore_dns_map(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)state, (void)version;
    const KernelDnsMapAccess *map = restore->process->instance->dns_map;
    KernelDnsMapping saved = {0}, here = {0};
    for (int i = 0; i < 2; ++i) {
        KernelDnsPool *pool = &saved.pools[i];
        pool->configured = snapshot_get_u8(in);
        pool->ipv6 = snapshot_get_u8(in);
        pool->prefix = snapshot_get_u8(in);
        snapshot_get_bytes(in, pool->base.bytes, sizeof(pool->base.bytes));
    }
    if (in->error) return FAIL(restore, -LINUX_EINVAL, "the snapshot's fake-ip names are damaged");
    // Configured here, then the same: CONFIGURE only checks a table that has pools.
    if (map->apply(map, KERNEL_DNS_MAP_POOLS, &here) || map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &saved))
        return FAIL(restore, -LINUX_ENOTSUP,
                    "the guest holds fake-ip addresses: restore it with the DNS setting it ran with (the same fake-ip pools)");
    for (;;) {
        KernelDnsMapping entry = {.index = snapshot_get_u32(in)};
        if (!entry.index || in->error) break;
        snapshot_get_string(in, entry.name, sizeof(entry.name));
        int64_t error = in->error ? -LINUX_EINVAL : map->apply(map, KERNEL_DNS_MAP_INSERT, &entry);
        if (error) return FAIL(restore, (int)error, "the snapshot's fake-ip name %s does not fit this instance's table",
                               entry.name[0] ? entry.name : "(damaged)");
    }
    if (in->error) return FAIL(restore, -LINUX_EINVAL, "the snapshot's fake-ip names are damaged");
    return 0;
}

static int restore_camera(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    unsigned char record[DEVICE_SLOT_RECORD_SIZE];
    snapshot_get_bytes(in, record, sizeof(record));
    uint64_t event_head = version ? snapshot_get_u64(in) : 0;
    if (in->error || state->camera_held || event_head == UINT64_MAX)
        return FAIL(restore, -LINUX_EINVAL, "the camera slot record is invalid");
    int error = kernel_camera_checkpoint_restore(restore->process->instance, record, sizeof(record), event_head);
    if (error) return FAIL(restore, error, "cannot restore the empty camera slot");
    state->camera_held = true;
    return 0;
}

// The mount the snapshot names must be here, of the same kind, and the same one unless it is
// bound anew (a host directory); or any file system where the restore remaps it
// (KernelSnapshotRestore.remap). One the runtime supplies with a device (KernelFsSnapshot.supplied:
// the GPU's drivers) may be missing, where the restoring instance has no such device; the
// snapshot holds no file of it.
static int restore_mount(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    char prefix[sizeof(((KernelMount *)0)->prefix)];
    unsigned flags;
    KernelFsSnapshot recorded;
    if (!snapshot_read_mount(in, version, prefix, sizeof(prefix), &flags, &recorded))
        return FAIL(restore, -LINUX_EINVAL, "invalid or unsupported mount record");
    if (recorded.pack == KERNEL_PACK_PINNED_SHA256 && restore->remap && *restore->remap)
        return FAIL(restore, -LINUX_EINVAL, "cannot remap a handoff snapshot");
    if (remapped(restore->remap, prefix)) return 0;
    const KernelFiles *files = restore->files;
    for (unsigned i = 0; i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (strcmp(mount->prefix, prefix)) continue;
        KernelFsSnapshot here = {0};
        if (!mount->ops->snapshot || mount->ops->snapshot(mount->fs, &here) || strcmp(here.kind, recorded.kind))
            return FAIL(restore, -LINUX_ENODEV, "%s is not a file system of kind %s here", prefix, recorded.kind);
        if (recorded.pack != here.pack || (recorded.pack && (flags != mount->flags || recorded.rebind)))
            return FAIL(restore, -LINUX_ENODEV, "%s pack binding differs, check --handoff and :ro", prefix);
        if (strcmp(here.identity, recorded.identity)) {
            if (!recorded.rebind && !recorded.supplied)
                return FAIL(restore, -LINUX_ENODEV, "%s is another %s file system here (%s, the snapshot's is %s)",
                            prefix, recorded.kind, here.identity, recorded.identity);
            state->rebound[i] = true;
        } else if (!strcmp(prefix, "/") && recorded.pack == KERNEL_PACK_PINNED_SHA256) {
            state->pinned_root = true;
        }
        return 0;
    }
    if (recorded.supplied) return 0;
    return FAIL(restore, -LINUX_ENODEV, "the snapshot needs a file system of kind %s at %s%s%s", recorded.kind, prefix,
                recorded.rebind ? ", bound from " : "", recorded.rebind ? recorded.identity : "");
}

static int restore_tmpfs(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    char name[KERNEL_TMPFS_MOUNT_NAME];
    kernel_tmpfs_snapshot_name(in, name, sizeof(name));
    if (in->error) return FAIL(restore, in->error, "the snapshot's tmpfs is damaged");
    KernelTmpFs *fs = kernel_snapshot_tmpfs_named(restore->files, name);
    if (!fs) {
        if (remapped(restore->remap, name)) return 0;
        return FAIL(restore, -LINUX_ENODEV, "the snapshot has files of the tmpfs %s, which is not mounted here", name);
    }
    int error = grow((void **)&state->tmpfs, &state->tmpfs_capacity, state->tmpfs_count, sizeof(*state->tmpfs));
    if (error) return FAIL(restore, error, "out of memory");
    state->tmpfs[state->tmpfs_count++] = fs;
    error = kernel_tmpfs_snapshot_restore(fs, in);
    if (error == -LINUX_EEXIST) return FAIL(restore, error, "the tmpfs %s holds files already here", name);
    return error ? FAIL(restore, error, "cannot restore the files of the tmpfs %s", name) : 0;
}

// KERNEL_SNAPSHOT_FILE_TMPFS: the mount's name, the inode, the offset and the open flags.
static int tmpfs_file_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version;
    char name[KERNEL_TMPFS_MOUNT_NAME];
    snapshot_get_string(in, name, sizeof(name));
    uint64_t ino = snapshot_get_u64(in), offset = snapshot_get_u64(in);
    unsigned open_flags = snapshot_get_u32(in);
    if (in->error || offset > INT64_MAX) return FAIL(restore, -LINUX_EINVAL, "the snapshot's files are damaged");
    const KernelMount *mount = tmpfs_mount_named(restore->files, name);
    if (!mount) return FAIL(restore, -LINUX_ENODEV, "the snapshot has a file of the tmpfs %s, which is not mounted here", name);
    KernelTmpFs *fs = tmpfs_of(restore->files, (unsigned)(mount - restore->files->fs->mounts));
    int error = kernel_tmpfs_open_node(fs, ino, open_flags, (int64_t)offset, out);
    if (error) return FAIL(restore, error, "the snapshot has a file of the tmpfs %s that it does not hold", name);
    // A snapshot records the tmpfs, not the mount the file was opened through (a bind of it):
    // the file is of the tmpfs's own mount (GuestFdResource.mount_id).
    out->mount_id = mount->mountinfo_id;
    return 0;
}

static const KernelSnapshotFileKind tmpfs_file_kind = {KERNEL_SNAPSHOT_FILE_TMPFS, 0, tmpfs_file_restore, NULL};

static int unlinked_file_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                 GuestFdResource *out) {
    (void)version;
    uint64_t flags = snapshot_get_u64(in);
    uint64_t offset = snapshot_get_u64(in);
    uint32_t mode = snapshot_get_u32(in);
    uint64_t size = snapshot_get_u64(in);
    if (in->error || size > in->size - in->position) return -LINUX_EINVAL;
    const void *bytes = size ? snapshot_get_view(in, (size_t)size) : NULL;
    if (in->error) return in->error;
    return kernel_tmpfs_unlinked_create(restore->process->instance, bytes, (size_t)size, mode,
                                        (unsigned)flags, (int64_t)offset, out);
}

static const KernelSnapshotFileKind unlinked_file_kind = {
    KERNEL_SNAPSHOT_FILE_UNLINKED, 0, unlinked_file_restore, NULL,
};

static int image_file_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                              GuestFdResource *out) {
    char path[KERNEL_PATH_MAX];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t flags = snapshot_get_u64(in), offset = snapshot_get_u64(in);
    unsigned type = snapshot_get_u32(in);
    snapshot_get_view(in, 16); // the pinned pack record below identifies the file
    uint64_t record = snapshot_get_u64(in);
    if (version || in->error || snapshot_more(in) || flags > UINT32_MAX || type != 0100000) return -LINUX_EINVAL;
    int error = kernel_imagefs_restore(restore->process->instance, record, path, (unsigned)flags, offset, out);
    // The image is the root file system: its file is of the root's mount (GuestFdResource.mount_id).
    const KernelMount *root = error ? NULL : kernel_files_find_mount(restore->files, "/", NULL);
    if (root) out->mount_id = root->mountinfo_id;
    return error;
}

static const KernelSnapshotFileKind image_file_kind = {KERNEL_SNAPSHOT_FILE_IMAGE, 0, image_file_restore, NULL};

// Session numbers identify open descriptions, not inodes. There need not be a
// descriptor in the leader. Publish a complete object before any peer can adopt
// it, dropping the private candidate if another member won the race.
static int share_core_file(Instance *instance, unsigned id, int image, GuestFdResource *resource) {
    if (!instance || !instance->snapshot_coord || !instance->objects || id > SNAPSHOT_SESSION_OBJECT_LIMIT)
        return -LINUX_ENOTSUP;
    _Atomic uint64_t *slot = &instance->snapshot_coord->core_descriptions[id];
    uint64_t value = atomic_load(slot);
    if (!value) {
        KernelObjectId candidate;
        uint64_t identity;
        int shared = image ? resource->ops->share(resource->metadata, 1, &candidate, &identity)
                           : kernel_tmpfs_share_file(resource, NULL, 0, &candidate);
        if (shared <= 0) return shared < 0 ? shared : -LINUX_ENOTSUP;
        uint64_t packed = (uint64_t)candidate.generation << 32 | candidate.index;
        if (atomic_compare_exchange_strong(slot, &value, packed)) return 0;
    }
    KernelObjectId object = {.index = (uint32_t)value, .generation = (uint32_t)(value >> 32)};
    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, object, objects->processes->self, 0);
    if (error) return error;
    GuestFdResource adopted;
    error = image ? kernel_imagefs_adopt(instance, object, &adopted)
                  : kernel_tmpfs_adopt_description(instance, object, NULL, &adopted);
    if (error) kernel_object_put(objects, object);
    else {
        adopted.mount_id = resource->mount_id; // the same file, at the same place
        guest_resource_close(*resource);
        *resource = adopted;
    }
    return error;
}

static const KernelSnapshotFileKind *find_kind(const KernelSnapshotRestore *restore, uint32_t id) {
    static const KernelSnapshotFileKind *const core_kinds[] = {
        &closed_kind, &image_file_kind, &tmpfs_file_kind, &unlinked_file_kind, &kernel_unix_snapshot_kind,
        &kernel_eventfd_snapshot_kind, &kernel_timerfd_snapshot_kind, &kernel_epoll_snapshot_kind,
        &kernel_signalfd_snapshot_kind, &kernel_generated_snapshot_kind, &kernel_camera_snapshot_kind,
        &kernel_uevent_snapshot_kind, &kernel_proc_fdinfo_snapshot_kind, &kernel_shared_pipe_snapshot_kind,
        &kernel_pidfd_snapshot_kind, &kernel_pty_snapshot_kind, &kernel_gpu_snapshot_kind,
    };
    for (size_t i = 0; i < sizeof(core_kinds) / sizeof(core_kinds[0]); ++i)
        if (core_kinds[i]->id == id) return core_kinds[i];
    for (size_t i = 0; i < restore->host_kind_count; ++i)
        if (restore->host_kinds[i].id == id) return &restore->host_kinds[i];
    return NULL;
}

// A file by its path, at its offset, with its flags: put_path_file's record, which core reads
// itself (restore_path_file); the kind says which version of it this build reads. Version 1 has
// the fields of version 0; its offset of an overlay's merged directory is the directory's position
// as it is now, a name's cookie (core/fs/overlayfs.c, "Positions"), where version 0's counted the
// directory's entries (refactor/11-snapshot.md, "打开的文件").
static const KernelSnapshotFileKind path_kind = {KERNEL_SNAPSHOT_FILE_PATH, 1, NULL, NULL};

// The index of the most specific mount that holds `path`, or -1: so that a remapped or rebound
// root cannot bypass the checks for a nested mount.
static int mount_of_path(const KernelSnapshotRestore *restore, const char *path) {
    int best = -1;
    size_t longest = 0;
    for (unsigned i = 0; i < restore->files->fs->mount_count; ++i) {
        const KernelMount *mount = &restore->files->fs->mounts[i];
        size_t length = strlen(mount->prefix);
        if (length > longest && !strncmp(mount->prefix, path, length) &&
            (length == 1 || path[length] == '/' || !path[length])) {
            best = (int)i;
            longest = length;
        }
    }
    return best;
}

// Whether a file at `path` is known by the device and inode numbers the snapshot recorded: not
// where an explicit remap may rebind it (outside a session, whose processes must find one file),
// nor in a file system other than the snapshot's (RestoreState.rebound), whose numbers are its
// own: the same host directory seen by another host (Linux's st_dev and st_ino, Windows' volume
// serial and file id) has other numbers for every file.
static int file_identity_kept(const KernelSnapshotRestore *restore, const RestoreState *state, const char *path) {
    int mount = mount_of_path(restore, path);
    if (mount < 0) return 1;
    if (state->rebound[mount]) return 0;
    return restore->session || !remapped(restore->remap, restore->files->fs->mounts[mount].prefix);
}

static int restore_path_file(KernelSnapshotRestore *restore, const RestoreState *state, uint32_t version,
                             SnapshotReader *in, GuestFileDescription **out) {
    char path[KERNEL_PATH_MAX];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t flags = snapshot_get_u64(in);
    int64_t offset = (int64_t)snapshot_get_u64(in);
    uint32_t type = snapshot_get_u32(in);
    uint64_t device = snapshot_get_u64(in), inode = snapshot_get_u64(in);
    if (in->error || !type || type & ~STAT_TYPE)
        return FAIL(restore, -LINUX_EINVAL, "an open file's record is damaged");
    uint64_t open_flags = flags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_TRUNC);
    int error = kernel_files_open(restore->files, path, open_flags, out);
    int darwin_boot = restore->process && restore->process->instance && restore->process->instance->processes &&
                      restore->process->instance->processes->records &&
                      (restore->process->instance->processes->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT);
    if (error && darwin_boot) {
        ClosedSocket *closed = malloc(sizeof(*closed));
        if (!closed) return FAIL(restore, -LINUX_ENOMEM, "out of memory");
        closed->open_flags = (unsigned)open_flags;
        GuestFdResource res = {.metadata = closed, .kind = GUEST_FILE_KERNEL, .ops = &closed_socket_ops};
        *out = guest_file_create(restore->files->table, res);
        if (!*out) {
            free(closed);
            return FAIL(restore, -LINUX_ENOMEM, "out of memory");
        }
        return 0;
    }
    if (error) return FAIL(restore, error, "cannot open %s again", path);
    const GuestFdResource *file = guest_file_resource(*out);
    KernelStat identity;
    if (!file->ops->stat || file->ops->stat(file->metadata, &identity) ||
        (!darwin_boot && (identity.mode & STAT_TYPE) != type) ||
        (!darwin_boot && file_identity_kept(restore, state, path) && (identity.dev != device || identity.ino != inode))) {
        error = FAIL(restore, -LINUX_ESTALE, "the open file %s changed identity", path);
    } else if (offset >= 0 && file->ops->lseek) {
        int64_t position = offset;
        if (!version) {
            // An overlay's merged directory, counted by its entries: the same place by its names' cookies,
            // when one position is that place.
            position = kernel_overlayfs_position_of_entry(file, offset);
            if (position == -LINUX_ENOTDIR) position = offset;
            else if (position < 0)
                error = FAIL(restore, -LINUX_ENOTSUP,
                             "the directory %s was open part way through its listing (entry %lld) in a snapshot of an "
                             "earlier vmia, which counted entries: no position here goes on from that entry exactly",
                             path, (long long)offset);
        }
        int64_t at = error ? position : file->ops->lseek(file->metadata, position, LINUX_SEEK_SET);
        if (!error && at != position)
            error = FAIL(restore, at < 0 ? (int)at : -LINUX_EIO, "cannot seek %s back to %lld", path, (long long)offset);
    }
    if (error) {
        guest_file_release(*out);
        *out = NULL;
    }
    return error;
}

static int restore_description(KernelSnapshotRestore *restore, RestoreState *state, uint32_t index,
                               unsigned id, SnapshotReader *in) {
    uint32_t kind_word = snapshot_get_u32(in);
    uint32_t kind_id = kernel_snapshot_kind_id(kind_word), kind_version = kernel_snapshot_kind_version(kind_word);
    if (in->error || index != state->file_count) return FAIL(restore, -LINUX_EINVAL, "the snapshot's files are damaged");
    int error = grow((void **)&state->files, &state->file_capacity, state->file_count, sizeof(RestoredFile));
    if (error) return FAIL(restore, error, "out of memory");
    RestoredFile *restored = &state->files[state->file_count];
    *restored = (RestoredFile){.record = *in, .version = kind_version};
    const KernelSnapshotFileKind *kind = kind_id == KERNEL_SNAPSHOT_FILE_PATH ? &path_kind : find_kind(restore, kind_id);
    if (!kind) return FAIL(restore, -LINUX_ENOTSUP, "the snapshot has an open file of a kind (%u) this worker cannot make",
                           kind_id);
    if (kind_version > kind->version)
        return FAIL(restore, -LINUX_ENOTSUP,
                    "the snapshot has an open file of kind %u in a record of version %u, newer than this worker reads (%u)",
                    kind_id, kind_version, kind->version);
    int core_file = kind == &image_file_kind || kind == &tmpfs_file_kind;
    if (id && !core_file && restore->share_file) {
        error = restore->share_file(restore, id, &restored->file);
        if (error < 0) return FAIL(restore, error, "cannot import shared description %u", id);
        if (error > 0) {
            ++state->file_count;
            return 0;
        }
    }
    if (kind == &path_kind) {
        if ((error = restore_path_file(restore, state, kind_version, in, &restored->file))) return error;
    } else {
        GuestFdResource resource;
        if ((error = kind->restore(restore, kind_version, in, &resource))) {
            if (!restore->message[0]) FAIL(restore, error, "cannot make an open file (kind %u, err %d) again", kind_id, error);
            return error;
        }
        if (id && core_file &&
            (error = share_core_file(restore->process->instance, id, kind == &image_file_kind, &resource))) {
            guest_resource_close(resource);
            return FAIL(restore, error, "cannot share session description %u", id);
        }
        if (!(restored->file = guest_file_create(restore->files->table, resource))) return FAIL(restore, -LINUX_ENOMEM, "out of memory");
        restored->kind = kind;
    }
    ++state->file_count;
    if (id && !core_file && restore->share_file && (error = restore->share_file(restore, id, &restored->file)))
        return FAIL(restore, error, "cannot retain shared description %u", id);
    return 0;
}

static int restore_file(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    uint32_t index = snapshot_get_u32(in);
    if (snapshot_get_u64(in) || restore->session)
        return FAIL(restore, -LINUX_EINVAL, "file outside the session object directory");
    return restore_description(restore, state, index, 0, in);
}

static int restore_file_reference(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version,
                                  SnapshotReader *in) {
    (void)version;
    uint32_t index = snapshot_get_u32(in), id = snapshot_get_u32(in);
    if (in->error || snapshot_more(in) || !restore->session || !id || id > restore->session->objects ||
        restore->session->object[id - 1].type != SNAPSHOT_FILE)
        return FAIL(restore, -LINUX_EINVAL, "invalid session description reference");
    SnapshotReader record = restore->session->object[id - 1].record;
    return restore_description(restore, state, index, id, &record);
}

static int restore_tmpfs_reference(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version,
                                   SnapshotReader *in) {
    uint32_t id = snapshot_get_u32(in);
    if (in->error || snapshot_more(in) || !restore->session || !id || id > restore->session->objects ||
        restore->session->object[id - 1].type != SNAPSHOT_TMPFS)
        return FAIL(restore, -LINUX_EINVAL, "invalid session tmpfs reference");
    SnapshotReader record = restore->session->object[id - 1].record;
    return restore_tmpfs(restore, state, version, &record);
}

static int restore_descriptor(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    int fd = (int)snapshot_get_u32(in);
    uint32_t index = snapshot_get_u32(in);
    unsigned flags = snapshot_get_u32(in);
    uint64_t guard = 0;
    uint32_t guard_flags = 0;
    if (version >= 1) {
        guard = snapshot_get_u64(in);
        guard_flags = snapshot_get_u32(in);
    }
    if (in->error || index >= state->file_count) return FAIL(restore, -LINUX_EINVAL, "the snapshot's descriptors are damaged");
    if (guard_flags) guest_file_set_guard(state->files[index].file, guard, guard_flags);
    int result = guest_fd_install_file(restore->files->table, fd, guest_file_retain(state->files[index].file), flags);
    return result < 0 ? FAIL(restore, result, "cannot install descriptor %d", fd) : 0;
}

// The second pass over the files, once every descriptor is there; then the restore's own references go.
static int restore_file_lock(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version,
                             SnapshotReader *in) {
    (void)version;
    uint32_t index = snapshot_get_u32(in), count = snapshot_get_u32(in);
    // Each lock takes 18 bytes of the record: a count it cannot hold is damage.
    if (in->error || index >= state->file_count || !count || count > (in->size - in->position) / 18 ||
        state->files[index].locks)
        return FAIL(restore, -LINUX_EINVAL, "the snapshot's file locks are damaged");
    KernelHeldLock *locks = calloc(count, sizeof(*locks));
    if (!locks) return -LINUX_ENOMEM;
    for (uint32_t i = 0; i < count; ++i) {
        locks[i].kind = snapshot_get_u8(in);
        locks[i].write = snapshot_get_u8(in) != 0;
        locks[i].start = (int64_t)snapshot_get_u64(in);
        locks[i].end = (int64_t)snapshot_get_u64(in);
    }
    if (in->error) {
        free(locks);
        return FAIL(restore, -LINUX_EINVAL, "the snapshot's file locks are damaged");
    }
    state->files[index].locks = locks;
    state->files[index].lock_count = count;
    return 0;
}

// The locks a description held, taken again without waiting: one another process holds now
// (the process the snapshot was taken of, still running) fails the restore.
static int retake_file_locks(KernelSnapshotRestore *restore, const RestoredFile *restored, int fd) {
    for (size_t i = 0; i < restored->lock_count; ++i) {
        const KernelHeldLock *lock = &restored->locks[i];
        int error = kernel_files_lock_retake(restore->files, restore->process, restored->file, lock);
        if (error) {
            static const char *const kinds[] = {"POSIX", "OFD", "flock"};
            return FAIL(restore, error,
                        error == -LINUX_EAGAIN ? "descriptor %d's %s lock is held by another process now"
                                               : "cannot take descriptor %d's %s lock again",
                        fd, kinds[lock->kind < 3 ? lock->kind : 0]);
        }
    }
    return 0;
}

// The process's RLIMIT_NOFILE: its record's (restore_process_table, clamped there to what this
// worker may give); the hard limit its LIMITS section had, where that is lower; and its
// descriptors' soft limit, which its PROCESS section had, at most that hard limit. Where they
// differ from the record's (a table of version 9 or before has no limits, and the process then has
// the instance's, this worker's), they are the process's own from now.
// The instance runs what the restored process runs: a snapshot does not say it otherwise.
static void finish_personality(const KernelSnapshotRestore *restore) {
    KernelProcessTable *table = kernel_process_table(restore->process);
    if (!table) return;
    (void)kernel_ptable_admit(table, kernel_process_personality(restore->process));
}

static void finish_nofile(KernelSnapshotRestore *restore, const RestoreState *state) {
    KernelProcess *process = restore->process;
    KernelProcessTable *table = kernel_process_table(process);
    GuestFdTable *fds = restore->files ? restore->files->table : NULL;
    uint64_t limit[2];
    if (!table || !fds || kernel_ptable_process_nofile(table, process->pid, limit)) return;
    uint64_t hard = state->has_limits && state->nofile_hard < limit[1] ? state->nofile_hard : limit[1];
    uint64_t soft = (uint64_t)guest_fd_soft_limit(fds);
    if (soft > hard) soft = hard;
    if (soft != limit[0] || hard != limit[1]) {
        const uint64_t own[2] = {soft, hard};
        (void)kernel_ptable_rlimit(table, process->pid, NULL, 0, 7, own, NULL, 0, limit[0], limit[1]);
    }
    kernel_process_sync_nofile(process, fds);
}

static int finish_files(KernelSnapshotRestore *restore, RestoreState *state) {
    GuestFdTable *table = restore->files->table;
    int error = 0;
    for (size_t i = 0; i < state->file_count; ++i) {
        RestoredFile *restored = &state->files[i];
        if (!error && ((restored->kind && restored->kind->link) || restored->lock_count)) {
            int fd = guest_fd_next(table, 0);
            while (fd >= 0 && guest_fd_file(table, fd) != restored->file) fd = guest_fd_next(table, fd + 1);
            if (fd < 0) fd = GUEST_FD_LIMIT;
            if (restored->kind && restored->kind->link && fd < GUEST_FD_LIMIT &&
                (error = restored->kind->link(restore, restored->version, &restored->record, fd)) &&
                !restore->message[0])
                FAIL(restore, error, "cannot finish restoring descriptor %d", fd);
            if (!error) error = retake_file_locks(restore, restored, fd);
        }
        free(restored->owned_record);
        free(restored->locks);
        guest_file_release(restored->file);
    }
    state->file_count = 0;
    if (!error && state->root_path[0]) {
        error = kernel_files_chroot_path(restore->files, state->root_path);
        if (error) return FAIL(restore, error, "cannot restore chroot root %s", state->root_path);
    }
    return error;
}

static int restore_thread(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    KernelSnapshotThreadRecord record = {.tid = snapshot_get_u32(in)};
    record.tls = snapshot_get_u64(in);
    record.clear_child_tid = snapshot_get_u64(in);
    uint64_t mask = snapshot_get_u64(in), saved_mask = snapshot_get_u64(in);
    int has_saved_mask = snapshot_get_u8(in) != 0;
    LinuxStackT altstack = {.ss_sp = snapshot_get_u64(in)};
    altstack.ss_flags = (int32_t)snapshot_get_u32(in);
    altstack.ss_size = snapshot_get_u64(in);
    KernelSignalQueue pending;
    int error = get_signal_queue(in, &pending);
    record.regs_size = snapshot_get_u32(in);
    record.regs = snapshot_get_view(in, record.regs_size);
    if (version >= 1) record.gs_base = snapshot_get_u64(in);
    int has_park_timeout = 0;
    int64_t park_timeout_ns = 0;
    if (version >= 2) {
        has_park_timeout = snapshot_get_u8(in) != 0;
        if (has_park_timeout) park_timeout_ns = (int64_t)snapshot_get_u64(in);
    }
    if (error || in->error) return FAIL(restore, error ? error : in->error, "a thread's record is damaged");
    KernelTask *task = NULL;
    if ((error = restore->thread(restore, &record, &task))) {
        if (!restore->message[0]) FAIL(restore, error, "cannot make a thread again");
        return error;
    }
    kernel_task_set_tid(task, (int32_t)record.tid); // the process table's (restore_process_table)
    if ((error = grow((void **)&state->tasks, &state->task_capacity, state->task_count, sizeof(*state->tasks))))
        return FAIL(restore, error, "cannot retain restored threads");
    state->tasks[state->task_count++] = task;
    kernel_cred_adopt(task);          // its credentials, and the instance's identity, likewise
    // Its name likewise, where the table keeps one; the process's otherwise. The host thread that
    // will run it takes the name as it starts (not this one, which restores every thread).
    KernelProcessTable *table = kernel_process_table(task->process);
    KernelPidRecord named;
    const char *name = table && !kernel_ptable_get(table, task->tid, &named) && named.comm[0] ? named.comm : state->comm;
    snprintf(task->comm, sizeof(task->comm), "%s", name);
    task->signal_mask = 0;
    kernel_signal_swap_mask(task, mask); // the host catches what it blocks and the guest ignores
    task->saved_mask = saved_mask;
    task->has_saved_mask = has_saved_mask;
    task->altstack = altstack;
    kernel_signal_queue_clear(&task->pending);
    task->pending = pending; // nothing posts to a thread that does not run yet
    if (has_park_timeout && park_timeout_ns > 0) {
        task->park.timeout_ns = park_timeout_ns;
        task->park.has_timeout = 1;
        task->park.redo = 1;
    }
    if (snapshot_more(in)) {
        if ((error = kernel_seccomp_snapshot_restore(task, in)))
            return FAIL(restore, error, "cannot restore a thread's seccomp filters");
    }
    return 0;
}

// ---- Sections and their versions -----------------------------------------------------------------
//
// Every section this build knows, with its version: the one it writes, and the newest it reads.
// Raise a section's version when its fields change other than by growing at the end, and keep
// its reader reading every older version (refactor/11-snapshot.md, "兼容").

// 1: the instance's records, the segments' bytes in the tmpfs section (core/ipc/sysvipc.h). 0, a
// macOS worker's before them: its records, the segments' bytes, and its attaches, which its
// REGION_SYSV_SHM regions map (kernel_sysv_snapshot_restore_legacy).
static int restore_sysv(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)state;
    Instance *instance = restore->process->instance;
    int error = version ? kernel_sysv_snapshot_restore(instance, in)
                        : kernel_sysv_snapshot_restore_legacy(instance, restore->memory->memory, in);
    return error ? FAIL(restore, error, "cannot restore the System V IPC namespace") : 0;
}

typedef int (*SectionReader)(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in);

static int restore_base_ref(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    uint32_t base_id = snapshot_get_u32(in);
    char url[1024], etag[256];
    snapshot_get_string(in, url, sizeof(url));
    snapshot_get_string(in, etag, sizeof(etag));
    if (in->error || snapshot_more(in))
        return FAIL(restore, -LINUX_EINVAL, "damaged SNAPSHOT_BASE_REF section");
    if (base_id >= SNAPSHOT_LAZY_MAX_BASES)
        return FAIL(restore, -LINUX_ENOSPC, "too many base snapshot references");
    if (!restore->open_base_source)
        return FAIL(restore, -LINUX_ENOTSUP, "incremental snapshot requires a host base-source opener");
    SnapshotSource bsrc = {0};
    void *bhandle = NULL;
    void (*bclose)(void *) = NULL;
    int err = restore->open_base_source(restore->host, url, etag, &bsrc, &bhandle, &bclose);
    if (err)
        return FAIL(restore, err, "cannot open referenced base snapshot %s", url);
    if (restore->lazy) {
        int idx = snapshot_lazy_add_base(restore->lazy, url, etag, &bsrc, bhandle, bclose);
        if (idx < 0) {
            if (bclose) bclose(bhandle);
            return FAIL(restore, idx, "cannot register base snapshot %s", url);
        }
        state->base_lazy_index[base_id] = (uint8_t)idx;
    } else {
        if (state->eager_bases[base_id].active && state->eager_bases[base_id].close)
            state->eager_bases[base_id].close(state->eager_bases[base_id].handle);
        state->eager_bases[base_id].active = 1;
        state->eager_bases[base_id].source = bsrc;
        state->eager_bases[base_id].handle = bhandle;
        state->eager_bases[base_id].close = bclose;
    }
    return 0;
}

static int restore_page_ref(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    uint32_t base_id = snapshot_get_u32(in);
    uint64_t start = snapshot_get_u64(in);
    uint64_t length = snapshot_get_u64(in);
    uint64_t source_offset = snapshot_get_u64(in);
    uint64_t stored_length = snapshot_get_u64(in);
    uint8_t codec = snapshot_get_u8(in);
    uint8_t shared = snapshot_get_u8(in);
    uint8_t has_sha = snapshot_get_u8(in);
    uint8_t digest[32] = {0};
    if (has_sha) snapshot_get_bytes(in, digest, sizeof(digest));
    if (in->error || snapshot_more(in) || base_id >= SNAPSHOT_LAZY_MAX_BASES || !length)
        return FAIL(restore, -LINUX_EINVAL, "damaged SNAPSHOT_PAGE_REF section");
    size_t page = restore->memory->memory->page_size;
    if ((start % page) || (length % page))
        return FAIL(restore, -LINUX_EINVAL, "unaligned SNAPSHOT_PAGE_REF range");
    int found = 0;
    for (size_t i = 0; i < state->region_count; ++i) {
        GuestRegion region = state->regions[i];
        if (region_holds(region, start, length)) {
            found = 1;
            break;
        }
    }
    if (!found)
        return FAIL(restore, -LINUX_EINVAL, "SNAPSHOT_PAGE_REF at 0x%llx outside mappings",
                    (unsigned long long)start);
    if (restore->lazy) {
        uint8_t src_idx = state->base_lazy_index[base_id];
        if (!src_idx) return FAIL(restore, -LINUX_EINVAL, "SNAPSHOT_PAGE_REF names unknown base %u", base_id);
        int err = snapshot_lazy_add_from(restore->lazy, src_idx, start, length, source_offset, stored_length,
                                         codec, shared, has_sha ? digest : NULL);
        if (err) return FAIL(restore, err, "cannot register referenced lazy memory at 0x%llx", (unsigned long long)start);
        return 0;
    }
    if (!state->eager_bases[base_id].active || !state->eager_bases[base_id].source.read)
        return FAIL(restore, -LINUX_EINVAL, "SNAPSHOT_PAGE_REF names unknown base %u", base_id);
    const SnapshotSource *bsrc = &state->eager_bases[base_id].source;
    unsigned char *raw = malloc((size_t)stored_length);
    unsigned char *buf = (codec != SNAPSHOT_LAZY_CODEC_RAW) ? malloc((size_t)length) : raw;
    if (!raw || !buf) {
        if (buf != raw) free(buf);
        free(raw);
        return FAIL(restore, -LINUX_ENOMEM, "out of memory");
    }
    int err = bsrc->read(bsrc->context, source_offset, (size_t)stored_length, raw);
    if (!err && codec != SNAPSHOT_LAZY_CODEC_RAW) {
        if (codec == SNAPSHOT_LAZY_CODEC_LZ4)
            err = snapshot_lz4_decompress(raw, (size_t)stored_length, buf, (size_t)length);
        else if (codec == SNAPSHOT_LAZY_CODEC_ZSTD)
            err = snapshot_zstd_decompress(raw, (size_t)stored_length, buf, (size_t)length);
        else
            err = -LINUX_ENOTSUP;
    }
    if (!err && has_sha) {
        uint8_t got[32];
        sha256(buf, (size_t)length, got);
        if (memcmp(got, digest, 32) != 0) err = -LINUX_EIO;
    }
    if (!err) {
        forget_origin(restore, start, length);
        for (uint64_t off = 0; off < length; off += page)
            memcpy(guest_memory_data(restore->memory->memory, start + off), buf + off, page);
    }
    if (buf != raw) free(buf);
    free(raw);
    return err ? FAIL(restore, err, "cannot materialize referenced page at 0x%llx", (unsigned long long)start) : 0;
}

static int root_image_source_read(void *ctx, uint64_t offset, size_t length, void *out) {
    const KernelImageFs *image = ctx;
    if (!image || offset > image->source.size || length > image->source.size - offset) return -LINUX_EINVAL;
    if (!length) return 0;
    if (image->source.bytes) {
        memcpy(out, image->source.bytes + offset, length);
        return 0;
    }
    return image->source.read ? image->source.read(image->source.context, offset, out, length) : -LINUX_ENODEV;
}

static int restore_lazy_toc(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    uint32_t count = snapshot_get_u32(in);
    if (in->error) return FAIL(restore, in->error, "cannot read lazy TOC");
    // Each entry takes 26 bytes of the record (start, raw_len, comp_len, rel_off, codec, shared): a
    // count it cannot hold is damage, not memory to ask for.
    if (count > (in->size - in->position) / 26) return FAIL(restore, -LINUX_EINVAL, "damaged lazy TOC");
    free(state->lazy_toc);
    state->lazy_toc = NULL;
    state->lazy_toc_count = 0;
    if (!count) return 0;
    LazyTocEntry *entries = malloc((size_t)count * sizeof(*entries));
    if (!entries) return FAIL(restore, -LINUX_ENOMEM, "out of memory");
    for (uint32_t i = 0; i < count; ++i) {
        entries[i].start = snapshot_get_u64(in);
        entries[i].raw_len = snapshot_get_u32(in);
        entries[i].comp_len = snapshot_get_u32(in);
        entries[i].rel_off = snapshot_get_u64(in);
        entries[i].codec = snapshot_get_u8(in);
        entries[i].shared = snapshot_get_u8(in);
    }
    if (in->error) {
        free(entries);
        return FAIL(restore, in->error, "damaged lazy TOC");
    }
    if (version == 1) {
        const SnapshotSession *sess = restore->session;
        const KernelImageFs *root_image =
            (restore->process && restore->process->instance) ? restore->process->instance->root_image : NULL;
        int need_pool = 0, need_pack = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (entries[i].codec == SNAPSHOT_LAZY_CODEC_PACK) need_pack = 1;
            else need_pool = 1;
        }
        if (need_pool && (!sess || !sess->cold_pool_size)) {
            free(entries);
            return FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 requires session cold pool");
        }
        if (need_pack && !root_image) {
            free(entries);
            return FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 pack reference requires mounted root image");
        }
        if (restore->lazy) {
            int pack_src_idx = -1;
            if (need_pack) {
                SnapshotSource pack_src = {
                    .size = root_image->source.size,
                    .read = root_image_source_read,
                    .context = (void *)root_image,
                };
                pack_src_idx = snapshot_lazy_add_base(restore->lazy, "rootfs.pack", "", &pack_src, NULL, NULL);
                if (pack_src_idx < 0) {
                    free(entries);
                    return FAIL(restore, pack_src_idx, "cannot register root image source for lazy restore");
                }
            }
            for (uint32_t i = 0; i < count; ++i) {
                const LazyTocEntry *e = &entries[i];
                int err;
                if (e->codec == SNAPSHOT_LAZY_CODEC_PACK) {
                    if (e->rel_off > root_image->source.size || e->raw_len > root_image->source.size - e->rel_off) {
                        free(entries);
                        return FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 pack entry out of root image bounds");
                    }
                    err = snapshot_lazy_add_from(restore->lazy, (uint8_t)pack_src_idx, e->start, e->raw_len,
                                                 e->rel_off, e->raw_len, SNAPSHOT_LAZY_CODEC_RAW, e->shared, NULL);
                } else {
                    if (e->rel_off > sess->cold_pool_size || e->comp_len > sess->cold_pool_size - e->rel_off) {
                        free(entries);
                        return FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 entry out of cold pool bounds");
                    }
                    err = snapshot_lazy_add(restore->lazy, e->start, e->raw_len, sess->cold_pool_offset + e->rel_off,
                                            e->comp_len, e->codec, e->shared, NULL);
                }
                if (err) {
                    uint64_t bad_start = e->start;
                    free(entries);
                    return FAIL(restore, err, "cannot register lazy TOC v1 memory at 0x%llx",
                                (unsigned long long)bad_start);
                }
            }
            free(entries);
            return 0;
        }
        unsigned char *comp_buf = NULL, *raw_buf = NULL;
        size_t comp_cap = 0, raw_cap = 0;
        int err = 0;
        for (uint32_t i = 0; i < count && !err; ++i) {
            const LazyTocEntry *e = &entries[i];
            int wipe = 0, found = 0;
            for (size_t r = 0; r < state->region_count; ++r) {
                if (region_holds(state->regions[r], e->start, e->raw_len)) {
                    wipe = (state->regions[r].permissions & GUEST_WIPEONFORK) != 0;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                err = FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 memory at 0x%llx outside mappings",
                           (unsigned long long)e->start);
                break;
            }
            if (wipe) continue;
            if (e->codec == SNAPSHOT_LAZY_CODEC_PACK) {
                if (e->rel_off > root_image->source.size || e->raw_len > root_image->source.size - e->rel_off) {
                    err = FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 pack entry out of root image bounds");
                    break;
                }
                if (e->raw_len > raw_cap) {
                    unsigned char *g = realloc(raw_buf, e->raw_len);
                    if (!g) { err = FAIL(restore, -LINUX_ENOMEM, "out of memory"); break; }
                    raw_buf = g; raw_cap = e->raw_len;
                }
                err = root_image_source_read((void *)root_image, e->rel_off, e->raw_len, raw_buf);
                if (err) { err = FAIL(restore, err, "cannot read root image pack chunk"); break; }
                forget_origin(restore, e->start, e->raw_len);
                guest_memory_write(restore->memory->memory, e->start, raw_buf, e->raw_len);
                continue;
            }
            if (e->rel_off > sess->cold_pool_size || e->comp_len > sess->cold_pool_size - e->rel_off) {
                err = FAIL(restore, -LINUX_EINVAL, "lazy TOC v1 entry out of cold pool bounds");
                break;
            }
            const unsigned char *src_ptr = NULL;
            if (sess->cold_pool_data) {
                src_ptr = sess->cold_pool_data + e->rel_off;
            } else if (sess->cold_pool_source && sess->cold_pool_source->read) {
                if (e->comp_len > comp_cap) {
                    unsigned char *g = realloc(comp_buf, e->comp_len);
                    if (!g) { err = FAIL(restore, -LINUX_ENOMEM, "out of memory"); break; }
                    comp_buf = g; comp_cap = e->comp_len;
                }
                err = sess->cold_pool_source->read(sess->cold_pool_source->context,
                                                   sess->cold_pool_offset + e->rel_off, e->comp_len, comp_buf);
                if (err) { err = FAIL(restore, err, "cannot read cold pool chunk"); break; }
                src_ptr = comp_buf;
            } else {
                err = FAIL(restore, -LINUX_EINVAL, "no cold pool data source");
                break;
            }
            if (e->codec == SNAPSHOT_LAZY_CODEC_RAW) {
                if (e->comp_len != e->raw_len) { err = FAIL(restore, -LINUX_EINVAL, "bad raw cold chunk"); break; }
                forget_origin(restore, e->start, e->raw_len);
                guest_memory_write(restore->memory->memory, e->start, src_ptr, e->raw_len);
            } else if (e->codec == SNAPSHOT_LAZY_CODEC_LZ4 || e->codec == SNAPSHOT_LAZY_CODEC_ZSTD) {
                if (e->raw_len > raw_cap) {
                    unsigned char *g = realloc(raw_buf, e->raw_len);
                    if (!g) { err = FAIL(restore, -LINUX_ENOMEM, "out of memory"); break; }
                    raw_buf = g; raw_cap = e->raw_len;
                }
                err = (e->codec == SNAPSHOT_LAZY_CODEC_LZ4)
                          ? snapshot_lz4_decompress(src_ptr, e->comp_len, raw_buf, e->raw_len)
                          : snapshot_zstd_decompress(src_ptr, e->comp_len, raw_buf, e->raw_len);
                if (err) { err = FAIL(restore, err, "cannot decompress cold pool chunk"); break; }
                forget_origin(restore, e->start, e->raw_len);
                guest_memory_write(restore->memory->memory, e->start, raw_buf, e->raw_len);
            } else {
                err = FAIL(restore, -LINUX_ENOTSUP, "unsupported cold pool codec %u", e->codec);
                break;
            }
        }
        free(comp_buf);
        free(raw_buf);
        free(entries);
        return err;
    }
    state->lazy_toc = entries;
    state->lazy_toc_count = count;
    return 0;
}

static int restore_cold_blob(KernelSnapshotRestore *restore, RestoreState *state, uint32_t version, SnapshotReader *in) {
    (void)version;
    size_t pos = 16;
    while (pos + 16 <= in->size) {
        const unsigned char *hdr = in->data + pos;
        uint32_t type = read_le32(hdr);
        uint64_t len = read_le64(hdr + 8);
        pos += 16;
        if (len > in->size - pos) return FAIL(restore, -LINUX_EINVAL, "damaged cold blob");
        SnapshotReader sub = {.data = in->data + pos, .size = (size_t)len};
        int err = 0;
        if (type == SNAPSHOT_PAGES) err = restore_pages(restore, state, 0, &sub);
        else if (type == SNAPSHOT_PAGES_COMPRESSED) err = restore_pages_compressed(restore, state, 0, &sub);
        if (err) return err;
        pos += (size_t)len;
    }
    return 0;
}

static int restore_darwin_backings(KernelSnapshotRestore *restore, RestoreState *state, unsigned version,
                                   SnapshotReader *in) {
    (void)state;
    if (version != 1) return -LINUX_ENOTSUP;
    Instance *inst = restore->process ? restore->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!inst || !inst->objects || !inst->hold_handle || !coord)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore Darwin shared backings");
    uint32_t count = snapshot_get_u32(in);
    if (in->error || count > SNAPSHOT_DARWIN_BACKINGS_MAX)
        return FAIL(restore, -LINUX_EINVAL, "damaged SNAPSHOT_DARWIN_BACKINGS section");
    coord->darwin_backing_count = 0;
    for (uint32_t n = 0; n < count; ++n) {
        uint32_t old_index = snapshot_get_u32(in);
        uint32_t old_gen = snapshot_get_u32(in);
        uint32_t kind = snapshot_get_u32(in);
        uint64_t size = snapshot_get_u64(in);
        if (in->error || !size ||
            (kind != KERNEL_OBJECT_DARWIN_MEMORY && kind != KERNEL_OBJECT_DARWIN_SURFACE))
            return FAIL(restore, -LINUX_EINVAL, "damaged Darwin shared backing record");
        int64_t handle = -1;
        if (host_memory_create(size, &handle))
            return FAIL(restore, -LINUX_ENOMEM, "cannot allocate Darwin shared backing");
        unsigned char *view = host_memory_map(handle, size);
        int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
        while (!error) {
            uint64_t offset = snapshot_get_u64(in);
            uint32_t raw_len = snapshot_get_u32(in);
            if (in->error) { error = in->error; break; }
            if (!raw_len) break;
            uint32_t stored_len = snapshot_get_u32(in);
            uint8_t codec = snapshot_get_u8(in);
            if (in->error || offset > size || raw_len > size - offset || !stored_len) {
                error = -LINUX_EINVAL;
                break;
            }
            if (codec == SNAPSHOT_LAZY_CODEC_RAW) {
                if (stored_len != raw_len) { error = -LINUX_EINVAL; break; }
                // What the section holds, or nothing: a short run writes no zeros for what is not there.
                const void *raw = snapshot_get_view(in, raw_len);
                if (in->error) { error = in->error; break; }
                memcpy(view + offset, raw, raw_len);
            } else if (codec == SNAPSHOT_LAZY_CODEC_LZ4) {
                const void *comp = snapshot_get_view(in, stored_len);
                if (in->error) { error = in->error; break; }
                error = snapshot_lz4_decompress(comp, stored_len, view + offset, raw_len);
            } else if (codec == SNAPSHOT_LAZY_CODEC_ZSTD) {
                const void *comp = snapshot_get_view(in, stored_len);
                if (in->error) { error = in->error; break; }
                error = snapshot_zstd_decompress(comp, stored_len, view + offset, raw_len);
            } else {
                error = -LINUX_ENOTSUP;
            }
        }
        if (view) host_memory_unmap(view, size);
        KernelObjectKey source_obj = {0};
        KernelObjectId new_id = {0};
        if (!error) error = kernel_instance_register_darwin_backing(inst, kind, handle, size, &source_obj, &new_id);
        host_memory_close(handle);
        if (error) return FAIL(restore, error, "cannot restore Darwin shared backing (%u:%u)", old_index, old_gen);
        coord->darwin_backings[coord->darwin_backing_count++] = (KernelSnapshotDarwinBacking){
            .old_index = old_index,
            .old_generation = old_gen,
            .kind = kind,
            .size = size,
            .handle_id = (int64_t)source_obj.key[0],
            .new_id = new_id,
        };
    }
    return 0;
}

static int restore_darwin_process(KernelSnapshotRestore *restore, RestoreState *state, unsigned version,
                                  SnapshotReader *in) {
    // The section table checks the upper bound before dispatch.
    if (!version) return -LINUX_ENOTSUP;
    if (!restore->darwin) return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore Darwin state");
    return restore->darwin->restore(in, version, restore->process, state->tasks, state->task_count);
}

static int restore_darwin_channels(KernelSnapshotRestore *restore, RestoreState *state, unsigned version,
                                   SnapshotReader *in) {
    (void)state;
    if (version != 2) return -LINUX_ENOTSUP;
    if (!restore->process || !restore->process->instance) return 0;
    const DarwinAbiState *darwin = kernel_darwin_state(restore->process);
    KernelChannels *channels = darwin && darwin->channels ? darwin->channels : restore->process->instance->channels;
    return channels ? kernel_channels_snapshot_restore(in, channels) : 0;
}

static const struct {
    uint32_t type;
    uint32_t version;
    const char *name;
    SectionReader read;
} sections[] = {
    // 1: the CPU model's feature words are counted; 2: its vendor; 3: its signature
    {SNAPSHOT_HEADER, 3, "header", restore_header},
    {SNAPSHOT_CLOCK, 0, "clock", restore_clock},
    {SNAPSHOT_REGION, 0, "region", restore_region},
    // PAGES_HIDDEN (1): the bytes of a mapping that allows no access, written only there (begin_pages)
    {SNAPSHOT_PAGES, PAGES_HIDDEN, "pages", restore_pages},
    {SNAPSHOT_PACK_PAGES, PAGES_HIDDEN, "pinned pack pages", restore_pack_pages},
    {SNAPSHOT_PAGES_COMPRESSED, PAGES_HIDDEN, "compressed pages", restore_pages_compressed},
    {SNAPSHOT_BASE_REF, 0, "base reference", restore_base_ref},
    {SNAPSHOT_PAGE_REF, 0, "page reference", restore_page_ref},
    {SNAPSHOT_PROCESS, 0, "process", restore_process},
    {SNAPSHOT_LIMITS, 0, "resource limits", restore_limits},
    // 2 adds user namespaces to version 1's process and thread records.
    {SNAPSHOT_PROCESS_TABLE, SNAPSHOT_PROCESS_TABLE_VERSION, "process table", restore_process_table},
    {SNAPSHOT_MOUNT, 1, "mount", restore_mount},
    {SNAPSHOT_FILE, 0, "file", restore_file},
    {SNAPSHOT_FILE_REFERENCE, 0, "session file reference", restore_file_reference},
    {SNAPSHOT_DESCRIPTOR, 1, "descriptor", restore_descriptor}, // 1: Darwin guarded FD (guard, guard_flags)
    {SNAPSHOT_THREAD, 2, "thread", restore_thread}, // 1: the GS base; 2: parked relative-timeout deadline
    {SNAPSHOT_DNS_MAP, 0, "fake-ip names", restore_dns_map},
    {SNAPSHOT_TMPFS, 0, "tmpfs", restore_tmpfs},
    {SNAPSHOT_TMPFS_REFERENCE, 0, "session tmpfs reference", restore_tmpfs_reference},
    {SNAPSHOT_CAMERA, 1, "camera slot", restore_camera},
    {SNAPSHOT_SYSV_IPC, 1, "System V IPC namespace", restore_sysv},
    {SNAPSHOT_FILE_LOCK, 0, "file locks", restore_file_lock},
    {SNAPSHOT_LAZY_TOC, 1, "lazy TOC", restore_lazy_toc},
    {SNAPSHOT_COLD_BLOB, 0, "cold pages", restore_cold_blob},
    {SNAPSHOT_DARWIN_PROCESS, 5, "darwin process", restore_darwin_process},
    {SNAPSHOT_DARWIN_CHANNELS, 2, "darwin channels", restore_darwin_channels},
    {SNAPSHOT_DARWIN_BACKINGS, 1, "darwin backings", restore_darwin_backings},
};

static int section_index(uint32_t type) {
    for (size_t i = 0; i < sizeof(sections) / sizeof(sections[0]); ++i)
        if (sections[i].type == type) return (int)i;
    return -1;
}

static uint32_t section_version(uint32_t type) {
    int index = section_index(type);
    return index < 0 ? 0 : sections[index].version;
}

int snapshot_section_supported(uint32_t type, uint32_t flags) {
    int index = section_index(type);
    return index < 0 ? !(flags & SNAPSHOT_REQUIRED) : snapshot_version_of(flags) <= sections[index].version;
}

int kernel_snapshot_machine(const void *data, size_t size, GuestMachine *machine) {
    SnapshotReader stream, in;
    uint32_t type, flags;
    int error = snapshot_reader_init(&stream, data, size);
    if (error) return error;
    int more = snapshot_next(&stream, &type, &flags, &in);
    if (more < 0) return more;
    if (!more || type != SNAPSHOT_HEADER) return -LINUX_EINVAL;
    uint16_t value = snapshot_get_u16(&in);
    if (in.error) return in.error;
    if (value != GUEST_X86_64 && value != GUEST_AARCH64) return -LINUX_ENOEXEC;
    *machine = (GuestMachine)value;
    return 0;
}

int kernel_snapshot_source_machine(const SnapshotSource *source, GuestMachine *machine) {
    SnapshotSessionSource *session = calloc(1, sizeof(*session));
    if (!session) return -LINUX_ENOMEM;
    // A session's members are one instance's processes, of one machine: its first member says.
    int grouped = snapshot_session_read_source(source, session);
    uint64_t offset = grouped == 1 && session->session.members ? session->member_span[0].offset : 0;
    uint64_t size = grouped == 1 && session->session.members ? session->member_span[0].size : source->size;
    snapshot_session_source_release(session);
    free(session);
    if (grouped < 0) return grouped;
    // The header is the stream's first section, a few dozen bytes into it.
    unsigned char head[512];
    size_t probe = size < sizeof(head) ? (size_t)size : sizeof(head);
    int error = probe < 32 ? -LINUX_EINVAL : source->read(source->context, offset, probe, head);
    return error ? error : kernel_snapshot_machine(head, probe, machine);
}

int kernel_snapshot_restore(KernelSnapshotRestore *restore, const void *data, size_t size) {
    restore->message[0] = 0;
    // The directory entry cache is host state no snapshot holds: the restored process starts
    // without one, whatever this worker looked up before (core/fs/dcache.h).
    kernel_dcache_flush(NULL);
    if (!restore->process->abi || !restore->process->abi->context_decode || !restore->thread)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore a guest's registers");
    SnapshotReader stream;
    int error = snapshot_reader_init(&stream, data, size);
    if (error) return FAIL(restore, error, error == -LINUX_ENOTSUP ? "unsupported snapshot format" : "not a snapshot");
    RestoreState state = {.stream = &stream};
    uint32_t type, flags;
    SnapshotReader in;
    int more;
    while (!error && (more = snapshot_next(&stream, &type, &flags, &in)) > 0) {
        if (type != SNAPSHOT_HEADER && !state.header) {
            error = FAIL(restore, -LINUX_EINVAL, "the snapshot does not start with its header");
            break;
        }
        int index = section_index(type);
        uint32_t version = snapshot_version_of(flags);
        if (index < 0) {
            if (flags & SNAPSHOT_REQUIRED)
                error = FAIL(restore, -LINUX_ENOTSUP, "the snapshot has a section (%u) this worker does not know", type);
        } else if (version > sections[index].version) {
            error = FAIL(restore, -LINUX_ENOTSUP, "the snapshot's %s section is of version %u, newer than this worker reads (%u)",
                         sections[index].name, version, sections[index].version);
        } else {
            error = sections[index].read(restore, &state, version, &in);
        }
    }
    if (!error && more < 0) error = FAIL(restore, more, "the snapshot is truncated");
    int files_error = finish_files(restore, &state);
    if (!error) error = files_error;
    // Its memory is back: its System V attaches count again (core/ipc/sysvipc.h).
    if (!error) kernel_sysv_snapshot_attached(restore->process->instance, restore->memory->memory);
    // A later session member may still need an unnamed node that the leader did not open or map.
    if (!restore->session || error) {
        for (size_t i = 0; i < state.tmpfs_count; ++i) kernel_tmpfs_snapshot_finish(state.tmpfs[i]);
        if (restore->process && restore->memory)
            kernel_snapshot_finish_darwin_backings(restore->process->instance, restore->memory->memory);
    }
    free(state.tmpfs);
    if (!error) error = finish_memory(restore, &state);
    if (!error) kernel_process_sigchld_changed(restore->process);
    if (!error) finish_nofile(restore, &state);
    if (!error) finish_personality(restore);
    free(state.lazy_toc);
    free(state.tasks);
    free(state.files);
    free(state.regions);
    free(state.gaps);
    assert(!state.camera_held || restore->process); // held for the process's instance (restore_camera)
    if (state.camera_held) kernel_camera_checkpoint_end(restore->process->instance);
    return error;
}

static uint32_t read_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const unsigned char *p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

typedef struct {
    const SnapshotSource *source;
    const unsigned char *head;
    uint64_t head_end;
    unsigned char *buf;
    size_t cap;
    uint64_t start, end;
} SourceBuf;

// Buffered read over SnapshotSource: serves [0..head_end) directly from the single initial fetch
// (metadata + Hot Bundle in 1 Range RTT without duplicating the buffer), and coalesces any later
// section-header reads past head_end into small 4 KiB fetches so cold pages are never over-fetched.
static int source_buf_read(SourceBuf *sb, uint64_t offset, size_t length, void *out) {
    if (!length) return 0;
    if (offset > sb->source->size || length > sb->source->size - offset) return -LINUX_EINVAL;
    if (sb->head && offset <= sb->head_end && length <= (size_t)(sb->head_end - offset)) {
        memcpy(out, sb->head + offset, length);
        return 0;
    }
    if (sb->buf && offset >= sb->start && offset <= sb->end && length <= (size_t)(sb->end - offset)) {
        memcpy(out, sb->buf + (offset - sb->start), length);
        return 0;
    }
    if (length <= sb->cap) {
        if (!sb->buf) sb->buf = malloc(sb->cap);
        if (sb->buf) {
            size_t want = sb->cap;
            if (want > sb->source->size - offset) want = (size_t)(sb->source->size - offset);
            int err = sb->source->read(sb->source->context, offset, want, sb->buf);
            if (err) return err;
            sb->start = offset;
            sb->end = offset + want;
            memcpy(out, sb->buf, length);
            return 0;
        }
    }
    return sb->source->read(sb->source->context, offset, length, out);
}

int kernel_snapshot_restore_source(KernelSnapshotRestore *restore, const SnapshotSource *source) {
    restore->message[0] = 0;
    kernel_dcache_flush(NULL);
    if (!source || !source->read || source->size < 16)
        return FAIL(restore, -LINUX_EINVAL, "not a snapshot");
    if (!restore->process->abi || !restore->process->abi->context_decode || !restore->thread)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore a guest's registers");

    size_t head_cap = restore->head_read_cap ? restore->head_read_cap : (1024u * 1024u);
    if (head_cap < 4096u) head_cap = 4096u;
    if (head_cap > source->size) head_cap = (size_t)source->size;
    unsigned char *head_buf = malloc(head_cap);
    uint64_t head_end = 0;
    unsigned char hdr[16];
    int error = 0;
    if (head_buf) {
        error = source->read(source->context, 0, head_cap, head_buf);
        if (!error) {
            head_end = head_cap;
            memcpy(hdr, head_buf, sizeof(hdr));
        }
    } else {
        error = source->read(source->context, 0, sizeof(hdr), hdr);
    }
    if (error) {
        free(head_buf);
        return FAIL(restore, error, "cannot read snapshot header");
    }
    SourceBuf sb = {
        .source = source,
        .head = head_buf,
        .head_end = head_end,
        .buf = NULL,
        .cap = 4096u,
        .start = 0,
        .end = 0,
    };
    SnapshotReader check;
    error = snapshot_reader_init(&check, hdr, sizeof(hdr));
    if (error) {
        free(head_buf);
        free(sb.buf);
        return FAIL(restore, error, error == -LINUX_ENOTSUP ? "unsupported snapshot format" : "not a snapshot");
    }

    RestoreState state = {.stream = NULL};
    uint64_t pos = 16;
    uint64_t hot_start = UINT64_MAX, hot_end = 0;
    int saw_hot_boundary = 0;
    int saw_end = 0;
    while (!error) {
        if (pos > source->size || source->size - pos < 16) {
            error = FAIL(restore, -LINUX_EINVAL, "the snapshot is truncated");
            break;
        }
        unsigned char shdr[16];
        error = source_buf_read(&sb, pos, sizeof(shdr), shdr);
        if (error) {
            error = FAIL(restore, error, "cannot read snapshot section header");
            break;
        }
        uint32_t type = read_le32(shdr);
        uint32_t flags = read_le32(shdr + 4);
        uint64_t length = read_le64(shdr + 8);
        pos += 16;
        if (length > source->size - pos) {
            error = FAIL(restore, -LINUX_EINVAL, "the snapshot is truncated");
            break;
        }
        if (type == SNAPSHOT_END) {
            saw_end = 1;
            break;
        }
        if (type != SNAPSHOT_HEADER && !state.header) {
            error = FAIL(restore, -LINUX_EINVAL, "the snapshot does not start with its header");
            break;
        }
        if (type == SNAPSHOT_HOT_BOUNDARY) {
            saw_hot_boundary = 1;
            // After the Hot Bundle, keep metadata-header reads small so cold pages aren't over-fetched.
            if (sb.cap > 4096u) sb.cap = 4096u;
            pos += length;
            continue;
        }
        int index = section_index(type);
        uint32_t version = snapshot_version_of(flags);
        if (index < 0) {
            if (restore->extra_section) {
                unsigned char *ebuf = length ? malloc((size_t)length) : NULL;
                if (length && !ebuf) {
                    error = FAIL(restore, -LINUX_ENOMEM, "out of memory");
                    break;
                }
                error = length ? source_buf_read(&sb, pos, (size_t)length, ebuf) : 0;
                if (!error) {
                    SnapshotReader er = {.data = ebuf, .size = (size_t)length};
                    error = restore->extra_section(restore, type, flags, &er);
                    if (error && !restore->message[0]) FAIL(restore, error, "cannot restore section %u", type);
                }
                free(ebuf);
                if (error) break;
            } else if (flags & SNAPSHOT_REQUIRED) {
                error = FAIL(restore, -LINUX_ENOTSUP, "the snapshot has a section (%u) this worker does not know", type);
            }
            pos += length;
            continue;
        }
        if (version > sections[index].version) {
            error = FAIL(restore, -LINUX_ENOTSUP, "the snapshot's %s section is of version %u, newer than this worker reads (%u)",
                         sections[index].name, version, sections[index].version);
            break;
        }
        if (type == SNAPSHOT_COLD_BLOB && restore->lazy && state.lazy_toc) {
            uint64_t blob_base = restore->source_base + pos;
            for (size_t i = 0; i < state.lazy_toc_count; ++i) {
                const LazyTocEntry *e = &state.lazy_toc[i];
                error = snapshot_lazy_add(restore->lazy, e->start, e->raw_len, blob_base + e->rel_off,
                                          e->comp_len, e->codec, e->shared, NULL);
                if (error) {
                    error = FAIL(restore, error, "cannot register lazy TOC memory at 0x%llx",
                                 (unsigned long long)e->start);
                    break;
                }
            }
            free(state.lazy_toc);
            state.lazy_toc = NULL;
            state.lazy_toc_count = 0;
            pos += length;
            continue;
        }
        if (type == SNAPSHOT_PAGES_COMPRESSED && restore->lazy && length >= 16) {
            unsigned char cbuf[16];
            error = source_buf_read(&sb, pos, sizeof(cbuf), cbuf);
            if (error) {
                error = FAIL(restore, error, "cannot read compressed page header");
                break;
            }
            uint64_t start = read_le64(cbuf);
            uint32_t raw_len = read_le32(cbuf + 8);
            uint8_t codec = cbuf[12];
            uint64_t comp_len = length - 16;
            size_t page = restore->memory->memory->page_size;
            if (!raw_len || (raw_len % page) || !comp_len) {
                error = FAIL(restore, -LINUX_EINVAL, "the snapshot's compressed memory is damaged");
                break;
            }
            int found = 0, eager = 0;
            for (size_t i = 0; i < state.region_count; ++i) {
                GuestRegion region = state.regions[i];
                if (region_holds(region, start, raw_len) && inaccessible(region)) {
                    eager = 1; // restore_pages_compressed writes it now (open_inaccessible)
                    break;
                }
                if (region_holds(region, start, raw_len)) {
                    int shared = (region.permissions & GUEST_SHARED) != 0;
                    uint64_t payload_off = restore->source_base + pos + 16;
                    if (!saw_hot_boundary) {
                        if (payload_off < hot_start) hot_start = payload_off;
                        if (payload_off + comp_len > hot_end) hot_end = payload_off + comp_len;
                    }
                    error = snapshot_lazy_add(restore->lazy, start, raw_len, payload_off, comp_len,
                                              codec, shared, NULL);
                    if (error) error = FAIL(restore, error, "cannot register lazy compressed memory at 0x%llx",
                                            (unsigned long long)start);
                    found = 1;
                    break;
                }
            }
            if (!eager) {
                if (!found)
                    error = FAIL(restore, -LINUX_EINVAL, "the snapshot has memory at 0x%llx outside its mappings",
                                 (unsigned long long)start);
                pos += length;
                continue;
            }
        }
        if (type == SNAPSHOT_PAGES && restore->lazy && length >= 8) {
            unsigned char sbuf[8];
            error = source_buf_read(&sb, pos, sizeof(sbuf), sbuf);
            if (error) {
                error = FAIL(restore, error, "cannot read snapshot page header");
                break;
            }
            uint64_t start = read_le64(sbuf);
            uint64_t bytes = length - 8;
            size_t page = restore->memory->memory->page_size;
            if (bytes % page) {
                error = FAIL(restore, -LINUX_EINVAL, "the snapshot's memory is damaged");
                break;
            }
            int found = 0, eager = 0;
            for (size_t i = 0; i < state.region_count; ++i) {
                GuestRegion region = state.regions[i];
                if (region_holds(region, start, bytes) && inaccessible(region)) {
                    eager = 1; // restore_pages writes it now (open_inaccessible)
                    break;
                }
                if (region_holds(region, start, bytes)) {
                    int shared = (region.permissions & GUEST_SHARED) != 0;
                    uint64_t payload_off = restore->source_base + pos + 8;
                    if (!saw_hot_boundary) {
                        if (payload_off < hot_start) hot_start = payload_off;
                        if (payload_off + bytes > hot_end) hot_end = payload_off + bytes;
                    }
                    error = snapshot_lazy_add(restore->lazy, start, bytes, payload_off, bytes,
                                              SNAPSHOT_LAZY_CODEC_RAW, shared, NULL);
                    if (error) error = FAIL(restore, error, "cannot register lazy snapshot memory at 0x%llx",
                                            (unsigned long long)start);
                    found = 1;
                    break;
                }
            }
            if (!eager) {
                if (!found)
                    error = FAIL(restore, -LINUX_EINVAL, "the snapshot has memory at 0x%llx outside its mappings",
                                 (unsigned long long)start);
                pos += length;
                continue;
            }
        }
        unsigned char *payload = length ? malloc((size_t)length) : NULL;
        if (length && !payload) {
            error = FAIL(restore, -LINUX_ENOMEM, "out of memory");
            break;
        }
        if (length) {
            error = source_buf_read(&sb, pos, (size_t)length, payload);
            if (error) {
                free(payload);
                error = FAIL(restore, error, "cannot read snapshot %s section", sections[index].name);
                break;
            }
        }
        SnapshotReader in = {.data = payload, .size = (size_t)length, .position = 0, .error = 0};
        size_t before = state.file_count;
        error = sections[index].read(restore, &state, version, &in);
        // A streamed section normally dies here. A two-pass file such as
        // epoll still needs its original bytes once every fd is installed.
        // Session references borrow their record from the object directory.
        if (state.file_count > before) {
            RestoredFile *file = &state.files[before];
            if (file->kind && file->kind->link && file->record.data == payload) {
                file->owned_record = payload;
                payload = NULL;
            }
        }
        free(payload);
        pos += length;
    }
    if (!error && !saw_end) error = FAIL(restore, -LINUX_EINVAL, "the snapshot is truncated");
    int files_error = finish_files(restore, &state);
    if (!error) error = files_error;
    if (!error) kernel_sysv_snapshot_attached(restore->process->instance, restore->memory->memory);
    if (!restore->session || error) {
        for (size_t i = 0; i < state.tmpfs_count; ++i) kernel_tmpfs_snapshot_finish(state.tmpfs[i]);
        if (restore->process && restore->memory)
            kernel_snapshot_finish_darwin_backings(restore->process->instance, restore->memory->memory);
    }
    free(state.tmpfs);
    if (!error) error = finish_memory(restore, &state);
    if (!error && restore->lazy) {
        if (head_buf && restore->source_base == 0 && head_end > 0) {
            // Install every lazy chunk already downloaded inside the initial 1 MiB fetch (0 extra RTT, 0 wasted bytes).
            (void)snapshot_lazy_fill_from_buffer(restore->lazy, head_buf, 0, head_end, 0, head_end);
        }
        if (saw_hot_boundary && hot_start < hot_end && !(head_buf && restore->source_base == 0 && hot_end <= head_end)) {
            (void)snapshot_lazy_prefetch_source_range(restore->lazy, hot_start, hot_end);
        }
    }
    free(head_buf);
    free(sb.buf);
    if (!error) kernel_process_sigchld_changed(restore->process);
    if (!error) finish_nofile(restore, &state);
    if (!error) finish_personality(restore);
    for (unsigned i = 0; i < SNAPSHOT_LAZY_MAX_BASES; ++i)
        if (state.eager_bases[i].active && state.eager_bases[i].close)
            state.eager_bases[i].close(state.eager_bases[i].handle);
    free(state.lazy_toc);
    free(state.tasks);
    free(state.files);
    free(state.regions);
    free(state.gaps);
    assert(!state.camera_held || restore->process); // held for the process's instance (restore_camera)
    if (state.camera_held) kernel_camera_checkpoint_end(restore->process->instance);
    return error;
}

int kernel_snapshot_prepare_parked(const KernelTask *task, const struct GuestAbi *abi,
                                   GuestContext *regs, uint64_t syscall_number) {
    if (!abi || !regs) return -LINUX_EINVAL;
    GuestRestart kind = abi->restart_kind ? abi->restart_kind(syscall_number) : GUEST_RESTART_SA_RESTART;
    if (kind == GUEST_RESTART_NEVER) {
        if (abi->syscall_return) abi->syscall_return(regs, -LINUX_EINTR);
        return 0;
    }
    // If a parked sleep already reached its monotonic deadline before checkpointing, complete it
    // cleanly with 0 instead of restarting a full sleep on the restoring host.
    if (task && task->park.timeout_ns > 0 && kernel_clock_monotonic_ns() >= task->park.timeout_ns) {
        int is_sleep = (abi->machine == GUEST_X86_64 && (syscall_number == 35 || syscall_number == 230)) ||
                       (abi->machine == GUEST_AARCH64 && (syscall_number == 101 || syscall_number == 115));
        if (is_sleep) {
            if (abi->syscall_return) abi->syscall_return(regs, 0);
            return 0;
        }
    }
    if (abi->syscall_restart) abi->syscall_restart(regs, syscall_number);
    return 0;
}
