#ifndef ELF_RUNTIME_CORE_UTIL_TAR_H
#define ELF_RUNTIME_CORE_UTIL_TAR_H

// A tar archive read as a stream (POSIX.1-2001 pax, ustar, GNU's long names and base-256 numbers,
// and the old V7 format): bytes go in through tar_reader_write, a ByteSink's write, and come out
// as entries to a TarVisitor, a file's contents a piece at a time. What it reads it never keeps but
// one header and, for long names and pax records, their text.
//
// The paths it gives are an archive's names made safe to put under a directory: relative, with no
// empty, "." or ".." component and no trailing slash; "" is the archive's root. An archive that
// names something above its root ("..") is refused, not trimmed: it was not made as a root file
// system. Symbolic links are given as the archive has them, to be made, never followed, by whoever
// writes them (refactor/31-cli.md, section 2.1).

#include "byte_stream.h"

#include <stddef.h>
#include <stdint.h>

typedef enum { TAR_FILE, TAR_DIRECTORY, TAR_SYMLINK, TAR_HARDLINK, TAR_FIFO, TAR_CHARACTER, TAR_BLOCK } TarType;

typedef struct {
    TarType type;
    const char *path;  // made safe, as above
    const char *link;  // a symbolic link's target as it is; a hard link's, made safe as `path`
    uint32_t mode;     // the permission bits, with set-user-ID, set-group-ID and sticky (07777)
    uint32_t uid, gid;
    int64_t mtime;     // seconds since the epoch
    uint64_t size;     // a file's length
    uint32_t major, minor; // a device's numbers
} TarEntry;

typedef struct {
    // Each entry; a file's contents follow through `data`, then `end`. Each returns 0 to go on, or
    // a positive value that ends the reading and that tar_reader_write returns.
    int (*entry)(void *context, const TarEntry *entry);
    int (*data)(void *context, const void *bytes, size_t size);
    int (*end)(void *context);
    void *context;
} TarVisitor;

enum {
    TAR_CORRUPT = -1101,     // a header is not one (checksum, number, field)
    TAR_TRUNCATED = -1102,   // the archive ends inside an entry
    TAR_UNSAFE = -1103,      // a name reaches above the archive's root
    TAR_UNSUPPORTED = -1104, // an entry of a kind this reader does not know
    TAR_NO_MEMORY = -1105,
    TAR_TOO_LONG = -1106,    // a name or a pax record longer than TAR_TEXT_MAX
    TAR_TEXT_MAX = 1 << 16,
};

typedef struct TarReader TarReader;

// A reader that gives what it reads to `visitor`, which must outlive it. NULL without memory.
TarReader *tar_reader_new(const TarVisitor *visitor);
// More of the archive (a ByteSink's write: `reader` is the TarReader). 0, a TAR_* error, or the
// visitor's positive value; once it returned nonzero, it returns the same again.
int tar_reader_write(void *reader, const void *data, size_t size);
// The archive ended: 0 when it ended where an entry could (its end-of-archive blocks may be
// missing), else TAR_TRUNCATED or the error that stopped it.
int tar_reader_finish(TarReader *reader);
// The name of the entry the reader was at, for a message; "" before the first.
const char *tar_reader_where(const TarReader *reader);
void tar_reader_free(TarReader *reader);

// The text of a TAR_* error.
const char *tar_error(int error);

#endif
