#ifndef VMIA_TESTS_FUZZ_FUZZ_H
#define VMIA_TESTS_FUZZ_FUZZ_H

// What the harnesses of tests/fuzz share (runtime/refactor/54-fuzzing.md): each is a libFuzzer
// target, LLVMFuzzerTestOneInput, built with AddressSanitizer and UndefinedBehaviorSanitizer by
// tests/fuzz/run.sh. A harness may also check what the parser promises (a length it returns is
// within what it was given): FUZZ_ASSERT aborts, which libFuzzer reports as a crash with the input.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define FUZZ_ASSERT(expr)                                                                   \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "%s:%d: the parser broke its promise: %s\n", __FILE__, __LINE__, \
                    #expr);                                                                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

// The input read a piece at a time, as a ByteSource reads a file or a socket: the pieces' sizes
// come from `pieces` (the harness's choice, often the input's own first bytes), so that a reader
// that keeps state between pieces is tried at every boundary.
typedef struct {
    const uint8_t *data;
    size_t size, at;
    uint32_t pieces; // a state for the sizes: never 0
} FuzzStream;

static inline size_t fuzz_piece(FuzzStream *stream, size_t capacity) {
    uint32_t x = stream->pieces;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    stream->pieces = x;
    // Mostly small pieces, now and then a large one.
    size_t piece = (x & 7) ? 1 + (x >> 8) % 64 : 1 + (x >> 8) % 8192;
    size_t left = stream->size - stream->at;
    if (piece > left) piece = left;
    return piece > capacity ? capacity : piece;
}

static inline long fuzz_stream_read(void *context, void *buffer, size_t capacity) {
    FuzzStream *stream = context;
    size_t piece = fuzz_piece(stream, capacity);
    for (size_t i = 0; i < piece; ++i) ((uint8_t *)buffer)[i] = stream->data[stream->at + i];
    stream->at += piece;
    return (long)piece;
}

#endif
