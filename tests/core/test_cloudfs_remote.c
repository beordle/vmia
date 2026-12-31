// cloudfs's packs, versions and terms (core/fs/cloudfs/remote.h) over a metadata engine and an object
// store in memory, which fail when they are told to.
#include "check.h"
#include "core/fs/cloudfs/remote.h"
#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[CLOUDFS_OBJECT_NAME];
    unsigned char *bytes;
    uint64_t size;
} Object;

typedef struct {
    Object objects[512];
    size_t count;
    CloudfsPackRef packs[256];
    size_t pack_count;
    uint64_t term, version, committed_term, log_position, last_commit;
    int fail_put, fail_commit, lose_answer; // the next one
    int gets;
} Store;

static Object *find(Store *store, const char *name) {
    for (size_t i = 0; i < store->count; ++i)
        if (!strcmp(store->objects[i].name, name)) return &store->objects[i];
    return NULL;
}

static int put(void *context, const char *name, const CloudfsSource *source) {
    Store *store = context;
    if (store->fail_put) return store->fail_put = 0, -LINUX_ECONNRESET;
    Object *object = find(store, name);
    if (!object) object = &store->objects[store->count++];
    else free(object->bytes);
    snprintf(object->name, sizeof(object->name), "%s", name);
    object->size = source->size;
    object->bytes = malloc((size_t)source->size + 1);
    // In parts that no block ends at: a store may read any.
    for (uint64_t at = 0; at < source->size;) {
        size_t part = source->size - at < 5000 ? (size_t)(source->size - at) : 5000;
        int error = source->read(source->context, at, object->bytes + at, part);
        if (error) return error;
        at += part;
    }
    return 0;
}

static int get(void *context, const char *name, uint64_t offset, void *buffer, size_t size) {
    Object *object = find(context, name);
    ++((Store *)context)->gets;
    if (!object) return -LINUX_ENOENT;
    if (offset > object->size || size > object->size - offset) return -LINUX_EIO;
    memcpy(buffer, object->bytes + offset, size);
    return 0;
}

static int drop(void *context, const char *name) {
    Store *store = context;
    Object *object = find(store, name);
    if (!object) return 0;
    free(object->bytes);
    *object = store->objects[--store->count];
    return 0;
}

static int list(void *context, const char *prefix, int (*found)(void *, const char *), void *argument) {
    Store *store = context;
    for (size_t i = store->count; i-- > 0;) {
        char name[CLOUDFS_OBJECT_NAME];
        strcpy(name, store->objects[i].name);
        if (!strncmp(name, prefix, strlen(prefix))) found(argument, name);
    }
    return 0;
}

static int open_session(void *context, const char *session, CloudfsOpening *out) {
    (void)session;
    Store *store = context;
    *out = (CloudfsOpening){++store->term, store->version, store->committed_term, store->log_position, store->pack_count};
    return 0;
}

// As open_session, but the session stays its owner's.
static int look(void *context, const char *session, CloudfsOpening *out) {
    int error = open_session(context, session, out);
    --((Store *)context)->term;
    return error;
}

static int64_t manifest(void *context, const char *session, uint64_t version, uint64_t first, CloudfsPackRef *out,
                        size_t capacity) {
    (void)session;
    Store *store = context;
    if (version != store->version) return -LINUX_EEXIST;
    size_t count = 0;
    while (count < capacity && count < 3 && first + count < store->pack_count) {
        out[count] = store->packs[first + count];
        ++count;
    }
    return (int64_t)count;
}

static int commit(void *context, const char *session, const CloudfsCommit *change, uint64_t *version) {
    (void)session;
    Store *store = context;
    if (store->fail_commit) return store->fail_commit = 0, -LINUX_ETIMEDOUT;
    if (change->commit != store->last_commit) {
        if (change->term != store->term) return -LINUX_ESTALE;
        if (change->base_version != store->version) return -LINUX_EEXIST;
        size_t kept = 0;
        for (size_t i = 0; i < store->pack_count; ++i) {
            size_t r = 0;
            while (r < change->removed_count && change->removed[r] != store->packs[i].id) ++r;
            if (r == change->removed_count) store->packs[kept++] = store->packs[i];
        }
        store->packs[kept++] = change->added;
        store->pack_count = kept;
        ++store->version;
        store->committed_term = change->term;
        store->log_position = change->log_position;
        store->last_commit = change->commit;
    }
    *version = store->version;
    if (store->lose_answer) return store->lose_answer = 0, -LINUX_ETIMEDOUT;
    return 0;
}

