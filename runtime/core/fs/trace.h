#ifndef VMIA_CORE_FS_TRACE_H
#define VMIA_CORE_FS_TRACE_H

// tracefs's ring buffer and the files over it (refactor/43-android-devices.md, "tracefs"):
// trace_marker, trace and tracing_on, as Linux's kernel/trace with the nop tracer and no event
// enabled. Android's libcutils (atrace) opens trace_marker at its first trace point and writes
// "B|PID|NAME", "E|PID" and the like to it.
//
// One ring per instance, in its shared memory: what any process writes to trace_marker, any
// process reads in trace. A write(2) to trace_marker is one entry (tracing_mark_write), the text
// as written, at most KERNEL_TRACE_MARKER_MAX bytes (what one entry of Linux's default 4 KiB
// sub-buffers holds: a longer write takes that much and says so); EBADF while tracing_on is 0,
// as Linux's when the ring buffer does not record. trace reads as Linux's default output: the
// header, then each entry "COMM-PID [CPU] FLAGS SECONDS.MICROS: tracing_mark_write: TEXT", a
// newline added to a text that has none; COMM is "<...>" (no command lines are saved: Linux's
// saved_cmdlines fills only from the sched_switch event), PID the writer's thread, CPU 000 (the
// guest's threads are tied to no CPU it can name, as getcpu says), the time the instance's
// monotonic clock (trace_clock "local"). Opening trace for writing with O_TRUNC empties the ring;
// a write to it is taken and does nothing. When the ring is full, the oldest entries go (Linux's
// overwrite mode); "entries-in-buffer/entries-written" counts both. tracing_on reads "1" or "0"
// and takes a decimal number (0 stops recording, any other starts it). The three files keep a
// mode, owner and group of their own, which chmod and chown change (init's "chmod 0222
// .../trace_marker").
//
// Not done: events (but the syscall formats sysfs.c's tracefs shows for perf), tracers, ftrace,
// trace_pipe, per_cpu, instances, options, buffer_size_kb (the ring is KERNEL_TRACE_BYTES for
// the whole instance) and trace_marker_raw. debugfs's "tracing" is tracefs (core/fs/power.c),
// as Linux's automount makes it, but without a mount of its own in mountinfo. A snapshot does not
// record the ring.

#include "core/fs/fs.h"

#include <stdatomic.h>
#include <stdint.h>

enum {
    KERNEL_TRACE_BYTES = 64 * 1024,
    KERNEL_TRACE_MARKER_MAX = 4054,
    KERNEL_TRACE_FILE_TRACE = 0, KERNEL_TRACE_FILE_MARKER, KERNEL_TRACE_FILE_ON, KERNEL_TRACE_FILES,
};

typedef struct {
    uint32_t set; // 0: the file's own mode and owner, root's
    uint32_t mode, uid, gid;
} KernelTraceOwner;

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is an empty
// ring that records. Entries lie in `ring` from `head`, `used` bytes, each a header and its text
// padded to 8 bytes, wrapping around the end. Transient: a snapshot does not record it.
typedef struct {
    _Atomic uint32_t lock;
    uint8_t off;              // tracing_on 0
    uint32_t head, used;      // the oldest entry's offset, and the bytes the entries take
    uint64_t entries, written; // entries in the ring, and written since the last clear
    KernelTraceOwner owners[KERNEL_TRACE_FILES];
    _Alignas(8) unsigned char ring[KERNEL_TRACE_BYTES];
} KernelTrace;

struct Instance;

// Which of the files `name` is (a name in tracefs's top directory), or -1.
int kernel_trace_file_named(const char *name);
// Opens file `file` of the instance's ring with open(2)'s flags.
int kernel_trace_open(struct Instance *instance, int file, uint64_t flags, KernelOpened *out);
// The same, opened below debugfs's "tracing" (`below` nonzero, core/fs/power.c) or at tracefs's top.
int kernel_trace_open_below(struct Instance *instance, int file, uint64_t flags, int below, KernelOpened *out);
// The path of `file`, if it is one of the ring's files opened as `below` says: "/NAME" inside tracefs,
// "/tracing/NAME" inside debugfs (KernelFsOps.describe_file, what /proc/PID/fd names it by, which
// zygote checks against its list of files a fork may keep open). -LINUX_ENOENT for any other.
int kernel_trace_describe(const GuestFdResource *file, int below, char *out, size_t cap);
int kernel_trace_stat(struct Instance *instance, int file, KernelStat *out);
// chmod (`change_owner` 0) or chown of file `file`.
int kernel_trace_change(struct Instance *instance, int file, uint32_t uid, uint32_t gid, uint32_t mode,
                        int change_owner);
// Appends one trace_marker entry of thread `tid`: what Linux's tracing_mark_write does with a
// write of `length` bytes. The bytes taken, or -LINUX_EBADF while tracing is off.
int64_t kernel_trace_mark(struct Instance *instance, int32_t tid, const void *text, size_t length);

#endif
