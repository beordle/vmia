// A session in the metadata engine and the object store (remote.h).

#include "core/fs/cloudfs/remote.h"
#include "core/linux_errno.h"
#include "core/util/sha256.h"
#include "core/util/zstd_decompress.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cloudfs_pack_name(char out[CLOUDFS_OBJECT_NAME], const char *session, uint64_t pack) {
    snprintf(out, CLOUDFS_OBJECT_NAME, "%s/%016" PRIx64, session, pack);
}

// Object names of templates and of sessions' packs never meet: a digest is longer than an id.
static void template_name(char out[CLOUDFS_OBJECT_NAME], const CloudfsPackRef *template) {
    size_t at = (size_t)snprintf(out, CLOUDFS_OBJECT_NAME, "templates/");
    for (size_t i = 0; i < CLOUDFS_DIGEST_BYTES; ++i) at += (size_t)snprintf(out + at, CLOUDFS_OBJECT_NAME - at, "%02x", template->digest[i]);
}

// Not from the image, which may be changing (cloudfs_remote_read).
static void object_name(char out[CLOUDFS_OBJECT_NAME], const CloudfsRemote *remote, uint64_t pack) {
    if (pack == CLOUDFS_TEMPLATE_PACK) memcpy(out, remote->template, CLOUDFS_OBJECT_NAME);
    else cloudfs_pack_name(out, remote->session, pack);
}

static int add_template(CloudfsRemote *remote, const CloudfsPackRef *template) {
    template_name(remote->template, template);
    return cloudfs_image_add_pack(&remote->image, template);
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
        // Somebody else has committed since this opened it, and so has taken it over.
        if (count == -LINUX_EEXIST) return -LINUX_ESTALE;
        if (count <= 0) return count ? (int)count : -LINUX_EIO;
        for (int64_t i = 0; i < count; ++i) {
            int error = cloudfs_image_add_pack(&remote->image, &refs[i]);
            if (error) return error;
        }
        first += (uint64_t)count;
    }
    return 0;
}

static int read_index(CloudfsRemote *remote, CloudfsPackRef ref);

// The first index that is read says whether the session has a template, whose image is what that index goes on
// from unless it is a checkpoint.
static int read_template(CloudfsRemote *remote, const CloudfsPackRef *of, const unsigned char *index, size_t size) {
    CloudfsPackRef template;
    if (!cloudfs_index_template(index, size, &template) || cloudfs_image_template(&remote->image)) return 0;
    int error = add_template(remote, &template);
    return error || of->flags & CLOUDFS_PACK_CHECKPOINT ? error : read_index(remote, template);
}

static int read_index(CloudfsRemote *remote, CloudfsPackRef ref) {
    char name[CLOUDFS_OBJECT_NAME];
    object_name(name, remote, ref.id);
    // The trailer and, mostly, the whole index with it.
    enum { TAIL = 64 << 10, INDEX_MOST = 1 << 30 };
    unsigned char digest[CLOUDFS_DIGEST_BYTES];
    uint32_t index_size;
    uint64_t offset, size;
    if (ref.size < CLOUDFS_PACK_TRAILER) return -LINUX_EIO;
    const size_t tail_size = ref.size < TAIL ? (size_t)ref.size : TAIL;
    const uint64_t tail_at = ref.size - tail_size;
    unsigned char *tail = malloc(tail_size), *rest = NULL, *index = NULL;
    const CloudfsObjects *objects = remote->objects;
    int error = tail ? objects->get(objects->context, name, tail_at, tail, tail_size) : -LINUX_ENOMEM;
    if (!error)
        error = cloudfs_trailer_get(tail + tail_size - CLOUDFS_PACK_TRAILER, ref.size, ref.digest, &index_size, &offset, &size);
    if (!error && (!index_size || index_size > INDEX_MOST || size > INDEX_MOST)) error = -LINUX_EIO;
    const unsigned char *stored = NULL;
    if (!error && offset >= tail_at) {
        stored = tail + (offset - tail_at);
    } else if (!error) {
        stored = rest = malloc((size_t)size);
        error = rest ? objects->get(objects->context, name, offset, rest, (size_t)size) : -LINUX_ENOMEM;
    }
    if (!error) {
        sha256(stored, (size_t)size, digest);
        if (memcmp(digest, ref.digest, sizeof(digest))) error = -LINUX_EIO;
    }
    if (!error && !(index = malloc(index_size))) error = -LINUX_ENOMEM;
    if (!error && kernel_zstd_decompress(stored, (size_t)size, index, index_size)) error = -LINUX_EIO;
    if (!error) error = read_template(remote, &ref, index, index_size);
    if (!error) error = cloudfs_image_apply(&remote->image, index, index_size);
    free(index);
    free(rest);
    free(tail);
    return error;
}

