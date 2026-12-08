// The archives a root file system comes in (core/util/archive.h, inflate.h, tar.h): gzip and zstd
// decoded byte for byte, whatever pieces the input comes in; damage refused, never read past; tar's
// formats (ustar, GNU, pax) read, and names that would leave the archive's root refused. The
// compressed inputs are tests/core/archive_vectors.h (tests/core/archive_vectors.py); the tar
// archives the test writes itself.

#include "check.h"
#include "util/archive.h"
#include "util/inflate.h"
#include "util/tar.h"

#include "archive_vectors.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The generator of archive_vectors.py's pattern().
static unsigned char *pattern(size_t size) {
    unsigned char *out = malloc(size);
    size_t used = 0;
    uint32_t x = 2463534242u;
    while (used < size) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        if (used < 64 || x % 8 == 0) {
            out[used++] = (unsigned char)"abcdefgh"[(x >> 3) & 7];
            continue;
        }
        size_t length = 4 + (x >> 4) % 60;
        size_t limit = used < 32000 ? used : 32000;
        size_t distance = 1 + (x >> 10) % limit;
        for (size_t i = 0; i < length && used < size; ++i, ++used) out[used] = out[used - distance];
    }
    return out;
}

// Input from memory, `piece` bytes at a time at most.
typedef struct {
    const unsigned char *data;
    size_t size, at, piece;
} Memory;

static long memory_read(void *context, void *buffer, size_t capacity) {
    Memory *memory = context;
    size_t size = memory->size - memory->at;
    if (size > capacity) size = capacity;
    if (size > memory->piece) size = memory->piece;
    memcpy(buffer, memory->data + memory->at, size);
    memory->at += size;
    return (long)size;
}

// Output compared with `expected` (when it is not NULL) as it comes.
typedef struct {
    const unsigned char *expected;
    size_t size;  // of `expected`
    size_t got;
    int wrong;
    size_t stop_after; // return 7 once this many bytes came; 0: never
} Compare;

static int compare_write(void *context, const void *data, size_t size) {
    Compare *compare = context;
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        size_t at = compare->got + i;
        if (compare->expected && (at >= compare->size || bytes[i] != compare->expected[at])) compare->wrong++;
    }
    compare->got += size;
    return compare->stop_after && compare->got >= compare->stop_after ? 7 : 0;
}

static int decompress(const unsigned char *data, size_t size, size_t piece, Compare *compare, char *message) {
    Memory memory = {data, size, 0, piece};
    ByteSource source = {memory_read, &memory};
    ByteSink sink = {compare_write, compare};
    return archive_decompress(&source, &sink, message, 256);
}

static void check_crc(void) {
    CHECK_EQ(crc32_update(0, "123456789", 9), 0xcbf43926u);
    // In pieces, the same.
    CHECK_EQ(crc32_update(crc32_update(0, "1234", 4), "56789", 5), 0xcbf43926u);
    CHECK_EQ(crc32_update(0, "", 0), 0);
}

static void check_pattern(const unsigned char *data, size_t size) {
    unsigned char *expected = pattern(PATTERN_BYTES);
    size_t pieces[] = {1, 7, 4096, 1 << 20};
    char message[256];
    for (size_t i = 0; i < sizeof(pieces) / sizeof(*pieces); ++i) {
        Compare compare = {expected, PATTERN_BYTES, 0, 0, 0};
        CHECK_EQ(decompress(data, size, pieces[i], &compare, message), 0);
        CHECK_EQ(compare.got, PATTERN_BYTES);
        CHECK_EQ(compare.wrong, 0);
    }
    // The sink's value ends the decoding and comes back.
    Compare stopped = {expected, PATTERN_BYTES, 0, 0, 1000};
    CHECK_EQ(decompress(data, size, 4096, &stopped, message), 7);
    free(expected);
}

