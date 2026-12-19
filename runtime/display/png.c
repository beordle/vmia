#include "png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc_update(uint32_t crc, const unsigned char *bytes, size_t length) {
    crc = ~crc;
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_be32(unsigned char *at, uint32_t value) {
    at[0] = (unsigned char)(value >> 24), at[1] = (unsigned char)(value >> 16);
    at[2] = (unsigned char)(value >> 8), at[3] = (unsigned char)value;
}

static int chunk(FILE *out, const char *type, const unsigned char *data, size_t length) {
    unsigned char head[8];
    put_be32(head, (uint32_t)length);
    memcpy(head + 4, type, 4);
    uint32_t crc = crc_update(crc_update(0, head + 4, 4), data, length);
    unsigned char tail[4];
    put_be32(tail, crc);
    return fwrite(head, 1, 8, out) != 8 || (length && fwrite(data, 1, length, out) != length) ||
           fwrite(tail, 1, 4, out) != 4;
}

int display_png_write(const char *path, const void *pixels, int32_t width, int32_t height, int32_t stride) {
    if (!path || !pixels || width <= 0 || height <= 0 || stride < width * 4) return -1;
    size_t row = 1 + (size_t)width * 3, raw = row * (size_t)height;
    // zlib: a header, stored blocks of at most 65535 bytes (5 bytes of header each), Adler-32.
    size_t blocks = (raw + 65534) / 65535, size = 2 + raw + blocks * 5 + 4;
    unsigned char *image = malloc(raw), *z = malloc(size);
    int failed = !image || !z;
    if (!failed) {
        for (int32_t y = 0; y < height; ++y) {
            const unsigned char *in = (const unsigned char *)pixels + (size_t)y * (size_t)stride;
            unsigned char *line = image + (size_t)y * row;
            line[0] = 0; // no filter
            for (int32_t x = 0; x < width; ++x) {
                line[1 + x * 3] = in[x * 4 + 2];
                line[2 + x * 3] = in[x * 4 + 1];
                line[3 + x * 3] = in[x * 4];
            }
        }
        size_t at = 0, done = 0;
        z[at++] = 0x78, z[at++] = 0x01;
        uint32_t a = 1, b = 0;
        for (size_t i = 0; i < raw; ++i) a = (a + image[i]) % 65521, b = (b + a) % 65521;
        while (done < raw) {
            size_t length = raw - done > 65535 ? 65535 : raw - done;
            z[at++] = done + length == raw;
            z[at++] = (unsigned char)length, z[at++] = (unsigned char)(length >> 8);
            z[at++] = (unsigned char)~length, z[at++] = (unsigned char)(~length >> 8);
            memcpy(z + at, image + done, length);
            at += length, done += length;
        }
        put_be32(z + at, (b << 16) | a);
        at += 4;
        size_t path_length = strlen(path);
        char *temporary = malloc(path_length + 5);
        FILE *out = NULL;
        if (temporary) {
            memcpy(temporary, path, path_length);
            memcpy(temporary + path_length, ".new", 5);
            out = fopen(temporary, "wb");
        }
        unsigned char header[13];
        put_be32(header, (uint32_t)width), put_be32(header + 4, (uint32_t)height);
        header[8] = 8, header[9] = 2, header[10] = 0, header[11] = 0, header[12] = 0; // 8-bit RGB
        failed = !out || fwrite("\x89PNG\r\n\x1a\n", 1, 8, out) != 8 || chunk(out, "IHDR", header, 13) ||
                 chunk(out, "IDAT", z, at) || chunk(out, "IEND", NULL, 0);
        if (out && fclose(out)) failed = 1;
        if (!failed && rename(temporary, path)) failed = 1;
        if (failed && temporary) remove(temporary);
        free(temporary);
    }
    free(image);
    free(z);
    return failed ? -1 : 0;
}
