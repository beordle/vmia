// tracefs's ring buffer: trace_marker, trace and tracing_on (core/fs/trace.h).

#include "core/fs/trace.h"

#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/fs/kernfs.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TRACEFS_MAGIC = 0x74726163, FIRST_INODE = 3520 };

static const struct {
    const char *name;
    uint32_t mode;
} trace_files[KERNEL_TRACE_FILES] = {{"trace", 0640}, {"trace_marker", 0220}, {"tracing_on", 0640}};

typedef struct {
    uint64_t ns;
    int32_t tid;
    uint32_t length;
} Entry;

static KernelTrace *trace_of(Instance *instance) { return instance->trace; }
static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &trace_of(instance)->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&trace_of(instance)->lock); }

static size_t padded(size_t length) { return (length + 7) & ~(size_t)7; }

// The ring's bytes at `offset`, which may wrap.
static void ring_copy_in(KernelTrace *trace, uint32_t offset, const void *from, size_t length) {
    size_t first = KERNEL_TRACE_BYTES - offset < length ? KERNEL_TRACE_BYTES - offset : length;
    memcpy(trace->ring + offset, from, first);
    memcpy(trace->ring, (const unsigned char *)from + first, length - first);
}

static void ring_copy_out(const KernelTrace *trace, uint32_t offset, void *to, size_t length) {
    size_t first = KERNEL_TRACE_BYTES - offset < length ? KERNEL_TRACE_BYTES - offset : length;
    memcpy(to, trace->ring + offset, first);
    memcpy((unsigned char *)to + first, trace->ring, length - first);
}

static uint32_t advance(uint32_t offset, size_t by) { return (uint32_t)((offset + by) % KERNEL_TRACE_BYTES); }

// Under the lock: the oldest entry goes.
static void drop_oldest(KernelTrace *trace) {
    Entry entry;
    ring_copy_out(trace, trace->head, &entry, sizeof(entry));
    size_t size = sizeof(entry) + padded(entry.length);
    trace->head = advance(trace->head, size);
    trace->used -= (uint32_t)size;
    --trace->entries;
}

static void clear(KernelTrace *trace) {
    trace->head = trace->used = 0;
    trace->entries = trace->written = 0;
}

int kernel_trace_file_named(const char *name) {
    for (int file = 0; file < KERNEL_TRACE_FILES; ++file)
        if (!strcmp(trace_files[file].name, name)) return file;
    return -1;
}

int64_t kernel_trace_mark(Instance *instance, int32_t tid, const void *text, size_t length) {
    if (!instance || !instance->trace) return -LINUX_ENODEV;
    if (length > KERNEL_TRACE_MARKER_MAX) length = KERNEL_TRACE_MARKER_MAX;
    Entry entry = {.ns = (uint64_t)kernel_clock_monotonic_ns(), .tid = tid, .length = (uint32_t)length};
    size_t size = sizeof(entry) + padded(length);
    KernelTrace *trace = trace_of(instance);
    lock(instance);
    if (trace->off) {
        unlock(instance);
        return -LINUX_EBADF; // the ring buffer does not record: "as if not open for write"
    }
    while (trace->used + size > KERNEL_TRACE_BYTES) drop_oldest(trace);
    uint32_t at = advance(trace->head, trace->used);
    ring_copy_in(trace, at, &entry, sizeof(entry));
    ring_copy_in(trace, advance(at, sizeof(entry)), text, length);
    trace->used += (uint32_t)size;
    ++trace->entries;
    ++trace->written;
    unlock(instance);
    return (int64_t)length;
}

// ---- What the files show ------------------------------------------------------------------------

typedef struct {
    char *text;
    size_t length, capacity;
    int failed;
} Text;

