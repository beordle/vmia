#ifndef ELF_RUNTIME_CORE_UTIL_ARCHIVE_H
#define ELF_RUNTIME_CORE_UTIL_ARCHIVE_H

// The archive a root file system comes in (refactor/31-cli.md, section 2.1): a tar archive, plain or
// compressed with zstd (RFC 8878) or gzip (RFC 1952), which of them told by its first bytes, read
// as a stream from `source` into `visitor` (core/util/tar.h). zstd is decoded by the vendored
// decoder (third_party/zstd), gzip by core/util/inflate.h: vmia needs no host program and no host
// library to read one.

#include "byte_stream.h"
#include "tar.h"

#include <stddef.h>

typedef enum { ARCHIVE_NONE, ARCHIVE_GZIP, ARCHIVE_ZSTD, ARCHIVE_UNSUPPORTED } ArchiveCompression;

// What the first `size` bytes of a stream say it is compressed with: ARCHIVE_UNSUPPORTED for a
// compression this reader does not decode (xz, bzip2), ARCHIVE_NONE for anything else.
ArchiveCompression archive_compression(const unsigned char *bytes, size_t size);

// Decompresses `source` into `sink`, which of zstd, gzip or none told by its first bytes. 0; the
// sink's nonzero value; or -1 with why in `message`.
int archive_decompress(const ByteSource *source, const ByteSink *sink, char *message, size_t capacity);

// Reads the whole archive, decompressed as above, into `visitor`. 0; the visitor's positive
// value; or -1 with why in `message` (the error, and the name of the entry it was at).
int archive_read(const ByteSource *source, const TarVisitor *visitor, char *message, size_t capacity);

#endif
