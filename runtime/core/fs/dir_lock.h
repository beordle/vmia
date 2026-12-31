#ifndef ELF_RUNTIME_CORE_FS_DIR_LOCK_H
#define ELF_RUNTIME_CORE_FS_DIR_LOCK_H

// Directory locks for a file system whose names take several questions to read and several steps to
// change (core/fs/overlayfs.h): what the lock of a directory's inode is on Linux, for the whole
// instance (refactor/63-overlay-objects.md, section 5.5).
//
// A call that changes a name locks the directory the name is in, and with it every directory whose
// contents it also decides about (the one an rmdir removes). It takes all its locks at once and none
// while it holds one, so no two calls wait for each other. It asks what the name is again once it has
// them, unless the directory's version says that nothing changed since it asked (kernel_dir_version),
// and changes the version before its first step (kernel_dir_changing).
//
// A reader takes no lock: it notes the version, asks its questions, and believes the answers when the
// version is the same and nobody held the lock at the start. Otherwise it asks once more, under the lock.
//
// Locks and versions are shared by directories whose identities hash alike: that costs a wait or a
// question, never an answer.
//
// A lock is a member's word (core/instance/process_table.h, kernel_ptable_lock_member_word): its
// holder may ask the host and the broker, a holder that died is taken over from, and a process ends
// only when its threads hold none. The holder must not let go of the process's locks to sleep
// (kernel_block_begin): the thread that then holds those may be waiting here.

#include "core/fs/fs.h"

#include <stdatomic.h>
#include <stdint.h>

struct KernelProcessTable;

enum { KERNEL_DIR_LOCKS = 256, KERNEL_DIR_HOLD = 4 };

// In the memory the instance's processes share (KernelInstanceShared); zeroed is unlocked.
typedef struct KernelDirLocks {
    struct {
        _Atomic uint32_t lock;
        _Atomic uint32_t version;
    } words[KERNEL_DIR_LOCKS];
    _Atomic uint32_t taken_away; // kernel_dir_taken_away
} KernelDirLocks;

// The locks a call holds. `table` is NULL when it holds none.
typedef struct KernelDirHold {
    KernelDirLocks *table;
    struct KernelProcessTable *processes;
    unsigned count;
    uint16_t words[KERNEL_DIR_HOLD]; // ascending
    struct KernelDirHold *outer;     // this thread's, of another table
} KernelDirHold;

// The table for the current task: its instance's, or this process's own without an instance.
KernelDirLocks *kernel_dir_locks_current(void);

// Locks the `count` directories (KERNEL_DIR_HOLD at most). The thread holds none of `table`.
void kernel_dir_lock(KernelDirLocks *table, const KernelNodeId *dirs, unsigned count, KernelDirHold *hold);
// The holder is about to change what the locked directories have.
void kernel_dir_changing(const KernelDirHold *hold);
// Lets go of what `hold` has, if anything.
void kernel_dir_unlock(KernelDirHold *hold);
// Whether the calling thread holds locks of `table`: then what it reads stays as it is, and it may
// not wait for another.
int kernel_dir_locks_held(const KernelDirLocks *table);

// The version of `dir` now, before it is read; 0 while another thread holds its lock.
uint64_t kernel_dir_version(const KernelDirLocks *table, KernelNodeId dir);
// Whether nothing changed in `dir` since `version` (never for 0).
int kernel_dir_unchanged(const KernelDirLocks *table, KernelNodeId dir, uint64_t version);

// A directory that merges layers was removed, or an attempt undone, by the lock's holder; and how
// often that happened. For an answer about a whole path from a process that takes no part in the locks:
// it stands when the count is as it was before and no change to a directory was under way at either end
// (kernel_dcache_unsettled).
void kernel_dir_taken_away(KernelDirLocks *table);
uint32_t kernel_dir_taken_away_count(const KernelDirLocks *table);

// In the child of a host fork: the locks other threads of the parent held are not the child's.
void kernel_dir_locks_forked(void);

#endif
