#ifndef ELF_RUNTIME_CORE_FILE_LOCK_H
#define ELF_RUNTIME_CORE_FILE_LOCK_H

// Linux advisory file locks: the semantics, as lock sets that a host can keep anywhere (shared
// memory included), and the table of the locks that core/ keeps itself.
//
// Files with an instance description use the instance's lock table. An inode has a flock set
// and a record-lock set. POSIX locks belong to the guest pid, and flock and OFD locks belong to
// the open description. Hosts can also supply native locking through KernelFileOps.flock/.lock.
// A file whose open descriptions the instance cannot name (no KernelFileOps.lock_description) falls
// back to the table of the host process's own below, which records only flock and OFD locks. Deadlock detection and mandatory locks are outside these lock sets.

#include "core/fd/fd_table.h"
#include "core/event/waiter.h"
#include "core/event/wake.h"
#include "core/instance/instance_limits.h"

#include <stddef.h>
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

// The mode of an fcntl lock command (LINUX_F_GETLK .. LINUX_F_OFD_SETLKW).
static inline KernelLockMode kernel_lock_mode(int command) {
    return command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK   ? KERNEL_LOCK_TEST
           : command == LINUX_F_SETLK || command == LINUX_F_OFD_SETLK ? KERNEL_LOCK_TRY
                                                                      : KERNEL_LOCK_WAIT;
}

// The lock type (LINUX_F_*) that a valid flock(2) operation asks for.
static inline int kernel_flock_type(int operation) {
    int kind = operation & ~LINUX_LOCK_NB;
    return kind == LINUX_LOCK_SH ? LINUX_F_RDLCK : kind == LINUX_LOCK_EX ? LINUX_F_WRLCK : LINUX_F_UNLCK;
}

// The bytes [*start, *end] that a struct flock names, given `base`, the offset its whence counts
// from (0, the file position or the file's size). A zero l_len ends at INT64_MAX, which is itself
// a valid byte offset; a negative l_len names the bytes before l_start. Returns 0,
// -LINUX_EINVAL for bytes before the start of the file, or -LINUX_EOVERFLOW.
int kernel_lock_range(const LinuxFlock *request, int64_t base, int64_t *start, int64_t *end);

// ---- Lock sets ----------------------------------------------------------------------------------

// KernelLockKind is fd_table.h's, which KernelFileOps.held_locks reports in.

// A lock as a lock set holds it. It is plain data without pointers, so that a set can live in
// memory that several processes map at different addresses. Two locks have the same owner when
// their kinds and owners are equal: a table's POSIX locks and its descriptions' OFD locks
// conflict with each other, as on Linux.
typedef struct {
    KernelFileId file;
    uint64_t owner;     // the FD table's owner for KERNEL_LOCK_POSIX, the open file description otherwise
    int64_t start, end; // inclusive byte offsets; INT64_MAX also represents "to the end of the file"
    int32_t pid;        // the holder F_GETLK reports: the process for a POSIX lock, -1 otherwise
    uint8_t kind;       // KernelLockKind
    uint8_t write;      // a write (exclusive) lock, else a read (shared) one
    uint16_t lock_namespace; // KernelLockNamespace
} KernelLockRecord;
_Static_assert(sizeof(KernelLockRecord) == 48, "a lock record is plain data of a fixed size");

// A set of locks is an array `records` of `*count` records, with room for `capacity`. The order
// of the records means nothing; a set holds one owner's locks on a file as disjoint ranges, and
// adjacent ranges of one type merged, as Linux reports them.

// Room a set needs beyond its count for any one request to be applied.
enum { KERNEL_LOCK_SET_SLACK = 2 };

