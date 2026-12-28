#ifndef VMIA_PAGE_POOL_H
#define VMIA_PAGE_POOL_H
/* The pages behind mmap and munmap. WebAssembly memory only grows, so a page that is unmapped and then forgotten is lost
 * until the program ends. The pool therefore remembers every free region, however many there are: the record of a region
 * is in the region's own first page. The records form a treap, ordered by address, in which each knows the largest
 * region below it. Neighbours are always merged, and the lowest region that is large enough is used first.
 *
 * Not synchronized: the caller holds a lock. The caller also defines how memory grows (vmia_pool_grow). */
#include <stddef.h>
#include <stdint.h>

#define VMIA_POOL_PAGE 4096u
#define VMIA_POOL_SLAB (4u << 20) /* growing is slow with shared memory, so it is done in steps of at least this */

typedef struct vmia_region {
    struct vmia_region *left, *right;
    size_t size;
    size_t largest; /* size of the largest region in this subtree */
} vmia_region_t;

typedef struct {
    vmia_region_t *root;
    uintptr_t fresh, fresh_end; /* grown and never used: still zero */
} vmia_pool_t;

/* Grows memory by at least `bytes`. Returns where the new part starts, or 0, and sets *got to its size. */
static uintptr_t vmia_pool_grow(size_t bytes, size_t *got);

static inline uint32_t vmia_region_priority(const vmia_region_t *r) {
    uint32_t h = (uint32_t)((uintptr_t)r / VMIA_POOL_PAGE) * 0x9E3779B1u;
    h = (h ^ (h >> 15)) * 0x85EBCA77u;
    return h ^ (h >> 13);
}

static inline size_t vmia_region_largest(const vmia_region_t *r) { return r ? r->largest : 0; }

static inline void vmia_region_update(vmia_region_t *r) {
    size_t l = vmia_region_largest(r->left), g = vmia_region_largest(r->right);
    r->largest = r->size > l ? r->size : l;
    if (g > r->largest) r->largest = g;
}

static vmia_region_t *vmia_region_join(vmia_region_t *a, vmia_region_t *b) { /* all of a is below b */
    if (!a) return b;
    if (!b) return a;
    if (vmia_region_priority(a) >= vmia_region_priority(b)) {
        a->right = vmia_region_join(a->right, b);
        vmia_region_update(a);
        return a;
    }
    b->left = vmia_region_join(a, b->left);
    vmia_region_update(b);
    return b;
}

static void vmia_region_split(vmia_region_t *t, uintptr_t at, vmia_region_t **below, vmia_region_t **above) {
    if (!t) {
        *below = *above = NULL;
    } else if ((uintptr_t)t < at) {
        vmia_region_split(t->right, at, &t->right, above);
        vmia_region_update(t);
        *below = t;
    } else {
        vmia_region_split(t->left, at, below, &t->left);
        vmia_region_update(t);
        *above = t;
    }
}

static vmia_region_t *vmia_region_take_first(vmia_region_t *t, vmia_region_t **first) {
    if (!t->left) {
        *first = t;
        return t->right;
    }
    t->left = vmia_region_take_first(t->left, first);
    vmia_region_update(t);
    return t;
}

static vmia_region_t *vmia_region_take_last(vmia_region_t *t, vmia_region_t **last) {
    if (!t->right) {
        *last = t;
        return t->left;
    }
    t->right = vmia_region_take_last(t->right, last);
    vmia_region_update(t);
    return t;
}

static void vmia_pool_free(vmia_pool_t *pool, uintptr_t addr, size_t size) {
    vmia_region_t *below, *above, *next;
    if (!size) return;
    vmia_region_split(pool->root, addr, &below, &above);
    next = above;
    while (next && next->left) next = next->left;
    if (next && addr + size == (uintptr_t)next) {
        above = vmia_region_take_first(above, &next);
        size += next->size;
    }
    vmia_region_t *last = below;
    while (last && last->right) last = last->right;
    if (last && (uintptr_t)last + last->size == addr) {
        below = vmia_region_take_last(below, &last);
        addr = (uintptr_t)last;
        size += last->size;
    }
    vmia_region_t *r = (vmia_region_t *)addr;
    r->left = r->right = NULL;
    r->size = r->largest = size;
    pool->root = vmia_region_join(vmia_region_join(below, r), above);
}

/* Takes the lowest region of at least `need` bytes out of the tree. Leaves *fit alone if there is none. */
static vmia_region_t *vmia_region_take_fit(vmia_region_t *t, size_t need, vmia_region_t **fit) {
    if (!t || t->largest < need) return t;
    if (vmia_region_largest(t->left) >= need) {
        t->left = vmia_region_take_fit(t->left, need, fit);
    } else if (t->size >= need) {
        *fit = t;
        return vmia_region_join(t->left, t->right);
    } else {
        t->right = vmia_region_take_fit(t->right, need, fit);
    }
    vmia_region_update(t);
    return t;
}

/* `need` is a multiple of VMIA_POOL_PAGE. Returns 0 when memory cannot grow. *dirty: the pages were used before. */
static uintptr_t vmia_pool_alloc(vmia_pool_t *pool, size_t need, int *dirty) {
    vmia_region_t *fit = NULL;
    pool->root = vmia_region_take_fit(pool->root, need, &fit);
    if (fit) {
        size_t rest = fit->size - need;
        vmia_pool_free(pool, (uintptr_t)fit + need, rest);
        *dirty = 1;
        return (uintptr_t)fit;
    }
    *dirty = 0;
    while (pool->fresh_end - pool->fresh < need) {
        size_t missing = need - (pool->fresh_end - pool->fresh), got = 0;
        uintptr_t base = vmia_pool_grow(missing < VMIA_POOL_SLAB ? VMIA_POOL_SLAB : missing, &got);
        if (!base && missing < VMIA_POOL_SLAB) base = vmia_pool_grow(missing, &got);
        if (!base) return 0;
        if (base != pool->fresh_end) { /* something else grew memory in between */
            vmia_pool_free(pool, pool->fresh, pool->fresh_end - pool->fresh);
            pool->fresh = base;
        }
        pool->fresh_end = base + got;
    }
    uintptr_t base = pool->fresh;
    pool->fresh += need;
    return base;
}

#endif
