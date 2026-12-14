#ifndef ELF_RUNTIME_CORE_SLOT_POOL_H
#define ELF_RUNTIME_CORE_SLOT_POOL_H

// Pointer-free, zeroed-is-empty slot allocator and active-set iterator for tables in
// KernelInstanceShared (core/instance/instance.h).
//
// - Indices returned to callers are 1-based (1..capacity), with 0 meaning "none" / full.
// - Never touches slots >= pool->used, so large virtual reservations stay demand-paged on
//   Linux/macOS and never fault in unused pages.
// - Allocation and release are O(1) via an intrusive freelist kept alongside the bitmap, so
//   callers may zero their own element structs without corrupting pool links.
// - Iteration visits only live slots via a 64-bit active bitmap up to pool->used, eliminating
//   full-table linear scans over empty capacity.

#include <stdint.h>

#define KERNEL_SLOT_BITMAP_WORDS(capacity) ((((uint32_t)(capacity)) + 63u) / 64u)

typedef struct {
    uint32_t used;      // high-water mark of 0-based slots ever allocated (0..capacity)
    uint32_t active;    // count of currently live slots
    uint32_t free_head; // 1-based head of free list (0 = empty)
} KernelSlotPool;

// Convenience helper for embedding a fixed-capacity pool's metadata in a shared table struct.
#define KERNEL_SLOT_POOL_STORAGE(name, capacity) \
    KernelSlotPool name;                         \
    uint32_t name##_free_next[capacity];         \
    uint64_t name##_active_bits[KERNEL_SLOT_BITMAP_WORDS(capacity)]

static inline uint32_t kernel_slot_ctz64(uint64_t word) {
    return (uint32_t)__builtin_ctzll(word);
}

static inline int kernel_slot_pool_is_active(const KernelSlotPool *pool, const uint64_t *active_bits,
                                             uint32_t id) {
    if (!id || id > pool->used) return 0;
    uint32_t slot = id - 1u;
    return (active_bits[slot >> 6] & (UINT64_C(1) << (slot & 63u))) != 0;
}

// Allocates a slot and returns its 1-based id (1..capacity), or 0 if full.
static inline uint32_t kernel_slot_pool_alloc(KernelSlotPool *pool, uint32_t *free_next,
                                              uint64_t *active_bits, uint32_t capacity) {
    uint32_t slot;
    if (pool->free_head) {
        slot = pool->free_head - 1u;
        pool->free_head = free_next[slot];
        free_next[slot] = 0;
    } else if (pool->used < capacity) {
        slot = pool->used++;
    } else {
        return 0;
    }
    active_bits[slot >> 6] |= UINT64_C(1) << (slot & 63u);
    ++pool->active;
    return slot + 1u;
}

// Releases a 1-based slot id. Ignores invalid or already-free ids.
static inline int kernel_slot_pool_free(KernelSlotPool *pool, uint32_t *free_next,
                                        uint64_t *active_bits, uint32_t id) {
    if (!kernel_slot_pool_is_active(pool, active_bits, id)) return 0;
    uint32_t slot = id - 1u;
    active_bits[slot >> 6] &= ~(UINT64_C(1) << (slot & 63u));
    --pool->active;
    free_next[slot] = pool->free_head;
    pool->free_head = id;
    return 1;
}

// Returns the next active 1-based slot id strictly greater than `prev_id` (pass 0 to start),
// or 0 when no more active slots exist.
static inline uint32_t kernel_slot_pool_next_active(const KernelSlotPool *pool,
                                                    const uint64_t *active_bits,
                                                    uint32_t prev_id) {
    if (!pool->active || prev_id >= pool->used) return 0;
    uint32_t start = prev_id; // 0-based index to begin searching at
    uint32_t word_index = start >> 6;
    uint32_t word_limit = KERNEL_SLOT_BITMAP_WORDS(pool->used);
    uint64_t mask = ~UINT64_C(0) << (start & 63u);
    for (; word_index < word_limit; ++word_index, mask = ~UINT64_C(0)) {
        uint64_t bits = active_bits[word_index] & mask;
        if (!bits) continue;
        uint32_t slot = (word_index << 6) + kernel_slot_ctz64(bits);
        return slot < pool->used ? slot + 1u : 0;
    }
    return 0;
}

#define KERNEL_SLOT_POOL_ALLOC(owner, field, cap) \
    kernel_slot_pool_alloc(&(owner)->field, (owner)->field##_free_next, (owner)->field##_active_bits, (cap))

#define KERNEL_SLOT_POOL_FREE(owner, field, id) \
    kernel_slot_pool_free(&(owner)->field, (owner)->field##_free_next, (owner)->field##_active_bits, (id))

#define KERNEL_SLOT_POOL_IS_ACTIVE(owner, field, id) \
    kernel_slot_pool_is_active(&(owner)->field, (owner)->field##_active_bits, (id))

// var is the name the loop declares, which cannot be parenthesized.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define KERNEL_SLOT_POOL_FOR_EACH(owner, field, var)                                       \
    for (uint32_t var = kernel_slot_pool_next_active(&(owner)->field, (owner)->field##_active_bits, 0); \
         var;                                                                              \
         var = kernel_slot_pool_next_active(&(owner)->field, (owner)->field##_active_bits, var))
// NOLINTEND(bugprone-macro-parentheses)

#endif
