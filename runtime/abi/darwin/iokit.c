#include "iokit.h"

#include <string.h>

enum { SIGNATURE = 0xd3, DICTIONARY = 0x01000000u, ARRAY = 0x02000000u, SET = 0x03000000u,
       NUMBER = 0x04000000u, SYMBOL = 0x08000000u, STRING = 0x09000000u, DATA = 0x0a000000u,
       OBJECT = 0x0b000000u, BOOLEAN = 0x0c000000u, END = 0x80000000u, LENGTH = 0x00ffffffu };

int darwin_iokit_method(const uint8_t *bytes, size_t size, DarwinIOMethod *method) {
    enum { SCALAR_MAX = 16, FIXED = 52 };
    if (size < FIXED) return 0;
    *method = (DarwinIOMethod){.scalars = bytes + 8};
    memcpy(&method->selector, bytes, 4);
    memcpy(&method->scalar_count, bytes + 4, 4);
    if (method->scalar_count > SCALAR_MAX || method->scalar_count * 8 > size - FIXED) return 0;
    size_t offset = 8 + method->scalar_count * 8;
    memcpy(&method->input_size, bytes + offset, 4);
    if (method->input_size > DARWIN_IO_INBAND_MAX) return 0;
    size_t padded = (method->input_size + 3u) & ~3u;
    if (padded != size - FIXED - method->scalar_count * 8) return 0;
    method->input = bytes + offset + 4;
    const uint8_t *tail = method->input + padded;
    static const uint8_t empty[16] = {0}; // This transport handles in-band buffers.
    if (memcmp(tail, empty, sizeof(empty)) || memcmp(tail + 24, empty, sizeof(empty))) return 0;
    memcpy(&method->output_size, tail + 16, 4);
    memcpy(&method->output_scalars, tail + 20, 4);
    return method->output_size <= DARWIN_IO_INBAND_MAX && method->output_scalars <= SCALAR_MAX;
}

uint32_t darwin_iokit_framebuffer_swap(const uint8_t *bytes, size_t size, uint32_t swap, uint32_t *surface) {
    // The 25A362 framework passes this record to external method 5. Accept a single
    // full-frame layer with the default transform and no fences or color overrides.
    enum { SIZE = 0x548, SWAP = 0x98, SURFACE = 0x9c, SOURCE = 0xac, DESTINATION = 0x10c,
           LAYER_CONFIGURED = 0xec, ENABLED_LAYERS = 0x14c };
    if (size != SIZE) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t supplied_swap;
    memcpy(&supplied_swap, bytes + SWAP, sizeof(supplied_swap));
    if (!swap || supplied_swap != swap) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    memcpy(surface, bytes + SURFACE, sizeof(*surface));
    if (!*surface) return DARWIN_IO_RETURN_BAD_ARGUMENT;

    uint8_t supported[SIZE] = {0};
    const int32_t full_frame[] = {0, 0, DARWIN_FRAMEBUFFER_WIDTH, DARWIN_FRAMEBUFFER_HEIGHT};
    memcpy(supported + SWAP, &swap, sizeof(swap));
    memcpy(supported + SURFACE, surface, sizeof(*surface));
    memcpy(supported + SOURCE, full_frame, sizeof(full_frame));
    memcpy(supported + DESTINATION, full_frame, sizeof(full_frame));
    supported[LAYER_CONFIGURED] = supported[ENABLED_LAYERS] = 1;
    return memcmp(bytes, supported, sizeof(supported)) ? DARWIN_IO_RETURN_UNSUPPORTED : 0;
}

static const char *counted_string(const uint8_t *bytes, size_t count) {
    return count && memchr(bytes, 0, count) == bytes + count - 1 ? (const char *)bytes : NULL;
}

const char *darwin_iokit_read_string(const uint8_t **bytes, size_t *size, size_t max) {
    uint32_t offset, count;
    if (*size < 8) return NULL;
    memcpy(&offset, *bytes, 4);
    memcpy(&count, *bytes + 4, 4);
    if (offset || count > max || 8 + ((count + 3) & ~3u) > *size) return NULL;
    const char *name = counted_string(*bytes + 8, count);
    *bytes += 8 + ((count + 3) & ~3u);
    *size -= 8 + ((count + 3) & ~3u);
    return name;
}

const char *darwin_iokit_string(const uint8_t *bytes, size_t size, size_t max) {
    const char *name = darwin_iokit_read_string(&bytes, &size, max);
    return size ? NULL : name;
}