// Looks at `request` (its file, owner, kind, range and pid; `type` is LINUX_F_RDLCK, _WRLCK or
// _UNLCK) against the set. A flock request first gives up its owner's lock on the file, as
// Linux's does even when the new lock must wait (not for KERNEL_LOCK_TEST). Then a lock of
// another owner in the way is copied to *conflict (when not NULL) and the result is -LINUX_EAGAIN,
// whatever `mode`. Otherwise KERNEL_LOCK_TEST returns 0, and the other modes apply the request:
// the owner's locks over the range are replaced (split where they reach past it, converted
// between read and write as needed) and, unless `type` unlocks, the new lock is merged with the
// owner's adjacent locks of its type. -LINUX_ENOLCK means there was no room (fewer than
// KERNEL_LOCK_SET_SLACK records free), and nothing changed but the flock request's release.
// *changed says whether the set changed, so that the owners' waiters look again.
int kernel_lock_set_try(KernelLockRecord *records, size_t *count, size_t capacity, KernelLockMode mode, int type,
                        const KernelLockRecord *request, KernelLockRecord *conflict, int *changed);

// Removes every lock of `owner` (its POSIX locks when `posix`, else its OFD and flock locks).
// Returns whether any went.
int kernel_lock_set_drop(KernelLockRecord *records, size_t *count, int posix, uint64_t owner);

// Fills a F_GETLK answer: `conflict`, counted from the start of the file, or when it is NULL, no
// lock (only l_type changes, to F_UNLCK, as on Linux).
void kernel_lock_report(LinuxFlock *answer, const KernelLockRecord *conflict);

// ---- The locks core/ keeps ----------------------------------------------------------------------

// A request on `file` from `owner`, an open file description, or NULL for the process's own
// POSIX locks (not recorded). `is_flock` selects flock's locks, which are apart from fcntl's.
// `type` is LINUX_F_RDLCK, LINUX_F_WRLCK or LINUX_F_UNLCK, over bytes [*start, *end]; *end is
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

// The flock and OFD locks of `owner` that core/ keeps: fills up to `capacity` of `held` and
// returns how many there are.
size_t kernel_file_locks_held(const void *owner, KernelHeldLock *held, size_t capacity);

// Fork hooks for the host-process lock table: before_fork / after_fork_parent serialize table.lock
// across host fork(), and forked re-initializes table.lock and clears stale stack waiters in child.
void kernel_file_locks_before_fork(void);
void kernel_file_locks_after_fork_parent(void);
void kernel_file_locks_forked(void);

struct Instance;

typedef struct {
    _Atomic uint32_t lock;
    _Atomic uint32_t used;
    KernelWakePoint changed;
    KernelLockRecord records[KERNEL_INSTANCE_FILE_LOCKS];
    uint32_t waiters_used;
    KernelLockRecord posix_waiters[KERNEL_INSTANCE_POSIX_LOCK_WAITERS]; // pid 0 is a free slot
} KernelInstanceLocks;

int kernel_instance_file_lock(struct Instance *instance, const KernelLockRecord *request,
                              KernelLockMode mode, int type, KernelLockRecord *conflict,
                              const KernelBlockHooks *block);
void kernel_instance_file_locks_close(struct Instance *instance, KernelFileId file, KernelLockNamespace lock_namespace,
                                      int32_t table_owner);
// With a pid, release its POSIX locks. With zero, reap dead descriptions' locks.
void kernel_instance_file_locks_reap(struct Instance *instance, int32_t pid);
void kernel_file_locks_close_fd(GuestFdTable *table, const GuestFdResource *resource);
// The locks in the instance's table on `file` in `lock_namespace` that open file description
// `description` (an owner as kernel_lock_description_owner gives it) holds, and with `posix_owner`
// not zero, that FD table owner's POSIX locks on the file. Fills up to `capacity` of `held` and
// returns how many there are.
size_t kernel_instance_file_locks_held(struct Instance *instance, KernelFileId file, KernelLockNamespace lock_namespace,
                                       uint64_t description, int32_t posix_owner, KernelHeldLock *held,
                                       size_t capacity);

static inline uint64_t kernel_lock_description_owner(KernelObjectId id) {
    return (uint64_t)id.generation << 32 | id.index;
}

#endif