static unsigned char spooled[4 << 20];

static int spool_write(void *context, uint64_t offset, const void *data, size_t size) {
    (void)context;
    if (offset > sizeof(spooled) || size > sizeof(spooled) - offset) return -LINUX_ENOSPC;
    memcpy(spooled + offset, data, size);
    return 0;
}

static int spool_read(void *context, uint64_t offset, void *buffer, size_t size) {
    (void)context;
    memcpy(buffer, spooled + offset, size);
    return 0;
}

static const CloudfsSpool spool = {NULL, spool_write, spool_read};

// Block `block` of file 1 becomes all `value`; the root and "a" are its names.
static int write_block(CloudfsRemote *remote, uint64_t block, unsigned char value, uint64_t size) {
    unsigned char bytes[CLOUDFS_BLOCK];
    memset(bytes, value, sizeof(bytes));
    CloudfsIndex index;
    uint64_t id = cloudfs_remote_next_pack(remote);
    cloudfs_index_begin(&index, id, 0, 3, cloudfs_image_template(&remote->image));
    if (!remote->image.file_count) cloudfs_index_file(&index, &(CloudfsFile){.id = 2, .mode = 040755});
    cloudfs_index_file(&index, &(CloudfsFile){.id = 1, .number = 77, .mode = 0100644, .size = size, .modified = 7,
                                              .attributes = (unsigned char *)"xy", .attribute_bytes = 2});
    CloudfsWriter writer;
    CloudfsPlace place;
    cloudfs_writer_begin(&writer, &spool, id);
    CHECK_EQ(cloudfs_writer_add(&writer, bytes, cloudfs_checksum(bytes, sizeof(bytes)), &place), 0);
    CHECK_EQ(cloudfs_writer_end(&writer), 0);
    cloudfs_index_block(&index, block, &place);
    if (!remote->image.name_count)
        cloudfs_index_names(&index, (CloudfsName[]){{(char *)"", 2}, {(char *)"a", 1}}, 2);
    CHECK_EQ(cloudfs_index_end(&index, writer.frames, writer.frame_count), 0);
    int error = cloudfs_remote_commit(remote, &writer, &index, 9);
    cloudfs_writer_free(&writer);
    cloudfs_index_free(&index);
    return error;
}

static int copy_out(void *context, uint64_t tag, const unsigned char *block) {
    memcpy((unsigned char *)context + tag * CLOUDFS_BLOCK, block, CLOUDFS_BLOCK);
    return 0;
}

static int block_value(const CloudfsRemote *remote, uint64_t block) {
    unsigned char bytes[CLOUDFS_BLOCK] = {0};
    const CloudfsFile *file = cloudfs_image_file(&remote->image, 1);
    if (!file) return -1;
    if (block < file->block_count && file->places[block].pack) {
        CloudfsWanted wanted = {file->places[block], 0};
        if (cloudfs_remote_read(remote, &wanted, 1, copy_out, bytes)) return -1;
    }
    for (size_t i = 1; i < sizeof(bytes); ++i)
        if (bytes[i] != bytes[0]) return -2;
    return bytes[0];
}

