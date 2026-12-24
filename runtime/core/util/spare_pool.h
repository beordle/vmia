#ifndef ELF_RUNTIME_CORE_UTIL_SPARE_POOL_H
#define ELF_RUNTIME_CORE_UTIL_SPARE_POOL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>

// Cache-line-isolated, thread-striped lock-free spare pool for large scratch structures
// that are too big for small thread/Wasm stacks but too frequent for per-call malloc/free.
// Slots live in static storage so leak checkers treat pooled spares as reachable.
#define KERNEL_SPARE_POOL(PREFIX, TYPE, COUNT, ALLOC_BYTES)                                             \
    enum { PREFIX##_SPARE_COUNT = (COUNT) };                                                            \
    static struct {                                                                                     \
        _Atomic(TYPE *) spare;                                                                          \
    } __attribute__((aligned(64))) PREFIX##_spares[PREFIX##_SPARE_COUNT];                               \
    static unsigned PREFIX##_spare_first(void) {                                                        \
        static _Atomic unsigned threads;                                                                \
        static _Thread_local unsigned first;                                                            \
        if (!first) first = 1u + atomic_fetch_add_explicit(&threads, 1u, memory_order_relaxed) %        \
                                     (unsigned)PREFIX##_SPARE_COUNT;                                    \
        return first - 1u;                                                                              \
    }                                                                                                   \
    static TYPE *PREFIX##_take(void) { /* NOLINT(bugprone-macro-parentheses) */                         \
        unsigned first = PREFIX##_spare_first();                                                        \
        for (unsigned n = 0; n < (unsigned)PREFIX##_SPARE_COUNT; ++n) {                                 \
            _Atomic(TYPE *) *slot = &PREFIX##_spares[(first + n) % (unsigned)PREFIX##_SPARE_COUNT].spare; \
            if (!atomic_load_explicit(slot, memory_order_relaxed)) continue;                            \
            TYPE *spare = atomic_exchange_explicit(slot, NULL, memory_order_acquire); /* NOLINT(bugprone-macro-parentheses) */ \
            if (spare) return spare;                                                                    \
        }                                                                                               \
        return malloc(ALLOC_BYTES);                                                                     \
    }                                                                                                   \
    static void PREFIX##_give(TYPE *item) { /* NOLINT(bugprone-macro-parentheses) */                    \
        if (!item) return;                                                                              \
        unsigned first = PREFIX##_spare_first();                                                        \
        for (unsigned n = 0; n < (unsigned)PREFIX##_SPARE_COUNT; ++n) {                                 \
            TYPE *empty = NULL; /* NOLINT(bugprone-macro-parentheses) */                                \
            if (atomic_compare_exchange_strong_explicit(                                                \
                    &PREFIX##_spares[(first + n) % (unsigned)PREFIX##_SPARE_COUNT].spare, &empty, item, \
                    memory_order_release, memory_order_relaxed))                                        \
                return;                                                                                 \
        }                                                                                               \
        free(item);                                                                                     \
    }

#endif
