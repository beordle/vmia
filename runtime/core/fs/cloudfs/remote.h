#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_REMOTE_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_REMOTE_H

// A session as its owner sees it in the metadata engine and the object store: opening it, reading
// its blocks, and committing a new version (refactor/63-cloudfs.md, section 5). It knows nothing of
// working files or the log, and is used by one thread.
//
// No call here waits and tries again: an error other than -LINUX_ESTALE may pass, and the caller makes the
// same call again when it likes.

#include "core/fs/cloudfs/image.h"

typedef struct {
    const CloudfsMetadata *metadata;
    const CloudfsObjects *objects;
    char session[CLOUDFS_SESSION_MAX];
    CloudfsOpening opening;
    uint64_t version;
    uint32_t next_pack; // the next pack's number in this term
    CloudfsImage image;
} CloudfsRemote;

// Takes the session over (every earlier opener's commits are refused from here on) and reads its version.
int cloudfs_remote_open(CloudfsRemote *remote, const CloudfsMetadata *metadata, const CloudfsObjects *objects,
                        const char *session);
void cloudfs_remote_close(CloudfsRemote *remote);

void cloudfs_pack_name(char out[CLOUDFS_OBJECT_NAME], const char *session, uint64_t pack);
uint64_t cloudfs_remote_next_pack(const CloudfsRemote *remote);

// Blocks [first, first + count) of `file` as the version has them, their checksums checked.
int cloudfs_remote_read(const CloudfsRemote *remote, const CloudfsFile *file, uint64_t first, size_t count,
                        unsigned char *out);

// Commits pack cloudfs_remote_next_pack: its blocks are `blocks` (whole blocks, the first at offset 0),
// its index `index` (ended). 0 once the version it makes is durable; remote->image is that version then.
// `log_position` is what it holds of the log.
int cloudfs_remote_commit(CloudfsRemote *remote, const CloudfsSource *blocks, const CloudfsIndex *index,
                          uint64_t log_position);

// Whether packs should be merged: many, or mostly blocks that no longer count. cloudfs_remote_merge
// makes one step of it, a commit of the same files in fewer packs.
enum { CLOUDFS_PACKS_MOST = 64, CLOUDFS_PACKS_AFTER_MERGE = 24 };
int cloudfs_remote_should_merge(const CloudfsRemote *remote);
int cloudfs_remote_merge(CloudfsRemote *remote);

// Removes the objects that commits never named: those of earlier terms that the version does not hold,
// since no such term commits any more.
void cloudfs_remote_sweep(const CloudfsRemote *remote);

#endif
