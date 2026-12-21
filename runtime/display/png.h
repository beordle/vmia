#ifndef ELF_RUNTIME_DISPLAY_PNG_H
#define ELF_RUNTIME_DISPLAY_PNG_H

// A frame as a PNG file, for a display that writes what it shows (--debug gui-dump-png): 8-bit RGB,
// its image data in stored (uncompressed) deflate blocks, so that it needs no compressor. Pixels are
// as a HAL gets them: B, G, R, X in memory, `stride` bytes a row. Each frame is written over the
// last from the start of `out`, an open file (the worker opens it before it enters its sandbox),
// and flushed; a frame shorter than the last leaves the old one's tail after its IEND, which PNG
// readers ignore. A reader may see a frame half written: it reads again. 0, or -1.

#include <stdint.h>
#include <stdio.h>

int display_png_write(FILE *out, const void *pixels, int32_t width, int32_t height, int32_t stride);

#endif
