#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_BACKEND_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_BACKEND_H

// What cloudfs keeps a session in (refactor/63-cloudfs.md, section 3): three interfaces, each with
// more than one implementation. cloudfs asks no more of them than is written here.
//
//   CloudfsLog       the write log: changes that no committed version holds yet;
//   CloudfsMetadata  the metadata engine: who may write a session, and which packs its version is;
//   CloudfsObjects   the object store: packs, written once and never changed.
//
// Every function returns 0 (or a count, where it says so) or a negative Linux errno. How an
// implementation authenticates is its own: it is made with what it needs.

#include <stddef.h>
#include <stdint.h>

enum {
    CLOUDFS_SESSION_MAX = 96, // a session's id, with its NUL
    CLOUDFS_DIGEST_BYTES = 32,
};

// ---- The metadata engine -------------------------------------------------------------------------

// A pack of a session's version. Its object's name follows from the session and `id`
// (cloudfs_pack_name), and is never used again.
typedef struct {
    uint64_t id;    // the term it was written in << 32 | its number in that term
    uint64_t size;  // of the object
    uint32_t flags;  // CLOUDFS_PACK_*, which the engine keeps and does not read, nor the next
    uint32_t blocks; // it holds
    unsigned char digest[CLOUDFS_DIGEST_BYTES]; // of the pack's index, which holds its blocks' checksums
} CloudfsPackRef;

typedef struct {
    uint64_t term;           // the opener's: larger than every one before it
    uint64_t version;        // the session's current version, 0 for a new one
    uint64_t committed_term; // the term that version was committed in, 0 for a new one
    uint64_t log_position;   // what that commit said the version holds of its log
    uint64_t pack_count;
} CloudfsOpening;

typedef struct {
    uint64_t term;
    uint64_t base_version;
    uint64_t commit; // tells a commit sent again from a new one: the added pack's id
    uint64_t log_position;
    CloudfsPackRef added;
    const uint64_t *removed; // ids
    size_t removed_count;
} CloudfsCommit;

// What an implementation, and any proxy before it, must hold to:
//   - within a session everything is in one order, and a read is never of an older copy;
//   - `open` raises the term; from then on every commit of a smaller one is refused (-LINUX_ESTALE);
//   - a commit checks the term and the base version, changes the packs and raises the version, or
//     does none of it;
//   - what it answers 0 to is durable;
//   - a commit sent again (same `commit`) that was carried out answers with the version it made.
// It needs no transaction over two sessions, no clock, no lease and no notification.
typedef struct {
    void *context;
    int (*open)(void *context, const char *session, CloudfsOpening *out);
    // Packs [first, first + capacity) of `version`, in the order they were committed: how many.
    int64_t (*manifest)(void *context, const char *session, uint64_t version, uint64_t first, CloudfsPackRef *out,
                        size_t capacity);
    // -LINUX_ESTALE: another opener owns the session, for good. -LINUX_EEXIST: the version is not
    // `base_version`. Any other error says nothing of whether it was carried out: send it again.
    int (*commit)(void *context, const char *session, const CloudfsCommit *commit, uint64_t *version);
} CloudfsMetadata;

// ---- The object store ----------------------------------------------------------------------------

// The bytes of an object to be written, read in order or again from an earlier offset.
typedef struct {
    void *context;
    uint64_t size;
    int (*read)(void *context, uint64_t offset, void *buffer, size_t size); // all of them
} CloudfsSource;

// The four operations every S3 has. No conditional write, no overwrite with other bytes, no rename:
// a store that is only eventually consistent serves (a pack just written may not be readable or listed
// yet).
typedef struct {
    void *context;
    int (*put)(void *context, const char *name, const CloudfsSource *source); // 0: durable
    int (*get)(void *context, const char *name, uint64_t offset, void *buffer, size_t size); // all of them
    int (*remove)(void *context, const char *name); // 0 also when it is not there
    // Calls `found` with names that begin with `prefix`; may miss some.
    int (*list)(void *context, const char *prefix, int (*found)(void *argument, const char *name), void *argument);
} CloudfsObjects;

// ---- The write log -------------------------------------------------------------------------------

typedef enum {
    CLOUDFS_CHANGE_DATA = 1, // [offset, offset + length) of `file` was written
    CLOUDFS_CHANGE_SIZE,     // `file` changed its length: everything from `offset` on may differ
    CLOUDFS_CHANGE_NAMES,    // a name, or a file's attributes, changed
    CLOUDFS_CHANGE_GONE,     // `file` lost its last name: its number may be another file's from now on
    CLOUDFS_CHANGE_MAPPED,   // `file` is mapped shared and writable: its bytes change unseen
    CLOUDFS_CHANGE_ANY,      // some change was not kept: anything may differ (replay's alone)
} CloudfsChangeKind;

typedef struct {
    uint32_t kind;
    uint64_t file; // the working file's inode number
    uint64_t offset, length;
} CloudfsChange;

// What the log's durable records survive.
typedef enum {
    CLOUDFS_SURVIVES_PROCESS, // the end of every process of the instance, not of the machine
    CLOUDFS_SURVIVES_MACHINE, // the machine's
} CloudfsDurability;

// Positions grow by one with each change, over the whole life of a session's log. The instance's
// processes append one at a time (the volume's lock), each change before it is made in the working
// file; one process alone cuts, replays and truncates.
typedef struct {
    void *context;
    CloudfsDurability durability;
    // `data` is what is written there, of CLOUDFS_CHANGE_DATA. A log that outlives the working files
    // keeps it; the local one does not, since the files have it.
    int (*append)(void *context, const CloudfsChange *change, const void *data);
    // Returns once every change up to `position` has the durability the log declares.
    int (*wait)(void *context, uint64_t position);
    // The position of the last change so far. The log may begin a new segment after it.
    int (*cut)(void *context, uint64_t *position);
    // The changes after `after`, in order.
    int (*replay)(void *context, uint64_t after, int (*each)(void *argument, const CloudfsChange *change),
                  void *argument);
    // Forgets the changes up to `position`: a committed version holds them.
    int (*truncate)(void *context, uint64_t position);
} CloudfsLog;

#endif
