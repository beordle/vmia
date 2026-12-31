// A session in the metadata engine and the object store (remote.h).

#include "core/fs/cloudfs/remote.h"
#include "core/linux_errno.h"
#include "core/util/sha256.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cloudfs_pack_name(char out[CLOUDFS_OBJECT_NAME], const char *session, uint64_t pack) {
    snprintf(out, CLOUDFS_OBJECT_NAME, "%s/%016" PRIx64, session, pack);
}

uint64_t cloudfs_remote_next_pack(const CloudfsRemote *remote) {
    return remote->opening.term << 32 | remote->next_pack;
}

// ---- Opening -------------------------------------------------------------------------------------

static int read_manifest(CloudfsRemote *remote) {
    CloudfsPackRef refs[32];
    for (uint64_t first = 0; first < remote->opening.pack_count;) {
        int64_t count = remote->metadata->manifest(remote->metadata->context, remote->session, remote->version, first,
                                                   refs, sizeof(refs) / sizeof(refs[0]));
        if (count <= 0) return count ? (int)count : -LINUX_EIO;
        for (int64_t i = 0; i < count; ++i) {
            int error = cloudfs_image_add_pack(&remote->image, &refs[i]);
            if (error) return error;
        }
        first += (uint64_t)count;
    }
    return 0;
}

static int read_index(CloudfsRemote *remote, CloudfsPack *pack) {
    const CloudfsPackRef ref = pack->ref;
    char name[CLOUDFS_OBJECT_NAME];
    cloudfs_pack_name(name, remote->session, ref.id);
    unsigned char trailer[CLOUDFS_PACK_TRAILER], digest[CLOUDFS_DIGEST_BYTES];
    uint64_t offset, size;
    if (ref.size < sizeof(trailer)) return -LINUX_EIO;
    const CloudfsObjects *objects = remote->objects;
    int error = objects->get(objects->context, name, ref.size - sizeof(trailer), trailer, sizeof(trailer));
    if (!error) error = cloudfs_trailer_get(trailer, ref.size, ref.digest, &offset, &size);
    if (error) return error;
    unsigned char *index = malloc((size_t)size + 1);
    if (!index) return -LINUX_ENOMEM;
    error = objects->get(objects->context, name, offset, index, (size_t)size);
    if (!error) {
        sha256(index, (size_t)size, digest);
        error = memcmp(digest, ref.digest, sizeof(digest)) ? -LINUX_EIO : cloudfs_image_apply(&remote->image, index, (size_t)size);
    }
    free(index);
    return error;
}

int cloudfs_remote_open(CloudfsRemote *remote, const CloudfsMetadata *metadata, const CloudfsObjects *objects,
                        const char *session) {
    *remote = (CloudfsRemote){.metadata = metadata, .objects = objects, .next_pack = 1};
    if (strlen(session) >= sizeof(remote->session)) return -LINUX_ENAMETOOLONG;
    strcpy(remote->session, session);
    remote->image.next_file = 1;
    int error = metadata->open(metadata->context, session, &remote->opening);
    // A pack's id has 32 bits for the term.
    if (!error && (!remote->opening.term || remote->opening.term > UINT32_MAX)) error = -LINUX_EOVERFLOW;
    remote->version = remote->opening.version;
    if (!error) error = read_manifest(remote);
    CloudfsImage *image = &remote->image;
    size_t first = image->pack_count;
    while (!error && first > 0 && !(image->packs[--first].ref.flags & CLOUDFS_PACK_CHECKPOINT)) {}
    for (size_t i = first; !error && i < image->pack_count; ++i) error = read_index(remote, &image->packs[i]);
    // How much of a pack is blocks: all but its index, which is small beside them.
    for (size_t i = 0; !error && i < image->pack_count; ++i) image->packs[i].blocks = image->packs[i].ref.size / CLOUDFS_BLOCK;
    if (!error) error = cloudfs_image_count(image);
    if (error) cloudfs_remote_close(remote);
    return error;
}

void cloudfs_remote_close(CloudfsRemote *remote) { cloudfs_image_free(&remote->image); }

