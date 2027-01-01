// The memory of a snapshot (core/snapshot/pool.h): what is put into a pool reads back, at any offset and across
// groups, from any thread; equal groups are stored once, also those of a pool taken over by another; what a damaged
// or strange section says is refused, never believed. And how sections are stored compressed (core/snapshot/codec.h,
// SNAPSHOT_PACKED).

#include "check.h"
#include "snapshot_pool.h"
#include "linux_errno.h"
#include "core/snapshot/codec.h"

#include <pthread.h>
#include <string.h>

enum { GROUP = SNAPSHOT_POOL_GROUP, SAME = SNAPSHOT_POOL_SAME };

static uint32_t word_at(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_word(unsigned char *p, uint32_t value) {
    for (int i = 0; i < 4; ++i) p[i] = (unsigned char)(value >> (8 * i));
}

// The codec and the length of group `i` in the section that `file` holds.
static unsigned group_codec(const PoolFile *file, uint32_t i) {
    return word_at(file->stream.data + POOL_SECTION + 8 + 4 * i) >> 30;
}
static uint32_t group_length(const PoolFile *file, uint32_t i) {
    return word_at(file->stream.data + POOL_SECTION + 8 + 4 * i) & SNAPSHOT_POOL_LENGTH;
}

static int pool_get(const SnapshotPoolReader *pool, uint64_t offset, size_t size, void *out) {
    const SnapshotSource *source = snapshot_pool_source(pool);
    return source->read(source->context, offset, size, out);
}

static void check_put_and_read(void) {
    static unsigned char noise[GROUP], text[40000], got[3 * GROUP], zero[GROUP];
    pool_noise(noise, sizeof(noise), 1);
    for (size_t i = 0; i < sizeof(text); ++i) text[i] = (unsigned char)(i >> 6);
    SnapshotPool *pool = snapshot_pool_create(NULL);
    CHECK(pool != NULL);
    CHECK(snapshot_pool_empty(pool));
    uint64_t at[5];
    CHECK_EQ(snapshot_pool_put(pool, text, 0, &at[0]), -LINUX_EINVAL);
    CHECK_EQ(snapshot_pool_put(pool, text, GROUP + 1, &at[0]), -LINUX_EINVAL);
    CHECK(snapshot_pool_empty(pool));
    // Each lies in one group: what does not fit in what is left of one begins the next.
    CHECK_EQ(snapshot_pool_put(pool, text, sizeof(text), &at[0]), 0);
    CHECK(!snapshot_pool_empty(pool));
    CHECK_EQ(snapshot_pool_put(pool, noise, 4096, &at[1]), 0);
    CHECK_EQ(snapshot_pool_put(pool, noise, sizeof(noise), &at[2]), 0);
    CHECK_EQ(snapshot_pool_put(pool, text, 4096, &at[3]), 0);
    CHECK_EQ(snapshot_pool_align(pool), 0);
    CHECK_EQ(snapshot_pool_align(pool), 0); // nothing begun: nothing to end
    CHECK_EQ(snapshot_pool_put(pool, text, 4096, &at[4]), 0);
    CHECK_EQ(at[0], 0);
    CHECK_EQ(at[1], sizeof(text));
    CHECK_EQ(at[2], GROUP);
    CHECK_EQ(at[3], 2 * GROUP);
    CHECK_EQ(at[4], 3 * GROUP);
    PoolFile file;
    CHECK_EQ(pool_file_write(&file, pool), 0);
    // Its section, and nothing else, is what emit wrote.
    CHECK_EQ(word_at(file.stream.data + 16), SNAPSHOT_POOL);
    CHECK_EQ(word_at(file.stream.data + 20), SNAPSHOT_REQUIRED);
    CHECK_EQ(word_at(file.stream.data + 24), file.size);
    CHECK_EQ(word_at(file.stream.data + POOL_SECTION), GROUP);
    CHECK_EQ(word_at(file.stream.data + POOL_SECTION + 4), 4);
    CHECK_EQ(group_codec(&file, 0), SNAPSHOT_CODEC_LZ4);
    CHECK_EQ(group_codec(&file, 1), SNAPSHOT_CODEC_RAW);
    CHECK_EQ(group_length(&file, 1), GROUP);
    CHECK_EQ(group_codec(&file, 2), SNAPSHOT_CODEC_LZ4);
    CHECK_EQ(group_codec(&file, 3), SAME); // the same 4 KiB, then zeros
    CHECK_EQ(group_length(&file, 3), 2);

    SnapshotPoolReader *reader;
    CHECK_EQ(snapshot_pool_open(&file.file, POOL_SECTION, file.size, &reader), 0);
    CHECK_EQ(snapshot_pool_source(reader)->size, 4 * GROUP);
    uint64_t offset, size;
    snapshot_pool_place(reader, &offset, &size);
    CHECK_EQ(offset, POOL_SECTION);
    CHECK_EQ(size, file.size);
    for (int twice = 0; twice < 2; ++twice) { // decoded, then what is kept decoded
        memset(got, 0xee, sizeof(got));
        CHECK_EQ(pool_get(reader, at[0], sizeof(text), got), 0);
        CHECK(!memcmp(got, text, sizeof(text)));
        CHECK_EQ(pool_get(reader, at[1], 4096, got), 0);
        CHECK(!memcmp(got, noise, 4096));
        CHECK_EQ(pool_get(reader, at[2], GROUP, got), 0);
        CHECK(!memcmp(got, noise, GROUP));
        CHECK_EQ(pool_get(reader, at[4], 4096, got), 0);
        CHECK(!memcmp(got, text, 4096));
    }
    // From the middle of one group to the middle of the third.
    CHECK_EQ(pool_get(reader, GROUP - 100, GROUP + 200, got), 0);
    CHECK(!memcmp(got, zero, 100)); // the first group's end
    CHECK(!memcmp(got + 100, noise, GROUP));
    CHECK(!memcmp(got + 100 + GROUP, text, 100));
    CHECK_EQ(pool_get(reader, 2 * GROUP + 4096, GROUP, got), 0);
    CHECK(!memcmp(got, zero, GROUP - 4096) && !memcmp(got + GROUP - 4096, text, 4096));
    CHECK_EQ(pool_get(reader, 4 * GROUP, 0, got), 0);
    CHECK_EQ(pool_get(reader, 4 * GROUP - 1, 2, got), -LINUX_EINVAL);
    CHECK_EQ(pool_get(reader, UINT64_MAX, 2, got), -LINUX_EINVAL);
    // It is there until its last reference goes.
    CHECK(snapshot_pool_retain(reader) == reader);
    snapshot_pool_release(reader);
    CHECK_EQ(pool_get(reader, at[2], GROUP, got), 0);
    snapshot_pool_release(reader);
    CHECK(snapshot_pool_retain(NULL) == NULL);
    snapshot_pool_release(NULL);
    free(file.stream.data);

    // A pool of nothing.
    CHECK_EQ(pool_file_write(&file, snapshot_pool_create(NULL)), 0);
    CHECK_EQ(file.size, 8);
    CHECK_EQ(snapshot_pool_open(&file.file, POOL_SECTION, file.size, &reader), 0);
    CHECK_EQ(snapshot_pool_source(reader)->size, 0);
    CHECK_EQ(pool_get(reader, 0, 1, got), -LINUX_EINVAL);
    snapshot_pool_release(reader);
    free(file.stream.data);
}

// Puts whole groups of noise, each told by its number.
static int put_groups(SnapshotPool *pool, const unsigned *numbers, size_t count) {
    static unsigned char group[GROUP];
    int error = 0;
    for (size_t i = 0; i < count && !error; ++i) {
        uint64_t offset;
        pool_noise(group, sizeof(group), numbers[i]);
        error = snapshot_pool_put(pool, group, sizeof(group), &offset);
    }
    return error;
}

// Whether the groups of `reader` from `first` on are those of `numbers`.
static void check_groups(const SnapshotPoolReader *reader, uint32_t first, const unsigned *numbers, size_t count) {
    static unsigned char expected[GROUP], got[GROUP];
    for (size_t i = 0; i < count; ++i) {
        pool_noise(expected, sizeof(expected), numbers[i]);
        CHECK_EQ(pool_get(reader, (first + i) * (uint64_t)GROUP, GROUP, got), 0);
        CHECK(!memcmp(got, expected, GROUP));
    }
}

// Groups that are the same are stored once: in a pool, and when it takes over others, whose own names of earlier
// groups then lead to the one that is stored, at once.
static void check_same(void) {
    static const unsigned a[] = {1, 2, 1, 3, 2}, b[] = {4, 1, 1, 4, 5}, own[] = {5, 3};
    PoolFile first, second, both;
    SnapshotPool *pool = snapshot_pool_create(NULL);
    CHECK_EQ(put_groups(pool, a, 5), 0);
    CHECK_EQ(pool_file_write(&first, pool), 0);
    CHECK_EQ(first.size, 8 + 5 * 4 + 3 * GROUP);
    CHECK_EQ(group_codec(&first, 2), SAME);
    CHECK_EQ(group_length(&first, 2), 0);
    CHECK_EQ(group_codec(&first, 4), SAME);
    CHECK_EQ(group_length(&first, 4), 1);
    pool = snapshot_pool_create(NULL);
    CHECK_EQ(put_groups(pool, b, 5), 0);
    CHECK_EQ(pool_file_write(&second, pool), 0);

    pool = snapshot_pool_create(NULL);
    uint64_t base[2], offset;
    CHECK_EQ(put_groups(pool, own, 2), 0);
    CHECK_EQ(snapshot_pool_put(pool, "abc", 3, &offset), 0); // a group begun ends where another pool is taken over
    CHECK_EQ(snapshot_pool_adopt(pool, first.stream.data + POOL_SECTION, first.size, &base[0]), 0);
    CHECK_EQ(snapshot_pool_adopt(pool, second.stream.data + POOL_SECTION, second.size, &base[1]), 0);
    CHECK_EQ(base[0], 3 * GROUP);
    CHECK_EQ(base[1], 8 * GROUP);
    CHECK_EQ(pool_file_write(&both, pool), 0);
    // 5, 3, "abc", 1, 2 and 4: "abc" is a few bytes of LZ4.
    CHECK(both.size > 5 * GROUP && both.size < 5 * GROUP + 1024);
    for (uint32_t i = 0; i < 13; ++i) {
        if (group_codec(&both, i) != SAME) continue;
        CHECK(group_length(&both, i) < i);
        CHECK(group_codec(&both, group_length(&both, i)) != SAME);
    }
    SnapshotPoolReader *reader;
    CHECK_EQ(snapshot_pool_open(&both.file, POOL_SECTION, both.size, &reader), 0);
    CHECK_EQ(snapshot_pool_source(reader)->size, 13 * GROUP);
    check_groups(reader, 0, own, 2);
    check_groups(reader, 3, a, 5);
    check_groups(reader, 8, b, 5);
    char text[4];
    CHECK_EQ(pool_get(reader, 2 * GROUP, 4, text), 0);
    CHECK(!memcmp(text, "abc", 4));
    snapshot_pool_release(reader);

    // What is taken over is a section, and is asked whether it is a whole one.
    unsigned char *section = first.stream.data + POOL_SECTION;
    size_t size = (size_t)first.size;
    pool = snapshot_pool_create(NULL);
    CHECK_EQ(snapshot_pool_adopt(pool, section, 7, &offset), -LINUX_EINVAL);
    CHECK_EQ(snapshot_pool_adopt(pool, section, 8 + 4 * 4, &offset), -LINUX_EINVAL); // the index is cut
    CHECK_EQ(snapshot_pool_adopt(pool, section, size - 1, &offset), -LINUX_EINVAL);  // the last group is
    put_word(section, GROUP * 2);
    CHECK_EQ(snapshot_pool_adopt(pool, section, size, &offset), -LINUX_EINVAL);
    put_word(section, GROUP);
    put_word(section + 8 + 4 * 2, (uint32_t)SAME << 30 | 2); // itself
    CHECK_EQ(snapshot_pool_adopt(pool, section, size, &offset), -LINUX_EINVAL);
    put_word(section + 8 + 4 * 2, (uint32_t)SAME << 30 | 3); // a later one
    CHECK_EQ(snapshot_pool_adopt(pool, section, size, &offset), -LINUX_EINVAL);
    put_word(section + 4, 1); // more is stored than the index says
    CHECK_EQ(snapshot_pool_adopt(pool, section, size, &offset), -LINUX_EINVAL);
    snapshot_pool_destroy(pool);
    free(first.stream.data);
    free(second.stream.data);
    free(both.stream.data);
}

// Enough groups that the index and the table of what is stored grow, and that each finds the one before it.
static void check_many(void) {
    enum { COUNT = 3000, DISTINCT = 1100 };
    static unsigned char page[4096], got[4096];
    SnapshotPool *pool = snapshot_pool_create(NULL);
    int error = 0;
    for (unsigned i = 0; i < COUNT && !error; ++i) {
        uint64_t offset;
        pool_noise(page, sizeof(page), i % DISTINCT);
        error = snapshot_pool_put(pool, page, sizeof(page), &offset);
        CHECK_EQ(offset, i * (uint64_t)GROUP);
        if (!error) error = snapshot_pool_align(pool);
    }
    CHECK_EQ(error, 0);
    PoolFile file;
    CHECK_EQ(pool_file_write(&file, pool), 0);
    CHECK(file.size < 8 + COUNT * 4 + DISTINCT * (4096 + 600)); // a page of noise, and a run of zeros
    SnapshotPoolReader *reader;
    CHECK_EQ(snapshot_pool_open(&file.file, POOL_SECTION, file.size, &reader), 0);
    int wrong = 0;
    for (unsigned i = 0; i < COUNT; ++i) {
        CHECK_EQ(group_codec(&file, i), i < DISTINCT ? SNAPSHOT_CODEC_LZ4 : SAME);
        pool_noise(page, sizeof(page), i % DISTINCT);
        wrong += pool_get(reader, i * (uint64_t)GROUP, sizeof(got), got) || memcmp(got, page, sizeof(got));
    }
    CHECK_EQ(wrong, 0);
    snapshot_pool_release(reader);
    free(file.stream.data);
}

// ---- A store outside of memory -------------------------------------------------------------------

typedef struct {
    unsigned char *part[64];
    uint32_t size[64], parts, held;
    uint32_t full;        // the number of parts it takes, 0: all
    int broken;           // it can be read no more
} Store;

static int store_keep(void *context, const void *data, uint32_t size) {
    Store *store = context;
    if (store->parts == 64 || (store->full && store->parts == store->full)) return -LINUX_ENOSPC;
    unsigned char *copy = malloc(size);
    if (!copy) return -LINUX_ENOMEM;
    memcpy(copy, data, size);
    store->part[store->parts] = copy;
    store->size[store->parts++] = size;
    ++store->held;
    return 0;
}
static int store_read(void *context, uint32_t part, uint32_t offset, void *data, uint32_t size) {
    Store *store = context;
    if (store->broken) return -LINUX_EIO;
    int there = part < store->parts && store->part[part] && offset <= store->size[part] && size <= store->size[part] - offset;
    CHECK(there);
    if (!there) return -LINUX_EINVAL;
    memcpy(data, store->part[part] + offset, size);
    return 0;
}
static void store_drop(void *context, uint32_t part) {
    Store *store = context;
    CHECK(store->part[part] != NULL);
    free(store->part[part]);
    store->part[part] = NULL;
    --store->held;
}
static void store_free(Store *store) {
    for (uint32_t i = 0; i < store->parts; ++i) free(store->part[i]);
    *store = (Store){0};
}

static void check_spool(void) {
    unsigned numbers[24];
    for (unsigned i = 0; i < 24; ++i) numbers[i] = i < 20 ? i : i - 20; // the last are the first again
    PoolFile here, there;
    SnapshotPool *pool = snapshot_pool_create(NULL);
    CHECK_EQ(put_groups(pool, numbers, 24), 0);
    CHECK_EQ(pool_file_write(&here, pool), 0);
    Store store = {0};
    const SnapshotSpool spool = {&store, store_keep, store_read, store_drop};
    pool = snapshot_pool_create(&spool);
    CHECK_EQ(put_groups(pool, numbers, 24), 0);
    CHECK(store.parts > 3);
    CHECK_EQ(store.held, store.parts);
    CHECK_EQ(pool_file_write(&there, pool), 0);
    CHECK_EQ(store.held, 0);
    CHECK_EQ(here.stream.size, there.stream.size);
    CHECK(!memcmp(here.stream.data, there.stream.data, here.stream.size));
    free(here.stream.data);
    free(there.stream.data);
    store_free(&store);

    // One that is full, and one that loses what it was given.
    store.full = 1;
    pool = snapshot_pool_create(&spool);
    CHECK_EQ(put_groups(pool, numbers, 20), -LINUX_ENOSPC);
    snapshot_pool_destroy(pool);
    store_free(&store);
    pool = snapshot_pool_create(&spool);
    CHECK_EQ(put_groups(pool, numbers, 20), 0);
    store.broken = 1;
    CHECK_EQ(put_groups(pool, numbers, 1), 0); // begun, not ended
    CHECK_EQ(snapshot_pool_align(pool), -LINUX_EIO); // whether it is there already cannot be told
    CHECK_EQ(pool_file_write(&here, pool), -LINUX_EIO);
    free(here.stream.data);
    store_free(&store);
}

// ---- What a stranger's section may say -----------------------------------------------------------

typedef struct {
    unsigned char bytes[2048];
    size_t size;
} Section;

static Section section_of(uint32_t group, const uint32_t *words, uint32_t count) {
    Section section = {.size = 8 + (size_t)count * 4};
    put_word(section.bytes, group);
    put_word(section.bytes + 4, count);
    for (uint32_t i = 0; i < count; ++i) put_word(section.bytes + 8 + 4 * i, words[i]);
    return section;
}

static uint32_t section_add(Section *section, const void *bytes, size_t size, unsigned codec) {
    memcpy(section->bytes + section->size, bytes, size);
    section->size += size;
    return (uint32_t)codec << 30 | (uint32_t)size;
}

static int section_open(const Section *section, SnapshotPoolReader **reader) {
    static SnapshotMemorySource memory; // one at a time
    SnapshotSource file;
    snapshot_source_memory_init(&file, &memory, section->bytes, section->size);
    return snapshot_pool_open(&file, 0, section->size, reader);
}

static void refused(const Section *section, int line) {
    SnapshotPoolReader *reader = NULL;
    int error = section_open(section, &reader);
    if (error == -LINUX_EINVAL && !reader) return;
    fprintf(stderr, "%s:%d: a damaged section was opened (%d)\n", __FILE__, line, error);
    ++check_failures;
    snapshot_pool_release(reader);
}
#define REFUSED(section) refused(&(section), __LINE__)

static void check_damage(void) {
    enum { SMALL = 256 };
    unsigned char raw[SMALL], run[2 * SMALL], packed[SMALL];
    pool_noise(raw, sizeof(raw), 7);
    memset(run, 'z', sizeof(run));
    size_t stored = 0;
    CHECK_EQ(snapshot_lz4_compress(run, SMALL, packed, SMALL, &stored), 0);

    // A whole one: raw, LZ4, both again, and Zstandard, a frame of one block (RFC 8878).
    Section whole = section_of(SMALL, (const uint32_t[5]){0, 0, (uint32_t)SAME << 30 | 0, (uint32_t)SAME << 30 | 1, 0}, 5);
    put_word(whole.bytes + 8, section_add(&whole, raw, SMALL, SNAPSHOT_CODEC_RAW));
    put_word(whole.bytes + 12, section_add(&whole, packed, stored, SNAPSHOT_CODEC_LZ4));
    // 256 bytes (the size's field counts from there), then a block: 1 bit whether it is the last, 2 of its type
    // (1: a run), 21 of its size, and the run's byte.
    enum { BLOCK = 1 | 1 << 1 | SMALL << 3 };
    const unsigned char frame[] = {0x28, 0xb5, 0x2f, 0xfd, 0x60, 0, 0, BLOCK & 255, BLOCK >> 8, 0, 'z'};
    put_word(whole.bytes + 24, section_add(&whole, frame, sizeof(frame), SNAPSHOT_CODEC_ZSTD));
    SnapshotPoolReader *reader;
    CHECK_EQ(section_open(&whole, &reader), 0);
    if (reader) {
        unsigned char read[5 * SMALL];
        CHECK_EQ(snapshot_pool_source(reader)->size, sizeof(read));
        CHECK_EQ(pool_get(reader, 0, sizeof(read), read), 0);
        CHECK(!memcmp(read, raw, SMALL) && !memcmp(read + 2 * SMALL, raw, SMALL));
        CHECK(!memcmp(read + SMALL, run, SMALL) && !memcmp(read + 3 * SMALL, run, 2 * SMALL));
        snapshot_pool_release(reader);
    }
    // Cut anywhere, it is refused.
    for (size_t size = 0; size < whole.size; ++size) {
        Section cut = whole;
        cut.size = size;
        REFUSED(cut);
    }

    Section bad = whole;
    const uint32_t groups[] = {0, 3, SMALL + 1, SNAPSHOT_POOL_GROUP_MOST + 1, SNAPSHOT_POOL_GROUP_MOST * 2, UINT32_C(1) << 31};
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); ++i) {
        put_word(bad.bytes, groups[i]);
        REFUSED(bad);
    }
    bad = whole;
    put_word(bad.bytes + 4, UINT32_MAX); // more groups than the section has words
    REFUSED(bad);
    bad = whole;
    put_word(bad.bytes + 16, (uint32_t)SAME << 30 | 2); // itself
    REFUSED(bad);
    put_word(bad.bytes + 16, (uint32_t)SAME << 30 | 4); // a later one
    REFUSED(bad);
    put_word(bad.bytes + 16, (uint32_t)SAME << 30 | SNAPSHOT_POOL_LENGTH);
    REFUSED(bad);
    bad = whole;
    put_word(bad.bytes + 20, (uint32_t)SAME << 30 | 2); // one that is itself another
    REFUSED(bad);
    bad = whole;
    put_word(bad.bytes + 8, 0); // nothing stored
    REFUSED(bad);
    put_word(bad.bytes + 8, SMALL - 1); // a raw group is as long as a group
    REFUSED(bad);
    put_word(bad.bytes + 8, (uint32_t)SNAPSHOT_CODEC_LZ4 << 30 | (SMALL + 1)); // compressed, and longer than it is
    REFUSED(bad);

    // What a group decodes to is exactly a group: one that decodes to less, or to more, or to nothing is read as damage,
    // and the others are still there.
    for (int what = 0; what < 3; ++what) {
        Section wrong = section_of(SMALL, (const uint32_t[2]){0}, 2);
        size_t size = 9;
        memset(packed, 0xff, size);
        if (what < 2) CHECK_EQ(snapshot_lz4_compress(run, what ? 2 * SMALL : SMALL / 2, packed, SMALL, &size), 0);
        put_word(wrong.bytes + 8, section_add(&wrong, packed, size, what == 2 ? SNAPSHOT_CODEC_ZSTD : SNAPSHOT_CODEC_LZ4));
        put_word(wrong.bytes + 12, section_add(&wrong, raw, SMALL, SNAPSHOT_CODEC_RAW));
        CHECK_EQ(section_open(&wrong, &reader), 0);
        if (!reader) continue;
        unsigned char read[SMALL];
        CHECK_EQ(pool_get(reader, 0, 16, read), -LINUX_EINVAL);
        CHECK_EQ(pool_get(reader, 0, SMALL, read), -LINUX_EINVAL);
        CHECK_EQ(pool_get(reader, SMALL, SMALL, read), 0);
        CHECK(!memcmp(read, raw, SMALL));
        snapshot_pool_release(reader);
    }

    // A section that is not in its file.
    SnapshotMemorySource memory;
    SnapshotSource file;
    snapshot_source_memory_init(&file, &memory, whole.bytes, whole.size);
    CHECK_EQ(snapshot_pool_open(&file, 1, whole.size, &reader), -LINUX_EINVAL);
    CHECK_EQ(snapshot_pool_open(&file, whole.size + 1, 0, &reader), -LINUX_EINVAL);
    CHECK_EQ(snapshot_pool_open(&file, UINT64_MAX, 8, &reader), -LINUX_EINVAL);
    CHECK_EQ(snapshot_pool_open(NULL, 0, 8, &reader), -LINUX_EINVAL);
}