int cloudfs_remote_open(CloudfsRemote *remote, const CloudfsMetadata *metadata, const CloudfsObjects *objects,
                        const char *session, const CloudfsPackRef *template) {
    *remote = (CloudfsRemote){.metadata = metadata, .objects = objects, .next_pack = 1};
    kernel_mutex_init(&remote->changing);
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
    // Counted from the end: a template goes before them.
    for (size_t left = image->pack_count - first; !error && left; --left)
        error = read_index(remote, image->packs[image->pack_count - left].ref);
    if (!error && template) {
        error = remote->version ? -LINUX_EEXIST : add_template(remote, template);
        if (!error) error = read_index(remote, *template);
    }
    if (!error) error = cloudfs_image_count(image);
    if (error) cloudfs_remote_close(remote);
    return error;
}

void cloudfs_remote_close(CloudfsRemote *remote) { cloudfs_image_free(&remote->image); }

void cloudfs_remote_hold(CloudfsRemote *remote) { kernel_mutex_lock(&remote->changing); }
void cloudfs_remote_let_go(CloudfsRemote *remote) { kernel_mutex_unlock(&remote->changing); }

// ---- Reading -------------------------------------------------------------------------------------

static int by_place(const void *a, const void *b) {
    const CloudfsPlace *left = &((const CloudfsWanted *)a)->place, *right = &((const CloudfsWanted *)b)->place;
    if (left->pack != right->pack) return left->pack < right->pack ? -1 : 1;
    if (left->offset != right->offset) return left->offset < right->offset ? -1 : 1;
    return left->slot < right->slot ? -1 : left->slot > right->slot;
}

static int same_frame(const CloudfsPlace *a, const CloudfsPlace *b) { return a->pack == b->pack && a->offset == b->offset; }

int cloudfs_remote_read(const CloudfsRemote *remote, CloudfsWanted *wanted, size_t count,
                        int (*each)(void *context, uint64_t tag, const unsigned char *block), void *context) {
    // One request takes frames up to TOGETHER bytes, and what lies between two of them up to GAP.
    enum { TOGETHER = 4 << 20, GAP = 64 << 10, FRAME_BYTES = CLOUDFS_FRAME_BLOCKS * CLOUDFS_BLOCK };
    if (!count) return 0; // and `wanted` may be NULL
    qsort(wanted, count, sizeof(*wanted), by_place);
    unsigned char *frame = malloc(FRAME_BYTES), *stored = NULL;
    size_t capacity = 0;
    int error = frame ? 0 : -LINUX_ENOMEM;
    for (size_t done = 0; !error && done < count;) {
        const CloudfsPlace *first = &wanted[done].place;
        uint64_t end = first->offset + first->size;
        size_t last = done;
        for (; last < count && wanted[last].place.pack == first->pack; ++last) {
            const CloudfsPlace *place = &wanted[last].place;
            if (place->offset > end + GAP || place->offset + place->size - first->offset > (uint64_t)TOGETHER + first->size) break;
            if (place->offset + place->size > end) end = place->offset + place->size;
        }
        const size_t size = (size_t)(end - first->offset);
        if (size > capacity) {
            free(stored);
            stored = malloc(size);
            capacity = stored ? size : 0;
            if (!stored) {
                error = -LINUX_ENOMEM;
                break;
            }
        }
        char name[CLOUDFS_OBJECT_NAME];
        object_name(name, remote, first->pack);
        error = remote->objects->get(remote->objects->context, name, first->offset, stored, size);
        size_t have = 0; // bytes of the frame that is open
        for (size_t i = done; !error && i < last; ++i) {
            const CloudfsPlace *place = &wanted[i].place;
            if (i == done || !same_frame(place, &wanted[i - 1].place))
                have = kernel_zstd_decompress_some(stored + (place->offset - first->offset), place->size, frame, FRAME_BYTES);
            const unsigned char *block = frame + (size_t)place->slot * CLOUDFS_BLOCK;
            if (have < ((size_t)place->slot + 1) * CLOUDFS_BLOCK || cloudfs_checksum(block, CLOUDFS_BLOCK) != place->checksum)
                error = -LINUX_EIO;
            else error = each(context, wanted[i].tag, block);
        }
        done = last;
    }
    free(stored);
    free(frame);
    return error;
}

