#include "core/util/sha256.h"

#include <string.h>

#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

static const uint32_t round_constants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#if !(defined(__aarch64__) && defined(__ARM_FEATURE_SHA2))
static uint32_t rotate(uint32_t value, unsigned bits) { return value >> bits | value << (32 - bits); }

static void compress_block(uint32_t state[8], const unsigned char block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 |
               (uint32_t)block[4 * i + 2] << 8 | block[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + (rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25)) + ((e & f) ^ (~e & g)) +
                      round_constants[i] + w[i];
        uint32_t t2 = (rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void compress_portable(uint32_t state[8], const unsigned char *blocks, size_t count) {
    for (size_t i = 0; i < count; ++i) compress_block(state, blocks + 64 * i);
}
#endif

#if defined(__x86_64__)
// The same with the processor's SHA extensions, which the digest of a large image (a rootfs pack's,
// core/fs/imagefs.c) spends its time in. The state is kept as the instructions want it: ABEF and
// CDGH.
__attribute__((target("sha,sse4.1"))) static void compress_sha(uint32_t state[8], const unsigned char *blocks,
                                                              size_t count) {
    const __m128i big_endian = _mm_set_epi64x(0x0c0d0e0f08090a0bll, 0x0405060700010203ll);
    __m128i dcba = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&state[0]), 0xb1); // CDAB
    __m128i hgfe = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)&state[4]), 0x1b); // EFGH
    __m128i abef = _mm_alignr_epi8(dcba, hgfe, 8);
    __m128i cdgh = _mm_blend_epi16(hgfe, dcba, 0xf0);
    for (size_t b = 0; b < count; ++b) {
        const unsigned char *block = blocks + 64 * b;
        __m128i saved_abef = abef, saved_cdgh = cdgh, w[4];
        for (int i = 0; i < 4; ++i) w[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 16 * i)), big_endian);
        // Four rounds a step; w[i & 3] holds the step's message words, and then those of step i + 4.
        for (int i = 0; i < 16; ++i) {
            __m128i words = _mm_add_epi32(w[i & 3], _mm_loadu_si128((const __m128i *)&round_constants[4 * i]));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, words);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(words, 0x0e));
            if (i < 12) {
                __m128i next = _mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]);
                next = _mm_add_epi32(next, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
                w[i & 3] = _mm_sha256msg2_epu32(next, w[(i + 3) & 3]);
            }
        }
        abef = _mm_add_epi32(abef, saved_abef);
        cdgh = _mm_add_epi32(cdgh, saved_cdgh);
    }
    __m128i feba = _mm_shuffle_epi32(abef, 0x1b);
    __m128i dchg = _mm_shuffle_epi32(cdgh, 0xb1);
    _mm_storeu_si128((__m128i *)&state[0], _mm_blend_epi16(feba, dchg, 0xf0)); // DCBA
    _mm_storeu_si128((__m128i *)&state[4], _mm_alignr_epi8(dchg, feba, 8));    // HGFE
}

static int has_sha_extensions(void) {
    enum { SSSE3 = 1u << 9, SSE41 = 1u << 19, SHA = 1u << 29 };
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || (ecx & (SSSE3 | SSE41)) != (SSSE3 | SSE41)) return 0;
    if (__get_cpuid_max(0, NULL) < 7) return 0;
    __cpuid_count(7, 0, eax, ebx, ecx, edx);
    return (ebx & SHA) != 0;
}
#elif defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA2) && (defined(__clang__) || defined(__GNUC__))
#define VMIA_ARM64_SHA2_TARGET __attribute__((target("+sha2")))
#else
#define VMIA_ARM64_SHA2_TARGET
#endif

