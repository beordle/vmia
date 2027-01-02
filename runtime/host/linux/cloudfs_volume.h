#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_VOLUME_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_VOLUME_H

// What the two sides of a cloudfs volume share (cloudfs.h): the members, which change its files
// (cloudfs_mount.c), and the broker's process, which commits them (cloudfs_commit.c).

#include "core/fs/cloudfs/remote.h"
#include "host/linux/cloudfs.h"
#include "host/linux/cloudfs_absent.h"
#include "host/posix/dir_fs.h"
#include "host/posix/host_file.h"

#include <limits.h>
#include <stdatomic.h>

enum {
    // Files whose last name went while they may be open, which still take their space.
    CLOUDFS_REMOVED_MOST = 256,
    // This many bytes changed are committed without waiting for the interval.
    CLOUDFS_DIRTY_MOST = 8 << 20,
    // Files that were mapped, and so keep their pieces; more than these, and every file does.
    CLOUDFS_PINNED_MOST = 256,
    CLOUDFS_RECENT = 8192,
    CLOUDFS_STREAMS = 4, // files that are read from one piece to the next at a time, and so read ahead
    CLOUDFS_ROOM_MS = 30000, // how long who makes room waits for a commit, after which more can go
};

// Pieces [first, last] of a file, which were brought for who reads it from one piece to the next: the first read of any
// of them takes `inode` away and sets `reached`, and then the fetch thread brings what follows, before it is waited for.
// Without the lock: at worst a few pieces are brought that nobody reads, or that somebody waits for.
typedef struct {
    _Atomic uint64_t inode, first, last; // inode 0: nobody is to tell
    _Atomic uint32_t reached;
} CloudfsMark;

// In memory that every process of the instance maps. Fields without a comment of their own are changed
// under `lock`.
typedef struct {
    _Atomic uint32_t lock; // a member's word (core/instance/process_table.h)
    // Set for good once the session is another's.
    _Atomic uint32_t stopped;
    // What `used` is to stay within. It may be set lower at any time (vmia volume): the counting thread then takes
    // pieces away until it holds, and who needs space meanwhile waits for that as when the volume is full.
    _Atomic uint64_t limit;
    // What the files count for. A member adds what it makes them grow by before they do; what they
    // shrink by, but for a file cut shorter, is found by the next count (cloudfs_commit.c).
    _Atomic uint64_t used;
    _Atomic uint64_t dirty;   // bytes written since the last cut
    _Atomic uint64_t leaving; // those that cuts took and no commit has uploaded yet
    _Atomic uint32_t changed; // whether anything was, since the last cut

    // Futexes. Who wants a commit raises `commits_wanted` and rings `bell`, and waits until `commits_done`
    // is as far; who wants the files counted rings `count_bell`, and waits for `counts_done`.
    _Atomic uint32_t bell;
    _Atomic uint32_t commits_wanted, commits_done;
    _Atomic uint32_t count_bell, counts_done;

    // Who asks for pieces (cloudfs_absent.h) rings `fetch_bell`, and looks again when `fetched` changes.
    _Atomic uint32_t fetch_bell, fetched;
    CloudfsMark marks[CLOUDFS_STREAMS];
    // Bytes that a count is to make room for, by taking pieces away: within the limit, and on the host's disk, which said
    // that it was full.
    _Atomic uint64_t room, host_room;
    _Atomic uint32_t pinned_count;
    uint64_t pinned[CLOUDFS_PINNED_MOST]; // inode numbers
    // Set by who uses a piece, and taken back by who looks for one to take away: by cloudfs_recent. Without the lock.
    _Atomic unsigned char recent[CLOUDFS_RECENT];

    _Atomic uint32_t removed_count;
    uint64_t removed[CLOUDFS_REMOVED_MOST]; // inode numbers; 0: free

    // As commits_wanted and _done, for a template (core/fs/cloudfs/remote.h): the last one, or the one the session began
    // as, or "". And why the last one that was wanted is not there.
    _Atomic uint32_t templates_wanted, templates_done;
    int template_error;
    char template[CLOUDFS_TEMPLATE_TEXT];

    _Atomic uint64_t version, term; // to be shown
    _Atomic int failing;            // the last attempt to commit failed with this errno; 0: it did not
    _Atomic int fetch_failing;      // the same of bringing pieces
    _Atomic int fetch_error;        // why the last piece that is marked `failed` cannot be brought
} CloudfsShared;

static inline _Atomic unsigned char *cloudfs_recent(CloudfsShared *shared, uint64_t inode, uint64_t piece) {
    return &shared->recent[((inode * UINT64_C(0x9e3779b97f4a7c15) >> 40) + piece) % CLOUDFS_RECENT];
}

// A working file that the version had when this instance opened it, and the number it has there.
typedef struct {
    uint64_t inode, number;
} CloudfsNumber;

struct LinuxCloudfs {
    DirFs directory; // a member's: first, so that a pointer to the volume is one to its file system
    char files[PATH_MAX];  // the host directory that holds the next two
    char live[PATH_MAX];   // the guest's files
    const char *guest;     // where the guest sees them, as -v says it
    int live_fd, removed_fd; // that directory, and the one of files without a name (cloudfs_mount.c)
    CloudfsShared *shared;
    CloudfsLog log;
    CloudfsAbsent *absent;
    // The device and the inode numbers that the guest sees: the same wherever the session goes on, and in one that
    // began as its template (cloudfs_number). Made before the instance's processes part, and never changed.
    uint64_t device;
    CloudfsNumber *numbers; // by inode
    size_t number_count;
    uint64_t number_base;
    KernelProcessTable *processes;
    HostFileGuard guard;
    // The process's locks, and what its directory and files have in place of them (cloudfs_mount.c).
    const KernelBlockHooks *process_locks;
    KernelBlockHooks block;
    struct CloudfsCommitter *committer; // the broker's alone
};

// The volume's lock. Its holder may be a while (a cut): who waits sleeps.
void cloudfs_lock(LinuxCloudfs *volume);
void cloudfs_unlock(LinuxCloudfs *volume);
uint32_t cloudfs_ring(_Atomic uint32_t *word); // raises it, and wakes who waits for it: what it is now
// Sleeps while `word` is `seen`, but no longer than `ms` (-1: until it changes), or a signal.
void cloudfs_wait(_Atomic uint32_t *word, uint32_t seen, int ms);

// The number of the working file that has `inode`: the version's, for one that was there when the volume was opened, and
// for one made since a number beyond all of those. As any inode number, it may be another file's once its file is gone.
uint64_t cloudfs_number(const LinuxCloudfs *volume, uint64_t inode);

#endif