// ---- Its reads -----------------------------------------------------------------------------------

typedef struct {
    SnapshotSource backing;
    int fail; // so many reads from now on
    unsigned reads;
} FailingSource;

static int failing_read(void *context, uint64_t offset, size_t size, void *out) {
    FailingSource *source = context;
    ++source->reads;
    if (source->fail && source->fail--) return -LINUX_EIO;
    return source->backing.read(source->backing.context, offset, size, out);
}

// An error of the file is the reader's, and the next read asks the file again.
static void check_failed_reads(void) {
    static unsigned char bytes[2 * GROUP], got[2 * GROUP];
    pool_noise(bytes, GROUP, 3);
    PoolFile file;
    SnapshotPoolReader *reader = pool_file_of(&file, bytes, sizeof(bytes));
    CHECK(reader != NULL);
    snapshot_pool_release(reader);
    reader = NULL;
    FailingSource failing = {.backing = file.file, .fail = 1};
    SnapshotSource source = {.size = file.file.size, .read = failing_read, .context = &failing};
    CHECK_EQ(snapshot_pool_open(&source, POOL_SECTION, file.size, &reader), -LINUX_EIO);
    CHECK_EQ(snapshot_pool_open(&source, POOL_SECTION, file.size, &reader), 0);
    unsigned opened = failing.reads;
    for (uint64_t offset = 0; offset <= GROUP; offset += GROUP) {
        failing.fail = 1;
        CHECK_EQ(pool_get(reader, offset + 5, 4096, got), -LINUX_EIO);
        CHECK_EQ(pool_get(reader, offset + 5, 4096, got), 0);
        CHECK(!memcmp(got, bytes + offset + 5, 4096));
        CHECK_EQ(pool_get(reader, offset + 9000, 4096, got), 0); // of the group that is kept decoded
        CHECK(!memcmp(got, bytes + offset + 9000, 4096));
    }
    CHECK_EQ(failing.reads - opened, 4);
    snapshot_pool_release(reader);
    free(file.stream.data);
}