// ---- Reading -------------------------------------------------------------------------------------

int cloudfs_remote_read(const CloudfsRemote *remote, const CloudfsFile *file, uint64_t first, size_t count,
                        unsigned char *out) {
    for (size_t done = 0; done < count;) {
        uint64_t block = first + done;
        unsigned char *to = out + done * CLOUDFS_BLOCK;
        const CloudfsPlace *place = block < file->block_count ? &file->places[block] : NULL;
        if (!place || !place->pack) {
            memset(to, 0, CLOUDFS_BLOCK);
            ++done;
            continue;
        }
        size_t run = 1;
        while (done + run < count && block + run < file->block_count && place[run].pack == place->pack &&
               place[run].offset == place->offset + run * CLOUDFS_BLOCK)
            ++run;
        char name[CLOUDFS_OBJECT_NAME];
        cloudfs_pack_name(name, remote->session, place->pack);
        int error = remote->objects->get(remote->objects->context, name, place->offset, to, run * CLOUDFS_BLOCK);
        if (error) return error;
        for (size_t i = 0; i < run; ++i)
            if (cloudfs_checksum(to + i * CLOUDFS_BLOCK, CLOUDFS_BLOCK) != place[i].checksum) return -LINUX_EIO;
        done += run;
    }
    return 0;
}

// ---- Committing ----------------------------------------------------------------------------------

// A pack as one object: the blocks, the index, the trailer.
typedef struct {
    const CloudfsSource *blocks;
    const CloudfsIndex *index;
    unsigned char trailer[CLOUDFS_PACK_TRAILER];
} PackSource;

static int pack_read(void *context, uint64_t offset, void *buffer, size_t size) {
    const PackSource *pack = context;
    unsigned char *out = buffer;
    const uint64_t blocks = pack->blocks->size, index = pack->index->size;
    while (size) {
        size_t part;
        if (offset < blocks) {
            part = size < blocks - offset ? size : (size_t)(blocks - offset);
            int error = pack->blocks->read(pack->blocks->context, offset, out, part);
            if (error) return error;
        } else if (offset < blocks + index) {
            part = size < blocks + index - offset ? size : (size_t)(blocks + index - offset);
            memcpy(out, pack->index->bytes + (offset - blocks), part);
        } else {
            uint64_t at = offset - blocks - index;
            if (at >= sizeof(pack->trailer) || size > sizeof(pack->trailer) - at) return -LINUX_EINVAL;
            part = size;
            memcpy(out, pack->trailer + at, part);
        }
        out += part;
        offset += part;
        size -= part;
    }
    return 0;
}

// Packs whose blocks nothing uses, and whose index a later checkpoint made of no use.
static size_t useless_packs(const CloudfsImage *image, size_t checkpoint, uint64_t *ids) {
    size_t count = 0;
    for (size_t i = 0; i < checkpoint && i < image->pack_count; ++i)
        if (!image->packs[i].live) ids[count++] = image->packs[i].ref.id;
    return count;
}

static size_t last_checkpoint(const CloudfsImage *image) {
    for (size_t i = image->pack_count; i-- > 0;)
        if (image->packs[i].ref.flags & CLOUDFS_PACK_CHECKPOINT) return i;
    return 0;
}