// Another session's packs are its own; the objects are the same store's.
static void begun_as_a_template(CloudfsRemote *from, Store *store, const CloudfsObjects *objects) {
    static Store other;
    const CloudfsMetadata metadata = {&other, open_session, manifest, commit};
    CloudfsPackRef template, parsed;
    char text[CLOUDFS_TEMPLATE_TEXT], longer[CLOUDFS_TEMPLATE_TEXT + 1];
    CHECK_EQ(write_block(from, 0, 'A', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(write_block(from, 2, 'C', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(cloudfs_remote_make_template(from, &spool, &template), 0);
    cloudfs_template_text(&template, text);
    CHECK_EQ(cloudfs_template_parse(text, &parsed), 0);
    CHECK(parsed.size == template.size && !memcmp(parsed.digest, template.digest, sizeof(parsed.digest)));
    snprintf(longer, sizeof(longer), "%s0", text);
    CHECK_EQ(cloudfs_template_parse(longer, &parsed), -LINUX_EINVAL);
    text[strlen(text) - 1] = 0;
    CHECK_EQ(cloudfs_template_parse(text, &parsed), -LINUX_EINVAL);
    CHECK_EQ(cloudfs_template_parse("template:", &parsed), -LINUX_EINVAL);

    CloudfsRemote one, two;
    CHECK_EQ(cloudfs_remote_open(&one, &metadata, objects, "other", &template), 0);
    CHECK_EQ(block_value(&one, 0), 'A');
    CHECK_EQ(cloudfs_image_file(&one.image, 1)->number, 77);
    // Neither sees what the other does, whatever is merged and removed.
    CHECK_EQ(write_block(from, 2, 'x', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(cloudfs_remote_merge(from, &spool), 0);
    CHECK_EQ(write_block(&one, 0, 'B', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(block_value(&one, 2), 'C');
    CHECK_EQ(block_value(from, 0), 'A');
    CHECK_EQ(block_value(from, 2), 'x');
    CHECK_EQ(other.pack_count, 1); // which the metadata engine knows of
    CHECK(other.packs[0].blocks == 1);

    // Elsewhere, from the session alone; and a session that has a version does not become a template again.
    CHECK_EQ(cloudfs_remote_open(&two, &metadata, objects, "other", &template), -LINUX_EEXIST);
    CHECK_EQ(cloudfs_remote_open(&two, &metadata, objects, "other", NULL), 0);
    CHECK_EQ(block_value(&two, 0), 'B');
    CHECK_EQ(block_value(&two, 2), 'C');
    cloudfs_remote_close(&one);
    // Through merges the template stays as long as a block of it is used, and goes then.
    CHECK_EQ(cloudfs_remote_merge(&two, &spool), 0);
    CHECK(cloudfs_image_template(&two.image) != NULL);
    CHECK_EQ(cloudfs_remote_open(&one, &metadata, objects, "other", NULL), 0);
    CHECK_EQ(block_value(&one, 0), 'B');
    CHECK_EQ(block_value(&one, 2), 'C');
    cloudfs_remote_sweep(&one);
    CHECK_EQ(write_block(&one, 2, 'D', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(cloudfs_remote_merge(&one, &spool), 0);
    CHECK(!cloudfs_image_template(&one.image));
    cloudfs_remote_close(&two);
    CHECK_EQ(cloudfs_remote_open(&two, &metadata, objects, "other", NULL), 0);
    CHECK(!cloudfs_image_template(&two.image));
    CHECK_EQ(block_value(&two, 0), 'B');
    CHECK_EQ(block_value(&two, 2), 'D');
    // Removed by nobody.
    size_t templates = 0;
    for (size_t i = 0; i < store->count; ++i) templates += !strncmp(store->objects[i].name, "templates/", 10);
    CHECK_EQ(templates, 1);
    cloudfs_remote_close(&one);
    cloudfs_remote_close(&two);
}

int main(void) {
    static Store store;
    const CloudfsMetadata metadata = {&store, open_session, manifest, commit};
    const CloudfsObjects objects = {&store, put, get, drop, list};
    // XXH64's own answer for 32 bytes, so that another implementation of the format can use a library's.
    unsigned char ramp[32];
    for (int i = 0; i < 32; ++i) ramp[i] = (unsigned char)i;
    CHECK(cloudfs_checksum(ramp, sizeof(ramp)) == UINT64_C(0xcbf59c5116ff32b4));

    CloudfsRemote one, two;
    CHECK_EQ(cloudfs_remote_open(&one, &metadata, &objects, "s", NULL), 0);
    CHECK_EQ(one.opening.term, 1);
    CHECK_EQ(write_block(&one, 0, 'a', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(write_block(&one, 2, 'c', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(block_value(&one, 0), 'a');
    CHECK_EQ(block_value(&one, 1), 0); // a hole
    CHECK_EQ(block_value(&one, 2), 'c');

    // What did not arrive is sent again, and what arrived without an answer is not done twice.
    store.fail_put = 1;
    CHECK_EQ(write_block(&one, 0, 'b', 3 * CLOUDFS_BLOCK), -LINUX_ECONNRESET);
    store.fail_commit = 1;
    CHECK_EQ(write_block(&one, 0, 'b', 3 * CLOUDFS_BLOCK), -LINUX_ETIMEDOUT);
    store.lose_answer = 1;
    CHECK_EQ(write_block(&one, 0, 'b', 3 * CLOUDFS_BLOCK), -LINUX_ETIMEDOUT);
    CHECK_EQ(write_block(&one, 0, 'b', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(store.version, 3);
    CHECK_EQ(one.version, 3);

    // A second opener sees all of it, and the first commits nothing from then on.
    CHECK_EQ(cloudfs_remote_open(&two, &metadata, &objects, "s", NULL), 0);
    CHECK_EQ(two.opening.term, 2);
    CHECK_EQ(two.opening.committed_term, 1);
    CHECK_EQ(two.opening.log_position, 9);
    CHECK_EQ(block_value(&two, 0), 'b');
    CHECK_EQ(block_value(&two, 2), 'c');
    CHECK_EQ(two.image.name_count, 2);
    CHECK(!strcmp(two.image.names[1].path, "a"));
    CHECK_EQ(cloudfs_image_file(&two.image, 1)->attribute_bytes, 2);
    CHECK_EQ(write_block(&one, 0, 'z', 3 * CLOUDFS_BLOCK), -LINUX_ESTALE);
    CHECK_EQ(block_value(&two, 0), 'b');
    // The pack it left is swept; those of the version are not.
    size_t before = store.count;
    cloudfs_remote_sweep(&two);
    CHECK_EQ(store.count, before - 1);
    CHECK_EQ(block_value(&two, 2), 'c');
    cloudfs_remote_close(&one);

    // Shorter, then longer again: the blocks beyond are gone.
    CHECK_EQ(write_block(&two, 0, 'd', CLOUDFS_BLOCK), 0);
    CHECK_EQ(write_block(&two, 0, 'e', 3 * CLOUDFS_BLOCK), 0);
    CHECK_EQ(block_value(&two, 2), 0);

    // Many commits stay few packs, and read the same after.
    int merges = 0;
    for (int i = 0; i < 200; ++i) {
        CHECK_EQ(write_block(&two, (uint64_t)i % 100, (unsigned char)(i + 1), 100 * CLOUDFS_BLOCK), 0);
        if (cloudfs_remote_should_merge(&two)) {
            CHECK_EQ(cloudfs_remote_merge(&two, &spool), 0);
            ++merges;
        }
        // Whatever packs a version is of by now, it opens: also when a pack that a checkpoint tells of is gone.
        CloudfsRemote reader;
        CloudfsMetadata peek = metadata;
        peek.open = look;
        CHECK_EQ(cloudfs_remote_open(&reader, &peek, &objects, "s", NULL), 0);
        CHECK_EQ(block_value(&reader, (uint64_t)i % 100), i + 1);
        cloudfs_remote_close(&reader);
    }
    CHECK(merges > 0 && merges < 20);
    CHECK(two.image.pack_count <= CLOUDFS_PACKS_MOST);
    CHECK_EQ(store.count, two.image.pack_count);
    CHECK_EQ(cloudfs_remote_open(&one, &metadata, &objects, "s", NULL), 0);
    for (int i = 0; i < 100; ++i) CHECK_EQ(block_value(&one, (uint64_t)i), (i + 101) & 255);

    // Everything at once takes a request a pack, not one a block.
    static unsigned char all[100 * CLOUDFS_BLOCK];
    CloudfsWanted wanted[100];
    for (uint64_t i = 0; i < 100; ++i) wanted[i] = (CloudfsWanted){cloudfs_image_file(&one.image, 1)->places[i], i};
    store.gets = 0;
    CHECK_EQ(cloudfs_remote_read(&one, wanted, 100, copy_out, all), 0);
    CHECK(store.gets <= (int)one.image.pack_count);
    for (int i = 0; i < 100; ++i) CHECK_EQ(all[i * CLOUDFS_BLOCK + 77], (i + 101) & 255);

    {
        static Store apart;
        const CloudfsMetadata engine = {&apart, open_session, manifest, commit};
        CloudfsRemote from;
        CHECK_EQ(cloudfs_remote_open(&from, &engine, &objects, "from", NULL), 0);
        begun_as_a_template(&from, &store, &objects);
        cloudfs_remote_close(&from);
    }

    // Frames of more than one, of bytes that do not compress.
    enum { MANY = 2 * CLOUDFS_FRAME_BLOCKS + 3 };
    static unsigned char noise[CLOUDFS_BLOCK];
    uint64_t seed = 1, id = cloudfs_remote_next_pack(&one);
    CloudfsWriter writer;
    CloudfsIndex index;
    cloudfs_writer_begin(&writer, &spool, id);
    cloudfs_index_begin(&index, id, 0, 4, NULL);
    cloudfs_index_file(&index, &(CloudfsFile){.id = 3, .mode = 0100600, .size = (uint64_t)MANY * CLOUDFS_BLOCK});
    static uint64_t sums[MANY];
    for (uint64_t i = 0; i < MANY; ++i) {
        for (size_t j = 0; j < sizeof(noise); ++j) noise[j] = (unsigned char)((seed = seed * 6364136223846793005u + 1442695040888963407u) >> 56);
        CloudfsPlace at;
        sums[i] = cloudfs_checksum(noise, sizeof(noise));
        CHECK_EQ(cloudfs_writer_add(&writer, noise, sums[i], &at), 0);
        cloudfs_index_block(&index, i, &at);
    }
    cloudfs_index_names(&index, (CloudfsName[]){{(char *)"", 2}, {(char *)"a", 1}, {(char *)"b", 3}}, 3);
    CHECK_EQ(cloudfs_writer_end(&writer), 0);
    CHECK_EQ(writer.frame_count, 3);
    CHECK_EQ(cloudfs_index_end(&index, writer.frames, writer.frame_count), 0);
    CHECK_EQ(cloudfs_remote_commit(&one, &writer, &index, 10), 0);
    cloudfs_writer_free(&writer);
    cloudfs_index_free(&index);
    static CloudfsWanted many[MANY];
    static unsigned char back[MANY * CLOUDFS_BLOCK];
    for (uint64_t i = 0; i < MANY; ++i) many[i] = (CloudfsWanted){cloudfs_image_file(&one.image, 3)->places[MANY - 1 - i], MANY - 1 - i};
    CHECK_EQ(cloudfs_remote_read(&one, many, MANY, copy_out, back), 0);
    for (uint64_t i = 0; i < MANY; ++i) CHECK(cloudfs_checksum(back + i * CLOUDFS_BLOCK, CLOUDFS_BLOCK) == sums[i]);

    // A changed bit is found, in a block and in an index.
    const CloudfsPlace *place = &cloudfs_image_file(&one.image, 1)->places[5];
    char name[CLOUDFS_OBJECT_NAME];
    cloudfs_pack_name(name, "s", place->pack);
    find(&store, name)->bytes[place->offset + place->size / 2] ^= 1;
    CHECK_EQ(block_value(&one, 5), -1);
    cloudfs_remote_close(&two);
    cloudfs_pack_name(name, "s", one.image.packs[one.image.pack_count - 1].ref.id);
    Object *last = find(&store, name);
    last->bytes[last->size - CLOUDFS_PACK_TRAILER - 3] ^= 1;
    CHECK_EQ(cloudfs_remote_open(&two, &metadata, &objects, "s", NULL), -LINUX_EIO);
    cloudfs_remote_close(&one);
    for (size_t i = 0; i < store.count; ++i) free(store.objects[i].bytes);
    return check_result();
}
