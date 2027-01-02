#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_COMMITTER_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_COMMITTER_H

// The broker's side of a cloudfs volume, between its two files: cloudfs_commit.c takes the version to what the working
// files are, and cloudfs_pieces.c brings pieces of the version to the files and takes them away again.
//
// The commit thread alone changes the version. `tree` and `known` change under the volume's lock, the version's
// image under cloudfs_remote_hold; who takes both takes the volume's lock first.

#include "core/fs/cloudfs/remote.h"
#include "host/linux/cloudfs_tree.h"
#include "host/linux/cloudfs_volume.h"
#include "host/posix/cloudfs_servers.h"
#include "host/posix/cloudfs_store.h"

#include <pthread.h>

enum { WORK_PATH = PATH_MAX + 64 };

// A working file that the version has: by its inode number, in order.
typedef struct {
    uint64_t inode, id;
    uint64_t mapped; // it was mapped shared and writable: only its bytes tell whether they changed
} KnownFile;

// What the log says of a file since the last cut.
typedef struct {
    uint64_t inode;
    uint64_t cut_to; // the version's bytes from here on are gone; UINT64_MAX: none
    int mapped;
    unsigned char *blocks; // a bit for each block that was written
    uint64_t block_count;
} DirtyFile;

typedef struct {
    DirtyFile *files;
    size_t count, capacity;
    int names, any;
} Dirty;

struct CloudfsCommitter {
    LinuxCloudfs *volume;
    char directory[PATH_MAX]; // STORE
    CloudfsServers *servers;  // where the session is, or NULL: in `store`
    CloudfsDirectoryStore store;
    unsigned char identity[CLOUDFS_DIGEST_BYTES]; // the session's, of all that STORE/work may be of
    CloudfsMetadata metadata;
    CloudfsObjects objects;
    CloudfsRemote remote;
    char work[WORK_PATH + 8]; // and .new
    int lock, pack; // descriptors
    CloudfsSpool spool; // `pack`, as what a commit's blocks are made in
    CloudfsTree tree; // as the last scan had it
    KnownFile *known;
    size_t known_count;
    uint64_t template_version; // the version shared->template is of; 0: none
    int scan_names; // the next cut looks at every name, whatever the log says
    pthread_t commits, counts, fetches;
    int started;
    _Atomic int ending;
    int64_t interval;
};

KnownFile *cloudfs_known_file(const struct CloudfsCommitter *own, uint64_t inode); // or NULL

// With the volume's lock held: what the log says since the last commit's cut. cloudfs_dirty_free in every case.
int cloudfs_dirty_read(struct CloudfsCommitter *own, Dirty *dirty);
void cloudfs_dirty_free(Dirty *dirty);
DirtyFile *cloudfs_dirty_file(const Dirty *dirty, uint64_t inode); // or NULL
int cloudfs_block_dirty(const DirtyFile *file, uint64_t block);

// With the lock held: whether no process has the file open.
int cloudfs_unused(int directory, const char *name);
// Says it on standard error, with why (`error`, or 0).
void cloudfs_say(const LinuxCloudfs *volume, const char *what, int error);

// ---- cloudfs_pieces.c, without the lock ---------------------------------------------------------------

// Brings the pieces the members ask for, until the instance ends. `argument`: the committer.
void *cloudfs_fetch_thread(void *argument);
// What is absent of files that were removed but may be open, before a version without them is committed.
int cloudfs_bring_removed(struct CloudfsCommitter *own);
// Takes pieces away until `bytes` more fit, after a commit if it must. 0, or -LINUX_ENOSPC.
int cloudfs_make_room(struct CloudfsCommitter *own, uint64_t bytes);
// The host's disk was full: takes at least `bytes` of pieces away if it can, with `commit` after a commit if it must
// (not on the thread that commits). The bytes that went: 0 when the volume has nothing more to give.
uint64_t cloudfs_make_host_room(struct CloudfsCommitter *own, uint64_t bytes, int commit);
// After a commit, or once the limit was set: takes pieces away when the volume is nearly full.
void cloudfs_relieve(struct CloudfsCommitter *own);

#endif
