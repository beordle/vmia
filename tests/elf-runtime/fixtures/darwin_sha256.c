// The digest used by Mach-O page validation must match the portable implementation,
// including unaligned slices, SHA-256 padding boundaries and a partial final page.
#include "core/util/sha256.h"
#include "mbedtls/sha256.h"

#include <stdio.h>
#include <string.h>

int main(void) {
    static const size_t sizes[] = {0, 1, 55, 56, 63, 64, 65, 4095, 4096, 16383, 16384, 65536};
    unsigned char data[65537], expected[32], actual[32];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (unsigned char)(i * 31 + i / 97);
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        for (size_t offset = 0; offset <= 1; ++offset) {
            sha256(data + offset, sizes[i], expected);
            if (mbedtls_sha256(data + offset, sizes[i], actual, 0) || memcmp(expected, actual, sizeof(expected))) {
                fprintf(stderr, "SHA-256 mismatch for %zu bytes at offset %zu\n", sizes[i], offset);
                return 1;
            }
        }
    }
    return 0;
}
