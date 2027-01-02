#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_REMOTE_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_REMOTE_H

// A session as its owner sees it in the metadata engine and the object store: opening it, reading
// its blocks, and committing a new version (refactor/63-cloudfs.md, section 5). It knows nothing of
// working files or the log, and is used by one thread; but others may read the version's blocks meanwhile: they
// look at the image between cloudfs_remote_hold and _let_go, and call cloudfs_remote_read with what they found.
//
// No call here waits and tries again: an error other than -LINUX_ESTALE may pass, and the caller makes the
// same call again when it likes.

#include "core/fs/cloudfs/pack.h"
#include "core/host_sync.h"

typedef struct {
    const CloudfsMetadata *metadata;
    const CloudfsObjects *objects;
    char session[CLOUDFS_SESSION_MAX];
    char template[CLOUDFS_OBJECT_NAME]; // the object's name, if it began as one: stays as it is
    CloudfsOpening opening;
    uint64_t version;
    uint32_t next_pack; // the next pack's number in this term
    CloudfsImage image;
    KernelMutex changing; // held while the image is, by a commit
} CloudfsRemote;

// Takes the session over (every earlier opener's commits are refused from here on) and reads its version. With
// `template` (or NULL), a session without a version is that template from here on, and one that has a version is
// refused: -LINUX_EEXIST. -LINUX_ESTALE: another opener has taken it over meanwhile.
int cloudfs_remote_open(CloudfsRemote *remote, const CloudfsMetadata *metadata, const CloudfsObjects *objects,
                        const char *session, const CloudfsPackRef *template);
void cloudfs_remote_close(CloudfsRemote *remote);

// The image does not change between the two. A place found in it may be gone from the store a commit later:
// then the block is at another.
void cloudfs_remote_hold(CloudfsRemote *remote);
void cloudfs_remote_let_go(CloudfsRemote *remote);

void cloudfs_pack_name(char out[CLOUDFS_OBJECT_NAME], const char *session, uint64_t pack);
uint64_t cloudfs_remote_next_pack(const CloudfsRemote *remote);

// A block to be read: one of the version's (its place's pack is not 0).
typedef struct {
    CloudfsPlace place;
    uint64_t tag; // the caller's
} CloudfsWanted;

// Calls `each` with every one of `wanted`, its checksum checked, until one fails. They are read frame by
// frame, each frame once and neighbours together, and `wanted` is put in that order.
int cloudfs_remote_read(const CloudfsRemote *remote, CloudfsWanted *wanted, size_t count,
                        int (*each)(void *context, uint64_t tag, const unsigned char *block), void *context);

// Commits pack cloudfs_remote_next_pack, whose blocks are `blocks` and whose index is `index` (both ended).
// 0 once the version it makes is durable; remote->image is that version then.
// `log_position` is what it holds of the log.
int cloudfs_remote_commit(CloudfsRemote *remote, const CloudfsWriter *blocks, const CloudfsIndex *index,
                          uint64_t log_position);

// Whether packs should be merged: many, or mostly blocks that no longer count. cloudfs_remote_merge
// makes one step of it, a commit of the same files in fewer packs, whose blocks it makes in `spool`.
enum { CLOUDFS_PACKS_MOST = 64, CLOUDFS_PACKS_AFTER_MERGE = 24 };
int cloudfs_remote_should_merge(const CloudfsRemote *remote);
int cloudfs_remote_merge(CloudfsRemote *remote, const CloudfsSpool *spool);

// ---- Templates ---------------------------------------------------------------------------------------

// Writes the version's files as one object of its own, which any number of sessions of this store may begin as. It is
// no part of this session, which goes on without it, and nobody here ever removes it: who made it does, once no
// session uses it any more. Its name follows from its contents.
int cloudfs_remote_make_template(const CloudfsRemote *remote, const CloudfsSpool *spool, CloudfsPackRef *out);

// A template as text without spaces, which cloudfs_template_parse takes back: 0, or -LINUX_EINVAL.
enum { CLOUDFS_TEMPLATE_TEXT = 104 };
void cloudfs_template_text(const CloudfsPackRef *template, char out[CLOUDFS_TEMPLATE_TEXT]);
int cloudfs_template_parse(const char *text, CloudfsPackRef *out);

// Removes the objects that commits never named: those of earlier terms that the version does not hold,
// since no such term commits any more.
void cloudfs_remote_sweep(const CloudfsRemote *remote);

#endif