static void add(Text *text, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void add(Text *text, const char *format, ...) {
    va_list args;
    for (;;) {
        va_start(args, format);
        int n = vsnprintf(text->text ? text->text + text->length : NULL, text->text ? text->capacity - text->length : 0,
                          format, args);
        va_end(args);
        if (n < 0) {
            text->failed = 1;
            return;
        }
        if (text->text && text->length + (size_t)n < text->capacity) {
            text->length += (size_t)n;
            return;
        }
        size_t capacity = (text->capacity ? text->capacity * 2 : 4096) + (size_t)n;
        char *grown = realloc(text->text, capacity);
        if (!grown) {
            text->failed = 1;
            return;
        }
        text->text = grown;
        text->capacity = capacity;
    }
}

// trace: Linux's print_trace_header for the nop tracer with irq-info, then each entry as
// print_trace_line's default output of a print event.
static char *show_trace(Instance *instance, size_t *length) {
    KernelTrace *trace = trace_of(instance);
    Text text = {0};
    char *body = malloc(KERNEL_TRACE_MARKER_MAX + 1);
    if (!body) return NULL;
    lock(instance);
    add(&text, "# tracer: nop\n#\n# entries-in-buffer/entries-written: %llu/%llu   #P:%d\n#\n",
        (unsigned long long)trace->entries, (unsigned long long)trace->written, kernel_online_cpus());
    add(&text, "%s", "#                                _-----=> irqs-off/BH-disabled\n"
                     "#                               / _----=> need-resched\n"
                     "#                              | / _---=> hardirq/softirq\n"
                     "#                              || / _--=> preempt-depth\n"
                     "#                              ||| / _-=> migrate-disable\n"
                     "#                              |||| /     delay\n"
                     "#           TASK-PID     CPU#  |||||  TIMESTAMP  FUNCTION\n"
                     "#              | |         |   |||||     |         |\n");
    uint32_t at = trace->head;
    for (uint64_t i = 0; i < trace->entries; ++i) {
        Entry entry;
        ring_copy_out(trace, at, &entry, sizeof(entry));
        ring_copy_out(trace, advance(at, sizeof(entry)), body, entry.length);
        body[entry.length] = 0;
        uint64_t us = entry.ns / 1000;
        int newline = entry.length && body[entry.length - 1] == '\n';
        add(&text, "%16s-%-7d [%03d] ..... %5llu.%06llu: tracing_mark_write: ", "<...>", (int)entry.tid, 0,
            (unsigned long long)(us / 1000000), (unsigned long long)(us % 1000000));
        // The text as written, which may hold any byte.
        size_t start = text.length;
        add(&text, "%*s%s", (int)entry.length, "", newline ? "" : "\n");
        if (!text.failed) memcpy(text.text + start, body, entry.length);
        at = advance(at, sizeof(entry) + padded(entry.length));
    }
    unlock(instance);
    free(body);
    if (text.failed) {
        free(text.text);
        return NULL;
    }
    *length = text.length;
    return text.text;
}

// ---- Open files ---------------------------------------------------------------------------------

typedef struct {
    Instance *instance;
    int file;
    int below; // opened below debugfs's "tracing" (kernel_trace_open_below), not tracefs's top
    unsigned flags;
    int64_t offset;
    char *text; // what a read from offset 0 generated
    size_t length;
} TraceOpen;

static int64_t tr_pread(void *object, void *buffer, size_t length, int64_t offset) {
    TraceOpen *open = object;
    if (open->file == KERNEL_TRACE_FILE_MARKER) return -LINUX_EINVAL; // no read
    if (offset < 0) return -LINUX_EINVAL;
    if (!offset || !open->text) { // seq_file: a read from the start generates the text anew
        char *text;
        if (open->file == KERNEL_TRACE_FILE_TRACE) {
            text = show_trace(open->instance, &open->length);
        } else {
            text = malloc(4);
            if (text) {
                lock(open->instance);
                open->length = (size_t)snprintf(text, 4, "%d\n", !trace_of(open->instance)->off);
                unlock(open->instance);
            }
        }
        if (!text) return -LINUX_ENOMEM;
        free(open->text);
        open->text = text;
    }
    if ((size_t)offset >= open->length) return 0;
    if (length > open->length - (size_t)offset) length = open->length - (size_t)offset;
    memcpy(buffer, open->text + offset, length);
    return (int64_t)length;
}

static int64_t tr_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    TraceOpen *open = object;
    if ((open->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    int64_t n = tr_pread(object, buffer, length, open->offset);
    if (n > 0) open->offset += n;
    return n;
}

static int64_t tr_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)flags;
    TraceOpen *open = object;
    if (!(open->flags & KOPEN_ACCMODE)) return -LINUX_EBADF;
    if (open->file == KERNEL_TRACE_FILE_TRACE) return (int64_t)length; // tracing_write_stub
    if (open->file == KERNEL_TRACE_FILE_MARKER) {
        KernelTask *task = kernel_current;
        return kernel_trace_mark(open->instance, task ? task->tid : 0, bytes, length);
    }
    // tracing_on: kstrtoul_from_user, base 10, one trailing newline.
    char text[32];
    if (!length || length >= sizeof(text)) return -LINUX_EINVAL;
    memcpy(text, bytes, length);
    text[length] = 0;
    if (text[length - 1] == '\n') text[length - 1] = 0;
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (!*text || *end || errno || !isdigit((unsigned char)*text)) return -LINUX_EINVAL;
    lock(open->instance);
    trace_of(open->instance)->off = value == 0;
    unlock(open->instance);
    return (int64_t)length;
}

