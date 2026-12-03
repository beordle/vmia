#ifndef ELF_RUNTIME_CORE_FILE_LOCK_H
#define ELF_RUNTIME_CORE_FILE_LOCK_H

// Advisory file locks that core/ keeps itself: flock(2) locks and open file description (OFD)
// record locks (fcntl F_OFD_SETLK and the like) on files whose KernelFileOps do not lock them in
// the host (KernelFileOps.flock and .lock; host files of a POSIX host do). The locks are the
// process's: they conflict between its open file descriptions, not with other processes.
//
// Not covered: POSIX record locks (F_SETLK) of the process are not recorded, since they never
// conflict with each other within one process; they are checked against the OFD locks of other
// descriptions but do not hold those off. Deadlock detection (EDEADLK), mandatory locks and
// leases are not done.

#include "fd_table.h"
#include "waiter.h"

#include <stdint.h>

// Linux's struct flock on 64-bit architectures (x86-64 and aarch64 alike).
typedef struct {
    int16_t type;
    int16_t whence;
    int64_t start;
    int64_t len;
    int32_t pid;
} LinuxFlock;
_Static_assert(sizeof(LinuxFlock) == 32, "struct flock layout");

enum {
    LINUX_F_RDLCK = 0,
    LINUX_F_WRLCK = 1,
    LINUX_F_UNLCK = 2,
    // fcntl commands
    LINUX_F_GETLK = 5,
    LINUX_F_SETLK = 6,
    LINUX_F_SETLKW = 7,
    LINUX_F_OFD_GETLK = 36,
    LINUX_F_OFD_SETLK = 37,
    LINUX_F_OFD_SETLKW = 38,
    // flock operations
    LINUX_LOCK_SH = 1,
    LINUX_LOCK_EX = 2,
    LINUX_LOCK_NB = 4,
    LINUX_LOCK_UN = 8,
};

// Which file a lock is on: the device and inode of its stat, or for an object without an inode,
// its address.
typedef struct {
    uint64_t dev, ino;
} KernelFileId;

typedef enum {
    KERNEL_LOCK_TEST, // F_GETLK: report a conflicting lock, or none
    KERNEL_LOCK_TRY,  // F_SETLK, LOCK_NB: fail with EAGAIN on a conflict
    KERNEL_LOCK_WAIT, // F_SETLKW, flock without LOCK_NB: wait, interruptibly, for the conflict to go
} KernelLockMode;

// A request on `file` from `owner`, an open file description, or NULL for the process's own
// POSIX locks (not recorded). `is_flock` selects flock's locks, which are apart from fcntl's.
// `type` is LINUX_F_RDLCK, LINUX_F_WRLCK or LINUX_F_UNLCK, over bytes [*start, *end); *end is
// INT64_MAX for "to the end of the file, however long". A flock request covers the whole file and
// replaces the owner's lock before it looks for conflicts, as Linux's does.
//
// KERNEL_LOCK_TEST sets *type, *start and *end to a conflicting lock, or *type to LINUX_F_UNLCK.
// A wait drops the process locks (`block`) and ends with -LINUX_EINTR when the calling thread can
// take a signal. Returns 0, -LINUX_EAGAIN, -LINUX_EINTR or -LINUX_ENOMEM.
int kernel_file_lock(KernelFileId file, const void *owner, int is_flock, KernelLockMode mode, int *type,
                     int64_t *start, int64_t *end, const KernelBlockHooks *block);

// `owner`, an open file description, is gone: its locks go and their waiters look again. The
// file table calls it as the description is destroyed.
void kernel_file_locks_release(const void *owner);

#endif
