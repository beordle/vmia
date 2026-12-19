#ifndef ELF_RUNTIME_DISPLAY_PNG_H
#define ELF_RUNTIME_DISPLAY_PNG_H

// A frame as a PNG file, for a display that writes what it shows (--debug gui-dump-png): 8-bit RGB,
// its image data in stored (uncompressed) deflate blocks, so that it needs no compressor. Pixels are
// as a HAL gets them: B, G, R, X in memory, `stride` bytes a row. The file is written beside `path`
// and renamed over it, so that a reader sees one whole frame. 0, or -1.

#include <stdint.h>

int display_png_write(const char *path, const void *pixels, int32_t width, int32_t height, int32_t stride);

#endif
