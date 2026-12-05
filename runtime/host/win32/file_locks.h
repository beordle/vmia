#ifndef ELF_RUNTIME_WINDOWS_FILE_LOCKS_H
#define ELF_RUNTIME_WINDOWS_FILE_LOCKS_H

// Linux advisory file locks (flock(2), fcntl POSIX and OFD record locks) on Windows files, between
// all the worker processes that use a file: fork children and unrelated processes alike.
//
// Windows's own byte-range locks (LockFileEx) are no model for them: they are mandatory, so they
// would block reads and writes; a range is unlocked only as it was locked, without merging,
// splitting or converting; and nothing reports who holds a lock, which F_GETLK must. So the locks
// are kept with Linux's rules by core (a lock set, core/fd/file_lock.h) in a table that every
// process using the file maps: a named section per file identity, the volume serial number and
// file index that fstat reports as st_dev and st_ino, with a named mutex that guards it and a
// named semaphore that wakes the threads waiting for a change. The objects are named in the
// session's Local namespace, which an AppContainer worker sees as its own: the processes of one
// instance share the tables, as the processes of one Linux system share its locks. Reads and
// writes never look at the table, so the locks stay advisory.
//
// Owners. A POSIX lock belongs to the process, an OFD or flock lock to the open file description,
// which a fork child shares with its parent (its copy of the handle is the same open file). Each
// owner has a 64-bit id, made unique from the process's id and creation time, and holds a named
// event after it for as long as it lives: the process for as long as it runs, a description for as
// long as any process has it open (each holds a handle to the event; Windows closes them when a
// process ends, however it ends). A lock whose owner's event is gone is a lock nobody holds any
// more: the next request that finds it in its way drops it. A description gets its id and event
// when it first locks, or when it is first passed to a fork child, which opens the event again
// by the id its WindowsFileRecord carries (windows_file_locks_share, _adopt).
//
// Closing. When a description closes in a process, that process's POSIX locks on the file go, as
// Linux releases them at any close of the file (here: of an open file description), and so do the
// description's locks when no process has it open any more.
//
// Waiting. A request that must wait counts itself in the table and sleeps on the semaphore (and,
// for a POSIX lock in its way, on its holder's process handle) with the worker's locks dropped,
// until a change releases the semaphore, a signal the thread can take arrives (EINTR,
// host/win32/threads.h) or a while passes (WINDOWS_FILE_LOCK_RECHECK_MS), after which it looks again:
// that bounds the wait for a description whose last holder ended without a word.
//
// Deviations from Linux: no deadlock detection (EDEADLK); a table holds a fixed number of locks
// (WINDOWS_FILE_LOCK_RECORDS, then ENOLCK); a POSIX lock goes when the process closes an open file
// description of the file, not at the close of a duplicate descriptor that leaves it open; and a
// description that a fork child inherits counts as open in the child from when the child starts,
// so its locks can be taken as released when the parent closes it before then.

#include "../../core/fd/file_lock.h"
#include "../../core/event/waiter.h"

#include <stdint.h>

enum {
    WINDOWS_FILE_LOCK_RECORDS = 1024,
    WINDOWS_FILE_LOCK_RECHECK_MS = 500,
};

typedef struct WindowsLockTable WindowsLockTable;

// What an open file description has of the locks: all zero until it first locks or is shared.
typedef struct {
    uint64_t description;   // its owner id, 0 until it has one
    void *hold;             // its handle to its owner's event
    WindowsLockTable *table; // the file's table, mapped at its first lock
} WindowsFileLocks;

// A request of `kind` on the file `handle` (a disk file or directory) by the description `locks`
// or its process, as kernel_lock_set_try takes it: `type` over bytes [start, end). A wait drops
// the worker's locks through `block` (it may be NULL). Returns 0, or for KERNEL_LOCK_TEST 1 with
// the lock in the way in *conflict (its pid is its process's for a POSIX lock, -1 for others);
// or -LINUX_EAGAIN, -LINUX_EINTR, -LINUX_ENOLCK, -LINUX_EBADF.
int windows_file_lock(void *handle, WindowsFileLocks *locks, KernelLockKind kind, KernelLockMode mode, int type,
                      int64_t start, int64_t end, KernelLockRecord *conflict, const KernelBlockHooks *block);

// The description `locks` is closed in this process (its file's last close here): see "Closing".
void windows_file_locks_close(WindowsFileLocks *locks);

// The description's owner id for a fork child, which the description gets now if it has none;
// 0 when it cannot (the child's copy is then a description of its own, to the locks).
uint64_t windows_file_locks_share(WindowsFileLocks *locks);

// In a fork child: `locks` is the description with owner id `description` (non-zero), which this
// process now holds open.
void windows_file_locks_adopt(WindowsFileLocks *locks, uint64_t description);

#endif