// ---- Committing ----------------------------------------------------------------------------------

// A pack as one object: the frames, the index, the trailer.
typedef struct {
    const CloudfsWriter *blocks;
    unsigned char *index; // as it is stored
    size_t index_size;
    unsigned char trailer[CLOUDFS_PACK_TRAILER];
} PackSource;

static int pack_read(void *context, uint64_t offset, void *buffer, size_t size) {
    const PackSource *pack = context;
    unsigned char *out = buffer;
    const uint64_t blocks = pack->blocks->size, index = pack->index_size;
    while (size) {
        size_t part;
        if (offset < blocks) {
            part = size < blocks - offset ? size : (size_t)(blocks - offset);
            int error = pack->blocks->spool->read(pack->blocks->spool->context, offset, out, part);
            if (error) return error;
        } else if (offset < blocks + index) {
            part = size < blocks + index - offset ? size : (size_t)(blocks + index - offset);
            memcpy(out, pack->index + (offset - blocks), part);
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

// The object, and what the metadata engine keeps of it.
static int pack_seal(PackSource *pack, const CloudfsIndex *index, CloudfsPackRef *ref) {
    if (index->size > UINT32_MAX) return -LINUX_EFBIG;
    size_t bound = zstd_encoder_bound(index->size);
    ZstdEncoder *encoder = zstd_encoder_new();
    pack->index = malloc(bound);
    pack->index_size = encoder && pack->index ? zstd_encode(encoder, index->bytes, index->size, pack->index, bound) : 0;
    zstd_encoder_free(encoder);
    if (!pack->index_size) return -LINUX_ENOMEM;
    cloudfs_trailer_put(pack->trailer, (uint32_t)index->size, pack->blocks->size, pack->index, pack->index_size, ref->digest);
    ref->size = pack->blocks->size + pack->index_size + sizeof(pack->trailer);
    ref->blocks = pack->blocks->blocks;
    return 0;
}

// Packs whose blocks nothing uses, and whose index a later checkpoint made of no use. The template is not ours to
// remove.
static size_t useless_packs(const CloudfsImage *image, size_t checkpoint, uint64_t *ids) {
    size_t count = 0;
    for (size_t i = 0; i < checkpoint && i < image->pack_count; ++i)
        if (!image->packs[i].live && image->packs[i].ref.id != CLOUDFS_TEMPLATE_PACK) ids[count++] = image->packs[i].ref.id;
    return count;
}

static size_t last_checkpoint(const CloudfsImage *image) {
    for (size_t i = image->pack_count; i-- > 0;)
        if (image->packs[i].ref.flags & CLOUDFS_PACK_CHECKPOINT) return i;
    return 0;
}

static int commit(CloudfsRemote *remote, const CloudfsWriter *blocks, const CloudfsIndex *index, uint32_t flags,
                  const uint64_t *removed, size_t removed_count, uint64_t log_position) {
    uint64_t id = cloudfs_remote_next_pack(remote);
    PackSource pack = {.blocks = blocks};
    CloudfsCommit change = {.term = remote->opening.term, .base_version = remote->version, .commit = id,
                            .log_position = log_position, .removed = removed, .removed_count = removed_count};
    change.added = (CloudfsPackRef){.id = id, .flags = flags};
    char name[CLOUDFS_OBJECT_NAME];
    cloudfs_pack_name(name, remote->session, id);
    int error = pack_seal(&pack, index, &change.added);
    if (!error) error = remote->objects->put(remote->objects->context, name, &(CloudfsSource){&pack, change.added.size, pack_read});
    free(pack.index);
    uint64_t version = 0;
    if (!error) error = remote->metadata->commit(remote->metadata->context, remote->session, &change, &version);
    // Within a term the version is this owner's alone to change: another says someone else did.
    if (error == -LINUX_EEXIST) error = -LINUX_ESTALE;
    if (error) return error;
    remote->version = version;
    ++remote->next_pack;
    CloudfsImage *image = &remote->image;
    size_t kept = 0;
    CloudfsPackRef template;
    const int has_template = cloudfs_index_template(index->bytes, index->size, &template);
    cloudfs_remote_hold(remote);
    for (size_t i = 0; i < image->pack_count; ++i) {
        size_t r = 0;
        if (image->packs[i].ref.id == CLOUDFS_TEMPLATE_PACK && !has_template) continue;
        while (r < removed_count && removed[r] != image->packs[i].ref.id) ++r;
        if (r == removed_count) image->packs[kept++] = image->packs[i];
    }
    image->pack_count = kept;
    error = cloudfs_image_add_pack(image, &change.added);
    if (!error) error = cloudfs_image_apply(image, index->bytes, index->size);
    if (!error) error = cloudfs_image_count(image);
    cloudfs_remote_let_go(remote);
    // The version is made: what went wrong here is this process's memory alone, and it can go on
    // from no image. It gives the session up, as another opener would make it.
    if (error) return -LINUX_ESTALE;
    for (size_t i = 0; i < removed_count; ++i) {
        cloudfs_pack_name(name, remote->session, removed[i]);
        (void)remote->objects->remove(remote->objects->context, name); // or a later opener's sweep does
    }
    return 0;
}

int cloudfs_remote_commit(CloudfsRemote *remote, const CloudfsWriter *blocks, const CloudfsIndex *index,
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
    // What of the template is of no use any more takes no space of the session's.
    for (size_t i = cloudfs_image_template(image) ? 1 : 0; i < image->pack_count; ++i) {
        blocks += image->packs[i].ref.blocks;
        live += image->packs[i].live;
    }
    enum { FEW_BLOCKS = 1024 }; // 4 MiB of dead blocks are not worth a commit
    return image->pack_count > CLOUDFS_PACKS_MOST || (blocks > FEW_BLOCKS && live < blocks / 2);
}

typedef struct {
    CloudfsWriter *writer;
    CloudfsPlace *places; // of the merged blocks in the new pack, by their tags
} Merge;

static int merge_one(void *context, uint64_t tag, const unsigned char *block) {
    Merge *merge = context;
    return cloudfs_writer_add(merge->writer, block, cloudfs_checksum(block, CLOUDFS_BLOCK), &merge->places[tag]);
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

// Which packs a merge does away with: the smallest until few are left, and every one that is mostly dead.
static int choose_victims(const CloudfsImage *image, uint64_t *ids, size_t *count) {
    const size_t first = cloudfs_image_template(image) ? 1 : 0, packs = image->pack_count - first;
    CloudfsPack **order = malloc((packs + 1) * sizeof(*order));
    if (!order) return -LINUX_ENOMEM;
    for (size_t i = 0; i < packs; ++i) order[i] = &image->packs[first + i];
    qsort(order, packs, sizeof(*order), by_live);
    for (size_t i = 0; i < packs; ++i)
        if ((packs > CLOUDFS_PACKS_MOST && i < packs - CLOUDFS_PACKS_AFTER_MERGE) ||
            order[i]->live < order[i]->ref.blocks / 2 || !order[i]->live)
            ids[(*count)++] = order[i]->ref.id;
    free(order);
    return 0;
}

// Makes pack `id` in `writer`, and `index`, a checkpoint: the image, with the blocks of packs `ids` in the new one.
static int rewrite(const CloudfsRemote *remote, const CloudfsSpool *spool, uint64_t id, const uint64_t *ids, size_t count,
                   CloudfsWriter *writer, CloudfsIndex *index) {
    const CloudfsImage *image = &remote->image;
    size_t moved = 0, next = 0;
    for (size_t i = 0; i < image->pack_count; ++i)
        if (is_victim(ids, count, image->packs[i].ref.id)) moved += (size_t)image->packs[i].live;
    Merge merge = {.writer = writer, .places = malloc((moved + 1) * sizeof(*merge.places))};
    CloudfsWanted *wanted = malloc((moved + 1) * sizeof(*wanted));
    int error = merge.places && wanted ? 0 : -LINUX_ENOMEM;
    cloudfs_writer_begin(writer, spool, id);
    // The blocks that move, tagged by their order in the files: the order the index has them in, below.
    for (size_t f = 0; !error && f < image->file_count; ++f)
        for (uint64_t block = 0; block < image->files[f].block_count; ++block) {
            const CloudfsPlace *place = &image->files[f].places[block];
            if (!place->pack || !is_victim(ids, count, place->pack)) continue;
            if (next == moved) error = -LINUX_EIO; // more than the packs were counted to have
            else wanted[next] = (CloudfsWanted){*place, next}, ++next;
        }
    if (!error) error = cloudfs_remote_read(remote, wanted, next, merge_one, &merge);
    if (!error) error = cloudfs_writer_end(writer);
    if (!error) {
        // A template that is of no more use is left behind here.
        const CloudfsPack *template = cloudfs_image_template(image);
        next = 0;
        cloudfs_index_begin(index, id, CLOUDFS_PACK_CHECKPOINT, image->next_file,
                            template && template->live && !is_victim(ids, count, CLOUDFS_TEMPLATE_PACK) ? template : NULL);
        for (size_t f = 0; f < image->file_count; ++f) {
            const CloudfsFile *file = &image->files[f];
            cloudfs_index_file(index, file);
            for (uint64_t block = 0; block < file->block_count; ++block) {
                const CloudfsPlace *place = &file->places[block];
                if (place->pack) cloudfs_index_block(index, block, is_victim(ids, count, place->pack) ? &merge.places[next++] : place);
            }
        }
        cloudfs_index_names(index, image->names, image->name_count);
        error = cloudfs_index_end(index, writer->frames, writer->frame_count);
    }
    free(wanted);
    free(merge.places);
    return error;
}

int cloudfs_remote_merge(CloudfsRemote *remote, const CloudfsSpool *spool) {
    CloudfsWriter writer = {0};
    CloudfsIndex index = {0};
    size_t victims = 0;
    uint64_t *ids = malloc((remote->image.pack_count + 1) * sizeof(*ids));
    int error = ids ? choose_victims(&remote->image, ids, &victims) : -LINUX_ENOMEM;
    if (!error) error = rewrite(remote, spool, cloudfs_remote_next_pack(remote), ids, victims, &writer, &index);
    if (!error) error = commit(remote, &writer, &index, CLOUDFS_PACK_CHECKPOINT, ids, victims, remote->opening.log_position);
    cloudfs_index_free(&index);
    cloudfs_writer_free(&writer);
    free(ids);
    return error;
}

// ---- Templates -----------------------------------------------------------------------------------

int cloudfs_remote_make_template(const CloudfsRemote *remote, const CloudfsSpool *spool, CloudfsPackRef *out) {
    const CloudfsImage *image = &remote->image;
    CloudfsWriter writer = {0};
    CloudfsIndex index = {0};
    PackSource pack = {.blocks = &writer};
    uint64_t *ids = malloc((image->pack_count + 1) * sizeof(*ids));
    int error = ids ? 0 : -LINUX_ENOMEM;
    for (size_t i = 0; !error && i < image->pack_count; ++i) ids[i] = image->packs[i].ref.id;
    if (!error) error = rewrite(remote, spool, CLOUDFS_TEMPLATE_PACK, ids, image->pack_count, &writer, &index);
    *out = (CloudfsPackRef){.id = CLOUDFS_TEMPLATE_PACK, .flags = CLOUDFS_PACK_CHECKPOINT};
    if (!error) error = pack_seal(&pack, &index, out);
    if (!error) {
        char name[CLOUDFS_OBJECT_NAME];
        template_name(name, out);
        error = remote->objects->put(remote->objects->context, name, &(CloudfsSource){&pack, out->size, pack_read});
    }
    free(pack.index);
    cloudfs_index_free(&index);
    cloudfs_writer_free(&writer);
    free(ids);
    return error;
}

static const char TEMPLATE[] = "template:";

void cloudfs_template_text(const CloudfsPackRef *template, char out[CLOUDFS_TEMPLATE_TEXT]) {
    size_t at = (size_t)snprintf(out, CLOUDFS_TEMPLATE_TEXT, "%s%" PRIu64 ":", TEMPLATE, template->size);
    for (size_t i = 0; i < CLOUDFS_DIGEST_BYTES; ++i)
        at += (size_t)snprintf(out + at, CLOUDFS_TEMPLATE_TEXT - at, "%02x", template->digest[i]);
}

int cloudfs_template_parse(const char *text, CloudfsPackRef *out) {
    *out = (CloudfsPackRef){.id = CLOUDFS_TEMPLATE_PACK, .flags = CLOUDFS_PACK_CHECKPOINT};
    if (strncmp(text, TEMPLATE, sizeof(TEMPLATE) - 1)) return -LINUX_EINVAL;
    char *end;
    out->size = strtoull(text + sizeof(TEMPLATE) - 1, &end, 10);
    for (size_t i = 0; *end == ':' && i < 2 * CLOUDFS_DIGEST_BYTES; ++i) {
        const char digit = end[1 + i];
        const int value = digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
        if (value < 0) return -LINUX_EINVAL;
        out->digest[i / 2] = (unsigned char)(out->digest[i / 2] << 4 | value);
    }
    // There is one way to write it, so that two are the same when their texts are.
    char again[CLOUDFS_TEMPLATE_TEXT];
    cloudfs_template_text(out, again);
    return out->size && !strcmp(text, again) ? 0 : -LINUX_EINVAL;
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