static const uint8_t *read_binary(const uint8_t **bytes, size_t *size, uint32_t *tag) {
    if (*size < 4) return NULL;
    memcpy(tag, *bytes, 4);
    // A number's low bits describe its integer width. Its value occupies eight bytes.
    uint32_t padded = (*tag & ~(END | LENGTH)) == NUMBER ? 8 : ((*tag & LENGTH) + 3) & ~3u;
    if (padded > *size - 4) return NULL;
    const uint8_t *value = *bytes + 4;
    *bytes += 4 + padded;
    *size -= 4 + padded;
    return value;
}

uint32_t darwin_iokit_surface_layout(const uint8_t *bytes, size_t size, uint64_t page, DarwinSurfaceLayout *out) {
    enum { WIDTH, HEIGHT, ELEMENT, ROW, ALLOCATION, FORMAT, NAME, KEYS };
    static const char *const keys[KEYS] = {
        [WIDTH] = "IOSurfaceWidth", [HEIGHT] = "IOSurfaceHeight", [ELEMENT] = "IOSurfaceBytesPerElement",
        [ROW] = "IOSurfaceBytesPerRow", [ALLOCATION] = "IOSurfaceAllocSize", [FORMAT] = "IOSurfacePixelFormat",
        [NAME] = "IOSurfaceName",
    };
    uint32_t signature, dictionary;
    if (size < 8) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    memcpy(&signature, bytes, 4);
    memcpy(&dictionary, bytes + 4, 4);
    uint32_t count = dictionary & LENGTH;
    if (signature != SIGNATURE || (dictionary & ~LENGTH) != (END | DICTIONARY) || !count)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (count > KEYS) return DARWIN_IO_RETURN_UNSUPPORTED;
    bytes += 8;
    size -= 8;
    uint64_t values[KEYS] = {0};
    unsigned seen = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const uint8_t *symbol = read_binary(&bytes, &size, &tag);
        if (!symbol || (tag & ~LENGTH) != SYMBOL) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        const char *key = counted_string(symbol, tag & LENGTH);
        if (!key) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        unsigned field = 0;
        while (field < KEYS && strcmp(keys[field], key)) ++field;
        if (field == KEYS) return DARWIN_IO_RETURN_UNSUPPORTED;
        if (seen & (1u << field)) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        seen |= 1u << field;
        const uint8_t *value = read_binary(&bytes, &size, &tag);
        uint32_t end = i + 1 == count ? END : 0;
        if (!value || (tag & END) != end) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        uint32_t type = tag & ~(END | LENGTH);
        if (field == NAME) {
            if (type != DARWIN_IO_PROPERTY_STRING) return DARWIN_IO_RETURN_BAD_ARGUMENT;
            continue;
        }
        uint32_t width = tag & LENGTH;
        if (type != NUMBER || (width != 8 && width != 16 && width != 32 && width != 64))
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        memcpy(&values[field], value, 8);
    }
    if (size || !values[WIDTH] || values[WIDTH] > DARWIN_SURFACE_MAX_DIMENSION ||
        !values[HEIGHT] || values[HEIGHT] > DARWIN_SURFACE_MAX_DIMENSION ||
        !values[ELEMENT] || values[ELEMENT] > UINT8_MAX || values[FORMAT] > UINT32_MAX)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint64_t row = values[ROW], minimum = values[WIDTH] * values[ELEMENT];
    if (!row) row = (minimum + DARWIN_SURFACE_ROW_ALIGNMENT - 1) & ~(uint64_t)(DARWIN_SURFACE_ROW_ALIGNMENT - 1);
    if (row < minimum || row > DARWIN_SURFACE_MAX_ROW) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint64_t size_needed = row * values[HEIGHT];
    uint64_t allocation = values[ALLOCATION] ? values[ALLOCATION] : size_needed;
    if (allocation < size_needed || allocation > (uint64_t)DARWIN_SURFACE_MAX_ROW * DARWIN_SURFACE_MAX_DIMENSION)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    *out = (DarwinSurfaceLayout){(uint32_t)values[WIDTH], (uint32_t)values[HEIGHT], (uint32_t)values[ELEMENT],
                                 (uint32_t)row, (uint32_t)values[FORMAT], (allocation + page - 1) & ~(page - 1)};
    return 0;
}