static int commit(CloudfsRemote *remote, const CloudfsSource *blocks, const CloudfsIndex *index, uint32_t flags,
                  const uint64_t *removed, size_t removed_count, uint64_t log_position) {
    uint64_t id = cloudfs_remote_next_pack(remote);
    PackSource pack = {.blocks = blocks, .index = index};
    CloudfsCommit change = {.term = remote->opening.term, .base_version = remote->version, .commit = id,
                            .log_position = log_position, .removed = removed, .removed_count = removed_count};
    change.added = (CloudfsPackRef){.id = id, .size = blocks->size + index->size + sizeof(pack.trailer), .flags = flags};
    cloudfs_trailer_put(pack.trailer, blocks->size, index->bytes, index->size, change.added.digest);
    CloudfsSource object = {&pack, change.added.size, pack_read};
    char name[CLOUDFS_OBJECT_NAME];
    cloudfs_pack_name(name, remote->session, id);
    int error = remote->objects->put(remote->objects->context, name, &object);
    uint64_t version = 0;
    if (!error) error = remote->metadata->commit(remote->metadata->context, remote->session, &change, &version);
    // Within a term the version is this owner's alone to change: another says someone else did.
    if (error == -LINUX_EEXIST) error = -LINUX_ESTALE;
    if (error) return error;
    remote->version = version;
    ++remote->next_pack;
    CloudfsImage *image = &remote->image;
    size_t kept = 0;
    for (size_t i = 0; i < image->pack_count; ++i) {
        size_t r = 0;
        while (r < removed_count && removed[r] != image->packs[i].ref.id) ++r;
        if (r == removed_count) image->packs[kept++] = image->packs[i];
    }
    image->pack_count = kept;
    error = cloudfs_image_add_pack(image, &change.added);
    if (!error) error = cloudfs_image_apply(image, index->bytes, index->size);
    if (!error) error = cloudfs_image_count(image);
    // The version is made: what went wrong here is this process's memory alone, and it can go on
    // from no image. It gives the session up, as another opener would make it.
    if (error) return -LINUX_ESTALE;
    image->packs[image->pack_count - 1].blocks = blocks->size / CLOUDFS_BLOCK;
    for (size_t i = 0; i < removed_count; ++i) {
        cloudfs_pack_name(name, remote->session, removed[i]);
        (void)remote->objects->remove(remote->objects->context, name); // or a later opener's sweep does
    }
    return 0;
}

int cloudfs_remote_commit(CloudfsRemote *remote, const CloudfsSource *blocks, const CloudfsIndex *index,
                          uint64_t log_position) {
    const CloudfsImage *image = &remote->image;
    uint64_t *removed = malloc((image->pack_count + 1) * sizeof(*removed));
    if (!removed) return -LINUX_ENOMEM;
    size_t count = useless_packs(image, last_checkpoint(image), removed);
    int error = commit(remote, blocks, index, 0, removed, count, log_position);
    free(removed);
    remote->opening.log_position = error ? remote->opening.log_position : log_position;
    return error;
}

// ---- Merging -------------------------------------------------------------------------------------

int cloudfs_remote_should_merge(const CloudfsRemote *remote) {
    const CloudfsImage *image = &remote->image;
    uint64_t blocks = 0, live = 0;
    for (size_t i = 0; i < image->pack_count; ++i) {
        blocks += image->packs[i].blocks;
        live += image->packs[i].live;
    }
    enum { FEW_BLOCKS = 1024 }; // 4 MiB of dead blocks are not worth a commit
    return image->pack_count > CLOUDFS_PACKS_MOST || (blocks > FEW_BLOCKS && live < blocks / 2);
}

typedef struct {
    const CloudfsRemote *remote;
    CloudfsPlace *places; // of the merged pack's blocks, where they are now
    size_t count, capacity;
} MergeSource;

static int merge_read(void *context, uint64_t offset, void *buffer, size_t size) {
    const MergeSource *merge = context;
    unsigned char *out = buffer;
    while (size) {
        // As a file whose places these are, of which a store may ask any part.
        const CloudfsFile file = {.places = merge->places, .block_count = merge->count};
        uint64_t block = offset / CLOUDFS_BLOCK;
        size_t skip = (size_t)(offset % CLOUDFS_BLOCK), part;
        int error;
        if (!skip && size >= CLOUDFS_BLOCK) {
            part = size / CLOUDFS_BLOCK * CLOUDFS_BLOCK;
            error = cloudfs_remote_read(merge->remote, &file, block, part / CLOUDFS_BLOCK, out);
        } else {
            unsigned char whole[CLOUDFS_BLOCK];
            part = CLOUDFS_BLOCK - skip < size ? CLOUDFS_BLOCK - skip : size;
            error = cloudfs_remote_read(merge->remote, &file, block, 1, whole);
            if (!error) memcpy(out, whole + skip, part);
        }
        if (error) return error;
        out += part;
        offset += part;
        size -= part;
    }
    return 0;
}