static void check_small(void) {
    static const char hello[] = "hello, hello, hello world\n";
    size_t length = sizeof(hello) - 1;
    char message[256];
    const struct {
        const unsigned char *data;
        size_t size, copies;
    } vectors[] = {
        {hello_stored, sizeof(hello_stored), 1},
        {hello_fixed, sizeof(hello_fixed), 1},
        {hello_two_members, sizeof(hello_two_members), 2},
        {hello_zstd_two_frames, sizeof(hello_zstd_two_frames), 2},
    };
    unsigned char twice[64];
    memcpy(twice, hello, length);
    memcpy(twice + length, hello, length);
    for (size_t v = 0; v < sizeof(vectors) / sizeof(*vectors); ++v) {
        Compare compare = {twice, length * vectors[v].copies, 0, 0, 0};
        CHECK_EQ(decompress(vectors[v].data, vectors[v].size, 3, &compare, message), 0);
        CHECK_EQ(compare.got, length * vectors[v].copies);
        CHECK_EQ(compare.wrong, 0);
        // Every shorter input is refused, never taken for less data. (Cut where a gzip member
        // or a zstd frame ends, what came is whole: those cuts are the copies' lengths. Shorter
        // than a magic number, it is no compressed stream at all.)
        for (size_t cut = 4; cut < vectors[v].size; ++cut) {
            Compare partial = {twice, sizeof(twice), 0, 0, 0};
            int status = decompress(vectors[v].data, cut, 5, &partial, message);
            if (!status) CHECK(partial.got == length && vectors[v].copies == 2);
            else CHECK_EQ(status, -1);
        }
    }
}

// Damage anywhere is found or decodes to something; it never crashes or reads past (ASan).
static void check_damage(void) {
    char message[256];
    const struct {
        const unsigned char *data;
        size_t size;
    } vectors[] = {{pattern_gzip, sizeof(pattern_gzip)}, {pattern_zstd, sizeof(pattern_zstd)},
                   {hello_fixed, sizeof(hello_fixed)}, {small_tar_gzip, sizeof(small_tar_gzip)}};
    for (size_t v = 0; v < sizeof(vectors) / sizeof(*vectors); ++v) {
        unsigned char *copy = malloc(vectors[v].size);
        int refused = 0, tries = 0;
        // Past the magic numbers and gzip's header fields that nothing checks (its time, its OS).
        for (size_t at = 10; at < vectors[v].size; at += 1 + at / 16, ++tries) {
            memcpy(copy, vectors[v].data, vectors[v].size);
            copy[at] ^= (unsigned char)(0x5a + at);
            Compare compare = {NULL, 0, 0, 0, 0};
            refused += decompress(copy, vectors[v].size, 4096, &compare, message) != 0;
        }
        // A checksum covers what decodes: nearly every change is caught.
        CHECK(refused * 10 >= tries * 9);
        free(copy);
    }
    // A gzip member's CRC-32 is checked.
    unsigned char copy[sizeof(hello_fixed)];
    memcpy(copy, hello_fixed, sizeof(copy));
    copy[sizeof(copy) - 8] ^= 1;
    Compare compare = {NULL, 0, 0, 0, 0};
    CHECK_EQ(decompress(copy, sizeof(copy), 4096, &compare, message), -1);
    CHECK(!strcmp(message, "the gzip data does not match its checksum"));
    // xz is named, not taken for tar.
    static const unsigned char xz[] = {0xfd, '7', 'z', 'X', 'Z', 0, 0, 0};
    CHECK_EQ(decompress(xz, sizeof(xz), 4096, &compare, message), -1);
    CHECK(strstr(message, "xz") != NULL);
}

// ---- tar ---------------------------------------------------------------------------------------

typedef struct {
    char log[4096]; // "TYPE path [-> link] [size] [=data]" per entry, one a line
    size_t used;
    int stop_at; // the entry whose visit returns 9; 0: none
    int entries;
    int in_data; // the entry's data began
} Visit;

static void say(Visit *visit, const char *format, const char *a, const char *b) {
    int n = snprintf(visit->log + visit->used, sizeof(visit->log) - visit->used, format, a, b);
    if (n > 0) visit->used += (size_t)n;
}

