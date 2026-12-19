#ifndef VMIA_CORE_REMOTE_H
#define VMIA_CORE_REMOTE_H

// Requests to another process of the instance (refactor/32-ptrace.md, 3.3): its memory read or
// written, whether it runs or not (process_vm_readv, process_vm_writev, PTRACE_PEEK* and POKE*,
// /proc/PID/mem), and what a thread stopped for its tracer answers itself (its registers:
// core/task/ptrace.c). Another process
// is another host process, whose memory only it can reach: the relay thread of that host process
// (kernel_signal_relay) answers memory requests, under its address space's read lock, as Linux's
// access_process_vm reads a running process's memory beside its threads. The request is a record of
// the process table (KernelRemoteRequest), its bytes the requester's transfer block, at most
// KERNEL_TRANSFER_BLOCK of them at a time.

#include "core/instance/process_table.h"
#include "core/task/sys_signal.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelProcess;

// What a request asks (KernelRemoteRequest.op). The relay answers the memory ones, and makes a
// thread of its process look at a trap; the others are the stopped thread's (core/task/ptrace.c).
enum {
    KERNEL_REMOTE_READ = 1,   // `length` bytes at `address`: as many as can be read from there
    KERNEL_REMOTE_WRITE,      // the input to `address`: as many as the guest may write there
    KERNEL_REMOTE_FORCE_READ,  // as a debugger reads (FOLL_FORCE): what the guest may not read too
    KERNEL_REMOTE_FORCE_WRITE, // as a debugger writes (FOLL_FORCE): its code too
    KERNEL_REMOTE_TRAP,        // thread `address` of the process looks at the trap its tracer set
                               // (kernel_signal_trap): PTRACE_INTERRUPT
    KERNEL_REMOTE_FD_LINK,     // describe fd `address` of target process into output (NUL-terminated)
    KERNEL_REMOTE_FD_LIST,     // list open int32_t fd numbers of target process into output
    KERNEL_REMOTE_MM_AREAS,    // its arguments' and environment's addresses (KernelMmAreas)
    KERNEL_REMOTE_STATUS,      // what thread `address` shows in /proc/PID/status (KernelTaskStatus)
    KERNEL_REMOTE_MAPS,        // its mappings from `address` on, as KernelMapRecords
    KERNEL_REMOTE_THREAD_OPS = 16,
};

// Makes `request` (its answerer, op, target and address) of thread `task`, with `size` input bytes
// at `input` (at most KERNEL_TRANSFER_BLOCK), and waits for its answer: the result, with up to
// `capacity` bytes of what came back copied to `output` and request->size what came back. -ESRCH
// (kernel_ptable_remote_call), -EINTR for a signal before anyone took it, -ENOMEM when the host
// cannot commit the transfer block, -ENOSYS without an instance.
int64_t kernel_remote_call(struct KernelTask *task, KernelRemoteRequest *request, const void *input,
                           void *output, size_t capacity);

// `size` bytes of process `pid`'s memory (its canonical pid) at `address`, to or from `buffer` in
// this process: the bytes done, which stop at the first that cannot be, or a negative Linux errno
// (-ESRCH: no such process, or `space`, when not 0, is no longer its address space:
// kernel_ptable_space). A process's own memory is copied directly. With `force`, as a debugger
// (Linux's FOLL_FORCE): what the guest may not read (PROT_NONE) or write (its code) too.
int64_t kernel_remote_read(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address, void *buffer,
                           size_t size, int force);
int64_t kernel_remote_write(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address,
                            const void *buffer, size_t size, int force);
int64_t kernel_remote_fd_link(struct KernelTask *task, int32_t pid, int fd, char *out, size_t capacity);

// Where process `pid`'s memory holds its arguments and environment, as Linux's mm has them
// (GuestMemory.arg_start and the rest): its own, or what its relay answers. 0, or a negative Linux
// errno. All four are 0 where they are not known (a memory restored from a snapshot).
typedef struct {
    uint64_t arg_start, arg_end, env_start, env_end;
} KernelMmAreas;
int kernel_remote_mm_areas(struct KernelTask *task, int32_t pid, KernelMmAreas *out);
// What /proc/PID/status shows of a thread that only its own host process knows: its signals
// (core/task/sys_signal.h), its process's umask and the size of its address space, the mlock'ed
// part of it, its seccomp mode and filters.
typedef struct {
    KernelSignalStatus signals;
    uint64_t vm_size, vm_locked;
    uint32_t umask; // UINT32_MAX: no file state (Linux shows no Umask line then)
    uint32_t seccomp, seccomp_filters;
} KernelTaskStatus;
// Of thread `tid` of process `pid`: its own process's, or what its relay answers. 0, or a
// negative Linux errno (-ESRCH: no such thread or process).
int kernel_remote_task_status(struct KernelTask *task, int32_t pid, int32_t tid, KernelTaskStatus *out);

// One mapping of a process, as /proc/PID/maps shows it (core/fs/procfs.c formats it): `name_length`
// bytes of its file's name follow (no NUL), then padding to 8 bytes.
typedef struct {
    uint64_t start, end, offset, dev, ino;
    uint32_t permissions; // GUEST_READ, GUEST_WRITE, GUEST_EXEC, GUEST_SHARED
    uint16_t flags;       // KERNEL_MAP_*
    uint16_t name_length;
} KernelMapRecord;
enum {
    KERNEL_MAP_STACK = 1, // the main thread's stack: " [stack]"
    KERNEL_MAP_NAMED = 2, // a file's mapping whose name is known: " " and the name
    KERNEL_MAP_END = 4,   // no mapping: the ones before it were the last
};
// The size of a record with its name and padding.
static inline size_t kernel_map_record_size(const KernelMapRecord *record) {
    return (sizeof(*record) + record->name_length + 7) & ~(size_t)7;
}
// Records of process `pid`'s mappings that start at `cursor` or above, in address order, as many as
// fit whole in `capacity` bytes at `out` (aligned to 8), then a KERNEL_MAP_END record when there is
// room and none is left: the bytes written, or a negative Linux errno. Its own process's from its memory; another's from what its relay answers,
// a transfer block at most.
int64_t kernel_remote_maps(struct KernelTask *task, int32_t pid, uint64_t cursor, void *out, size_t capacity);

int64_t kernel_remote_fd_list(struct KernelTask *task, int32_t pid, int32_t *fds, size_t max_fds);

// The relay of `process`'s host process (`relay`, its stand-in task, holding the SIGNAL class's
// locks, or the host's lock): answers the memory requests made of it.
void kernel_remote_serve(struct KernelProcess *process, struct KernelTask *relay);

// process_vm_readv and process_vm_writev (`write`).
int64_t kernel_sys_process_vm(struct KernelTask *task, const uint64_t args[6], int write);

#endif
