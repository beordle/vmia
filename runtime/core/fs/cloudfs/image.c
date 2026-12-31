// A session's committed version, and the indexes of its packs (image.h).

#include "core/fs/cloudfs/image.h"
#include "core/linux_errno.h"
#include "core/util/sha256.h"

#include <stdlib.h>
#include <string.h>

static const char MAGIC[8] = {'V', 'M', 'I', 'A', 'C', 'L', 'D', '1'};
enum { INDEX_NAMES = 2 }; // an index's flags, beside CLOUDFS_PACK_CHECKPOINT

// ---- Checksums -----------------------------------------------------------------------------------

static uint64_t load64(const unsigned char *in);

static uint64_t rotated(uint64_t value, unsigned by) { return value << by | value >> (64 - by); }

// XXH64 with seed 0, of whole 32-byte stripes and then whole words: what cloudfs checks is blocks.
uint64_t cloudfs_checksum(const void *data, size_t size) {
    const uint64_t one = UINT64_C(0x9e3779b185ebca87), two = UINT64_C(0xc2b2ae3d27d4eb4f),
                   three = UINT64_C(0x165667b19e3779f9), four = UINT64_C(0x85ebca77c2b2ae63);
    const unsigned char *at = data;
    uint64_t lane[4] = {one + two, two, 0, 0 - one};
    for (size_t left = size; left >= 32; left -= 32, at += 32)
        for (int i = 0; i < 4; ++i) lane[i] = rotated(lane[i] + load64(at + 8 * i) * two, 31) * one;
    uint64_t sum = rotated(lane[0], 1) + rotated(lane[1], 7) + rotated(lane[2], 12) + rotated(lane[3], 18);
    for (int i = 0; i < 4; ++i) sum = (sum ^ rotated(lane[i] * two, 31) * one) * one + four;
    sum += size;
    sum = (sum ^ sum >> 33) * two;
    sum = (sum ^ sum >> 29) * three;
    return sum ^ sum >> 32;
}

int cloudfs_block_empty(const unsigned char *block) {
    return !block[0] && !memcmp(block, block + 1, CLOUDFS_BLOCK - 1);
}

// ---- The image -----------------------------------------------------------------------------------

static void file_free(CloudfsFile *file) {
    free(file->attributes);
    free(file->target);
    free(file->places);
}

static void names_free(CloudfsName *names, size_t count) {
    for (size_t i = 0; i < count; ++i) free(names[i].path);
    free(names);
}

void cloudfs_image_free(CloudfsImage *image) {
    for (size_t i = 0; i < image->file_count; ++i) file_free(&image->files[i]);
    free(image->files);
    names_free(image->names, image->name_count);
    free(image->packs);
    *image = (CloudfsImage){0};
}

// The place of `id` among the files, or where it would go.
static size_t file_at(const CloudfsImage *image, uint64_t id) {
    size_t low = 0, high = image->file_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (image->files[middle].id < id) low = middle + 1;
        else high = middle;
    }
    return low;
}

CloudfsFile *cloudfs_image_file(const CloudfsImage *image, uint64_t id) {
    size_t at = file_at(image, id);
    return at < image->file_count && image->files[at].id == id ? &image->files[at] : NULL;
}

CloudfsPack *cloudfs_image_pack(const CloudfsImage *image, uint64_t id) {
    // The latest are asked for most, and there are few (remote.h).
    for (size_t i = image->pack_count; i-- > 0;)
        if (image->packs[i].ref.id == id) return &image->packs[i];
    return NULL;
}

static int grow(void **items, size_t *capacity, size_t count, size_t size) {
    if (count < *capacity) return 0;
    size_t larger = *capacity ? *capacity * 2 : 16;
    void *moved = realloc(*items, larger * size);
    if (!moved) return -LINUX_ENOMEM;
    *items = moved;
    *capacity = larger;
    return 0;
}

int cloudfs_image_add_pack(CloudfsImage *image, const CloudfsPackRef *ref) {
    void *packs = image->packs;
    int error = grow(&packs, &image->pack_capacity, image->pack_count, sizeof(*image->packs));
    image->packs = packs;
    if (!error) image->packs[image->pack_count++] = (CloudfsPack){.ref = *ref};
    return error;
}

int cloudfs_image_count(CloudfsImage *image) {
    for (size_t i = 0; i < image->pack_count; ++i) image->packs[i].live = 0;
    CloudfsPack *pack = NULL;
    for (size_t i = 0; i < image->file_count; ++i) {
        const CloudfsFile *file = &image->files[i];
        for (uint64_t block = 0; block < file->block_count; ++block) {
            uint64_t id = file->places[block].pack;
            if (!id) continue;
            if (!pack || pack->ref.id != id) pack = cloudfs_image_pack(image, id);
            if (!pack) return -LINUX_EIO;
            ++pack->live;
        }
    }
    return 0;
}