static int merge_add(MergeSource *merge, const CloudfsPlace *place) {
    if (merge->count == merge->capacity) {
        size_t larger = merge->capacity ? merge->capacity * 2 : 256;
        CloudfsPlace *places = realloc(merge->places, larger * sizeof(*places));
        if (!places) return -LINUX_ENOMEM;
        merge->places = places;
        merge->capacity = larger;
    }
    merge->places[merge->count++] = *place;
    return 0;
}

static int by_live(const void *a, const void *b) {
    const CloudfsPack *left = *(CloudfsPack *const *)a, *right = *(CloudfsPack *const *)b;
    return left->live < right->live ? -1 : left->live > right->live;
}

static int is_victim(const uint64_t *victims, size_t count, uint64_t id) {
    for (size_t i = 0; i < count; ++i)
        if (victims[i] == id) return 1;
    return 0;
}

int cloudfs_remote_merge(CloudfsRemote *remote) {
    CloudfsImage *image = &remote->image;
    size_t packs = image->pack_count, victims = 0;
    CloudfsPack **order = malloc((packs + 1) * sizeof(*order));
    uint64_t *ids = malloc((packs + 1) * sizeof(*ids));
    MergeSource merge = {.remote = remote};
    CloudfsIndex index = {0};
    int error = order && ids ? 0 : -LINUX_ENOMEM;
    if (!error) {
        for (size_t i = 0; i < packs; ++i) order[i] = &image->packs[i];
        qsort(order, packs, sizeof(*order), by_live);
        // The smallest until few are left, and every one that is mostly dead.
        for (size_t i = 0; i < packs; ++i)
            if ((packs > CLOUDFS_PACKS_MOST && i < packs - CLOUDFS_PACKS_AFTER_MERGE) ||
                order[i]->live < order[i]->blocks / 2 || !order[i]->live)
                ids[victims++] = order[i]->ref.id;
        uint64_t id = cloudfs_remote_next_pack(remote);
        cloudfs_index_begin(&index, id, CLOUDFS_PACK_CHECKPOINT, image->next_file);
        for (size_t f = 0; !error && f < image->file_count; ++f) {
            const CloudfsFile *file = &image->files[f];
            cloudfs_index_file(&index, file);
            for (uint64_t block = 0; !error && block < file->block_count; ++block) {
                CloudfsPlace place = file->places[block];
                if (!place.pack) continue;
                if (is_victim(ids, victims, place.pack)) {
                    error = merge_add(&merge, &place);
                    place.pack = id;
                    place.offset = (uint64_t)(merge.count - 1) * CLOUDFS_BLOCK;
                }
                cloudfs_index_block(&index, block, &place);
            }
        }
        cloudfs_index_names(&index, image->names, image->name_count);
        if (!error) error = cloudfs_index_end(&index);
    }
    const CloudfsSource blocks = {&merge, (uint64_t)merge.count * CLOUDFS_BLOCK, merge_read};
    if (!error)
        error = commit(remote, &blocks, &index, CLOUDFS_PACK_CHECKPOINT, ids, victims, remote->opening.log_position);
    cloudfs_index_free(&index);
    free(merge.places);
    free(order);
    free(ids);
    return error;
}

// ---- Sweeping ------------------------------------------------------------------------------------

static int sweep_one(void *argument, const char *name) {
    const CloudfsRemote *remote = argument;
    const char *slash = strrchr(name, '/');
    char *end;
    uint64_t id = slash ? strtoull(slash + 1, &end, 16) : 0;
    if (slash && *end == 0 && id && id >> 32 < remote->opening.term && !cloudfs_image_pack(&remote->image, id))
        (void)remote->objects->remove(remote->objects->context, name);
    return 0;
}

void cloudfs_remote_sweep(const CloudfsRemote *remote) {
    char prefix[CLOUDFS_OBJECT_NAME];
    snprintf(prefix, sizeof(prefix), "%s/", remote->session);
    (void)remote->objects->list(remote->objects->context, prefix, sweep_one, (void *)remote);
}