static int visit_entry(void *context, const TarEntry *entry) {
    Visit *visit = context;
    static const char *const kinds[] = {"F", "D", "S", "H", "P", "C", "B"};
    say(visit, "%s %s", kinds[entry->type], entry->path);
    if (entry->type == TAR_SYMLINK || entry->type == TAR_HARDLINK) say(visit, " -> %s%s", entry->link, "");
    char mode[16];
    snprintf(mode, sizeof(mode), " %o", entry->mode);
    say(visit, "%s%s", mode, "");
    visit->in_data = 0;
    return ++visit->entries == visit->stop_at ? 9 : 0;
}

static int visit_data(void *context, const void *bytes, size_t size) {
    Visit *visit = context;
    char piece[256];
    snprintf(piece, sizeof(piece), "%.*s", (int)size, (const char *)bytes);
    for (char *c = piece; *c; ++c)
        if (*c == '\n') *c = '|';
    say(visit, "%s%s", visit->in_data ? "" : " =", piece);
    visit->in_data = 1;
    return 0;
}

static int visit_end(void *context) {
    say(context, "%s%s", ";", "");
    return 0;
}

static int read_archive(const unsigned char *data, size_t size, size_t piece, Visit *visit, char *message) {
    Memory memory = {data, size, 0, piece};
    ByteSource source = {memory_read, &memory};
    TarVisitor visitor = {visit_entry, visit_data, visit_end, visit};
    return archive_read(&source, &visitor, message, 256);
}

static void check_small_tar(void) {
    const char *expected = "D d 755"
                           "F d/f 644 =hello|;"
                           "S l -> /bin/busybox 644"
                           "H h -> d/f 644"
                           "F d/nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn"
                           " 644 =long|;";
    char message[256];
    size_t pieces[] = {1, 13, 1 << 16};
    for (size_t i = 0; i < 3; ++i) {
        Visit gz = {0}, zst = {0};
        CHECK_EQ(read_archive(small_tar_gzip, sizeof(small_tar_gzip), pieces[i], &gz, message), 0);
        CHECK(!strcmp(gz.log, expected));
        CHECK_EQ(read_archive(small_tar_zstd, sizeof(small_tar_zstd), pieces[i], &zst, message), 0);
        CHECK(!strcmp(zst.log, expected));
    }
    // The visitor's value ends the reading and comes back.
    Visit stopped = {.stop_at = 2};
    CHECK_EQ(read_archive(small_tar_gzip, sizeof(small_tar_gzip), 64, &stopped, message), 9);
    CHECK_EQ(stopped.entries, 2);
}

// A tar archive written here: headers made field by field.
typedef struct {
    unsigned char data[1 << 15];
    size_t used;
} Tar;

static void octal(unsigned char *field, size_t length, uint64_t value) {
    snprintf((char *)field, length, "%0*llo", (int)length - 1, (unsigned long long)value);
}

static unsigned char *add_header(Tar *tar, const char *name, char type, uint64_t size, const char *link) {
    unsigned char *h = tar->data + tar->used;
    memset(h, 0, 512);
    memcpy(h, name, strlen(name) < 100 ? strlen(name) : 100);
    octal(h + 100, 8, type == '5' ? 0755 : 04755);
    octal(h + 108, 8, 0);
    octal(h + 116, 8, 0);
    octal(h + 124, 12, size);
    octal(h + 136, 12, 1700000000);
    h[156] = (unsigned char)type;
    if (link) memcpy(h + 157, link, strlen(link));
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    tar->used += 512;
    return h;
}

static void seal(unsigned char *h) {
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) sum += h[i];
    snprintf((char *)h + 148, 8, "%06o", sum);
}

static void add(Tar *tar, const char *name, char type, const char *data, const char *link) {
    size_t size = data ? strlen(data) : 0;
    seal(add_header(tar, name, type, size, link));
    memcpy(tar->data + tar->used, data ? data : "", size);
    tar->used += (size + 511) / 512 * 512;
}

static void end(Tar *tar) {
    memset(tar->data + tar->used, 0, 1024);
    tar->used += 1024;
}

