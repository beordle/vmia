#ifndef VMIA_CORE_FS_KMSG_H
#define VMIA_CORE_FS_KMSG_H

// The kernel's log, as Linux's printk ring keeps it, and /dev/kmsg's view of it (devfs, 1:11;
// refactor/43-android-devices.md, "/dev/kmsg").
//
// One log per instance, in its shared memory: what any process writes to /dev/kmsg, any process
// reads. A write(2) is one record, its level and facility from a "<N>" prefix as Linux parses one
// (LOG_USER and the default level 4 without); one trailing newline is not part of the text, and a
// record without one is not final: readers see it once the next record comes, as Linux's. A
// read(2) is one record, as Linux formats it for /dev/kmsg: "PRI,SEQ,USEC,-;TEXT\n", the text's
// unprintable bytes and backslashes as \xNN, EINVAL when the buffer is too small for it (and the
// record is passed over). Each open
// file description reads from its own position, which starts at the oldest record; when the
// writers overtake it, the next read fails with EPIPE once and goes on from the oldest record
// left, and poll says so with POLLERR | POLLPRI. lseek(0, SEEK_SET / SEEK_DATA / SEEK_END) moves
// it to the oldest record, the first after the last clear, or past the newest.
//
// syslog(2) and /proc/kmsg read the same log as Linux's do_syslog: one reader for the whole
// instance (its position in the log, and how much of its record it has read), records as
// "<PRI>[SECONDS.MICROS] TEXT\n", each line of a record's text with that prefix, the text as
// written. The actions Linux restricts need CAP_SYSLOG or CAP_SYS_ADMIN; with
// kernel.dmesg_restrict 0 (the default) READ_ALL and SIZE_BUFFER need neither.
//
// Not done (refactor/43-android-devices.md): the rate limit of user writes (Linux's
// printk.devkmsg=ratelimit default; this log takes every write, as printk.devkmsg=on), and the
// console: no record is printed anywhere, so the console's level is kept and has no effect.

#include "core/event/wake.h"
#include "core/instance/instance_limits.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifndef HOST_KMSG_BYTES
#define HOST_KMSG_BYTES (128u * 1024u) // Linux's CONFIG_LOG_BUF_SHIFT=17
#endif

enum {
    KERNEL_KMSG_BYTES = HOST_KMSG_BYTES,
    KERNEL_KMSG_WRITE_MAX = 1024, // the longest write(2) taken, as Linux's PRINTKRB_RECORD_MAX
    KERNEL_KMSG_DEFAULT_LEVEL = 4, // CONFIG_MESSAGE_LOGLEVEL_DEFAULT
    KERNEL_KMSG_USER = 1,          // LOG_USER: a write's facility without one of its own
};

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is an empty log
// whose first record will be number 0. Records lie in `ring` one after another, each a
// KernelKmsgRecord and its text padded to 8 bytes, from `head` to `tail`, wrapping to the start
// where one does not fit before the end (a record of length KERNEL_KMSG_WRAP marks that).
// Transient: a snapshot does not record the log.
typedef struct {
    _Atomic uint32_t lock;
    KernelWakePoint changed; // a record arrived
    uint64_t first, next;    // the records [first, next) are in the ring
    uint32_t open_last;      // record next - 1 had no newline: readers do not see it yet
    uint64_t clear;          // the first record after the last clear (SEEK_DATA)
    uint32_t head, tail;     // where record `first` starts, and where record `next` will
    uint32_t used;           // bytes from head to tail, the wrap's padding included
    uint64_t syslog_seq;     // syslog(2)'s and /proc/kmsg's reader: its next record
    uint32_t syslog_offset;  // where that record was last seen (a hint)
    uint32_t syslog_partial; // the bytes of it already read
    uint8_t console_level;   // the console's level, CONSOLE_LOGLEVEL_DEFAULT (7) while 0
    uint8_t console_saved;   // the level CONSOLE_OFF saved, none while 0
    _Atomic uint8_t dmesg_restrict; // kernel.dmesg_restrict
    _Alignas(8) unsigned char ring[KERNEL_KMSG_BYTES];
} KernelKmsg;

struct Instance;