// Every read is noted as it was asked for, by its offset in the pool's bytes, whatever is stored of them.
static void check_trace(void) {
    static unsigned char bytes[3 * GROUP], got[2 * GROUP];
    PoolFile file;
    SnapshotPoolReader *reader = pool_file_of(&file, bytes, sizeof(bytes));
    CHECK(reader != NULL);
    CHECK_EQ(pool_get(reader, 0, 100, got), 0); // before anyone asked
    SnapshotSourceTrace trace;
    snapshot_source_trace_init(&trace);
    snapshot_pool_trace(reader, &trace);
    const SnapshotTraceRead asked[] = {{2 * GROUP + 8192, 4096}, {100, 2 * GROUP}, {2 * GROUP + 8192, 4096}};
    for (int i = 0; i < 3; ++i) CHECK_EQ(pool_get(reader, asked[i].offset, (size_t)asked[i].length, got), 0);
    CHECK_EQ(pool_get(reader, 3 * GROUP, 1, got), -LINUX_EINVAL); // no memory is there
    SnapshotTraceRead reads[4];
    CHECK_EQ(snapshot_source_trace_reads(&trace, 0, reads, 4), 3);
    for (int i = 0; i < 3; ++i) CHECK(reads[i].offset == asked[i].offset && reads[i].length == asked[i].length);
    snapshot_pool_release(reader);
    snapshot_source_trace_destroy(&trace);
    free(file.stream.data);
}