static void check_tar_formats(void) {
    char message[256];
    Tar tar = {0};
    add(&tar, "./", '5', NULL, NULL);
    add(&tar, "/etc//./x/", '5', NULL, NULL);       // absolute, redundant: made relative and tidy
    add(&tar, "etc/x/empty", '0', "", NULL);        // an empty file: its end at once
    add(&tar, "etc/x/suid", '0', "#!\n", NULL);     // the mode as it is: the writer decides
    add(&tar, "old-dir/", 0, NULL, NULL);           // V7's directory: a name with a slash
    // GNU's long name, then the entry it names.
    char longer[300];
    memset(longer, 'q', sizeof(longer) - 1);
    longer[sizeof(longer) - 1] = 0;
    char long_data[320];
    snprintf(long_data, sizeof(long_data), "a/%s", longer);
    add(&tar, "././@LongLink", 'L', long_data, NULL);
    add(&tar, "truncated-name", '0', "L\n", NULL);
    // GNU's base-256 size.
    unsigned char *h = add_header(&tar, "big", '0', 0, NULL);
    memset(h + 124, 0, 12);
    h[124] = 0x80;
    h[135] = 3;
    seal(h);
    memcpy(tar.data + tar.used, "xyz", 3);
    tar.used += 512;
    add(&tar, "fifo", '6', NULL, NULL);
    end(&tar);
    Visit visit = {0};
    CHECK_EQ(read_archive(tar.data, tar.used, 1, &visit, message), 0);
    char expected[1024];
    snprintf(expected, sizeof(expected),
             "D  755D etc/x 755F etc/x/empty 4755;F etc/x/suid 4755 =#!|;D old-dir 4755F a/%s 4755 =L|;"
             "F big 4755 =xyz;P fifo 4755",
             longer);
    CHECK(!strcmp(visit.log, expected));

    // Without its end blocks, an archive that ends where an entry could is whole.
    Visit unended = {0};
    CHECK_EQ(read_archive(tar.data, tar.used - 1024, 4096, &unended, message), 0);
    // Ended inside a file, it is not.
    Visit cut = {0};
    CHECK_EQ(read_archive(tar.data, 512 * 4 + 100, 4096, &cut, message), -1);
    CHECK(strstr(message, "ends inside an entry") != NULL);
}

static void check_tar_refusals(void) {
    char message[256];
    const struct {
        const char *name, *link;
        char type;
        const char *why;
    } bad[] = {
        {"a/../../etc/passwd", NULL, '0', "reaches above its root"},
        {"..", NULL, '5', "reaches above its root"},
        {"h", "../outside", '1', "reaches above its root"},
        {"v", NULL, 'V', "of a kind vmia does not know"},
        {"s", "", '2', "damaged"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        Tar tar = {0};
        add(&tar, "fine", '0', "ok", NULL);
        add(&tar, bad[i].name, bad[i].type, NULL, bad[i].link);
        end(&tar);
        Visit visit = {0};
        CHECK_EQ(read_archive(tar.data, tar.used, 4096, &visit, message), -1);
        CHECK(strstr(message, bad[i].why) != NULL);
        CHECK_EQ(visit.entries, 1); // the bad entry never reached the visitor
    }
    // A header whose checksum is wrong.
    Tar tar = {0};
    add(&tar, "fine", '0', "ok", NULL);
    tar.data[0] ^= 1;
    end(&tar);
    Visit visit = {0};
    CHECK_EQ(read_archive(tar.data, tar.used, 4096, &visit, message), -1);
    CHECK(strstr(message, "not a tar archive") != NULL);
    // Something that is no archive at all.
    static const unsigned char text[600] = "just some text";
    CHECK_EQ(read_archive(text, sizeof(text), 4096, &visit, message), -1);
}

int main(void) {
    check_crc();
    check_pattern(pattern_gzip, sizeof(pattern_gzip));
    check_pattern(pattern_zstd, sizeof(pattern_zstd));
    check_small();
    check_damage();
    check_small_tar();
    check_tar_formats();
    check_tar_refusals();
    return check_result();
}
