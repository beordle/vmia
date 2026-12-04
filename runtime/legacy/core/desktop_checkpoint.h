#ifndef VMIA_DESKTOP_CHECKPOINT_H
#define VMIA_DESKTOP_CHECKPOINT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum {
    DESKTOP_CHECKPOINT_HEADER_SIZE = 48,
    DESKTOP_CHECKPOINT_TEXT_LIMIT = 4 * 1024 * 1024,
    DESKTOP_CHECKPOINT_MODIFIED = 1,
    DESKTOP_CHECKPOINT_POSITION = 2,
};

typedef struct {
    char *text;
    size_t length;
    uint32_t cursor, selection;
    uint32_t width, height, flags;
    int32_t x, y;
} DesktopCheckpoint;

// The editor checkpoint uses UTF-8 text and character offsets, independent of
// host window handles. A successful read owns text, which the caller frees.
// Streams start at offset zero. A read leaves the output unchanged on failure.
int desktop_checkpoint_read(FILE *stream, DesktopCheckpoint *state);
int desktop_checkpoint_write(FILE *stream, const DesktopCheckpoint *state);

#endif
