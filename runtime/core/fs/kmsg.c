// The kernel's log and /dev/kmsg's records (core/fs/kmsg.h).

#include "core/fs/kmsg.h"

#include "core/fd/fd_events.h"
#include "core/fd/fd_table.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t seq;
    int64_t time_ns; // the guest's monotonic clock
    uint32_t length; // of the text; KERNEL_KMSG_WRAP: the rest of the ring is padding
    uint8_t facility, level;
    uint16_t reserved;
} KernelKmsgRecord;

enum { KERNEL_KMSG_WRAP = UINT32_MAX, KERNEL_KMSG_ESCAPED = 4 }; // \xNN

_Static_assert(KERNEL_KMSG_BYTES % 8 == 0 && KERNEL_KMSG_BYTES >= 4 * KERNEL_KMSG_WRITE_MAX,
               "the ring holds records of 8-byte alignment, several of the longest");

static KernelKmsg *log_of(Instance *instance) { return instance->kmsg; }

static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &log_of(instance)->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&log_of(instance)->lock); }

static uint32_t footprint(uint32_t length) { return (uint32_t)((sizeof(KernelKmsgRecord) + length + 7u) & ~7u); }

static KernelKmsgRecord *record_at(KernelKmsg *log, uint32_t offset) { return (KernelKmsgRecord *)(log->ring + offset); }

// Where the record at `at` really starts: at the ring's start where `at` is the wrap's padding,
// which may be too short to hold a header (every record's footprint is a multiple of 8).
static uint32_t record_start(KernelKmsg *log, uint32_t at) {
    return KERNEL_KMSG_BYTES - at < sizeof(KernelKmsgRecord) || record_at(log, at)->length == KERNEL_KMSG_WRAP ? 0 : at;
}

// Under the lock: drops the oldest record, with the padding before it.
static void drop_oldest(KernelKmsg *log) {
    uint32_t at = record_start(log, log->head);
    if (at != log->head) log->used -= KERNEL_KMSG_BYTES - log->head;
    uint32_t size = footprint(record_at(log, at)->length);
    log->used -= size;
    log->head = (at + size) % KERNEL_KMSG_BYTES;
    ++log->first;
    if (log->clear < log->first) log->clear = log->first;
}

// Under the lock: where a record of `size` bytes goes, the oldest records dropped to make room. The
// records lie from head to tail; the free space is [tail, end) and [0, head) while they do not
// wrap (tail > head, or the log is empty), else [tail, head).
static uint32_t make_room(KernelKmsg *log, uint32_t size) {
    for (;;) {
        if (log->first == log->next) {
            log->head = log->tail = log->used = 0;
            return 0;
        }
        if (log->tail > log->head) {
            if (KERNEL_KMSG_BYTES - log->tail >= size) return log->tail;
            if (log->head >= size) { // to the start, the rest of the ring padding
                uint32_t padding = KERNEL_KMSG_BYTES - log->tail;
                if (padding >= sizeof(KernelKmsgRecord)) record_at(log, log->tail)->length = KERNEL_KMSG_WRAP;
                log->used += padding;
                log->tail = 0;
                return 0;
            }
        } else if (log->head - log->tail >= size) {
            return log->tail;
        }
        drop_oldest(log);
    }
}

int kernel_kmsg_append(Instance *instance, unsigned facility, unsigned level, const char *text, size_t length,
                       int final) {
    if (length > KERNEL_KMSG_WRITE_MAX) return -LINUX_EINVAL;
    KernelKmsg *log = log_of(instance);
    uint32_t size = footprint((uint32_t)length);
    int64_t now = kernel_clock_monotonic_ns();
    lock(instance);
    uint32_t at = make_room(log, size);
    KernelKmsgRecord *record = record_at(log, at);
    *record = (KernelKmsgRecord){.seq = log->next, .time_ns = now, .length = (uint32_t)length,
                                 .facility = (uint8_t)facility, .level = (uint8_t)(level & 7u)};
    memcpy(record + 1, text, length);
    log->tail = (at + size) % KERNEL_KMSG_BYTES;
    log->used += size;
    ++log->next;
    log->open_last = !final;
    unlock(instance);
    kernel_wake_notify(instance->wake, &log->changed, GUEST_EVENT_IN);
    return 0;
}

