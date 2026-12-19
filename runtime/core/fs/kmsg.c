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