static int skip_binary_value(const uint8_t **bytes, size_t *size, int depth, uint32_t *out_tag) {
    if (depth > 8 || *size < 4) return 0;
    uint32_t tag;
    memcpy(&tag, *bytes, 4);
    *bytes += 4;
    *size -= 4;
    if (out_tag) *out_tag = tag;
    uint32_t type = tag & ~(END | LENGTH);
    uint32_t len = tag & LENGTH;
    if (type == DICTIONARY || type == ARRAY || type == SET) {
        size_t items = type == DICTIONARY ? (size_t)len * 2 : (size_t)len;
        for (size_t i = 0; i < items; ++i)
            if (!skip_binary_value(bytes, size, depth + 1, NULL)) return 0;
        return 1;
    }
    if (type == OBJECT || type == BOOLEAN) return 1;
    size_t padded = type == NUMBER ? 8 : (len + 3u) & ~3u;
    if (padded > *size) return 0;
    *bytes += padded;
    *size -= padded;
    return 1;
}

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match) {
    uint32_t signature, dictionary;
    if (size < 8) return 0;
    memcpy(&signature, bytes, 4);
    memcpy(&dictionary, bytes + 4, 4);
    uint32_t count = dictionary & LENGTH;
    if (signature != SIGNATURE || (dictionary & ~LENGTH) != (END | DICTIONARY) || !count || count > 32) return 0;
    bytes += 8;
    size -= 8;
    *match = (DarwinIOMatch){0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const uint8_t *symbol = read_binary(&bytes, &size, &tag);
        if (!symbol || (tag & ~LENGTH) != SYMBOL) return 0;
        const char *key = counted_string(symbol, tag & LENGTH);
        if (!key) return 0;
        char *output = NULL;
        if (!strcmp(key, "IOProviderClass")) output = match->provider_class;
        else if (!strcmp(key, "IOResourceMatch")) output = match->resource;
        else if (!strcmp(key, "IONameMatch")) output = match->name;
        if (!output) {
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        if (*output) return 0;
        const uint8_t *saved_bytes = bytes;
        size_t saved_size = size;
        const uint8_t *value = read_binary(&bytes, &size, &tag);
        uint32_t expected = DARWIN_IO_PROPERTY_STRING | (i + 1 == count ? END : 0);
        uint32_t length = tag & LENGTH;
        if (!value || (tag & ~LENGTH) != expected || !length ||
            length >= DARWIN_IO_NAME_MAX || memchr(value, 0, length)) {
            bytes = saved_bytes;
            size = saved_size;
            if (!skip_binary_value(&bytes, &size, 0, &tag)) return 0;
            if ((tag & END) != (i + 1 == count ? END : 0)) return 0;
            match->unmatched = 1;
            continue;
        }
        memcpy(output, value, length);
    }
    return size == 0;
}

static int write_binary(uint8_t **bytes, size_t *capacity, uint32_t tag, const void *data, size_t length) {
    if (length > LENGTH) return 0;
    size_t padded = (length + 3) & ~(size_t)3;
    if (*capacity < 4 + padded) return 0;
    memcpy(*bytes, &tag, 4);
    if (length) memcpy(*bytes + 4, data, length);
    memset(*bytes + 4 + length, 0, padded - length);
    *bytes += 4 + padded;
    *capacity -= 4 + padded;
    return 1;
}

size_t darwin_iokit_properties(uint8_t *bytes, size_t capacity, const DarwinIOProperty *properties,
                               size_t count, int dictionary) {
    size_t remaining = capacity;
    if ((!dictionary && count != 1) || count > LENGTH ||
        !write_binary(&bytes, &remaining, SIGNATURE, NULL, 0)) return 0;
    if (dictionary && !write_binary(&bytes, &remaining, END | DICTIONARY | (uint32_t)count, NULL, 0)) return 0;
    for (size_t i = 0; i < count; ++i) {
        const DarwinIOProperty *property = &properties[i];
        if (dictionary) {
            size_t length = strlen(property->key) + 1;
            if (!write_binary(&bytes, &remaining, SYMBOL | (uint32_t)length, property->key, length)) return 0;
        }
        uint32_t tag_len = property->type == NUMBER ? 64u : property->size;
        uint32_t tag = property->type | tag_len | (i + 1 == count ? END : 0);
        if (!write_binary(&bytes, &remaining, tag, property->value, property->size)) return 0;
    }
    return capacity - remaining;
}
