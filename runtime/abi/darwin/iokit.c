#include "iokit.h"

#include <string.h>

enum { SIGNATURE = 0xd3, DICTIONARY = 0x01000000u, SYMBOL = 0x08000000u,
       END = 0x80000000u, LENGTH = 0x00ffffffu };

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
    uint32_t padded = ((*tag & LENGTH) + 3) & ~3u;
    if (padded > *size - 4) return NULL;
    const uint8_t *value = *bytes + 4;
    *bytes += 4 + padded;
    *size -= 4 + padded;
    return value;
}

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match) {
    uint32_t signature, dictionary;
    if (size < 8) return 0;
    memcpy(&signature, bytes, 4);
    memcpy(&dictionary, bytes + 4, 4);
    uint32_t count = dictionary & LENGTH;
    if (signature != SIGNATURE || (dictionary & ~LENGTH) != (END | DICTIONARY) || !count || count > 3) return 0;
    bytes += 8;
    size -= 8;
    *match = (DarwinIOMatch){0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag;
        const uint8_t *symbol = read_binary(&bytes, &size, &tag);
        if (!symbol || (tag & ~LENGTH) != SYMBOL) return 0;
        const char *key = counted_string(symbol, tag & LENGTH);
        if (!key) return 0;
        char *output;
        if (!strcmp(key, "IOProviderClass")) output = match->provider_class;
        else if (!strcmp(key, "IOResourceMatch")) output = match->resource;
        else if (!strcmp(key, "IONameMatch")) output = match->name;
        else return 0;
        if (*output) return 0;
        const uint8_t *value = read_binary(&bytes, &size, &tag);
        if (!value) return 0;
        uint32_t expected = DARWIN_IO_PROPERTY_STRING | (i + 1 == count ? END : 0);
        uint32_t length = tag & LENGTH;
        if ((tag & ~LENGTH) != expected || !length ||
            length >= DARWIN_IO_NAME_MAX || memchr(value, 0, length)) return 0;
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
        uint32_t tag = property->type | property->size | (i + 1 == count ? END : 0);
        if (!write_binary(&bytes, &remaining, tag, property->value, property->size)) return 0;
    }
    return capacity - remaining;
}