int64_t kernel_kmsg_write(Instance *instance, const void *buffer, size_t length) {
    if (length > KERNEL_KMSG_WRITE_MAX) return -LINUX_EINVAL;
    const char *line = buffer, *end = line + length;
    unsigned level = KERNEL_KMSG_DEFAULT_LEVEL, facility = KERNEL_KMSG_USER;
    // devkmsg_write: "<N>" sets the level (N & 7) and, when N >> 3 is not 0, the facility.
    if (line < end && *line == '<') {
        const char *p = line + 1;
        uint64_t value = 0;
        while (p < end && *p >= '0' && *p <= '9') value = value * 10 + (uint64_t)(*p++ - '0');
        if (p < end && *p == '>') {
            level = (unsigned)(value & 7u);
            if (value >> 3) facility = (unsigned)((value >> 3) & 0xffu);
            line = p + 1;
        }
    }
    size_t text = (size_t)(end - line);
    int newline = text && line[text - 1] == '\n';
    int error = kernel_kmsg_append(instance, facility, level, line, text - (size_t)newline, newline); // vprintk_store
    return error ? error : (int64_t)length;
}

// Under the lock: the record numbered `seq`, in [first, next), at the hint `offset` or found from
// the oldest record on; *offset is where it starts.
static const KernelKmsgRecord *find(KernelKmsg *log, uint64_t seq, uint32_t *offset) {
    uint32_t at = *offset;
    if (at < KERNEL_KMSG_BYTES && !(at & 7u)) {
        at = record_start(log, at);
        const KernelKmsgRecord *hinted = record_at(log, at);
        // A hint past a reset of the log may meet any bytes: they must stay inside the ring.
        if (hinted->seq == seq && hinted->length <= KERNEL_KMSG_WRITE_MAX &&
            footprint(hinted->length) <= KERNEL_KMSG_BYTES - at) {
            *offset = at;
            return hinted;
        }
    }
    at = log->head;
    for (uint64_t n = log->first;; ++n) {
        at = record_start(log, at);
        const KernelKmsgRecord *record = record_at(log, at);
        if (n == seq) {
            *offset = at;
            return record;
        }
        at = (at + footprint(record->length)) % KERNEL_KMSG_BYTES;
    }
}

// Formats `record` as /dev/kmsg gives it: its length, or 0 when it does not fit in `capacity`.
static size_t format(const KernelKmsgRecord *record, char *out, size_t capacity) {
    char header[96];
    uint64_t usec = record->time_ns > 0 ? (uint64_t)record->time_ns / 1000u : 0;
    int n = snprintf(header, sizeof(header), "%u,%llu,%llu,-;", (unsigned)record->facility << 3 | record->level,
                     (unsigned long long)record->seq, (unsigned long long)usec);
    size_t size = (size_t)n;
    const unsigned char *text = (const unsigned char *)(record + 1);
    for (uint32_t i = 0; i < record->length; ++i)
        size += text[i] < ' ' || text[i] >= 127 || text[i] == '\\' ? KERNEL_KMSG_ESCAPED : 1;
    if (++size > capacity) return 0; // and the newline
    memcpy(out, header, (size_t)n);
    char *p = out + n;
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < record->length; ++i) {
        unsigned char c = text[i];
        if (c < ' ' || c >= 127 || c == '\\') *p++ = '\\', *p++ = 'x', *p++ = hex[c >> 4], *p++ = hex[c & 15u];
        else *p++ = (char)c;
    }
    *p++ = '\n';
    return size;
}

int64_t kernel_kmsg_read(Instance *instance, KernelKmsgPosition *position, void *buffer, size_t capacity) {
    KernelKmsg *log = log_of(instance);
    // The longest record formatted: its header and every byte escaped.
    char out[96 + KERNEL_KMSG_WRITE_MAX * KERNEL_KMSG_ESCAPED + 1];
    lock(instance);
    if (position->seq < log->first) {
        *position = (KernelKmsgPosition){log->first, log->head};
        unlock(instance);
        return -LINUX_EPIPE;
    }
    if (position->seq >= log->next - log->open_last) {
        unlock(instance);
        return -LINUX_EAGAIN;
    }
    uint32_t at = position->offset;
    const KernelKmsgRecord *record = find(log, position->seq, &at);
    size_t size = format(record, out, capacity < sizeof(out) ? capacity : sizeof(out));
    // Past the record even when it did not fit, as devkmsg_read: the reader loses it.
    *position = (KernelKmsgPosition){position->seq + 1, (at + footprint(record->length)) % KERNEL_KMSG_BYTES};
    unlock(instance);
    if (!size) return -LINUX_EINVAL;
    memcpy(buffer, out, size);
    return (int64_t)size;
}

KernelKmsgPosition kernel_kmsg_first(Instance *instance) {
    lock(instance);
    KernelKmsgPosition first = {log_of(instance)->first, log_of(instance)->head};
    unlock(instance);
    return first;
}

