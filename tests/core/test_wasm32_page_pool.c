// The pages behind mmap in wasm32 guests (runtime/guest/wasm32/musl-arch/vmia_page_pool.h): random use checked against
// a map of every page, and that memory which was given back is used again however scattered it is.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../runtime/guest/wasm32/musl-arch/vmia_page_pool.h"

#define PAGES (1u << 16)
static unsigned char *arena;
static size_t grown, limit;

static uintptr_t vmia_pool_grow(size_t bytes, size_t *got) {
    size_t size = (bytes + 65535u) & ~(size_t)65535u;
    if (grown + size > limit) return 0;
    uintptr_t at = (uintptr_t)arena + grown;
    grown += size;
    *got = size;
    return at;
}

static size_t check(const vmia_region_t *r, uintptr_t *end) { // free bytes; ordered, merged, and `largest` true
    if (!r) return 0;
    size_t bytes = check(r->left, end), largest = r->size;
    assert(!*end || *end < (uintptr_t)r);
    *end = (uintptr_t)r + r->size;
    bytes += r->size + check(r->right, end);
    if (r->left && r->left->largest > largest) largest = r->left->largest;
    if (r->right && r->right->largest > largest) largest = r->right->largest;
    assert(largest == r->largest);
    return bytes;
}

static void reset(vmia_pool_t *pool, size_t bytes) {
    memset(pool, 0, sizeof *pool);
    memset(arena, 0, grown);
    grown = 65536;
    limit = bytes;
}

static void random_use(unsigned seed) {
    static unsigned char used[PAGES];
    static struct { uintptr_t at; size_t size; } held[4000];
    size_t count = 0, live = 0, outside = 65536;
    vmia_pool_t pool;
    reset(&pool, (size_t)PAGES * 4096);
    memset(used, 0, sizeof used);
    srand(seed);
    for (int step = 0; step < 60000; ++step) {
        if (step % 5000 == 4999 && grown + 65536 <= limit) grown += 65536, outside += 65536; // someone else grows
        if (count < 4000 && rand() % 100 < (step / 10000 % 2 ? 35 : 60)) {
            size_t n = rand() % 50 ? 1 + rand() % 16 : 1 + rand() % 2000;
            int dirty;
            uintptr_t at = vmia_pool_alloc(&pool, n * 4096, &dirty);
            if (!at) continue;
            size_t page = (at - (uintptr_t)arena) / 4096;
            assert(at % 4096 == 0 && page + n <= grown / 4096);
            for (size_t i = 0; i < n; ++i) assert(!used[page + i]), used[page + i] = 1;
            if (!dirty) for (size_t i = 0; i < n * 4096; i += 8) assert(!*(uint64_t *)(at + i));
            memset((void *)at, 0xA5, n * 4096);
            held[count].at = at, held[count++].size = n * 4096, live += n * 4096;
        } else if (count) {
            size_t k = rand() % count;
            memset(used + (held[k].at - (uintptr_t)arena) / 4096, 0, held[k].size / 4096);
            live -= held[k].size;
            vmia_pool_free(&pool, held[k].at, held[k].size);
            held[k] = held[--count];
        }
        if (step % 500 == 0) {
            uintptr_t end = 0;
            assert(check(pool.root, &end) + (pool.fresh_end - pool.fresh) + live + outside == grown);
        }
    }
}

int main(void) {
    arena = aligned_alloc(65536, (size_t)PAGES * 4096);
    memset(arena, 0, (size_t)PAGES * 4096);
    for (unsigned seed = 1; seed <= 4; ++seed) random_use(seed);

    // Every other one of 20000 pages is given back, and then all of them: nothing may be lost.
    vmia_pool_t pool;
    static uintptr_t at[20000];
    int dirty;
    reset(&pool, (size_t)PAGES * 4096);
    for (int i = 0; i < 20000; ++i) at[i] = vmia_pool_alloc(&pool, 4096, &dirty);
    size_t before = grown;
    for (int i = 0; i < 20000; i += 2) vmia_pool_free(&pool, at[i], 4096);
    for (int i = 0; i < 20000; i += 2) at[i] = vmia_pool_alloc(&pool, 4096, &dirty), assert(dirty);
    assert(grown == before);
    for (int i = 0; i < 20000; ++i) vmia_pool_free(&pool, at[i], 4096);
    assert(pool.root && !pool.root->left && !pool.root->right && pool.root->size == 20000 * 4096u);
    puts("wasm32 page pool: ok");
    free(arena);
}
