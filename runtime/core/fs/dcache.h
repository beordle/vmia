#ifndef ELF_RUNTIME_CORE_DCACHE_H
#define ELF_RUNTIME_CORE_DCACHE_H

// The directory entry cache (refactor/18-path-resolution.md): what kernel_path_resolve
// (core/fd/files.c) learned of each name it looked up, as Linux's dcache keeps it, so that walking the
// same path again asks no file system anything.
//
// An entry is one name in one directory of one file system: the key is the file system, the
// directory's identity (its st_dev and st_ino, KernelNodeId) and the name. It holds what the
// file system's lookup answered: the entry's stat (its type, and the mode and owner the walk
// checks search permission with), the target of a symbolic link once read, and, for a directory,
// the node the walk goes on from (a host O_PATH descriptor, a tmpfs inode). A negative entry
// says the name does not exist. Keying by the directory's identity, not by a path, means a cache
// filled from one working directory serves every path that reaches the same directory, and
// renaming a directory leaves the entries below it right.
//
// The cache is host state of this host process: every thread of it shares it, a host fork copies
// it (descriptors and all) into the child, and nothing else ever sees it. A snapshot saves none
// of it, and a restored process, a Windows fork child and a new worker start empty.
//
// ---- Coherence ----------------------------------------------------------------------------------
//
// What a file system's entries may be trusted for is its policy (KernelFsOps.cache_policy):
//   NONE        nothing is kept (the default: a file system whose names may change behind core/'s
//               back, such as /proc).
//   IMMUTABLE   nothing ever changes its names or modes (a packed rootfs image): kept for good.
//   TRUST       only the instance changes it (a root file system the instance owns). Kept until
//               a change the instance makes says otherwise: every call that changes a name or a
//               mode (create, unlink, rename, link, symlink, mkdir, rmdir, mknod, chmod, chown,
//               a unix socket's bind) reports it here (kernel_dcache_changed and kernel_dcache_changed_inode)
//               once the file system made it, and the report reaches the other processes of the
//               instance through the journal in its shared memory (KernelDcacheJournal), which
//               each process reads before it resolves a path. Without a journal (an instance with
//               no shared memory) TRUST counts as REVALIDATE.
//   REVALIDATE  anyone may change it (a host directory mounted from outside): an entry is used
//               only after the file system says it is still the same file, unchanged
//               (KernelFsOps.revalidate: the same st_dev, st_ino and st_ctime to the nanosecond),
//               which costs one call instead of the lookup's several; no negative entries.
//               Without a revalidate operation, as NONE.
//
// Journal order: a change is reported after the file system made it, and a process reads the
// journal before every resolution, so a process that learns of a change from another (a pipe, a
// wait) and then resolves a path sees it. A process that falls more than the journal's length
// behind, or reads an entry that is being overwritten, forgets everything.

#include "core/fd/files.h"

#include <stdint.h>

typedef enum {
    KERNEL_FS_CACHE_NONE,
    KERNEL_FS_CACHE_REVALIDATE,
    KERNEL_FS_CACHE_TRUST,
    KERNEL_FS_CACHE_IMMUTABLE,
} KernelFsCachePolicy;

// ---- The journal, in the instance's shared memory (KernelInstanceShared) -----------------------

enum { KERNEL_DCACHE_JOURNAL = 512 };

typedef struct {
    _Atomic uint64_t sequence; // the event's number + 1 once written; 0 while it is written
    _Atomic uint64_t kind;
    _Atomic uint64_t dev, ino; // the directory (a name), or the file (an inode)
    _Atomic uint64_t hash;     // the name's (kernel_dcache_name_hash)
} KernelDcacheEvent;

typedef struct {
    _Atomic uint64_t head; // events written so far
    KernelDcacheEvent events[KERNEL_DCACHE_JOURNAL];
} KernelDcacheJournal;

// ---- Entries ------------------------------------------------------------------------------------

typedef struct KernelDentry KernelDentry;
struct KernelMount;

// The journal for the current task's instance, or NULL.
KernelDcacheJournal *kernel_dcache_current_journal(void);

// The cache's policy for the file system of `mount`, with the journal there is (or none).
KernelFsCachePolicy kernel_dcache_policy(const struct KernelMount *mount, const KernelDcacheJournal *journal);

// Reads the instance's journal (NULL: none) and forgets what it says changed. Before every
// resolution; core/fd/files.c calls it.
void kernel_dcache_sync(KernelDcacheJournal *journal);

