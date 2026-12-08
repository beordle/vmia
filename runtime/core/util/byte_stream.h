#ifndef ELF_RUNTIME_CORE_UTIL_BYTE_STREAM_H
#define ELF_RUNTIME_CORE_UTIL_BYTE_STREAM_H

// Where bytes come from and where they go, a piece at a time: what the archive readers
// (core/util/archive.h) are joined by, so that no archive and nothing it holds is ever whole in
// memory.

#include <stddef.h>

typedef struct {
    // Up to `capacity` bytes into `buffer`: their number, 0 at the end, or negative on an error.
    long (*read)(void *context, void *buffer, size_t capacity);
    void *context;
} ByteSource;

typedef struct {
    // `size` bytes: 0, or nonzero to stop, which the writer passes back to its caller.
    int (*write)(void *context, const void *data, size_t size);
    void *context;
} ByteSink;

#endif
