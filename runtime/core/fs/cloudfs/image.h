#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_IMAGE_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_IMAGE_H

// A session's committed version as its packs describe it (refactor/63-cloudfs.md, section 4): its files,
// their names, and where each block of each file is.
//
// A pack is an object of blocks in compressed frames (pack.h), then an index, then a trailer. Its index says what changed since the
// version before it; a checkpoint's says everything. Applying the indexes in order, from the last
// checkpoint on, gives the image: the one way it is made, by the writer after its commit as by
// a reader.
//
// A session may have begun as a copy of a template (remote.h): one object, of no session, that holds a whole image and
// never changes. Its blocks are used where they are: the template is a pack like the session's own, but for its id,
// CLOUDFS_TEMPLATE_PACK, and for the metadata engine, which does not know of it. Every index says which it is.
//
//   trailer (64 bytes, little-endian): "VMIACLD1", format u32, the index's size u32, and as it is stored
//   (one frame): offset u64, size u64, SHA-256.

#include "core/fs/cloudfs/backend.h"

enum {
    CLOUDFS_BLOCK = 4096,
    CLOUDFS_FRAME_BLOCKS = 256,
    CLOUDFS_PACK_FORMAT = 3, // a reader refuses any other (-LINUX_EPROTONOSUPPORT)
    CLOUDFS_PACK_TRAILER = 64,
    CLOUDFS_PACK_CHECKPOINT = 1, // CloudfsPackRef.flags: the image is this pack's index and later ones'
    CLOUDFS_OBJECT_NAME = CLOUDFS_SESSION_MAX + 24,
};
#define CLOUDFS_TEMPLATE_PACK UINT64_C(1) // no session's own: their terms begin at 1

typedef struct {
    uint64_t pack; // 0: a hole, which reads as zeros
    uint64_t offset; // of the frame it is in
    uint64_t checksum; // of the block
    uint32_t size; // of the frame
    uint32_t slot; // the block's in the frame
} CloudfsPlace;

typedef struct {
    uint64_t pack, offset;
    uint32_t size;
} CloudfsFrame;

typedef struct {
    uint64_t id; // never another file's in this session
    uint64_t number; // the inode number it is known by, as long as it exists and wherever it is
    uint32_t mode; // st_mode, the type with it
    uint64_t size;
    int64_t modified;
    uint32_t modified_ns;
    unsigned char *attributes; // extended ones, as the writer encoded them
    uint32_t attribute_bytes;
    char *target; // a symbolic link's
    CloudfsPlace *places; // of blocks [0, block_count); later ones are holes
    uint64_t block_count;
} CloudfsFile;

typedef struct {
    char *path; // relative to the session's root, "" for the root itself; a directory before what is in it
    uint64_t file;
} CloudfsName;

typedef struct {
    CloudfsPackRef ref;
    uint64_t live; // the blocks of it that the image uses
} CloudfsPack;

typedef struct {
    CloudfsFile *files; // by id
    size_t file_count, file_capacity;
    CloudfsName *names;
    size_t name_count;
    CloudfsPack *packs; // in the order they were committed
    size_t pack_count, pack_capacity; // the template first, if any
    uint64_t next_file;
} CloudfsImage;

void cloudfs_image_free(CloudfsImage *image);
CloudfsFile *cloudfs_image_file(const CloudfsImage *image, uint64_t id); // or NULL
CloudfsPack *cloudfs_image_pack(const CloudfsImage *image, uint64_t id); // or NULL
CloudfsPack *cloudfs_image_template(const CloudfsImage *image);           // or NULL

// Of a whole number of 32-byte stripes. 64 bits: that a block is the one a version has is told by this
// alone, and there are enough blocks that 32 would mistake one now and then.
uint64_t cloudfs_checksum(const void *data, size_t size);
// Whether `block` (CLOUDFS_BLOCK bytes) is all zeros.
int cloudfs_block_empty(const unsigned char *block);

// An index as it is written. Files, then names; a failure is kept in `error` until the end.
typedef struct {
    unsigned char *bytes;
    size_t size, capacity;
    int error;
    // Of the file that is open, where its counts go, and the run that is open.
    size_t run_count_at, run_at;
    uint32_t files, runs, run_blocks;
    CloudfsPlace run_first;
    uint64_t run_block;
    CloudfsFrame *frames; // that its runs name
    size_t frame_count, frame_capacity;
} CloudfsIndex;

// `template`: the pack that the session's image has for one, or NULL.
void cloudfs_index_begin(CloudfsIndex *index, uint64_t pack, uint32_t flags, uint64_t next_file, const CloudfsPack *template);
// `file`'s id, number, mode, size, times, attributes and target (its places are not read). Its earlier blocks stay,
// as far as `size` has room for them.
void cloudfs_index_file(CloudfsIndex *index, const CloudfsFile *file);
// Block `block` of that file is at `place`: blocks in ascending order.
void cloudfs_index_block(CloudfsIndex *index, uint64_t block, const CloudfsPlace *place);
// After the files: every name, replacing the version's before. Files without one are dropped. Or none:
// the names stay.
void cloudfs_index_names(CloudfsIndex *index, const CloudfsName *names, size_t count);
void cloudfs_index_set_next_file(CloudfsIndex *index, uint64_t next_file); // known once the files are
// 0, or the error met. `own`: the frames of the index's own pack, by the number its places have for them.
int cloudfs_index_end(CloudfsIndex *index, const CloudfsFrame *own, size_t own_count);
void cloudfs_index_free(CloudfsIndex *index);

// Whether an index is of a session that has a template: *ref is it then, but for .blocks.
int cloudfs_index_template(const unsigned char *index, size_t size, CloudfsPackRef *ref);
// Applies an index to `image`, whose packs already have the one it is of. -LINUX_EIO for one that is not
// well formed: the image is then of no use.
int cloudfs_image_apply(CloudfsImage *image, const unsigned char *index, size_t size);
// The template goes before the others, in place of one that is there.
int cloudfs_image_add_pack(CloudfsImage *image, const CloudfsPackRef *ref);
// Counts the blocks of each pack that the image uses. -LINUX_EIO when it uses one it does not have.
int cloudfs_image_count(CloudfsImage *image);

// The trailer of a pack whose index, of `index_size` bytes, is stored as `stored` at `offset`; and *digest,
// that of what is stored.
void cloudfs_trailer_put(unsigned char out[CLOUDFS_PACK_TRAILER], uint32_t index_size, uint64_t offset,
                         const unsigned char *stored, size_t size, unsigned char digest[CLOUDFS_DIGEST_BYTES]);
// 0 with where the index is, for a pack of `size` bytes whose index has `digest`.
int cloudfs_trailer_get(const unsigned char trailer[CLOUDFS_PACK_TRAILER], uint64_t size,
                        const unsigned char digest[CLOUDFS_DIGEST_BYTES], uint32_t *index_size, uint64_t *offset,
                        uint64_t *stored_size);

#endif