#if defined(__ARM_FEATURE_SHA2) || defined(__linux__)
VMIA_ARM64_SHA2_TARGET static void compress_sha_arm64(uint32_t state[8], const unsigned char *blocks, size_t count) {
    uint32x4_t abcd = vld1q_u32(&state[0]);
    uint32x4_t efgh = vld1q_u32(&state[4]);
    for (size_t b = 0; b < count; ++b) {
        const unsigned char *block = blocks + 64 * b;
        uint32x4_t saved_abcd = abcd, saved_efgh = efgh, w[4];
        for (int i = 0; i < 4; ++i)
            w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16 * i)));
        for (int i = 0; i < 16; ++i) {
            uint32x4_t wk = vaddq_u32(w[i & 3], vld1q_u32(&round_constants[4 * i]));
            uint32x4_t prev = abcd;
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, prev, wk);
            if (i < 12)
                w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]),
                                           w[(i + 2) & 3], w[(i + 3) & 3]);
        }
        abcd = vaddq_u32(abcd, saved_abcd);
        efgh = vaddq_u32(efgh, saved_efgh);
    }
    vst1q_u32(&state[0], abcd);
    vst1q_u32(&state[4], efgh);
}
#endif

#if !defined(__ARM_FEATURE_SHA2) && defined(__linux__)
extern unsigned long getauxval(unsigned long) __attribute__((weak));

static int has_arm64_sha2(void) {
    enum { LINUX_AT_HWCAP = 16, LINUX_HWCAP_SHA2 = 1u << 6 };
    return getauxval ? (getauxval(LINUX_AT_HWCAP) & LINUX_HWCAP_SHA2) != 0 : 0;
}
#endif
#endif

// Compresses `count` whole blocks into the state, with the fastest way the processor has.
static void compress(uint32_t state[8], const unsigned char *blocks, size_t count) {
#if defined(__x86_64__)
    static int sha = -1; // 1 when the processor has the SHA extensions; any thread may find out
    int known = __atomic_load_n(&sha, __ATOMIC_RELAXED);
    if (known < 0) __atomic_store_n(&sha, known = has_sha_extensions(), __ATOMIC_RELAXED);
    if (known) {
        compress_sha(state, blocks, count);
        return;
    }
#elif defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
    compress_sha_arm64(state, blocks, count);
    return;
#elif defined(__aarch64__) && defined(__linux__)
    static int sha = -1;
    int known = __atomic_load_n(&sha, __ATOMIC_RELAXED);
    if (known < 0) __atomic_store_n(&sha, known = has_arm64_sha2(), __ATOMIC_RELAXED);
    if (known) {
        compress_sha_arm64(state, blocks, count);
        return;
    }
#endif
#if !(defined(__aarch64__) && defined(__ARM_FEATURE_SHA2))
    compress_portable(state, blocks, count);
#endif
}

void sha256_init(Sha256 *hash) {
    static const uint32_t initial[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(hash->state, initial, sizeof(initial));
    hash->length = 0;
    hash->used = 0;
}

void sha256_update(Sha256 *hash, const void *data, size_t size) {
    const unsigned char *bytes = data;
    hash->length += size;
    if (hash->used) { // fill the block begun before
        size_t take = 64 - hash->used < size ? 64 - hash->used : size;
        memcpy(hash->block + hash->used, bytes, take);
        hash->used += take;
        bytes += take;
        size -= take;
        if (hash->used < 64) return;
        compress(hash->state, hash->block, 1);
        hash->used = 0;
    }
    compress(hash->state, bytes, size / 64); // whole blocks straight from the data
    bytes += size / 64 * 64;
    memcpy(hash->block, bytes, size % 64);
    hash->used = size % 64;
}

void sha256_final(Sha256 *hash, unsigned char digest[SHA256_DIGEST_BYTES]) {
    uint64_t bits = hash->length * 8;
    unsigned char pad = 0x80;
    sha256_update(hash, &pad, 1);
    pad = 0;
    while (hash->used != 56) sha256_update(hash, &pad, 1);
    unsigned char length[8];
    for (int i = 0; i < 8; ++i) length[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(hash, length, sizeof(length));
    for (int i = 0; i < 8; ++i) {
        digest[4 * i] = (unsigned char)(hash->state[i] >> 24);
        digest[4 * i + 1] = (unsigned char)(hash->state[i] >> 16);
        digest[4 * i + 2] = (unsigned char)(hash->state[i] >> 8);
        digest[4 * i + 3] = (unsigned char)hash->state[i];
    }
}

void sha256(const void *data, size_t size, unsigned char digest[SHA256_DIGEST_BYTES]) {
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, data, size);
    sha256_final(&hash, digest);
}