int64_t kernel_kmsg_seek(Instance *instance, KernelKmsgPosition *position, int64_t offset, int whence) {
    if (offset) return -LINUX_ESPIPE;
    KernelKmsg *log = log_of(instance);
    lock(instance);
    int64_t result = 0;
    if (whence == 0) *position = (KernelKmsgPosition){log->first, log->head}; // SEEK_SET
    else if (whence == KERNEL_SEEK_DATA) *position = (KernelKmsgPosition){log->clear, log->head};
    else if (whence == 2) *position = (KernelKmsgPosition){log->next, log->tail}; // SEEK_END
    else result = -LINUX_EINVAL;
    unlock(instance);
    return result;
}

uint32_t kernel_kmsg_poll(Instance *instance, KernelKmsgPosition position) {
    KernelKmsg *log = log_of(instance);
    lock(instance);
    uint32_t mask = 0;
    if (position.seq < log->next - log->open_last) mask = GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    if (position.seq < log->first) mask |= GUEST_EVENT_ERR | GUEST_EVENT_PRI;
    unlock(instance);
    return mask;
}

KernelWakePoint *kernel_kmsg_point(Instance *instance) { return &log_of(instance)->changed; }

// ---- syslog(2) and /proc/kmsg ------------------------------------------------------------------

enum { CONSOLE_LOGLEVEL_DEFAULT = 7, CONSOLE_LOGLEVEL_MIN = 1 };

// The bytes [skip, skip + capacity) of `record` as syslog formats it (record_print_text with the
// syslog prefix and the time), at `out`; returns the whole of its length.
static size_t syslog_text(const KernelKmsgRecord *record, char *out, size_t skip, size_t capacity) {
    char prefix[48];
    uint64_t ns = record->time_ns > 0 ? (uint64_t)record->time_ns : 0;
    int n = snprintf(prefix, sizeof(prefix), "<%u>[%5llu.%06llu] ", (unsigned)record->facility << 3 | record->level,
                     (unsigned long long)(ns / 1000000000u), (unsigned long long)(ns % 1000000000u / 1000u));
    const char *text = (const char *)(record + 1);
    size_t at = 0;
#define EMIT(bytes, count)                                                                                  \
    for (size_t i_ = 0; i_ < (count); ++i_, ++at)                                                           \
        if (at >= skip && at - skip < capacity) out[at - skip] = (bytes)[i_];
    for (size_t start = 0;;) {
        const char *newline = memchr(text + start, '\n', record->length - start);
        size_t end = newline ? (size_t)(newline - text) : record->length;
        EMIT(prefix, (size_t)n);
        EMIT(text + start, end - start);
        EMIT("\n", 1);
        if (!newline) break;
        start = end + 1;
    }
#undef EMIT
    return at;
}

static size_t syslog_size(const KernelKmsgRecord *record) { return syslog_text(record, NULL, 0, 0); }

// Under the lock: the records a reader sees end here (a record without its newline is not yet one).
static uint64_t visible_end(const KernelKmsg *log) { return log->next - log->open_last; }

static uint32_t after(const KernelKmsgRecord *record, uint32_t at) {
    return (at + footprint(record->length)) % KERNEL_KMSG_BYTES;
}

// Under the lock: the reader's record, moved on to the oldest one when the writers overtook it.
static void syslog_catch_up(KernelKmsg *log) {
    if (log->syslog_seq >= log->first) return;
    log->syslog_seq = log->first;
    log->syslog_offset = log->head;
    log->syslog_partial = 0;
}

// syslog_print: as much as fits of what the reader has not read, the first record in part when it
// does not fit whole, the others only whole.
static int64_t syslog_read(KernelKmsg *log, char *out, size_t size) {
    syslog_catch_up(log);
    uint64_t end = visible_end(log);
    if (log->syslog_seq >= end) return -LINUX_EAGAIN;
    size_t length = 0;
    while (size && log->syslog_seq < end) {
        uint32_t at = log->syslog_offset;
        const KernelKmsgRecord *record = find(log, log->syslog_seq, &at);
        size_t skip = log->syslog_partial, whole = syslog_size(record), n;
        if (whole - skip <= size) {
            n = whole - skip;
            ++log->syslog_seq;
            log->syslog_offset = after(record, at);
            log->syslog_partial = 0;
        } else if (!length) {
            n = size;
            log->syslog_offset = at;
            log->syslog_partial += (uint32_t)n;
        } else {
            break;
        }
        syslog_text(record, out + length, skip, n);
        length += n;
        size -= n;
    }
    return (int64_t)length;
}

