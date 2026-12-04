// core/util/sha256.c against the FIPS 180-4 example vectors, and incremental hashing in odd pieces.

#include "check.h"
#include "core/util/sha256.h"

#include <stdio.h>
#include <string.h>

static void hex(const unsigned char digest[SHA256_DIGEST_BYTES], char out[2 * SHA256_DIGEST_BYTES + 1]) {
    for (int i = 0; i < SHA256_DIGEST_BYTES; ++i) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

static void expect_digest(const char *input, size_t size, const char *expected) {
    unsigned char digest[SHA256_DIGEST_BYTES];
    char text[2 * SHA256_DIGEST_BYTES + 1];
    sha256(input, size, digest);
    hex(digest, text);
    CHECK(!strcmp(text, expected));

    // The same input in pieces of every length from 1 to 70 bytes.
    for (size_t piece = 1; piece <= 70; ++piece) {
        Sha256 hash;
        sha256_init(&hash);
        for (size_t at = 0; at < size; at += piece) sha256_update(&hash, input + at, size - at < piece ? size - at : piece);
        sha256_final(&hash, digest);
        hex(digest, text);
        if (strcmp(text, expected)) {
            fprintf(stderr, "pieces of %zu bytes: %s, expected %s\n", piece, text, expected);
            ++check_failures;
        }
    }
}

int main(void) {
    expect_digest("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    expect_digest("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    expect_digest(two_blocks, strlen(two_blocks), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    expect_digest(million, sizeof(million), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    return check_result();
}
