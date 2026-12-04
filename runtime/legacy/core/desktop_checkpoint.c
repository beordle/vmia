#include "desktop_checkpoint.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char signature[] = {'V', 'M', 'I', 'A', 'D', 'E', 'S', 'K'};
enum { DESKTOP_VERSION = 1, DESKTOP_EDITOR = 1 };

static uint32_t read_word(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static void write_word(unsigned char *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[i] = (unsigned char)(value >> (8 * i));
}

static int character_count(const char *text, size_t size, uint32_t *count) {
    const unsigned char *bytes = (const unsigned char *)text;
    *count = 0;
    for (size_t i = 0; i < size; ++*count) {
        uint32_t character = bytes[i++];
        if (!character) return EILSEQ;
        if (character < 0x80) continue;

        unsigned extra;
        uint32_t minimum;
        if (character >= 0xc2 && character <= 0xdf) {
            extra = 1; minimum = 0x80; character &= 0x1f;
        } else if (character >= 0xe0 && character <= 0xef) {
            extra = 2; minimum = 0x800; character &= 0x0f;
        } else if (character >= 0xf0 && character <= 0xf4) {
            extra = 3; minimum = 0x10000; character &= 0x07;
        } else {
            return EILSEQ;
        }
        if (extra > size - i) return EILSEQ;
        while (extra--) {
            unsigned char continuation = bytes[i++];
            if ((continuation & 0xc0) != 0x80) return EILSEQ;
            character = character << 6 | (continuation & 0x3f);
        }
        if (character < minimum || character > 0x10ffff ||
            (character >= 0xd800 && character <= 0xdfff)) return EILSEQ;
    }
    return 0;
}

static int validate(const DesktopCheckpoint *state) {
    if (state->length > DESKTOP_CHECKPOINT_TEXT_LIMIT || (state->length && !state->text) ||
        !state->width || !state->height || state->width > 16000 || state->height > 16000 ||
        (state->flags & ~(DESKTOP_CHECKPOINT_MODIFIED | DESKTOP_CHECKPOINT_POSITION)) ||
        state->x < -100000 || state->x > 100000 || state->y < -100000 || state->y > 100000)
        return EINVAL;
    uint32_t count;
    int error = character_count(state->text, state->length, &count);
    if (error) return error;
    return state->cursor <= count && state->selection <= count ? 0 : EINVAL;
}

int desktop_checkpoint_read(FILE *stream, DesktopCheckpoint *state) {
    unsigned char header[DESKTOP_CHECKPOINT_HEADER_SIZE];
    if (fread(header, 1, sizeof(header), stream) != sizeof(header)) return ferror(stream) ? EIO : EINVAL;
    if (memcmp(header, signature, sizeof(signature)) || read_word(header + 8) != DESKTOP_VERSION ||
        read_word(header + 12) != DESKTOP_EDITOR) return EINVAL;

    DesktopCheckpoint loaded = {.length = read_word(header + 16), .cursor = read_word(header + 20),
        .selection = read_word(header + 24), .width = read_word(header + 28), .height = read_word(header + 32),
        .x = (int32_t)read_word(header + 36), .y = (int32_t)read_word(header + 40), .flags = read_word(header + 44)};
    if (loaded.length > DESKTOP_CHECKPOINT_TEXT_LIMIT) return EINVAL;
    loaded.text = malloc(loaded.length + 1);
    if (!loaded.text) return ENOMEM;
    int error = 0;
    if (fread(loaded.text, 1, loaded.length, stream) != loaded.length || fgetc(stream) != EOF || ferror(stream))
        error = ferror(stream) ? EIO : EINVAL;
    if (!error) error = validate(&loaded);
    if (error) { free(loaded.text); return error; }
    loaded.text[loaded.length] = '\0';
    *state = loaded;
    return 0;
}

int desktop_checkpoint_write(FILE *stream, const DesktopCheckpoint *state) {
    int error = validate(state);
    if (error) return error;
    unsigned char header[DESKTOP_CHECKPOINT_HEADER_SIZE];
    memcpy(header, signature, sizeof(signature));
    write_word(header + 8, DESKTOP_VERSION);
    write_word(header + 12, DESKTOP_EDITOR);
    write_word(header + 16, (uint32_t)state->length);
    write_word(header + 20, state->cursor);
    write_word(header + 24, state->selection);
    write_word(header + 28, state->width);
    write_word(header + 32, state->height);
    write_word(header + 36, (uint32_t)state->x);
    write_word(header + 40, (uint32_t)state->y);
    write_word(header + 44, state->flags);
    if (fwrite(header, 1, sizeof(header), stream) != sizeof(header) ||
        (state->length && fwrite(state->text, 1, state->length, stream) != state->length)) return EIO;
    return 0;
}
