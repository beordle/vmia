#ifndef ELF_RUNTIME_CORE_UTIL_INFLATE_H
#define ELF_RUNTIME_CORE_UTIL_INFLATE_H

// gzip (RFC 1952) and the DEFLATE it holds (RFC 1951), decoded without a library: what vmia needs
// to read the archives a root file system comes in (refactor/31-cli.md, section 2.1). A stream may
// hold several gzip members, one after the other, as gzip(1) writes and reads them. Every member's
// CRC-32 and length are checked.

#include "byte_stream.h"

#include <stddef.h>
#include <stdint.h>

enum {
    GZIP_NOT_GZIP = -1001,  // the input does not start as gzip does
    GZIP_CORRUPT = -1002,   // the input is not gzip and DEFLATE as RFC 1951 and 1952 have them
    GZIP_TRUNCATED = -1003, // the input ends inside a member
    GZIP_CHECK = -1004,     // a member's CRC-32 or length is not that of what it decoded to
    GZIP_NO_MEMORY = -1005,
    GZIP_READ = -1006,      // the source failed
};

// Whether `bytes` (at least two) start a gzip member.
int gzip_magic(const unsigned char *bytes, size_t size);

// Decodes the whole of `source` into `sink`. 0, a GZIP_* error, or the sink's nonzero value. A
// source's error is GZIP_READ.
int gzip_decode(const ByteSource *source, const ByteSink *sink);

// The text of a GZIP_* error.
const char *gzip_error(int error);

// CRC-32 (ISO 3309, as gzip and zip have it) of `size` bytes, continued from `crc` (0 to start).
uint32_t crc32_update(uint32_t crc, const void *data, size_t size);

#endif
