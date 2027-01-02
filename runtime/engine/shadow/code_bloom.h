#pragma once
// Architecture- and platform-independent lock-free 1 MiB bloom filter tracking guest address
// ranges that may hold translated code, write-watched code pages, or shared-translation mappings.
//
// Invariant: any thread that is about to translate guest code, arm a private write watch, or
// register a shared-code mapping marks its range with release semantics before releasing the
// guest-memory read lock (or before dropping the engine lock). Any exec_invalidate caller holds
// the guest-memory write lock and queries with acquire semantics; if no overlapping 1 MiB bucket
// is marked (and no dual-mapped shared-code watch is active), the range cannot contain translated
// code or private watches and invalidation returns without taking the global engine lock.

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    SHADOW_CODE_BLOOM_SHIFT = 20, // 1 MiB per bit
    SHADOW_CODE_BLOOM_BITS = 16384, // 16 GiB wrap-around
    SHADOW_CODE_BLOOM_WORDS = SHADOW_CODE_BLOOM_BITS / 64,
};

typedef struct {
    _Atomic uint64_t words[SHADOW_CODE_BLOOM_WORDS];
} ShadowCodeBloom;

static inline void shadow_code_bloom_mark_addr(ShadowCodeBloom *b, uint64_t addr) {
    size_t bit = (size_t)((addr >> SHADOW_CODE_BLOOM_SHIFT) & (SHADOW_CODE_BLOOM_BITS - 1));
    uint64_t mask = UINT64_C(1) << (bit & 63);
    if (!(atomic_load_explicit(&b->words[bit >> 6], memory_order_relaxed) & mask))
        atomic_fetch_or_explicit(&b->words[bit >> 6], mask, memory_order_release);
}

static inline void shadow_code_bloom_mark_range(ShadowCodeBloom *b, uint64_t start, uint64_t size) {
    if (!size) return;
    uint64_t last = size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1;
    uint64_t r0 = start >> SHADOW_CODE_BLOOM_SHIFT;
    uint64_t r1 = last >> SHADOW_CODE_BLOOM_SHIFT;
    if (r1 - r0 >= SHADOW_CODE_BLOOM_BITS) {
        for (size_t i = 0; i < SHADOW_CODE_BLOOM_WORDS; ++i)
            atomic_store_explicit(&b->words[i], UINT64_MAX, memory_order_release);
        return;
    }
    for (uint64_t r = r0; r <= r1; ++r) {
        size_t bit = (size_t)(r & (SHADOW_CODE_BLOOM_BITS - 1));
        uint64_t mask = UINT64_C(1) << (bit & 63);
        if (!(atomic_load_explicit(&b->words[bit >> 6], memory_order_relaxed) & mask))
            atomic_fetch_or_explicit(&b->words[bit >> 6], mask, memory_order_release);
    }
}

static inline void shadow_code_bloom_clear(ShadowCodeBloom *b) {
    for (size_t i = 0; i < SHADOW_CODE_BLOOM_WORDS; ++i)
        atomic_store_explicit(&b->words[i], 0, memory_order_relaxed);
}

static inline void shadow_code_bloom_copy(ShadowCodeBloom *dst, const ShadowCodeBloom *src) {
    for (size_t i = 0; i < SHADOW_CODE_BLOOM_WORDS; ++i) {
        uint64_t w = atomic_load_explicit(&src->words[i], memory_order_acquire);
        if (w) atomic_fetch_or_explicit(&dst->words[i], w, memory_order_release);
    }
}

static inline int shadow_code_bloom_may_contain_inclusive(const ShadowCodeBloom *b, uint64_t first, uint64_t last) {
    uint64_t r0 = first >> SHADOW_CODE_BLOOM_SHIFT;
    uint64_t r1 = last >> SHADOW_CODE_BLOOM_SHIFT;
    if (r1 - r0 >= SHADOW_CODE_BLOOM_BITS) return 1;
    for (uint64_t r = r0; r <= r1; ++r) {
        size_t bit = (size_t)(r & (SHADOW_CODE_BLOOM_BITS - 1));
        if (atomic_load_explicit(&b->words[bit >> 6], memory_order_acquire) & (UINT64_C(1) << (bit & 63)))
            return 1;
    }
    return 0;
}

static inline int shadow_code_bloom_may_contain(const ShadowCodeBloom *b, uint64_t start, size_t size) {
    if (!size) return 0;
    uint64_t last = size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1;
    return shadow_code_bloom_may_contain_inclusive(b, start, last);
}
