#include "iokit.h"

#include <string.h>

static const char *counted_string(const uint8_t *bytes, size_t count) {
    return count && memchr(bytes, 0, count) == bytes + count - 1 ? (const char *)bytes : NULL;
}

const char *darwin_iokit_string(const uint8_t *bytes, size_t size, size_t max) {
    uint32_t offset, count;
    if (size < 8) return NULL;
    memcpy(&offset, bytes, 4);
    memcpy(&count, bytes + 4, 4);
    if (offset || count > max || 8 + ((count + 3) & ~3u) != size) return NULL;
    return counted_string(bytes + 8, count);
}

int darwin_iokit_provider_class(const uint8_t *bytes, size_t size, char name[DARWIN_IO_NAME_MAX]) {
    // IOCFSerialize emits a one-entry dictionary with the symbol IOProviderClass
    // and a string value. Both object payloads are padded to a four-byte boundary.
    static const uint8_t provider_key[] = {
        0xd3, 0, 0, 0, 1, 0, 0, 0x81, 16, 0, 0, 8,
        'I', 'O', 'P', 'r', 'o', 'v', 'i', 'd', 'e', 'r', 'C', 'l', 'a', 's', 's', 0,
    };
    enum { STRING_AT_END = 0x89000000u, DATA_LENGTH_MASK = 0x00ffffffu };
    size_t prefix = sizeof(provider_key);
    if (size < prefix + 4 || memcmp(bytes, provider_key, prefix)) return 0;
    uint32_t value;
    memcpy(&value, bytes + prefix, sizeof(value));
    uint32_t count = value & DATA_LENGTH_MASK;
    const uint8_t *string = bytes + prefix + 4;
    // The value's length excludes its terminator, unlike the symbol's length.
    if ((value & ~DATA_LENGTH_MASK) != STRING_AT_END || !count || count >= DARWIN_IO_NAME_MAX ||
        prefix + 4 + ((count + 3) & ~3u) != size || memchr(string, 0, count)) return 0;
    memcpy(name, string, count);
    name[count] = 0;
    return 1;
}