enum { THREADS = 4, THREAD_GROUPS = 20, THREAD_READS = 2000 };
typedef struct {
    const SnapshotPoolReader *reader;
    const unsigned char *bytes;
    uint32_t seed;
    int wrong;
} Reading;

// Reads here and there: more groups than are kept decoded, and all threads the same few at times.
static void *read_about(void *context) {
    Reading *self = context;
    static _Thread_local unsigned char got[GROUP];
    uint32_t x = self->seed;
    for (int i = 0; i < THREAD_READS; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        uint64_t whole = i % 16 ? 0 : 1, group = i % 4 ? x % THREAD_GROUPS : (unsigned)i / 64 % THREAD_GROUPS;
        size_t size = whole ? GROUP : 1 + (x >> 8) % 8192;
        uint64_t offset = group * GROUP + (whole ? 0 : (x >> 4) % GROUP);
        if (offset + size > THREAD_GROUPS * (uint64_t)GROUP) offset = THREAD_GROUPS * (uint64_t)GROUP - size;
        self->wrong += pool_get(self->reader, offset, size, got) || memcmp(got, self->bytes + offset, size);
    }
    return NULL;
}

static void check_threads(void) {
    unsigned char *bytes = calloc(THREAD_GROUPS, GROUP);
    CHECK(bytes != NULL);
    if (!bytes) return;
    for (unsigned i = 0; i < THREAD_GROUPS; ++i) pool_noise(bytes + i * (size_t)GROUP, i % 3 ? 5000 : GROUP, i % 15);
    PoolFile file;
    SnapshotPoolReader *reader = pool_file_of(&file, bytes, THREAD_GROUPS * (size_t)GROUP);
    CHECK(reader != NULL);
    SnapshotSourceTrace trace;
    snapshot_source_trace_init(&trace);
    snapshot_pool_trace(reader, &trace);
    Reading reading[THREADS];
    pthread_t thread[THREADS];
    for (uint32_t i = 0; i < THREADS; ++i) {
        reading[i] = (Reading){reader, bytes, 12345 + i * 77, 0};
        CHECK_EQ(pthread_create(&thread[i], NULL, read_about, &reading[i]), 0);
    }
    for (int i = 0; i < THREADS; ++i) {
        pthread_join(thread[i], NULL);
        CHECK_EQ(reading[i].wrong, 0);
    }
    CHECK_EQ(trace.count, THREADS * THREAD_READS);
    snapshot_pool_release(reader);
    snapshot_source_trace_destroy(&trace);
    free(file.stream.data);
    free(bytes);
}

