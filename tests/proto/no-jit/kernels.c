// The compute kernels the prototype interprets (runtime/refactor/32-no-jit.md, "原型").
//
// Built twice from this one file: as the guest, an AArch64 blob at a fixed guest address that the
// interpreters run (build.sh: -nostdlib, no libc, no SIMD), and into the host program itself, so
// that the same algorithm also runs natively. Everything a kernel touches is in guest memory, passed
// in by pointer; there are no globals, so the blob needs no relocation.
#include <stddef.h>
#include <stdint.h>

#ifdef KERNELS_GUEST
#define KERNEL static __attribute__((noinline))
#else
#define KERNEL __attribute__((noinline))
#endif

// Sum of i * 3 ^ (i >> 2) for i < n: a tight loop of ALU instructions.
KERNEL uint64_t k_loop(uint64_t n) {
    uint64_t sum = 0;
    for (uint64_t i = 0; i < n; ++i)
        sum += (i * 3) ^ (i >> 2);
    return sum;
}

// Recursive fib: calls, returns, stack frames.
KERNEL uint64_t k_fib(uint64_t n) {
    return n < 2 ? n : k_fib(n - 1) + k_fib(n - 2);
}

// FNV-1a over `size` bytes, `rounds` times: byte loads, xor, multiply.
KERNEL uint64_t k_hash(const uint8_t *data, uint64_t size, uint64_t rounds) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t r = 0; r < rounds; ++r)
        for (uint64_t i = 0; i < size; ++i) {
            h ^= data[i];
            h *= 1099511628211ull;
        }
    return h;
}

// Word copy, `rounds` times: loads and stores in a loop (memcpy-like).
KERNEL uint64_t k_copy(uint64_t *dst, const uint64_t *src, uint64_t words, uint64_t rounds) {
    for (uint64_t r = 0; r < rounds; ++r) {
        uint64_t *d = dst;
        const uint64_t *s = src;
        for (uint64_t i = 0; i < words; ++i)
            *d++ = *s++ + r;
    }
    return dst[words - 1];
}

KERNEL void qsort_rec(uint32_t *a, int64_t lo, int64_t hi) {
    while (lo < hi) {
        uint32_t pivot = a[(lo + hi) >> 1];
        int64_t i = lo, j = hi;
        while (i <= j) {
            while (a[i] < pivot) ++i;
            while (a[j] > pivot) --j;
            if (i <= j) {
                uint32_t t = a[i];
                a[i] = a[j];
                a[j] = t;
                ++i;
                --j;
            }
        }
        if (j - lo < hi - i) {
            qsort_rec(a, lo, j);
            lo = i;
        } else {
            qsort_rec(a, i, hi);
            hi = j;
        }
    }
}

// Fills `a` with `n` pseudo-random words (an LCG seeded by `seed`), sorts it, and returns a checksum
// that also says whether it is sorted.
KERNEL uint64_t k_sort(uint32_t *a, uint64_t n, uint64_t seed) {
    uint64_t x = seed;
    for (uint64_t i = 0; i < n; ++i) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        a[i] = (uint32_t)(x >> 33);
    }
    qsort_rec(a, 0, (int64_t)n - 1);
    uint64_t sum = 0, sorted = 1;
    for (uint64_t i = 0; i < n; ++i) {
        sum = sum * 31 + a[i];
        if (i && a[i - 1] > a[i]) sorted = 0;
    }
    return sum ^ (sorted << 63);
}

#ifdef KERNELS_GUEST
// The guest's one entry, at the start of the blob (build.sh links .text.entry first): x0 names the
// kernel, x1..x4 are its arguments. Returns to x30, which the interpreter set to its stop address.
uint64_t guest_entry(uint64_t which, uint64_t a, uint64_t b, uint64_t c,
                     uint64_t d) {
    switch (which) {
    case 0: return k_loop(a);
    case 1: return k_fib(a);
    case 2: return k_hash((const uint8_t *)a, b, c);
    case 3: return k_copy((uint64_t *)a, (const uint64_t *)b, c, d);
    case 4: return k_sort((uint32_t *)a, b, c);
    default: return 0;
    }
}
#endif