// ---- Writing an index ----------------------------------------------------------------------------

static void put(CloudfsIndex *index, const void *data, size_t size) {
    if (index->error) return;
    if (size > index->capacity - index->size) {
        size_t larger = index->capacity ? index->capacity : 4096;
        while (larger - index->size < size) larger *= 2;
        unsigned char *moved = realloc(index->bytes, larger);
        if (!moved) {
            index->error = -LINUX_ENOMEM;
            return;
        }
        index->bytes = moved;
        index->capacity = larger;
    }
    if (size) memcpy(index->bytes + index->size, data, size);
    index->size += size;
}

static void store32(unsigned char *out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static void store64(unsigned char *out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static void put32(CloudfsIndex *index, uint32_t value) {
    unsigned char bytes[4];
    store32(bytes, value);
    put(index, bytes, sizeof(bytes));
}

static void put64(CloudfsIndex *index, uint64_t value) {
    unsigned char bytes[8];
    store64(bytes, value);
    put(index, bytes, sizeof(bytes));
}

static void put_bytes(CloudfsIndex *index, const void *data, size_t size) {
    if (size > UINT32_MAX) index->error = -LINUX_EFBIG;
    put32(index, (uint32_t)size);
    put(index, data, size);
}

static void patch32(CloudfsIndex *index, size_t at, uint32_t value) {
    if (!index->error) store32(index->bytes + at, value);
}

void cloudfs_index_begin(CloudfsIndex *index, uint64_t pack, uint32_t flags, uint64_t next_file) {
    *index = (CloudfsIndex){0};
    put64(index, pack);
    put64(index, next_file);
    put32(index, flags);
    index->file_count_at = index->size;
    put32(index, 0);
}

static void end_file(CloudfsIndex *index) {
    if (index->run_blocks) patch32(index, index->run_at, index->run_blocks);
    if (index->run_count_at) patch32(index, index->run_count_at, index->runs);
    index->run_blocks = index->runs = 0;
    index->run_count_at = 0;
}

void cloudfs_index_file(CloudfsIndex *index, const CloudfsFile *file) {
    end_file(index);
    ++index->files;
    put64(index, file->id);
    put32(index, file->mode);
    put64(index, file->size);
    put64(index, (uint64_t)file->modified);
    put32(index, file->modified_ns);
    put_bytes(index, file->attributes, file->attribute_bytes);
    put_bytes(index, file->target, file->target ? strlen(file->target) : 0);
    index->run_count_at = index->size;
    put32(index, 0);
}

// Runs: first block, pack, offset of the first in it, count, then a checksum each (none for a hole).
void cloudfs_index_block(CloudfsIndex *index, uint64_t block, const CloudfsPlace *place) {
    int follows = index->run_blocks && index->run_blocks < UINT32_MAX && block == index->run_block + index->run_blocks &&
                  place->pack == index->run_first.pack &&
                  (!place->pack || place->offset == index->run_first.offset + (uint64_t)index->run_blocks * CLOUDFS_BLOCK);
    if (!follows) {
        if (index->run_blocks) patch32(index, index->run_at, index->run_blocks);
        ++index->runs;
        index->run_blocks = 0;
        index->run_block = block;
        index->run_first = *place;
        put64(index, block);
        put64(index, place->pack);
        put64(index, place->pack ? place->offset : 0);
        index->run_at = index->size;
        put32(index, 0);
    }
    ++index->run_blocks;
    if (place->pack) put64(index, place->checksum);
}

void cloudfs_index_names(CloudfsIndex *index, const CloudfsName *names, size_t count) {
    end_file(index);
    if (count > UINT32_MAX) index->error = -LINUX_EFBIG;
    if (!index->error) index->bytes[index->file_count_at - 4] |= INDEX_NAMES; // the flags' low byte
    put32(index, (uint32_t)count);
    for (size_t i = 0; i < count; ++i) {
        put64(index, names[i].file);
        put_bytes(index, names[i].path, strlen(names[i].path));
    }
}

void cloudfs_index_set_next_file(CloudfsIndex *index, uint64_t next_file) {
    if (!index->error) store64(index->bytes + 8, next_file);
}

int cloudfs_index_end(CloudfsIndex *index) {
    end_file(index);
    patch32(index, index->file_count_at, index->files);
    return index->error;
}

void cloudfs_index_free(CloudfsIndex *index) {
    free(index->bytes);
    *index = (CloudfsIndex){0};
}

// ---- Reading one ---------------------------------------------------------------------------------

typedef struct {
    const unsigned char *at, *end;
    int bad;
} Reader;

static const unsigned char *take(Reader *in, size_t size) {
    if (in->bad || size > (size_t)(in->end - in->at)) {
        in->bad = 1;
        return NULL;
    }
    const unsigned char *bytes = in->at;
    in->at += size;
    return bytes;
}

static uint32_t load32(const unsigned char *in) {
    return in ? (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24 : 0;
}

static uint64_t load64(const unsigned char *in) {
    return in ? load32(in) | (uint64_t)load32(in + 4) << 32 : 0;
}

static uint32_t take32(Reader *in) { return load32(take(in, 4)); }
static uint64_t take64(Reader *in) { return load64(take(in, 8)); }

// Bytes with their length before them, as a string of their own (NULL and 0 bytes: none).
static int take_bytes(Reader *in, unsigned char **out, uint32_t *size) {
    *size = take32(in);
    const unsigned char *bytes = take(in, *size);
    *out = NULL;
    if (in->bad) return -LINUX_EIO;
    if (!*size) return 0;
    *out = malloc((size_t)*size + 1);
    if (!*out) return -LINUX_ENOMEM;
    memcpy(*out, bytes, *size);
    (*out)[*size] = 0;
    return 0;
}

static int resize(CloudfsFile *file, uint64_t blocks) {
    if (blocks < file->block_count) file->block_count = blocks;
    if (blocks == file->block_count) return 0;
    if (blocks > SIZE_MAX / sizeof(*file->places)) return -LINUX_EFBIG;
    // Exactly as many as the file has: files grow by the commit, not by the block.
    CloudfsPlace *places = realloc(file->places, (size_t)blocks * sizeof(*places));
    if (!places) return -LINUX_ENOMEM;
    memset(places + file->block_count, 0, (size_t)(blocks - file->block_count) * sizeof(*places));
    file->places = places;
    file->block_count = blocks;
    return 0;
}

static int apply_file(CloudfsImage *image, Reader *in) {
    CloudfsFile read = {.id = take64(in)};
    read.mode = take32(in);
    read.size = take64(in);
    read.modified = (int64_t)take64(in);
    read.modified_ns = take32(in);
    unsigned char *target = NULL;
    uint32_t target_bytes = 0;
    int error = take_bytes(in, &read.attributes, &read.attribute_bytes);
    if (!error) error = take_bytes(in, &target, &target_bytes);
    read.target = (char *)target;
    uint32_t runs = take32(in);
    if (!error && (in->bad || !read.id)) error = -LINUX_EIO;
    size_t at = file_at(image, read.id);
    int known = at < image->file_count && image->files[at].id == read.id;
    if (!error && !known) {
        void *files = image->files;
        error = grow(&files, &image->file_capacity, image->file_count, sizeof(*image->files));
        image->files = files;
        if (!error) {
            memmove(&image->files[at + 1], &image->files[at], (image->file_count - at) * sizeof(*image->files));
            image->files[at] = (CloudfsFile){.id = read.id};
            ++image->file_count;
        }
    }
    if (error) {
        file_free(&read);
        return error;
    }
    CloudfsFile *file = &image->files[at];
    read.places = file->places;
    read.block_count = file->block_count;
    free(file->attributes);
    free(file->target);
    *file = read;
    uint64_t blocks = file->size / CLOUDFS_BLOCK + (file->size % CLOUDFS_BLOCK != 0);
    if (blocks < file->block_count) file->block_count = blocks;
    while (runs--) {
        uint64_t first = take64(in), pack = take64(in), offset = take64(in);
        uint32_t count = take32(in);
        const unsigned char *checksums = pack ? take(in, (size_t)count * 8) : NULL;
        if (in->bad || first > blocks || count > blocks - first) return -LINUX_EIO;
        const CloudfsPack *of = pack ? cloudfs_image_pack(image, pack) : NULL;
        // A pack that is gone held only blocks that later indexes replace (cloudfs_image_count sees to it).
        if (of && (offset > of->ref.size || (uint64_t)count * CLOUDFS_BLOCK > of->ref.size - offset)) return -LINUX_EIO;
        if (first + count > file->block_count && (error = resize(file, first + count))) return error;
        if (count && !file->places) return -LINUX_EIO;
        for (uint32_t i = 0; i < count; ++i)
            file->places[first + i] = pack ? (CloudfsPlace){pack, offset + (uint64_t)i * CLOUDFS_BLOCK,
                                                            load64(checksums + (size_t)i * 8)}
                                           : (CloudfsPlace){0};
    }
    return 0;
}

static int by_number(const void *a, const void *b) {
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return left < right ? -1 : left > right;
}

// A path that a restore may make below the session's root.
static int path_stays(const char *path) {
    if (!*path) return 1;
    for (const char *part = path;; ++part) {
        size_t length = strcspn(part, "/");
        if (!length || (length == 1 && part[0] == '.') || (length == 2 && part[0] == '.' && part[1] == '.')) return 0;
        part += length;
        if (!*part) return 1;
    }
}

static int apply_names(CloudfsImage *image, Reader *in) {
    uint32_t count = take32(in);
    // Each takes 12 bytes at least, so a count beyond the index allocates nothing.
    if (in->bad || count > (size_t)(in->end - in->at) / 12) return -LINUX_EIO;
    CloudfsName *names = calloc((size_t)count + 1, sizeof(*names));
    uint64_t *used = malloc(((size_t)count + 1) * sizeof(*used));
    int error = names && used ? 0 : -LINUX_ENOMEM;
    size_t made = 0;
    while (!error && made < count) {
        names[made].file = take64(in);
        unsigned char *path = NULL;
        uint32_t size;
        error = take_bytes(in, &path, &size);
        if (!error && !path && !(path = calloc(1, 1))) error = -LINUX_ENOMEM;
        if (error) break;
        names[made].path = (char *)path;
        used[made] = names[made].file;
        if (strlen((char *)path) != size || !path_stays((char *)path) || !cloudfs_image_file(image, names[made].file))
            error = -LINUX_EIO;
        ++made;
    }
    if (error) {
        names_free(names, made);
        free(used);
        return error;
    }
    names_free(image->names, image->name_count);
    image->names = names;
    image->name_count = count;
    qsort(used, count, sizeof(*used), by_number);
    size_t kept = 0;
    for (size_t i = 0; i < image->file_count; ++i) {
        if (bsearch(&image->files[i].id, used, count, sizeof(*used), by_number)) image->files[kept++] = image->files[i];
        else file_free(&image->files[i]);
    }
    image->file_count = kept;
    free(used);
    return 0;
}

int cloudfs_image_apply(CloudfsImage *image, const unsigned char *index, size_t size) {
    Reader in = {index, index + size, 0};
    uint64_t pack = take64(&in), next_file = take64(&in);
    uint32_t flags = take32(&in), files = take32(&in);
    if (in.bad || !cloudfs_image_pack(image, pack)) return -LINUX_EIO;
    if (flags & CLOUDFS_PACK_CHECKPOINT) {
        for (size_t i = 0; i < image->file_count; ++i) file_free(&image->files[i]);
        image->file_count = 0;
    }
    image->next_file = next_file;
    int error = 0;
    while (!error && files--) error = apply_file(image, &in);
    if (!error && (flags & INDEX_NAMES)) error = apply_names(image, &in);
    return error ? error : in.bad || in.at != in.end ? -LINUX_EIO : 0;
}

// ---- Trailers ------------------------------------------------------------------------------------

void cloudfs_trailer_put(unsigned char out[CLOUDFS_PACK_TRAILER], uint64_t offset, const unsigned char *index,
                         size_t size, unsigned char digest[CLOUDFS_DIGEST_BYTES]) {
    memcpy(out, MAGIC, sizeof(MAGIC));
    store32(out + 8, CLOUDFS_PACK_FORMAT);
    store32(out + 12, 0);
    store64(out + 16, offset);
    store64(out + 24, size);
    sha256(index, size, digest);
    memcpy(out + 32, digest, CLOUDFS_DIGEST_BYTES);
}

int cloudfs_trailer_get(const unsigned char trailer[CLOUDFS_PACK_TRAILER], uint64_t size,
                        const unsigned char digest[CLOUDFS_DIGEST_BYTES], uint64_t *offset, uint64_t *index_size) {
    if (memcmp(trailer, MAGIC, sizeof(MAGIC))) return -LINUX_EIO;
    if (load32(trailer + 8) > CLOUDFS_PACK_FORMAT) return -LINUX_EPROTONOSUPPORT;
    *offset = load64(trailer + 16);
    *index_size = load64(trailer + 24);
    if (size < CLOUDFS_PACK_TRAILER || *offset > size - CLOUDFS_PACK_TRAILER ||
        *index_size != size - CLOUDFS_PACK_TRAILER - *offset || memcmp(trailer + 32, digest, CLOUDFS_DIGEST_BYTES))
        return -LINUX_EIO;
    return 0;
}
