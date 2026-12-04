#ifndef ELF_RUNTIME_CORE_SHA256_H
#define ELF_RUNTIME_CORE_SHA256_H

// SHA-256 (FIPS 180-4), for content keys that must be the same on every host.

#include <stddef.h>
#include <stdint.h>

enum { SHA256_DIGEST_BYTES = 32 };

typedef struct {
    uint32_t state[8];
    uint64_t length; // bytes hashed so far
    unsigned char block[64];
    size_t used;
} Sha256;

void sha256_init(Sha256 *hash);
void sha256_update(Sha256 *hash, const void *data, size_t size);
void sha256_final(Sha256 *hash, unsigned char digest[SHA256_DIGEST_BYTES]);
void sha256(const void *data, size_t size, unsigned char digest[SHA256_DIGEST_BYTES]);

#endif
