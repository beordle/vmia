#ifndef ELF_RUNTIME_HOST_POSIX_CLOUDFS_STORE_H
#define ELF_RUNTIME_HOST_POSIX_CLOUDFS_STORE_H

// The metadata engine and the object store of cloudfs in a host directory (core/fs/cloudfs/backend.h):
// for one machine, and to test against. DIRECTORY/meta has a file for each session, replaced whole
// under a lock; DIRECTORY/objects has a file for each object. What they answer 0 to is on the disk.
//
// Several processes may use one directory at once, each through a store of its own.

#include "core/fs/cloudfs/backend.h"

#include <limits.h>

typedef struct {
    char directory[PATH_MAX];
} CloudfsDirectoryStore;

// Makes the two directories. 0 or a negative Linux errno.
int cloudfs_directory_store_open(CloudfsDirectoryStore *store, const char *directory, CloudfsMetadata *metadata,
                                 CloudfsObjects *objects);

#endif