// A reader's position: the number of the next record it reads, and where in the ring that record
// was last seen (a hint, checked against the record's number).
typedef struct {
    uint64_t seq;
    uint32_t offset;
} KernelKmsgPosition;

// Appends one record of `level` and `facility` (Linux's pri: facility << 3 | level), its text
// `text` of `length` bytes, at the guest's monotonic time, and wakes readers. Readers see it now
// when `final`, else when the next record comes (and with it). 0, or -LINUX_EINVAL for a text
// longer than KERNEL_KMSG_WRITE_MAX.
int kernel_kmsg_append(struct Instance *instance, unsigned facility, unsigned level, const char *text, size_t length,
                       int final);

// write(2) on /dev/kmsg: `buffer` is one record, with its "<N>" prefix if any. `length` or a
// negative Linux errno.
int64_t kernel_kmsg_write(struct Instance *instance, const void *buffer, size_t length);

// read(2) on /dev/kmsg from *position, which moves on past the record read: its length, or
// -LINUX_EAGAIN when there is none yet (the caller waits on the log's wake point, armed first:
// kernel_kmsg_point), -LINUX_EPIPE when records were lost before *position (which then is the
// oldest one's), -LINUX_EINVAL when `capacity` is too small for the record (which is passed over,
// as Linux's reader passes it).
int64_t kernel_kmsg_read(struct Instance *instance, KernelKmsgPosition *position, void *buffer, size_t capacity);

// A new reader's position: the oldest record's.
KernelKmsgPosition kernel_kmsg_first(struct Instance *instance);

// lseek(2) on /dev/kmsg: 0, -LINUX_ESPIPE for an offset other than 0, -LINUX_EINVAL for another
// `whence` than SEEK_SET, SEEK_DATA and SEEK_END.
int64_t kernel_kmsg_seek(struct Instance *instance, KernelKmsgPosition *position, int64_t offset, int whence);

// poll(2) on /dev/kmsg at `position`: GUEST_EVENT_IN | GUEST_EVENT_RDNORM when a record is there to
// read, with GUEST_EVENT_ERR | GUEST_EVENT_PRI when records were lost before it; else 0.
uint32_t kernel_kmsg_poll(struct Instance *instance, KernelKmsgPosition position);

// syslog(2)'s actions, as Linux numbers them.
enum {
    KERNEL_SYSLOG_CLOSE,
    KERNEL_SYSLOG_OPEN,
    KERNEL_SYSLOG_READ,
    KERNEL_SYSLOG_READ_ALL,
    KERNEL_SYSLOG_READ_CLEAR,
    KERNEL_SYSLOG_CLEAR,
    KERNEL_SYSLOG_CONSOLE_OFF,
    KERNEL_SYSLOG_CONSOLE_ON,
    KERNEL_SYSLOG_CONSOLE_LEVEL,
    KERNEL_SYSLOG_SIZE_UNREAD,
    KERNEL_SYSLOG_SIZE_BUFFER,
};

// check_syslog_permissions: whether a caller may do `action`, `privileged` when it has CAP_SYSLOG
// or CAP_SYS_ADMIN; `from_proc` for /proc/kmsg, whose reads were checked at its open (OPEN). 0 or
// -LINUX_EPERM.
int kernel_kmsg_syslog_allowed(struct Instance *instance, int action, int privileged, int from_proc);

// do_syslog's `action`, allowed (above), `buffer` of `length` bytes for the reads, `length` the
// level for CONSOLE_LEVEL. Its result, or a negative Linux errno: -LINUX_EAGAIN for READ when
// there is nothing unread (the caller waits on kernel_kmsg_point and tries again), -LINUX_EINVAL
// for an action Linux does not have. SIZE_UNREAD counts records `from_proc`, else bytes.
int64_t kernel_kmsg_syslog(struct Instance *instance, int action, void *buffer, size_t length, int from_proc);

// kernel.dmesg_restrict: 0 or 1.
unsigned kernel_kmsg_dmesg_restrict(struct Instance *instance);
void kernel_kmsg_set_dmesg_restrict(struct Instance *instance, unsigned restrict_);

// What readers wait on: notified at each append.
KernelWakePoint *kernel_kmsg_point(struct Instance *instance);

#endif
