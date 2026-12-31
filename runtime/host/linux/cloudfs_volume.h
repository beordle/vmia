#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_VOLUME_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_VOLUME_H

// What the two sides of a cloudfs volume share (cloudfs.h): the members, which change its files
// (cloudfs_mount.c), and the broker's process, which commits them (cloudfs_commit.c).

#include "core/fs/cloudfs/backend.h"
#include "host/linux/cloudfs.h"
#include "host/posix/dir_fs.h"
#include "host/posix/host_file.h"

#include <limits.h>
#include <stdatomic.h>

enum {
    // Files whose last name went while they may be open, which still take their space.
    CLOUDFS_REMOVED_MOST = 256,
    // This many bytes changed are committed without waiting for the interval.
    CLOUDFS_DIRTY_MOST = 8 << 20,
};

// In memory that every process of the instance maps. Fields without a comment of their own are changed
// under `lock`.
typedef struct {
    _Atomic uint32_t lock; // a member's word (core/instance/process_table.h)
    // Set for good once the session is another's.
    _Atomic uint32_t stopped;
    uint64_t limit; // constant
    // What the files count for. A member adds what it makes them grow by before they do; what they
    // shrink by, but for a file cut shorter, is found by the next count (cloudfs_commit.c).
    _Atomic uint64_t used;
    _Atomic uint64_t dirty;   // bytes written since the last cut
    _Atomic uint32_t changed; // whether anything was, since the last cut

    // Futexes. Who wants a commit raises `commits_wanted` and rings `bell`, and waits until `commits_done`
    // is as far; who wants the files counted rings `count_bell`, and waits for `counts_done`.
    _Atomic uint32_t bell;
    _Atomic uint32_t commits_wanted, commits_done;
    _Atomic uint32_t count_bell, counts_done;

    _Atomic uint32_t removed_count;
    uint64_t removed[CLOUDFS_REMOVED_MOST]; // inode numbers; 0: free

    _Atomic uint64_t version, term; // to be shown
    _Atomic int failing;            // the last attempt to commit failed with this errno; 0: it did not
} CloudfsShared;

struct LinuxCloudfs {
    DirFs directory; // a member's: first, so that a pointer to the volume is one to its file system
    char files[PATH_MAX];  // the host directory that holds the next two
    char live[PATH_MAX];   // the guest's files
    int live_fd, removed_fd; // that directory, and the one of files without a name (cloudfs_mount.c)
    CloudfsShared *shared;
    CloudfsLog log;
    KernelProcessTable *processes;
    HostFileGuard guard;
    struct CloudfsCommitter *committer; // the broker's alone
};

// The volume's lock. Its holder may be a while (a cut): who waits sleeps.
void cloudfs_lock(LinuxCloudfs *volume);
void cloudfs_unlock(LinuxCloudfs *volume);
uint32_t cloudfs_ring(_Atomic uint32_t *word); // raises it, and wakes who waits for it: what it is now
// Sleeps while `word` is `seen`, but no longer than `ms` (-1: until it changes), or a signal.
void cloudfs_wait(_Atomic uint32_t *word, uint32_t seen, int ms);

#endif