static int64_t tr_lseek(void *object, int64_t offset, int whence) {
    TraceOpen *open = object;
    int64_t base = whence == 0 ? 0 : whence == 1 ? open->offset : -1;
    if (base < 0 || offset < -base) return -LINUX_EINVAL;
    open->offset = base + offset;
    return open->offset;
}

static void stat_of(Instance *instance, int file, KernelStat *out) {
    const KernelTraceOwner *owner = &trace_of(instance)->owners[file];
    *out = (KernelStat){.ino = FIRST_INODE + (uint64_t)file, .blksize = 4096, .nlink = 1,
                        .mode = 0100000 | (owner->set ? owner->mode : trace_files[file].mode),
                        .uid = owner->set ? owner->uid : 0, .gid = owner->set ? owner->gid : 0};
}

int kernel_trace_stat(Instance *instance, int file, KernelStat *out) {
    if (!instance || !instance->trace || file < 0 || file >= KERNEL_TRACE_FILES) return -LINUX_ENOENT;
    lock(instance);
    stat_of(instance, file, out);
    unlock(instance);
    return 0;
}

int kernel_trace_change(Instance *instance, int file, uint32_t uid, uint32_t gid, uint32_t mode, int change_owner) {
    if (!instance || !instance->trace || file < 0 || file >= KERNEL_TRACE_FILES) return -LINUX_ENOENT;
    lock(instance);
    KernelTraceOwner *owner = &trace_of(instance)->owners[file];
    if (!owner->set) *owner = (KernelTraceOwner){.set = 1, .mode = trace_files[file].mode};
    if (change_owner) owner->uid = uid, owner->gid = gid;
    owner->mode = mode & 07777;
    unlock(instance);
    return 0;
}

static int tr_fstat(void *object, KernelStat *out) {
    const TraceOpen *open = object;
    return kernel_trace_stat(open->instance, open->file, out);
}

static int tr_fstatfs(void *object, KernelStatfs *out) {
    (void)object;
    *out = (KernelStatfs){.f_type = TRACEFS_MAGIC, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}

static uint32_t tr_poll(void *object) {
    (void)object;
    return GUEST_EVENT_DEFAULT_POLL;
}

static int tr_flags(void *object) { return (int)((TraceOpen *)object)->flags; }

static int tr_fchmod(void *object, uint32_t mode) {
    const TraceOpen *open = object;
    return kernel_trace_change(open->instance, open->file, 0, 0, mode, 0);
}

static int tr_fchown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    const TraceOpen *open = object;
    return kernel_trace_change(open->instance, open->file, uid, gid, mode, 1);
}

static void tr_close(void *object) {
    TraceOpen *open = object;
    free(open->text);
    free(open);
}

// One write(2) is one op call: the limit is above what an entry takes, so a marker write that
// takes KERNEL_TRACE_MARKER_MAX moves less than the limit and sys_file.c does not go on with the
// rest (Linux returns the short count).
static const KernelFileOps trace_file_ops = {
    .scope = KSCOPE_PROCESS, .transfer_limit = 4096, .check_empty_write = 1,
    .get_flags = tr_flags, .read = tr_read, .write = tr_write, .pread = tr_pread, .lseek = tr_lseek,
    .stat = tr_fstat, .statfs = tr_fstatfs, .poll_mask = tr_poll, .chmod = tr_fchmod, .chown = tr_fchown,
    .close = tr_close,
};

int kernel_trace_describe(const GuestFdResource *file, int below, char *out, size_t cap) {
    if (file->kind != GUEST_FILE_KERNEL || file->ops != &trace_file_ops) return -LINUX_ENOENT;
    const TraceOpen *open = file->metadata;
    if (open->below != below) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "%s/%s", below ? "/tracing" : "", trace_files[open->file].name);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_trace_open(Instance *instance, int file, uint64_t flags, KernelOpened *out) {
    return kernel_trace_open_below(instance, file, flags, 0, out);
}

int kernel_trace_open_below(Instance *instance, int file, uint64_t flags, int below, KernelOpened *out) {
    if (!instance || !instance->trace || file < 0 || file >= KERNEL_TRACE_FILES) return -LINUX_ENOENT;
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    TraceOpen *open = calloc(1, sizeof(*open));
    if (!open) return -LINUX_ENOMEM;
    *open = (TraceOpen){.instance = instance, .file = file, .below = below != 0, .flags = (unsigned)flags};
    // tracing_open: opened for writing with O_TRUNC, the ring empties.
    if (file == KERNEL_TRACE_FILE_TRACE && (flags & KOPEN_ACCMODE) && (flags & KOPEN_TRUNC)) {
        lock(instance);
        clear(trace_of(instance));
        unlock(instance);
    }
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &trace_file_ops, .metadata = open}};
    return 0;
}
