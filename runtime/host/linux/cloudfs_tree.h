#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_TREE_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_TREE_H

// The working files of a cloudfs volume as its version records them (core/fs/cloudfs/image.h): read from
// a host directory, and made in one. Nothing else changes the directory meanwhile: the caller holds the
// volume's lock, or no guest runs yet.

#include "core/fs/cloudfs/remote.h"
#include "host/linux/cloudfs_absent.h"

#include <sys/stat.h>

typedef struct {
    char *path; // below the root, "" for the root itself; a directory before what is in it
    uint64_t inode;
    uint64_t links;
    // What the version says of it: .id and the places are the caller's.
    CloudfsFile file;
} CloudfsEntry;

typedef struct {
    CloudfsEntry *entries; // the names of a directory in order
    size_t count, capacity;
} CloudfsTree;

// What a file of `size` bytes and this mode counts for: its blocks, and one for the file itself.
uint64_t cloudfs_charge(uint32_t mode, uint64_t size);

// Reads every name below `root` (but the staging names of host/posix/dir_fs.c).
int cloudfs_tree_scan(CloudfsTree *tree, int root);
// Reads again what is said of `entry`'s file.
int cloudfs_tree_refresh(int root, CloudfsEntry *entry);
void cloudfs_tree_free(CloudfsTree *tree);
// What the files count for, each once, without what is absent.
uint64_t cloudfs_tree_charge(const CloudfsTree *tree, CloudfsAbsent *absent);
// Opens regular file `path` below `root` with `access` (O_RDONLY, O_RDWR), whatever its mode. A descriptor or a
// negative Linux errno.
int cloudfs_tree_open(int root, const char *path, int access);

// Makes the version's files in the empty directory `root`, their bytes absent; but for `most` bytes of what is
// likely wanted first, which it brings: of the files that changed last, small ones whole, and the ends of others.
int cloudfs_tree_restore(const CloudfsRemote *remote, int root, CloudfsAbsent *absent, uint64_t most);

#endif