// syslog_print_all: the newest records since the last clear that fit whole, oldest first.
static int64_t syslog_read_all(KernelKmsg *log, char *out, size_t size, int clear) {
    uint64_t end = visible_end(log), start = log->clear > log->first ? log->clear : log->first;
    uint32_t at = log->head;
    size_t total = 0;
    uint32_t start_at = 0;
    for (uint64_t seq = start; seq < end; ++seq) {
        const KernelKmsgRecord *record = find(log, seq, &at);
        if (seq == start) start_at = at;
        total += syslog_size(record);
        at = after(record, at);
    }
    at = start_at;
    while (total > size && start < end) {
        const KernelKmsgRecord *record = find(log, start++, &at);
        total -= syslog_size(record);
        at = after(record, at);
    }
    size_t length = 0;
    uint64_t seq = start;
    for (; seq < end; ++seq) {
        const KernelKmsgRecord *record = find(log, seq, &at);
        size_t whole = syslog_size(record);
        if (length + whole > size) break;
        syslog_text(record, out + length, 0, whole);
        length += whole;
        at = after(record, at);
    }
    if (clear) log->clear = seq;
    return (int64_t)length;
}

static int64_t syslog_unread(KernelKmsg *log, int from_proc) {
    syslog_catch_up(log);
    uint64_t end = visible_end(log);
    if (log->syslog_seq >= end) return 0;
    if (from_proc) return (int64_t)(end - log->syslog_seq);
    int64_t total = -(int64_t)log->syslog_partial;
    uint32_t at = log->syslog_offset;
    for (uint64_t seq = log->syslog_seq; seq < end; ++seq) {
        const KernelKmsgRecord *record = find(log, seq, &at);
        total += (int64_t)syslog_size(record);
        at = after(record, at);
    }
    return total;
}

int kernel_kmsg_syslog_allowed(Instance *instance, int action, int privileged, int from_proc) {
    if (from_proc && action != KERNEL_SYSLOG_OPEN) return 0;
    if (privileged) return 0;
    int restricted = kernel_kmsg_dmesg_restrict(instance) ||
                     (action != KERNEL_SYSLOG_READ_ALL && action != KERNEL_SYSLOG_SIZE_BUFFER);
    return restricted ? -LINUX_EPERM : 0;
}

int64_t kernel_kmsg_syslog(Instance *instance, int action, void *buffer, size_t length, int from_proc) {
    KernelKmsg *log = log_of(instance);
    int64_t result = 0;
    lock(instance);
    switch (action) {
    case KERNEL_SYSLOG_CLOSE:
    case KERNEL_SYSLOG_OPEN: break;
    case KERNEL_SYSLOG_READ: result = syslog_read(log, buffer, length); break;
    case KERNEL_SYSLOG_READ_ALL:
    case KERNEL_SYSLOG_READ_CLEAR:
        result = syslog_read_all(log, buffer, length, action == KERNEL_SYSLOG_READ_CLEAR);
        break;
    case KERNEL_SYSLOG_CLEAR: log->clear = visible_end(log); break;
    case KERNEL_SYSLOG_CONSOLE_OFF:
        if (!log->console_saved) {
            log->console_saved = log->console_level ? log->console_level : CONSOLE_LOGLEVEL_DEFAULT;
            log->console_level = CONSOLE_LOGLEVEL_MIN;
        }
        break;
    case KERNEL_SYSLOG_CONSOLE_ON:
        if (log->console_saved) {
            log->console_level = log->console_saved;
            log->console_saved = 0;
        }
        break;
    case KERNEL_SYSLOG_CONSOLE_LEVEL:
        if (length < 1 || length > 8) {
            result = -LINUX_EINVAL;
            break;
        }
        log->console_level = (uint8_t)(length < CONSOLE_LOGLEVEL_MIN ? CONSOLE_LOGLEVEL_MIN : length);
        log->console_saved = 0;
        break;
    case KERNEL_SYSLOG_SIZE_UNREAD: result = syslog_unread(log, from_proc); break;
    case KERNEL_SYSLOG_SIZE_BUFFER: result = KERNEL_KMSG_BYTES; break;
    default: result = -LINUX_EINVAL;
    }
    unlock(instance);
    return result;
}

unsigned kernel_kmsg_dmesg_restrict(Instance *instance) {
    return atomic_load(&log_of(instance)->dmesg_restrict);
}

void kernel_kmsg_set_dmesg_restrict(Instance *instance, unsigned restrict_) {
    atomic_store(&log_of(instance)->dmesg_restrict, (uint8_t)(restrict_ != 0));
}
