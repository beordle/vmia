/* malloc and free of programs with threads: a small cache of free blocks for each thread, in front of musl's heap.
 *
 * musl's heap (mallocng) has one lock. A thread that does not get it sleeps in a futex, which in WebAssembly is a call out to
 * JavaScript, so threads that allocate much at once spend most of their time there. Most blocks are small, and freed soon by
 * the thread that asked for them. Those come from its cache without a lock; an empty bin takes several blocks from the heap
 * under one lock.
 *
 * There is still one heap: a cached block is a block in use to it, and what any thread frees any other can have. What the
 * caches hold back is bounded, by BIN_BYTES for each size and thread, and goes back when the thread ends. */
#ifdef VMIA_MT_TLS
#include "meta.h"
#undef malloc
#undef free

#define CLASSES 28              /* mallocng's size classes up to 4 KiB; larger blocks are rare and go to the heap */
#define BIN_BYTES (16u << 10)
#define BIN_BLOCKS 64u
#define REFILL_BYTES (4u << 10)

typedef struct vmia_block { struct vmia_block *next; } vmia_block_t;

static _Thread_local struct {
    vmia_block_t *first;
    unsigned count;
} bins[CLASSES];

/* What a block of the class holds. A cached block has exactly this size, which is how `free` knows it. */
static inline size_t capacity(int class) { return UNIT * size_classes[class] - IB; }

static inline unsigned at_most(size_t bytes, size_t size, unsigned count) {
    return bytes / size < count ? (unsigned)(bytes / size) : count;
}

static void *refill(int class) {
    size_t size = capacity(class);
    unsigned wanted = 1 + at_most(REFILL_BYTES, size, BIN_BLOCKS / 2);
    rdlock();
    struct meta *group = ctx.active[class];
    uint32_t avail = group ? group->avail_mask : 0, taken = 0;
    for (; wanted && avail; --wanted) {
        taken |= avail & -avail;
        avail &= avail - 1;
    }
    if (taken) group->avail_mask = avail;
    int counter = ctx.mmap_counter;
    unlock();
    if (!taken) return __libc_malloc_impl(size); /* finds or makes the next group */
    void *result = enframe(group, a_ctz_32(taken), size, counter);
    while (taken &= taken - 1) {
        vmia_block_t *block = enframe(group, a_ctz_32(taken), size, counter);
        block->next = bins[class].first;
        bins[class].first = block;
        ++bins[class].count;
    }
    return result;
}

void *malloc(size_t n) {
    if (!MT || n > capacity(CLASSES - 1)) return __libc_malloc_impl(n);
    int class = size_to_class(n);
    vmia_block_t *block = bins[class].first;
    if (!block) return refill(class);
    bins[class].first = block->next;
    --bins[class].count;
    return block;
}

static void give_back(int class, unsigned keep) {
    while (bins[class].count > keep) {
        vmia_block_t *block = bins[class].first;
        bins[class].first = block->next;
        --bins[class].count;
        __libc_free(block);
    }
}

void free(void *p) {
    if (!p) return;
    if (MT) {
        size_t size = malloc_usable_size(p);
        int class = size <= capacity(CLASSES - 1) ? size_to_class(size) : CLASSES;
        if (class < CLASSES && size == capacity(class)) {
            unsigned most = 1 + at_most(BIN_BYTES, size, BIN_BLOCKS);
            if (bins[class].count >= most) give_back(class, most / 2);
            vmia_block_t *block = p;
            block->next = bins[class].first;
            bins[class].first = block;
            ++bins[class].count;
            return;
        }
    }
    __libc_free(p);
}

/* A thread's last act with memory: __pthread_exit calls this before it takes any lock, as fork takes the heap's before the
 * thread list's. */
void __vmia_thread_cache_end(void) {
    for (int class = 0; class < CLASSES; ++class) give_back(class, 0);
}
#endif
