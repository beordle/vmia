// The archive a root file system comes in (core/util/archive.h): tar (ustar, GNU, pax, V7), plain
// or compressed with gzip (core/util/inflate.h, vmia's own DEFLATE) or zstd (the vendored decoder:
// what is fuzzed is our use of it, the framing in core/util/archive.c). `vmia import` and the
// default environment's first fetch read such an archive from a file or the network.
//
// The input is the archive as a file holds it; it is read in pieces whose sizes the input's length
// chooses, so that every reader that keeps state between pieces is cut at many places. Checked
// besides the sanitizers: every path the tar reader gives is safe to put under a directory (no
// "..", no empty component, not absolute), and a file's contents come to exactly its size.

#include "fuzz.h"
#include "core/util/archive.h"
#include "core/util/inflate.h"
#include "core/util/tar.h"

#include <string.h>

static void check_safe(const char *path, int may_be_root) {
    FUZZ_ASSERT(path);
    if (!*path) {
        FUZZ_ASSERT(may_be_root);
        return;
    }
    FUZZ_ASSERT(path[0] != '/');
    for (const char *at = path;;) {
        const char *end = strchr(at, '/');
        size_t length = end ? (size_t)(end - at) : strlen(at);
        FUZZ_ASSERT(length > 0);
        FUZZ_ASSERT(!(length == 1 && at[0] == '.'));
        FUZZ_ASSERT(!(length == 2 && at[0] == '.' && at[1] == '.'));
        if (!end) break;
        at = end + 1;
    }
}

typedef struct {
    int in_file;
    uint64_t size, got;
} Visit;

static int on_entry(void *context, const TarEntry *entry) {
    Visit *visit = context;
    FUZZ_ASSERT(!visit->in_file);
    check_safe(entry->path, 1);
    FUZZ_ASSERT((entry->mode & ~07777u) == 0);
    if (entry->type == TAR_SYMLINK) FUZZ_ASSERT(entry->link);
    if (entry->type == TAR_HARDLINK) {
        FUZZ_ASSERT(entry->link);
        check_safe(entry->link, 1);
    }
    if (entry->link) (void)strlen(entry->link);
    visit->in_file = entry->type == TAR_FILE;
    visit->size = entry->size;
    visit->got = 0;
    if (!visit->in_file) FUZZ_ASSERT(1);
    return 0;
}

static int on_data(void *context, const void *bytes, size_t size) {
    Visit *visit = context;
    FUZZ_ASSERT(visit->in_file);
    FUZZ_ASSERT(size <= visit->size - visit->got);
    // Touch every byte: the sanitizers see a read past what the reader holds.
    volatile unsigned char sum = 0;
    for (size_t i = 0; i < size; ++i) sum ^= ((const unsigned char *)bytes)[i];
    visit->got += size;
    return 0;
}

static int on_end(void *context) {
    Visit *visit = context;
    if (visit->in_file) FUZZ_ASSERT(visit->got == visit->size);
    visit->in_file = 0;
    return 0;
}

// Decompressed output, every byte looked at, and its amount bounded so that a small input that
// inflates to gigabytes stops (as a disk would fill): a positive value ends the decoding.
typedef struct {
    size_t total;
} Drain;

static int drain_write(void *context, const void *data, size_t size) {
    Drain *drain = context;
    volatile unsigned char sum = 0;
    for (size_t i = 0; i < size; ++i) sum ^= ((const unsigned char *)data)[i];
    drain->total += size;
    return drain->total > (64u << 20) ? 1 : 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint32_t pieces = (uint32_t)size * 2654435761u | 1u;
    char message[256];

    // The whole archive, as vmia import reads it.
    FuzzStream stream = {data, size, 0, pieces};
    ByteSource source = {fuzz_stream_read, &stream};
    Visit visit = {0};
    TarVisitor visitor = {on_entry, on_data, on_end, &visit};
    int status = archive_read(&source, &visitor, message, sizeof(message));
    FUZZ_ASSERT(status <= 0);
    FUZZ_ASSERT(memchr(message, 0, sizeof(message)));

    // The decompression alone, into a sink that looks at every byte.
    stream = (FuzzStream){data, size, 0, pieces ^ 0x9e3779b9u};
    Drain drain = {0};
    ByteSink sink = {drain_write, &drain};
    status = archive_decompress(&source, &sink, message, sizeof(message));
    FUZZ_ASSERT(status == 0 || status == -1 || status == 1);

    // gzip's decoder by itself, whatever the first bytes are.
    stream = (FuzzStream){data, size, 0, pieces ^ 0x85ebca6bu};
    drain.total = 0;
    status = gzip_decode(&source, &sink);
    FUZZ_ASSERT(status == 0 || status == 1 || (status <= GZIP_NOT_GZIP && status >= GZIP_READ));
    return 0;
}
