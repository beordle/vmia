#ifndef ELF_RUNTIME_CORE_LEASE_H
#define ELF_RUNTIME_CORE_LEASE_H

// File leases, as Linux's fs/locks.c: fcntl's F_SETLEASE and F_GETLEASE.
//
// A lease belongs to an open file description on a regular file. A read lease (F_RDLCK) needs
// the file open for writing nowhere; a write lease (F_WRLCK) needs it open nowhere else and no
// other lease on it; either needs the caller to own the file (or CAP_LEASE). When any process
// opens the file in a way that conflicts (for writing, against any lease; for reading, against
// a write lease) or truncates it, the lease is broken: its holder gets SIGIO, or the F_SETSIG
// signal with si_code POLL_MSG and si_fd the descriptor F_SETLEASE came through, sent to the
// description's owner (F_SETOWN, which F_SETLEASE sets to the caller's process when it has
// none), and the opener waits until the holder removes or downgrades the lease, or until
// lease-break-time seconds (/proc/sys/fs/lease-break-time, 45) have passed, after which the
// lease goes (or becomes a read lease) all the same. An opener with O_NONBLOCK starts the break
// and fails with EWOULDBLOCK. While a break is pending, F_GETLEASE reports what the lease must
// become. Removing a lease (F_UNLCK) clears the description's owner and F_SETSIG signal.
//
// The leases of an instance live in its shared memory (KernelInstanceShared), so they hold
// between its processes; where the instance has none (macOS), a process keeps its own, which
// its other processes do not see. The signal goes through the process table as kill's do
// (core/fd/fasync.h, kernel_fasync_send).
//
// Not covered: when a write lease is set, only the caller's own process is searched for other
// open descriptions of the file; another process's opens that predate the lease do not refuse
// it. A lease is kept by the process that set it: a description that a fork child inherited
// does not hold it there.

#include "core/fd/fd_table.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdint.h>

struct Instance;
struct KernelProcessTable;

enum {
    LINUX_F_SETLEASE = 1024,
    LINUX_F_GETLEASE = 1025,
    KERNEL_LEASES = 64,            // leases in an instance: F_SETLEASE fails with ENOLCK beyond
    KERNEL_LEASE_BREAK_TIME = 45,  // seconds, Linux's default lease-break-time
};

// One lease. Plain data without pointers, so that the table maps at any address in any process.
typedef struct {
    uint64_t dev, ino;        // the file
    uint64_t description;     // the holder's open file description (its address in the holder)
    int64_t deadline_ns;      // while a break is pending: when it ends regardless (monotonic)
    int32_t pid;              // the holder's process; 0 in a free record
    int32_t fd;               // the descriptor F_SETLEASE came through: the signal's si_fd
    int32_t owner_type, owner; // where the break's signal goes: the description's F_SETOWN
    int32_t signal;           // the description's F_SETSIG: 0 sends SIGIO without siginfo
    uint8_t type;             // LINUX_F_RDLCK or LINUX_F_WRLCK
    uint8_t target;           // while a break is pending, what the lease must become (F_UNLCK,
                              // F_RDLCK); KERNEL_LEASE_SETTLED otherwise
    uint16_t reserved;
} KernelLeaseRecord;

enum { KERNEL_LEASE_SETTLED = 0xff };

typedef struct {
    _Atomic uint32_t lock;   // kernel_ptable_lock_word, where the table is shared
    _Atomic uint32_t count;  // records in use: an open looks no further while it is 0
    uint32_t break_time;     // lease-break-time, in seconds
    uint32_t reserved;
    KernelLeaseRecord records[KERNEL_LEASES];
} KernelLeaseTable;

// Formats zeroed memory as an empty table: writes its break time only (core/instance/instance.h, "Zeroed
// is empty").
void kernel_lease_format(KernelLeaseTable *table);

// F_SETLEASE and F_GETLEASE on descriptor `fd`: what fcntl returns.
int64_t kernel_lease_fcntl(KernelTask *task, GuestFdTable *files, int fd, unsigned command, uint64_t argument);

// The calling task opened `resource` with open flags `kflags` (KOPEN_*), or truncates it (pass
// KOPEN_WRONLY): conflicting leases are broken, and the call waits for them as Linux's
// break_lease does, with the task's locks let go of. 0, -LINUX_EWOULDBLOCK (O_NONBLOCK, a break
// pending) or -LINUX_EINTR. Costs one atomic load while no lease exists.
int kernel_lease_break(KernelTask *task, const GuestFdResource *resource, uint64_t kflags);

// The owner or signal of `file` changed (F_SETOWN, F_SETSIG): its lease's break signal follows.
void kernel_lease_owner_changed(GuestFileDescription *file);

// `file`, an open file description of this process, is gone: its lease goes. The file table
// calls it as the description is destroyed.
void kernel_lease_release(const GuestFileDescription *file);

// Process `pid` of the instance is gone: its leases go.
void kernel_lease_process_gone(KernelLeaseTable *table, struct KernelProcessTable *processes, int32_t pid);

// lease-break-time of the instance `instance` (NULL: this process's own table), in seconds.
uint32_t kernel_lease_break_time(struct Instance *instance);

#endif