// The entry for `name` in directory `dir` of `mount`'s file system, with a reference the caller
// gives back with kernel_dcache_put, or NULL. A REVALIDATE entry is checked first (through `node`,
// the directory), and dropped when it is stale.
KernelDentry *kernel_dcache_find(const struct KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                 KernelFsNode node, const char *name);
// How many changes that may touch `name` in `dir` this process has applied, its own and those the
// journal brought. Read before a lookup asks the file system, for kernel_dcache_add.
uint64_t kernel_dcache_changes(KernelNodeId dir, const char *name);
// Records what lookup said of `name` in `dir`, unless a change came since `changes` was read (the
// answer may be from before it, and the change will not be reported again): `error` 0 with its stat
// and, for a directory, the node (`child`, which the cache takes; has_child 0 without one), or
// -LINUX_ENOENT for a negative entry. Returns the entry with a reference, or NULL when nothing was
// kept (the node is then still the caller's).
KernelDentry *kernel_dcache_add(const struct KernelMount *mount, KernelFsCachePolicy policy, KernelNodeId dir,
                                const char *name, uint64_t changes, int error, const KernelStat *status,
                                KernelFsNode child, int has_child);
// Gives the directory node to an entry that has none (its node was let go to keep the number of
// open nodes down); the cache takes it. Returns 0, or -1 when the entry has one already
// (kernel_dentry_node) or is in the cache no more (the caller still owns `child`).
int kernel_dcache_set_node(KernelDentry *entry, KernelFsNode child);
void kernel_dcache_hold(KernelDentry *entry);
void kernel_dcache_put(KernelDentry *entry);

// What an entry says.
int kernel_dentry_negative(const KernelDentry *entry);
const KernelStat *kernel_dentry_stat(const KernelDentry *entry);
// The directory node of the entry (borrowed while the caller holds a reference); 0 without one.
int kernel_dentry_node(const KernelDentry *entry, KernelFsNode *out);
// The target of the symbolic link, once read (kernel_dentry_set_link): its length, or -1.
int64_t kernel_dentry_link(const KernelDentry *entry, char *out, size_t cap);
void kernel_dentry_set_link(KernelDentry *entry, const char *target, size_t length);

// A change the instance made: the entry `name` of directory `dir` of `mount`'s file system (made,
// removed, renamed, or its mode or owner changed). `name` may be a path below `dir`, which drops
// everything the file system cached. Reports it in `journal` too.
void kernel_dcache_changed(KernelDcacheJournal *journal, const struct KernelMount *mount, KernelNodeId dir,
                           const char *name);
// The same for a file known by its identity alone (fchmod, fchown): every entry of it,
// and every entry in it.
void kernel_dcache_changed_inode(KernelDcacheJournal *journal, KernelNodeId file);
// A change to what directory `dir` itself is in its file system, beyond its names: an overlay
// directory that a copy-up gave an upper layer, or one renamed (core/fs/overlayfs.c). The same as
// kernel_dcache_changed_inode, and nodes held outside the cache (a working directory, an open
// directory, a walk) learn of it by kernel_dcache_generation.
void kernel_dcache_changed_node(KernelDcacheJournal *journal, KernelNodeId dir);
// How many such changes (and flushes) this process has applied, its own and those the journal
// brought: a file system whose nodes can go stale (overlayfs) checks a node again when it moved
// since the node was last checked. Read after kernel_dcache_sync, it covers every change made
// before that resolution began.
uint64_t kernel_dcache_generation(void);
// Around a change to what a directory is and its report (kernel_dcache_changed_node). Another thread
// may see the change in the file system before the report moves the generation, and act on it; while
// kernel_dcache_changing says one is under way, an unmoved generation says nothing. Read it before
// the generation. Changes of this process only.
void kernel_dcache_change_begin(void);
void kernel_dcache_change_end(void);
int kernel_dcache_changing(void);
// Forgets everything (a restored process; a file system that goes away), and reports it in
// `journal` when one is given.
void kernel_dcache_flush(KernelDcacheJournal *journal);
// Forgets every entry of one file system (its mount went away and it is destroyed).
void kernel_dcache_forget_fs(const void *fs);

// In the child of a host fork (before it runs guest code): the cache's lock may have been held by
// a thread the child does not have.
void kernel_dcache_forked(void);

// How many entries and nodes the cache holds, and its hits and misses so far (tests, statistics).
typedef struct {
    uint64_t entries, nodes, hits, misses, revalidations, invalidations, flushes;
} KernelDcacheStats;
void kernel_dcache_stats(KernelDcacheStats *out);

uint64_t kernel_dcache_name_hash(KernelNodeId dir, const char *name, size_t length);

#endif