// ---- Sections that are stored compressed ---------------------------------------------------------

static void check_packed_sections(void) {
    enum { KNOWN = 100, SIZE = 40000 };
    static unsigned char text[SIZE], noise[SIZE];
    for (size_t i = 0; i < SIZE; ++i) text[i] = (unsigned char)(i / 100);
    pool_noise(noise, SIZE, 5);
    const struct {
        const unsigned char *bytes;
        size_t size;
        int pack, packed;
    } cases[] = {
        {text, SIZE, 1, 1},
        {text, 4096, 1, 1},
        {text, 4095, 1, 0},   // too small to be worth it
        {noise, SIZE, 1, 0},  // not made smaller
        {text, SIZE, 0, 0},   // a writer that does not
        {text, 0, 1, 0},
    };
    enum { CASES = sizeof(cases) / sizeof(cases[0]) };
    SnapshotBuffer stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &stream);
    for (int i = 0; i < CASES; ++i) {
        writer.pack = cases[i].pack;
        if (i % 2) {
            snapshot_section(&writer, KNOWN, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(3), cases[i].bytes, cases[i].size);
        } else {
            snapshot_begin(&writer, KNOWN, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(3));
            snapshot_put_bytes(&writer, cases[i].bytes, cases[i].size);
            snapshot_end(&writer);
        }
    }
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotMemorySource memory;
    SnapshotSource source;
    snapshot_source_memory_init(&source, &memory, stream.data, stream.size);
    SnapshotReader reader, payload, in;
    uint32_t type, flags;
    unsigned char *owned;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    for (int i = 0; i < CASES; ++i) {
        CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
        CHECK_EQ(type, KNOWN);
        CHECK_EQ(snapshot_version_of(flags), 3);
        CHECK((flags & SNAPSHOT_REQUIRED) != 0);
        CHECK_EQ((flags & SNAPSHOT_PACKED) != 0, cases[i].packed);
        CHECK(cases[i].packed ? payload.size < cases[i].size / 2 + 100 : payload.size == cases[i].size);
        in = payload;
        CHECK_EQ(snapshot_unpack(flags, &in, &owned), 0);
        CHECK_EQ(owned != NULL, cases[i].packed);
        CHECK_EQ(in.size, cases[i].size);
        CHECK(!in.size || !memcmp(in.data, cases[i].bytes, cases[i].size));
        free(owned);
        // Through a source: whole, or its beginning.
        uint64_t at = (uint64_t)(payload.data - stream.data);
        CHECK_EQ(snapshot_section_read(&source, flags, at, payload.size, SIZE_MAX, &in, &owned), 0);
        CHECK_EQ(in.size, cases[i].size);
        CHECK(!in.size || (in.data == owned && !memcmp(in.data, cases[i].bytes, cases[i].size)));
        free(owned);
        CHECK_EQ(snapshot_section_read(&source, flags, at, payload.size, 10, &in, &owned), 0);
        CHECK_EQ(in.size, cases[i].size < 10 ? cases[i].size : 10);
        CHECK(!in.size || !memcmp(in.data, cases[i].bytes, in.size));
        free(owned);
    }
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 0);

    // The first one, damaged: a size that its bytes do not decode to, a codec there is none of, and cut.
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    unsigned char *bytes = stream.data + (payload.data - stream.data);
    const uint32_t sizes[] = {0, 1, SIZE - 1, SIZE + 1, 1 << 29, (1 << 29) + 1, UINT32_MAX};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        put_word(bytes, sizes[i]);
        in = payload;
        CHECK_EQ(snapshot_unpack(flags, &in, &owned), -LINUX_EINVAL);
        CHECK(owned == NULL);
        CHECK_EQ(snapshot_section_read(&source, flags, POOL_SECTION, payload.size, SIZE_MAX, &in, &owned), -LINUX_EINVAL);
        CHECK(owned == NULL && in.size == 0);
    }
    put_word(bytes, SIZE);
    put_word(bytes + 4, 1); // 4 GiB more
    in = payload;
    CHECK_EQ(snapshot_unpack(flags, &in, &owned), -LINUX_EINVAL);
    put_word(bytes + 4, 0);
    bytes[8] = 9;
    in = payload;
    CHECK_EQ(snapshot_unpack(flags, &in, &owned), -LINUX_ENOTSUP);
    bytes[8] = SNAPSHOT_CODEC_RAW;
    in = payload;
    CHECK_EQ(snapshot_unpack(flags, &in, &owned), -LINUX_EINVAL);
    bytes[8] = SNAPSHOT_CODEC_LZ4;
    for (size_t size = 0; size < payload.size; size += size < 16 ? 1 : payload.size / 7) {
        in = payload;
        in.size = size;
        CHECK_EQ(snapshot_unpack(flags, &in, &owned), -LINUX_EINVAL);
        CHECK_EQ(snapshot_section_read(&source, flags, POOL_SECTION, size, SIZE_MAX, &in, &owned), -LINUX_EINVAL);
    }
    in = payload;
    CHECK_EQ(snapshot_unpack(flags, &in, &owned), 0); // whole again
    CHECK(owned && !memcmp(in.data, text, SIZE));
    free(owned);
    CHECK_EQ(snapshot_section_read(&source, 0, stream.size, 1, SIZE_MAX, &in, &owned), -LINUX_EINVAL);
    free(stream.data);
}

int main(void) {
    check_put_and_read();
    check_same();
    check_many();
    check_spool();
    check_damage();
    check_failed_reads();
    check_trace();
    check_threads();
    check_packed_sections();
    return check_result();
}
