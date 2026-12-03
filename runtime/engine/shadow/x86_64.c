// The host-independent part of the x86-64 shadow engine (engine/shadow/x86_64.h): code banks,
// blocks, lookup, direct-branch linking, write watches, invalidation and traps. Ahead-of-time
// translation is in x86_64_image.c.

#include "x86_64_internal.h"
#include "../../abi/guest_abi.h"
#include "../../core/clock.h"
#include "../../core/exec_hooks.h"
#include "../../core/host_sync.h"

#include <cpuid.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    X86_BLOCK_BUCKETS = 1u << 16,    // 65536 hash buckets for exact block lookup
    X86_WATCH_BUCKETS = 1u << 12,    // 4096 hash buckets for write-watched guest code pages
};

enum { SHARED_NONE, SHARED_ARMED, SHARED_DROPPED };

typedef struct X86Block {
    uint64_t guest_rip;
    size_t guest_bytes;
    uintptr_t shadow_pc; // the entry; the block's code starts X86_BLOCK_HEADER_BYTES before it
    size_t code_bytes;   // its header included
    int immutable;
    // A block that is only run this once, by the thread it was translated for: its page could
    // not be watched (translate), so the engine neither keeps nor links it.
    int transient;
    // How it was translated: at run time (0), or as a position-independent block of an image
    // (X86Image), with RIP-relative operands kept (1) or rewritten (2).
    int image_form;
    struct X86Block *next_bucket;
    struct X86Block *next_all;
} X86Block;

// An image's blocks and links (x86_shadow_add_image). Its blocks become X86Blocks when the engine
// first looks for them (find_block). Once a change of guest memory touches the image,
// it is dead: its links into what changed are undone, and its blocks are no longer handed out.
typedef struct LoadedImage {
    X86Image image;
    int dead;
    struct LoadedImage *next;
} LoadedImage;

// A direct branch linked to a block, and how to undo it.
typedef struct DirectPatch {
    uintptr_t patch_site;
    int32_t orig_rel32;
    uint64_t target_rip;
    size_t target_bytes;
    struct DirectPatch *next;
} DirectPatch;

typedef struct WatchPage {
    uint64_t page;
    struct WatchPage *next;
} WatchPage;

// The lookup table (shadow_abi.h): the header of a block for each entry, or of no block.
static uintptr_t x86_shadow_table[X86_TABLE_SIZE];
static const uint64_t empty_header[2] = {X86_TABLE_EMPTY_KEY, 0};

static struct {
    X86ShadowHost host;
    KernelMutex lock;
    KernelCond changed; // x86_shadow_wait_locked
    uint64_t xsave_mask; // the guest vector state threads keep (guest_vector_state)

    unsigned char *banks[X86_MAX_BANKS];
    size_t bank_used[X86_MAX_BANKS];
    size_t bank_cells[X86_MAX_BANKS]; // bytes of cells at the bank's end
    // How much of each bank is committed: bytes from its start, and bytes before its end.
    size_t bank_committed_low[X86_MAX_BANKS];
    size_t bank_committed_high[X86_MAX_BANKS];
    uint64_t bank_home[X86_MAX_BANKS];
    int bank_guest_relative[X86_MAX_BANKS];
    size_t bank_count;
    // How many banks there may be, and how much code each may hold: X86_MAX_BANKS and all of a
    // bank, unless a test asks for less (ELFRUN_SHADOW_BANKS, x86_shadow_init) to run out soon.
    size_t bank_limit;
    size_t bank_code_limit;
    // Banks opened for code translated at run time, which the engine empties for reuse when every
    // bank is full (recycle_locked), and those it is emptying now, which take no code meanwhile.
    unsigned char bank_runtime[X86_MAX_BANKS];
    unsigned char bank_retired[X86_MAX_BANKS];

    // Reuse of code space. Threads leave the engine for translated code with the epoch they
    // may run code of (X86ThreadState.epoch, .running, set under the lock); retiring code
    // advances the epoch, and its space is reused once no thread runs code of an epoch that saw it.
    X86ThreadState *threads; // every thread that ran translated code, until x86_shadow_thread_exit
    uint64_t epoch;
    uint64_t retired_epoch; // the last epoch whose code was retired, 0 for none
    int recycling;
    KernelMutex pause_lock; // what a thread that waits for others sleeps on
    KernelCond pause;

    X86Block *buckets[X86_BLOCK_BUCKETS];
    X86Block *all_blocks;
    DirectPatch *patches;
    WatchPage *watch[X86_WATCH_BUCKETS];
    size_t watched_count;
    // Pages made writable again after a watch: a write another thread made at the same time
    // faulted too, and is retried (x86_shadow_write_fault), however long ago that was. A new
    // watch or a change of the page (invalidate_range_locked) takes a page out.
    WatchPage *released[X86_WATCH_BUCKETS];
    size_t released_count;
    // What translate hands out for a block it does not keep (X86Block.transient).
    X86Block transient;
    // Shared code: blocks translated from a shared executable mapping, which another mapping of
    // the same object may write at another address (a dual-mapped JIT writes through an RW view
    // and runs an RX one). The engine does not know which mappings share an object, so while it
    // holds such blocks (SHARED_ARMED) every writable shared mapping is write-protected, and a
    // write to one, or any change of guest memory, drops all of shared code (drop_shared_locked).
    // `shared` holds the shared mappings as they were when it was armed; after a write dropped it
    // (SHARED_DROPPED) it still tells a write another thread made at the same time to retry.
    GuestRegion *shared;
    size_t shared_count;
    int shared_state;
    uint64_t min_block_rip;
    uint64_t max_block_end;
    LoadedImage *images;

    X86ShadowStats stats;
} engine;

// The engine's records come from the heap; metadata_bytes counts what they hold.
static void *new_record(size_t size) {
    void *record = malloc(size);
    if (record) engine.stats.metadata_bytes += size;
    return record;
}

static void free_record(void *record, size_t size) {
    free(record);
    engine.stats.metadata_bytes -= size;
}

static inline size_t block_bucket(uint64_t guest_rip) {
    return (size_t)((guest_rip ^ (guest_rip >> 11) ^ (guest_rip >> 23)) & (X86_BLOCK_BUCKETS - 1));
}

static inline size_t watch_bucket(uint64_t page) {
    return (size_t)(((page >> 12) ^ (page >> 24)) & (X86_WATCH_BUCKETS - 1));
}

unsigned char *x86_shadow_writable(void *address, size_t size) { return engine.host.writable_code(address, size); }

// The stubs at the start of a bank: `jmp [rip + 0]` followed by the trampoline's address.
static void write_header(unsigned char *bank) {
    const uintptr_t targets[X86_STUB_COUNT] = {
        [X86_STUB_INDIRECT] = (uintptr_t)x86_64_shadow_dispatch_indirect,
        [X86_STUB_DIRECT] = (uintptr_t)x86_64_shadow_direct_trampoline,
        [X86_STUB_SYSCALL] = (uintptr_t)x86_64_shadow_syscall_trampoline,
        [X86_STUB_TRAP] = (uintptr_t)x86_64_shadow_trap_trampoline,
    };
    _Static_assert(X86_BANK_TABLE_SLOT + 8 <= X86_BANK_HEADER_BYTES, "bank header");
    bank = x86_shadow_writable(bank, X86_BANK_HEADER_BYTES);
    for (size_t i = 0; i < X86_STUB_COUNT; ++i) {
        unsigned char *stub = bank + i * X86_STUB_BYTES;
        static const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        memcpy(stub, jump, sizeof(jump));
        memcpy(stub + 6, &targets[i], 8);
        stub[14] = stub[15] = 0xcc;
    }
    const uintptr_t table = (uintptr_t)x86_shadow_table;
    memcpy(bank + X86_BANK_TABLE_SLOT, &table, sizeof(table));
    const uint64_t empty = X86_TABLE_EMPTY_KEY;
    memcpy(bank + X86_BANK_EMPTY_HEADER, &empty, sizeof(empty));
}

void x86_shadow_empty_cells(unsigned char *bank, size_t from, size_t to) {
    const uintptr_t empty = (uintptr_t)bank + X86_BANK_EMPTY_HEADER;
    for (size_t at = from; at < to; at += 8) memcpy(bank + at, &empty, sizeof(empty));
}

static size_t round_up_step(size_t bytes) {
    return (bytes + X86_CODE_COMMIT_STEP - 1) & ~(size_t)(X86_CODE_COMMIT_STEP - 1);
}

// Bytes of bank `index` committed (its two parts never overlap: X86_BANK_CELL_GAP).
static size_t bank_committed(size_t index) {
    return engine.bank_committed_low[index] + engine.bank_committed_high[index];
}

int x86_shadow_commit(unsigned char *bank, size_t *committed_low, size_t *committed_high, size_t code, size_t cells) {
    size_t low = round_up_step(code), high = round_up_step(cells);
    if (low > *committed_low) {
        if (engine.host.commit_code(bank + *committed_low, low - *committed_low, 0)) return -1;
        *committed_low = low;
    }
    if (high > *committed_high) {
        if (engine.host.commit_code(bank + X86_BANK_BYTES - high, high - *committed_high, 1)) return -1;
        *committed_high = high;
    }
    return 0;
}

// x86_shadow_commit for bank `index`.
static int bank_commit(size_t index, size_t code, size_t cells) {
    size_t before = bank_committed(index);
    int error = x86_shadow_commit(engine.banks[index], &engine.bank_committed_low[index],
                                  &engine.bank_committed_high[index], code, cells);
    engine.stats.bank_bytes_committed += bank_committed(index) - before;
    return error;
}

static int bank_fits(size_t index, size_t code, size_t cells) {
    return x86_shadow_fits(engine.bank_used[index], engine.bank_cells[index], code, cells) &&
           engine.bank_used[index] + code <= engine.bank_code_limit;
}

static uintptr_t stub(const unsigned char *bank, size_t which) { return (uintptr_t)bank + which * X86_STUB_BYTES; }

long x86_shadow_adopt_bank(const X86BankUse *use) {
    if (engine.bank_count >= X86_MAX_BANKS || use->code_bytes < X86_BANK_HEADER_BYTES || use->cell_bytes % 8 ||
        use->code_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP ||
        use->cell_bytes > X86_BANK_BYTES - X86_BANK_CELL_GAP - use->code_bytes)
        return -1;
    size_t index = engine.bank_count;
    size_t low = 0, high = 0;
    if (x86_shadow_commit(use->base, &low, &high, use->code_bytes, use->cell_bytes)) return -1;
    engine.banks[index] = use->base;
    engine.bank_committed_low[index] = low;
    engine.bank_committed_high[index] = high;
    engine.stats.bank_bytes_reserved += X86_BANK_BYTES;
    engine.stats.bank_bytes_committed += bank_committed(index);
    write_header(use->base);
    x86_shadow_empty_cells(use->base, X86_BANK_BYTES - use->cell_bytes, X86_BANK_BYTES);
    engine.bank_used[index] = use->code_bytes;
    engine.bank_cells[index] = use->cell_bytes;
    engine.bank_home[index] = use->home;
    engine.bank_guest_relative[index] = use->guest_relative;
    // Published after the bank: x86_shadow_steer reads the banks without the lock.
    __atomic_store_n(&engine.bank_count, index + 1, __ATOMIC_RELEASE);
    engine.stats.shadow_bytes_used += use->code_bytes + use->cell_bytes;
    return (long)index;
}

size_t x86_shadow_bank_count(void) { return engine.bank_count; }

int x86_shadow_image_bank_free(void) {
    // Images are not worth the last banks, which code translated at run time needs.
    size_t runtime = engine.bank_limit == X86_MAX_BANKS ? X86_RUNTIME_BANKS : 2;
    return engine.bank_count + runtime < engine.bank_limit;
}


void *x86_shadow_allocate_bank(uintptr_t hint_addr) {
    void *mem = NULL;
    // Prefer a bank within +-1 GiB of the guest code, so RIP-relative operands keep a disp32.
    if (hint_addr) {
        uintptr_t base = (hint_addr + (64u << 20)) & ~(uintptr_t)((1u << 20) - 1);
        for (int tries = 0; tries < 8 && !mem; ++tries) {
            uintptr_t cand = base + (uintptr_t)tries * (128u << 20);
            if (cand < UINT64_C(0x00007fff00000000)) mem = engine.host.allocate_code(cand, X86_BANK_BYTES);
        }
    }
    return mem ? mem : engine.host.allocate_code(0, X86_BANK_BYTES);
}

// Adds `mem`, from allocate_code, as a new, empty bank for code translated at run time, whose home
// is `home`; gives it back when it cannot. Returns its index, or -1.
static long adopt_runtime_bank(void *mem, uintptr_t home) {
    long index = x86_shadow_adopt_bank(&(X86BankUse){.base = mem, .code_bytes = X86_BANK_HEADER_BYTES, .home = home});
    if (index >= 0) engine.bank_runtime[index] = 1;
    else if (engine.host.release_code) engine.host.release_code(mem, X86_BANK_BYTES);
    return index;
}

// Adds a new, empty bank whose home is `hint`, preferably near it. Returns its index, or -1.
static long open_bank(uintptr_t hint_addr) {
    if (engine.bank_count >= engine.bank_limit) return -1;
    void *mem = x86_shadow_allocate_bank(hint_addr);
    if (!mem) return -1;
    return adopt_runtime_bank(mem, hint_addr);
}

// The bank for a block at guest_rip: the newest of the banks whose home is nearest it, or, when
// that one has no room, a new bank with the same home next to it, within reach of a `jmp rel32`;
// when no bank can be opened, the nearest one with room. -1 when there is none: the banks are full
// (recycle_locked). Banks being emptied for reuse take nothing.
static long bank_for(uint64_t guest_rip) {
    long best = -1, roomy = -1;
    uint64_t best_distance = 0, roomy_distance = 0;
    for (size_t i = 0; i < engine.bank_count; ++i) {
        if (engine.bank_retired[i]) continue;
        uint64_t home = engine.bank_home[i];
        uint64_t distance = guest_rip > home ? guest_rip - home : home - guest_rip;
        if (best < 0 || distance <= best_distance) {
            best = (long)i;
            best_distance = distance;
        }
        if (bank_fits(i, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS) && (roomy < 0 || distance <= roomy_distance)) {
            roomy = (long)i;
            roomy_distance = distance;
        }
    }
    if (best >= 0 && roomy == best) return best;
    long opened = -1;
    if (best < 0) {
        opened = open_bank((uintptr_t)guest_rip);
    } else if (engine.bank_count < engine.bank_limit) {
        uintptr_t full = (uintptr_t)engine.banks[best], home = engine.bank_home[best];
        void *mem = engine.host.allocate_code(full + X86_BANK_BYTES, X86_BANK_BYTES);
        if (!mem && full >= X86_BANK_BYTES) mem = engine.host.allocate_code(full - X86_BANK_BYTES, X86_BANK_BYTES);
        opened = mem ? adopt_runtime_bank(mem, home) : open_bank(home);
    }
    return opened >= 0 ? opened : roomy;
}

static X86Block *record_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes,
                              int immutable);

// The image block at guest_rip, which is in the image, or NULL.
static const X86ImageBlock *image_block(const X86Image *image, uint64_t guest_rip) {
    uint64_t offset = guest_rip - image->start;
    size_t low = 0, high = image->block_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (image->blocks[middle].guest_offset < offset) low = middle + 1;
        else high = middle;
    }
    return low < image->block_count && image->blocks[low].guest_offset == offset ? &image->blocks[low] : NULL;
}

// Records an image's block.
static X86Block *record_image_block(const X86Image *image, const X86ImageBlock *block) {
    X86Block *b = record_block(image->start + block->guest_offset, block->guest_bytes,
                               (uintptr_t)image->bank + block->code_offset + X86_BLOCK_HEADER_BYTES,
                               block->code_bytes, 1);
    if (b) b->image_form = image->far_rip_relative ? 2 : 1;
    return b;
}

// The block at guest_rip: recorded, or in a live image (and recorded now). NULL when there is none.
static X86Block *find_block(uint64_t guest_rip) {
    for (X86Block *b = engine.buckets[block_bucket(guest_rip)]; b; b = b->next_bucket)
        if (b->guest_rip == guest_rip) return b;
    for (const LoadedImage *loaded = engine.images; loaded; loaded = loaded->next) {
        const X86Image *image = &loaded->image;
        if (loaded->dead || guest_rip < image->start || guest_rip >= image->end) continue;
        const X86ImageBlock *block = image_block(image, guest_rip);
        if (block) return record_image_block(image, block);
    }
    return NULL;
}

int x86_shadow_add_image(const X86Image *image) {
    LoadedImage *loaded = new_record(sizeof(*loaded));
    if (!loaded) return -1;
    *loaded = (LoadedImage){.image = *image, .next = engine.images};
    engine.images = loaded;
    // invalidate_range_locked looks at images on its own, but at blocks only in this range.
    if (engine.min_block_rip == 0 || image->start < engine.min_block_rip) engine.min_block_rip = image->start;
    if (image->end > engine.max_block_end) engine.max_block_end = image->end;
    return 0;
}

// Makes the images that [start, end) touches dead: undoes their links into it and empties the
// headers of their blocks in it, so that no cell reaches them.
static void invalidate_images_locked(uint64_t start, uint64_t end) {
    for (LoadedImage *loaded = engine.images; loaded; loaded = loaded->next) {
        const X86Image *image = &loaded->image;
        if (start >= image->end || end <= image->start) continue;
        loaded->dead = 1;
        for (size_t i = 0; i < image->patch_count; ++i) {
            const X86ImagePatch *p = &image->patches[i];
            uint64_t target = image->start + p->target_offset;
            if (target < end && target + p->target_bytes > start)
                memcpy(x86_shadow_writable(image->bank + p->site_offset + 1, 4), &p->orig_rel32, 4);
        }
        for (size_t i = 0; i < image->block_count; ++i) {
            const X86ImageBlock *b = &image->blocks[i];
            uint64_t rip = image->start + b->guest_offset;
            if (rip < end && rip + b->guest_bytes > start)
                __atomic_store_n((uint64_t *)x86_shadow_writable(image->bank + b->code_offset, 8),
                                 (uint64_t)X86_TABLE_EMPTY_KEY, __ATOMIC_RELEASE);
        }
    }
}

// Drops every image (execve).
static void forget_images_locked(void) {
    while (engine.images) {
        LoadedImage *loaded = engine.images;
        engine.images = loaded->next;
        loaded->image.release(loaded->image.owner);
        free_record(loaded, sizeof(*loaded));
    }
}

// An entry is the block's header, which translated code checks the key in (shadow_abi.h): one
// 8-byte store, which every thread sees whole.
static void publish_table_slot(uint64_t guest_rip, uintptr_t shadow_pc) {
    __atomic_store_n(&x86_shadow_table[x86_table_index(guest_rip)], shadow_pc - X86_BLOCK_HEADER_BYTES,
                     __ATOMIC_RELEASE);
}

// Empties the block's entry, if it is the block's.
static void evict_table_slot(uint64_t guest_rip, uintptr_t shadow_pc) {
    uintptr_t header = shadow_pc - X86_BLOCK_HEADER_BYTES;
    __atomic_compare_exchange_n(&x86_shadow_table[x86_table_index(guest_rip)], &header, (uintptr_t)empty_header, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void clear_table(void) {
    for (size_t i = 0; i < X86_TABLE_SIZE; ++i)
        __atomic_store_n(&x86_shadow_table[i], (uintptr_t)empty_header, __ATOMIC_RELAXED);
}

// Sets of pages (the watched ones, the released ones): a hash of WatchPage records.
static WatchPage **page_slot(WatchPage **set, uint64_t page) {
    WatchPage **slot = &set[watch_bucket(page)];
    while (*slot && (*slot)->page != page) slot = &(*slot)->next;
    return slot;
}

// 1 when the page was not in the set and is now, 0 when it was, -1 without memory.
static int page_add(WatchPage **set, size_t *count, uint64_t page) {
    WatchPage **slot = page_slot(set, page);
    if (*slot) return 0;
    WatchPage *w = new_record(sizeof(*w));
    if (!w) return -1;
    w->page = page;
    w->next = NULL;
    *slot = w;
    ++*count;
    return 1;
}

// Whether the page was in the set.
static int page_remove(WatchPage **set, size_t *count, uint64_t page) {
    WatchPage **slot = page_slot(set, page);
    WatchPage *victim = *slot;
    if (!victim) return 0;
    *slot = victim->next;
    free_record(victim, sizeof(*victim));
    --*count;
    return 1;
}

// Takes the pages of [start, end) out of the set, in O(its size), calling `each` (when not NULL)
// for each.
static void page_remove_range(WatchPage **set, size_t *count, uint64_t start, uint64_t end, void (*each)(uint64_t)) {
    if (!*count || end <= start) return;
    uint64_t p0 = start & ~(uint64_t)(X86_PAGE_SIZE - 1), p1 = (end - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
    for (size_t b = 0; b < X86_WATCH_BUCKETS; ++b) {
        WatchPage **slot = &set[b];
        while (*slot) {
            WatchPage *w = *slot;
            if (w->page >= p0 && w->page <= p1) {
                if (each) each(w->page);
                *slot = w->next;
                free_record(w, sizeof(*w));
                --*count;
            } else {
                slot = &w->next;
            }
        }
    }
}

static void page_remove_all(WatchPage **set, size_t *count) { page_remove_range(set, count, 0, UINT64_MAX, NULL); }

// Watches a page for writes: 1 when it is watched now and was not, 0 when it was already, -1 when
// it cannot be (no memory for the record, or the host could not make the page read-only).
static int watch_page_locked(uint64_t page) {
    page_remove(engine.released, &engine.released_count, page);
    int added = page_add(engine.watch, &engine.watched_count, page);
    if (added > 0 && engine.host.protect_page(page, 0)) {
        page_remove(engine.watch, &engine.watched_count, page);
        if (engine.host.trace)
            fprintf(stderr, "elfrun-x86-shadow: cannot watch page %#llx for writes\n", (unsigned long long)page);
        return -1;
    }
    return added;
}

static int unwatch_page_locked(uint64_t page) { return page_remove(engine.watch, &engine.watched_count, page); }

// Whether guest_rip is in executable guest memory, and how much of it follows.
static int exec_region(uint64_t guest_rip, size_t *avail_bytes, unsigned *perms_out) {
    const GuestMemory *mem = engine.host.memory;
    for (size_t i = 0; i < mem->region_count; ++i) {
        GuestRegion r = mem->regions[i];
        if (guest_rip >= r.start.value && guest_rip - r.start.value < r.size) {
            if (!(r.permissions & GUEST_EXEC)) return 0;
            uint64_t rem = r.size - (guest_rip - r.start.value);
            *avail_bytes = rem > 1024 ? 1024 : (size_t)rem;
            *perms_out = r.permissions;
            return 1;
        }
    }
    return 0;
}

static void invalidate_range(uint64_t start, size_t size);

// A page the engine no longer watches: writable again, as the guest's memory is.
static void make_writable(uint64_t page) {
    if (engine.host.protect_page(page, 1) && engine.host.trace)
        fprintf(stderr, "elfrun-x86-shadow: cannot make page %#llx writable again\n", (unsigned long long)page);
}
static void no_op(void) {}

// The XSAVE components the engine keeps for guest code while its own C code runs: x87, SSE, AVX
// and AVX-512, as far as the host's OS has enabled them (XCR0). 0 without XSAVEOPT (which skips
// what the guest left alone since it was restored), or when they do not fit in X86ThreadState.
static uint64_t guest_vector_state(void) {
    enum { X87_SSE_AVX = 0x7, AVX512 = 0xe0, OSXSAVE = 1u << 27, XSAVEOPT = 1 };
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & OSXSAVE)) return 0;
    __cpuid_count(0xd, 1, eax, ebx, ecx, edx);
    if (!(eax & XSAVEOPT)) return 0;
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    uint64_t mask = (((uint64_t)high << 32) | low) & (X87_SSE_AVX | AVX512);
    size_t end = 512 + 64; // the legacy area and the XSAVE header
    for (unsigned component = 2; component < 8; ++component) {
        if (!(mask & (UINT64_C(1) << component))) continue;
        __cpuid_count(0xd, component, eax, ebx, ecx, edx);
        if ((size_t)ebx + eax > end) end = (size_t)ebx + eax; // offset + size
    }
    return end <= X86_XSAVE_BYTES ? mask : 0;
}

// Emulated RDTSC and RDTSCP read nanoseconds of the guest's monotonic clock (core/clock.h), which
// a restored process finds where it left it, unless the host has a counter of its own.
static uint64_t guest_clock_counter(void) { return (uint64_t)kernel_clock_monotonic_ns(); }

static uint64_t host_tsc(void) {
    uint32_t low, high;
    __asm__ volatile("lfence\n\trdtsc" : "=a"(low), "=d"(high)::"memory");
    return (uint64_t)high << 32 | low;
}

GuestVdsoCounter x86_shadow_vdso_counter(const X86InsnPolicy *policy, uint64_t (*read_tsc)(void),
                                         int host_tsc_trusted) {
    GuestVdsoCounter none = {0};
    switch (policy->actions[X86_INSN_RDTSC]) {
    case X86_INSN_RUN: {
        unsigned eax, ebx, ecx, edx;
        int invariant = __get_cpuid(0x80000007, &eax, &ebx, &ecx, &edx) && (edx & (1u << 8));
        return invariant && host_tsc_trusted ? (GuestVdsoCounter){.read = host_tsc} : none;
    }
    case X86_INSN_EMULATE:
        if (read_tsc) return (GuestVdsoCounter){.read = read_tsc};
        return (GuestVdsoCounter){.read = guest_clock_counter, .hz = UINT64_C(1000000000)};
    default:
        return none;
    }
}

int x86_shadow_init(const X86ShadowHost *host) {
    X86ShadowHost with = *host;
    if (!with.insn.read_tsc) with.insn.read_tsc = guest_clock_counter;
    if (!x86_insn_policy_supported(&with.policy, &with.insn)) return -1;
    uint64_t xsave_mask = guest_vector_state();
    if (!xsave_mask) return -1;
    memset(&engine, 0, sizeof(engine));
    engine.xsave_mask = xsave_mask;
    engine.bank_limit = X86_MAX_BANKS;
    engine.bank_code_limit = X86_BANK_BYTES;
    engine.epoch = 1;
    // ELFRUN_SHADOW_BANKS=COUNT[:BYTES], for tests: at most COUNT banks (at least 2), each with at
    // most BYTES of code, so that a test runs out of code space soon.
    const char *limit = getenv("ELFRUN_SHADOW_BANKS");
    if (limit && *limit) {
        char *end;
        unsigned long count = strtoul(limit, &end, 0);
        if (count >= 2 && count < X86_MAX_BANKS) engine.bank_limit = count;
        unsigned long bytes = *end == ':' ? strtoul(end + 1, NULL, 0) : 0;
        if (bytes >= X86_BANK_HEADER_BYTES + X86_MAX_BLOCK_BYTES && bytes < X86_BANK_BYTES)
            engine.bank_code_limit = bytes;
    }
    clear_table();
    engine.host = with;
    kernel_mutex_init(&engine.lock);
    kernel_mutex_init(&engine.pause_lock);
    kernel_cond_init(&engine.pause);
    kernel_cond_init(&engine.changed);
    static const ExecHooks hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
    };
    static const ExecHooks ahead_of_time_hooks = {
        .invalidate = invalidate_range,
        .host_block = no_op,
        .host_unblock = no_op,
        .image_mapped = x86_shadow_image_mapped,
        .image_machine = GUEST_X86_64,
    };
    exec_hooks_set(host->mode != X86_SHADOW_ON_DEMAND ? &ahead_of_time_hooks : &hooks);
    return 0;
}

void x86_shadow_thread_init(X86ThreadState *state, void *dispatch_sp, uint64_t rip, uint64_t rsp) {
    // A state the engine lists (execve) stays listed.
    X86ThreadState *next = state->next_thread;
    int listed = state->listed;
    memset(state, 0, sizeof(*state));
    state->next_thread = next;
    state->listed = listed;
    state->dispatch_sp = dispatch_sp;
    state->saved_rflags = 0x202;
    // Vector state starts in its initial state (XSTATE_BV 0), except MXCSR, which XRSTOR loads
    // from the legacy area regardless.
    state->xsave_mask = engine.xsave_mask;
    uint32_t mxcsr = 0x1f80;
    memcpy(x86_xsave_area(state) + 24, &mxcsr, sizeof(mxcsr));
    state->saved_rip = rip;
    state->saved_rsp = rsp;
    state->pkru = X86_INIT_PKRU;
}

// Mirror: engine/shadow/aarch64.h:aarch64_shadow_thread_restore
int x86_shadow_thread_restore(X86ThreadState *state, void *dispatch_sp, const unsigned char *record, size_t size,
                              uint64_t fs_base) {
    x86_shadow_thread_init(state, dispatch_sp, 0, 0);
    GuestContext regs;
    x86_shadow_save_context(&regs, state); // the state's own vector area, to decode into
    int error = guest_abi_x86_64.context_decode(&regs, record, size);
    if (error) return error;
    x86_shadow_load_context(state, &regs);
    state->fs_base = fs_base;
    return 0;
}

void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp) {
    *child = *parent;
    // The vector state is at a 64-byte boundary inside each state, not at the same offset in both.
    memcpy(x86_xsave_area(child), x86_xsave_area((X86ThreadState *)parent), X86_XSAVE_BYTES);
    child->dispatch_sp = dispatch_sp;
    child->saved_rax = 0;
    if (rsp) child->saved_rsp = rsp;
    // What the parent was asked to stop for is the parent's, and so is its place in the list.
    child->safe_point = child->stepping = 0;
    child->fault_pc = 0;
    child->running = 0;
    child->next_thread = NULL;
    child->listed = 0;
}

static void unlist_locked(X86ThreadState *state) {
    for (X86ThreadState **link = &engine.threads; *link; link = &(*link)->next_thread)
        if (*link == state) {
            *link = state->next_thread;
            break;
        }
    state->next_thread = NULL;
    state->listed = 0;
}

void x86_shadow_thread_exit(X86ThreadState *state) {
    if (!state->listed) return;
    kernel_mutex_lock(&engine.lock);
    unlist_locked(state);
    kernel_mutex_unlock(&engine.lock);
}

static void empty_retired_cells_locked(void);
static size_t reuse_retired_locked(void);

void x86_shadow_thread_alone(X86ThreadState *state) {
    engine.threads = NULL;
    if (state && state->listed) {
        state->next_thread = NULL;
        engine.threads = state;
    }
    // The fork came while another thread emptied banks for reuse (recycle_locked waits with the
    // lock let go): that thread is not in the child, where no other thread runs code any more.
    if (engine.recycling) {
        empty_retired_cells_locked();
        reuse_retired_locked();
    }
}

// The thread leaves the engine for a translation it got under the lock.
static void leave_locked(X86ThreadState *state) {
    if (!state->listed) {
        state->next_thread = engine.threads;
        engine.threads = state;
        state->listed = 1;
    }
    state->epoch = engine.epoch;
    __atomic_store_n(&state->running, 1, __ATOMIC_RELAXED); // read under the lock (wait_for_threads_locked)
}

// The host's fault hook ends the process; the engine never continues past it.
static _Noreturn void guest_fault(uint64_t guest_rip, X86ShadowFault fault) {
    engine.host.fault(guest_rip, fault);
    abort();
}

const X86ShadowHost *x86_shadow_host(void) { return &engine.host; }
X86ShadowStats *x86_shadow_stats_mut(void) { return &engine.stats; }

void x86_shadow_lock(void) {
    if (engine.host.lock_memory) engine.host.lock_memory();
    kernel_mutex_lock(&engine.lock);
}

void x86_shadow_unlock(void) {
    kernel_mutex_unlock(&engine.lock);
    if (engine.host.unlock_memory) engine.host.unlock_memory();
}

void x86_shadow_lock_engine(void) { kernel_mutex_lock(&engine.lock); }
void x86_shadow_unlock_engine(void) { kernel_mutex_unlock(&engine.lock); }
void x86_shadow_wait_locked(void) { kernel_cond_wait(&engine.changed, &engine.lock); }
void x86_shadow_wake_locked(void) { kernel_cond_broadcast(&engine.changed); }

static X86Block *record_block(uint64_t guest_rip, size_t guest_bytes, uintptr_t shadow_pc, size_t code_bytes,
                              int immutable) {
    X86Block *b = new_record(sizeof(*b));
    if (!b) return NULL;
    b->guest_rip = guest_rip;
    b->guest_bytes = guest_bytes;
    b->shadow_pc = shadow_pc;
    b->code_bytes = code_bytes;
    b->immutable = immutable;
    b->transient = 0;
    b->image_form = 0;

    size_t bkt = block_bucket(guest_rip);
    b->next_bucket = engine.buckets[bkt];
    engine.buckets[bkt] = b;
    b->next_all = engine.all_blocks;
    engine.all_blocks = b;
    if (engine.min_block_rip == 0 || b->guest_rip < engine.min_block_rip)
        engine.min_block_rip = b->guest_rip;
    if (b->guest_rip + b->guest_bytes > engine.max_block_end)
        engine.max_block_end = b->guest_rip + b->guest_bytes;

    publish_table_slot(guest_rip, b->shadow_pc);
    return b;
}


X86TranslateRequest x86_shadow_request(const unsigned char *bank, size_t cell_bytes, uintptr_t shadow_base,
                                       uint64_t guest_rip, const unsigned char *bytes, size_t avail, int immutable) {
    return (X86TranslateRequest){
        .guest_rip = guest_rip,
        .bytes = bytes,
        .max_bytes = avail,
        .shadow_base = shadow_base,
        .indirect_tramp = stub(bank, X86_STUB_INDIRECT),
        .direct_tramp = stub(bank, X86_STUB_DIRECT),
        .syscall_tramp = stub(bank, X86_STUB_SYSCALL),
        .trap_tramp = stub(bank, X86_STUB_TRAP),
        .table_slot = (uintptr_t)bank + X86_BANK_TABLE_SLOT,
        .cell_top = (uintptr_t)bank + X86_BANK_BYTES - cell_bytes,
        .insn_actions = engine.host.policy.actions,
        .isa = &engine.host.policy.isa,
        .immutable = immutable,
        .frames_on_stack = engine.host.frames_on_stack,
    };
}

// The request that translates the block at guest_rip, from guest memory, to `shadow_base` in bank
// `bank_idx`. The same request translates it the same way again (find_instruction).
static X86TranslateRequest block_request(size_t bank_idx, uintptr_t shadow_base, uint64_t guest_rip, size_t avail,
                                         int immutable) {
    return x86_shadow_request(engine.banks[bank_idx], engine.bank_cells[bank_idx], shadow_base, guest_rip,
                              (const unsigned char *)(uintptr_t)guest_rip, avail, immutable);
}

static void invalidate_range_locked(uint64_t start, uint64_t size);

static void protect_pages(GuestRegion region, int writable) {
    for (uint64_t page = region.start.value; page - region.start.value < region.size; page += X86_PAGE_SIZE)
        engine.host.protect_page(page, writable);
}

// Shared code is about to be translated: write-protects every writable shared mapping, unless
// that is done already. 0, or -1 without memory for the list.
//
// Mirror: macos/fixed_native.c arm_shared_locked; the same scheme on the aarch64 engine.
static int arm_shared_locked(void) {
    if (engine.shared_state == SHARED_ARMED) return 0;
    const GuestMemory *memory = engine.host.memory;
    size_t count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) count += !!(memory->regions[i].permissions & GUEST_SHARED);
    GuestRegion *list = realloc(engine.shared, count * sizeof(*list));
    if (!list) return -1;
    engine.shared = list;
    engine.shared_count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (!(region.permissions & GUEST_SHARED)) continue;
        list[engine.shared_count++] = region;
        if (region.permissions & GUEST_WRITE) protect_pages(region, 0);
    }
    __atomic_store_n(&engine.shared_state, SHARED_ARMED, __ATOMIC_RELEASE);
    return 0;
}

// Makes the writable shared mappings writable again and drops every block of shared code.
// `keep`: the list stays, to retry writes that faulted at the same time (a write dropped it);
// otherwise guest memory is about to change and the list goes.
static void drop_shared_locked(int keep) {
    if (engine.shared_state == SHARED_ARMED) {
        for (size_t i = 0; i < engine.shared_count; ++i)
            if (engine.shared[i].permissions & GUEST_WRITE) protect_pages(engine.shared[i], 1);
        for (size_t i = 0; i < engine.shared_count; ++i)
            if (engine.shared[i].permissions & GUEST_EXEC)
                invalidate_range_locked(engine.shared[i].start.value, engine.shared[i].size);
        ++engine.stats.shared_code_drops;
    }
    if (!keep) engine.shared_count = 0;
    __atomic_store_n(&engine.shared_state, keep && engine.shared_count ? SHARED_DROPPED : SHARED_NONE,
                     __ATOMIC_RELEASE);
}

// Whether `address` is in a writable shared mapping of the list.
static int in_shared_locked(uint64_t address) {
    for (size_t i = 0; i < engine.shared_count; ++i) {
        GuestRegion region = engine.shared[i];
        if ((region.permissions & GUEST_WRITE) && address - region.start.value < region.size) return 1;
    }
    return 0;
}

// Translates the block at guest_rip into the newest bank whose home is nearest it, or into a new
// bank next to that one when it has no room (bank_for). NULL with *full set when every bank is.
static X86Block *translate(uint64_t guest_rip, int *full) {
    long index = bank_for(guest_rip);
    *full = index < 0;
    if (index < 0) return NULL;
    size_t bank_idx = (size_t)index;
    size_t avail = 0;
    unsigned perms = 0;
    if (!exec_region(guest_rip, &avail, &perms)) return NULL;
    // Shared code can change through another mapping, so it is never immutable.
    int immutable = !(perms & (GUEST_WRITE | GUEST_SHARED));
    if ((perms & GUEST_SHARED) && arm_shared_locked()) return NULL;
    // The translator needs the block's address before it emits it: the end of the bank's code.
    if (!bank_fits(bank_idx, X86_MAX_BLOCK_BYTES, 8 * X86_MAX_BLOCK_CELLS)) return NULL;
    // Code that may change is watched before its bytes are read: a write after that faults and
    // drops the block (x86_shadow_write_fault, which waits for the lock), and one before it is in
    // the bytes read. The block may span the next page too (avail is at most 1024 bytes); that one
    // is watched only for as long as the block turns out to need it. A page that cannot be
    // watched leaves the block transient: run once, never kept or linked.
    uint64_t first_page = guest_rip & ~(uint64_t)(X86_PAGE_SIZE - 1);
    uint64_t last_page = (guest_rip + avail - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1);
    int watched[2] = {0, 0}, transient = 0;
    for (uint64_t p = first_page; (perms & GUEST_WRITE) && p <= last_page; p += X86_PAGE_SIZE) {
        watched[p != first_page] = watch_page_locked(p);
        transient |= watched[p != first_page] < 0;
    }
    unsigned char *bank = engine.banks[bank_idx], *dst = bank + engine.bank_used[bank_idx];
    X86TranslateRequest req = block_request(bank_idx, (uintptr_t)dst, guest_rip, avail, immutable);
    X86TranslateResult res = {0};
    int failed = x86_64_translate_block(&req, &res);
    // A page it watched for nothing.
    if (watched[1] > 0 && (failed || ((guest_rip + res.guest_bytes - 1) & ~(uint64_t)(X86_PAGE_SIZE - 1)) == first_page) &&
        unwatch_page_locked(last_page))
        engine.host.protect_page(last_page, 1);
    if (failed) return NULL;

    // The block goes where it was translated for, which bank_fits made sure has room.
    size_t code_bytes = (res.code_bytes + 15u) & ~(size_t)15u, cell_bytes = 8 * res.cell_count;
    if (bank_commit(bank_idx, engine.bank_used[bank_idx] + code_bytes, engine.bank_cells[bank_idx] + cell_bytes)) {
        free(res.code);
        return NULL;
    }
    engine.bank_used[bank_idx] += code_bytes;
    x86_shadow_empty_cells(bank, X86_BANK_BYTES - engine.bank_cells[bank_idx] - cell_bytes,
                           X86_BANK_BYTES - engine.bank_cells[bank_idx]);
    engine.bank_cells[bank_idx] += cell_bytes;
    engine.stats.shadow_bytes_used += code_bytes + cell_bytes;
    engine.bank_guest_relative[bank_idx] |= res.guest_relative;
    memcpy(x86_shadow_writable(dst, res.code_bytes), res.code, res.code_bytes);
    free(res.code);

    if (transient) {
        // No lookup finds it: its key matches no RIP.
        uint64_t key = X86_TABLE_EMPTY_KEY;
        memcpy(x86_shadow_writable(dst, sizeof(key)), &key, sizeof(key));
        engine.transient = (X86Block){.guest_rip = guest_rip, .guest_bytes = res.guest_bytes,
                                      .shadow_pc = (uintptr_t)dst + X86_BLOCK_HEADER_BYTES,
                                      .code_bytes = res.code_bytes, .transient = 1};
        ++engine.stats.blocks_translated;
        return &engine.transient;
    }
    X86Block *b = record_block(guest_rip, res.guest_bytes, (uintptr_t)dst + X86_BLOCK_HEADER_BYTES,
                               res.code_bytes, immutable);
    if (b) ++engine.stats.blocks_translated;
    return b;
}

// ---- Reusing code space ---------------------------------------------------------------------------
//
// Translations of code that changes (a JIT's) are dropped and made again, and the space of the
// dropped ones stays used: an engine that runs long enough fills every bank. Then the engine
// empties the banks of code translated at run time (images keep theirs) and reuses them, once no
// thread can still be in that code or reach it:
//
// 1. Retire: the banks take no code, and every way into their blocks goes (their keys are emptied,
//    the table is cleared, links to them are undone, cells that point to them are emptied), so a
//    thread that leaves the engine from now on never reaches them. The epoch advances.
// 2. Wait until no thread runs code of the epoch before (X86ThreadState.running and .epoch),
//    kicking those that do (X86ShadowHost.kick: a thread in a loop of image code never leaves it on
//    its own). Threads of that epoch may have put a retired block back into a cell (they loaded it
//    before step 1 emptied it): empty those cells again, which nothing fills any more, and advance
//    the epoch.
// 3. Wait the same for that epoch: a thread may have loaded such a cell before it was emptied
//    again, and read the header it points to only once the space holds other code.
// 4. The banks are empty and take code again.
//
// The thread that does it waits with no lock held. A fault in retired code cannot be found again:
// it is reported as not at a guest instruction (find_instruction).

// Whether `address` is in a bank being emptied.
static int in_retired(uintptr_t address) {
    for (size_t i = 0; i < engine.bank_count; ++i)
        if (engine.bank_retired[i] && address - (uintptr_t)engine.banks[i] < X86_BANK_BYTES) return 1;
    return 0;
}

// Points every cell that points into a bank being emptied, of the banks that are not, to its own
// bank's empty header.
static void empty_retired_cells_locked(void) {
    for (size_t i = 0; i < engine.bank_count; ++i) {
        if (engine.bank_retired[i]) continue;
        unsigned char *bank = engine.banks[i];
        uintptr_t empty = (uintptr_t)bank + X86_BANK_EMPTY_HEADER;
        for (size_t at = X86_BANK_BYTES - engine.bank_cells[i]; at < X86_BANK_BYTES; at += 8) {
            uintptr_t *cell = (uintptr_t *)(bank + at);
            if (in_retired(__atomic_load_n(cell, __ATOMIC_RELAXED))) __atomic_store_n(cell, empty, __ATOMIC_RELEASE);
        }
    }
}

// Step 1, for the banks marked retired.
static void drop_retired_locked(void) {
    clear_table();
    X86Block **aslot = &engine.all_blocks;
    while (*aslot) {
        X86Block *b = *aslot;
        if (!in_retired(b->shadow_pc)) {
            aslot = &b->next_all;
            continue;
        }
        __atomic_store_n((uint64_t *)x86_shadow_writable((unsigned char *)(b->shadow_pc - X86_BLOCK_HEADER_BYTES), 8),
                         (uint64_t)X86_TABLE_EMPTY_KEY, __ATOMIC_RELEASE);
        X86Block **bslot = &engine.buckets[block_bucket(b->guest_rip)];
        while (*bslot && *bslot != b) bslot = &(*bslot)->next_bucket;
        if (*bslot == b) *bslot = b->next_bucket;
        *aslot = b->next_all;
        free_record(b, sizeof(*b));
    }
    // Links into retired blocks are undone, also those between two of them, so that a thread still
    // in them leaves; links out of them are only forgotten.
    DirectPatch **pslot = &engine.patches;
    while (*pslot) {
        DirectPatch *p = *pslot;
        unsigned char *site = (unsigned char *)p->patch_site;
        int32_t rel;
        memcpy(&rel, site + 1, 4);
        int into = in_retired(p->patch_site + 5 + (uintptr_t)(intptr_t)rel);
        if (into) memcpy(x86_shadow_writable(site + 1, 4), &p->orig_rel32, 4);
        if (into || in_retired(p->patch_site)) {
            *pslot = p->next;
            free_record(p, sizeof(*p));
        } else {
            pslot = &p->next;
        }
    }
    empty_retired_cells_locked();
}

// Sleeps a millisecond.
static void pause_unlocked(void) {
    kernel_mutex_lock(&engine.pause_lock);
    kernel_cond_wait_ns(&engine.pause, &engine.pause_lock, 1000 * 1000);
    kernel_mutex_unlock(&engine.pause_lock);
}

// Returns once no thread runs code of `epoch` or of an epoch before; lets go of the locks meanwhile.
static void wait_for_threads_locked(uint64_t epoch) {
    for (;;) {
        int waiting = 0;
        for (X86ThreadState *t = engine.threads; t; t = t->next_thread)
            if (__atomic_load_n(&t->running, __ATOMIC_RELAXED) && t->epoch <= epoch) {
                waiting = 1;
                if (engine.host.kick) engine.host.kick(t);
            }
        if (!waiting) return;
        x86_shadow_unlock();
        pause_unlocked();
        x86_shadow_lock();
    }
}

// Step 4: returns the bytes the retired banks free.
static size_t reuse_retired_locked(void) {
    size_t freed = 0;
    for (size_t i = 0; i < engine.bank_count; ++i) {
        if (!engine.bank_retired[i]) continue;
        freed += engine.bank_used[i] - X86_BANK_HEADER_BYTES + engine.bank_cells[i];
        engine.bank_used[i] = X86_BANK_HEADER_BYTES;
        engine.bank_cells[i] = 0;
        engine.bank_guest_relative[i] = 0;
        engine.bank_retired[i] = 0;
    }
    engine.stats.shadow_bytes_used -= freed;
    ++engine.stats.recycles;
    engine.recycling = 0;
    return freed;
}

// Every bank is full: empties the banks of code translated at run time for reuse, or waits for the
// thread that does so. Returns 1 when there may be room now, 0 when there are no such banks. Lets
// go of the locks meanwhile, so what the caller found out under them is to be found out again.
static int recycle_locked(void) {
    if (engine.recycling) {
        while (engine.recycling) {
            x86_shadow_unlock();
            pause_unlocked();
            x86_shadow_lock();
        }
        return 1;
    }
    size_t retired = 0, freed = 0;
    for (size_t i = 0; i < engine.bank_count; ++i)
        if (engine.bank_runtime[i]) {
            engine.bank_retired[i] = 1;
            ++retired;
        }
    if (!retired) return 0;
    engine.recycling = 1;
    uint64_t epoch = engine.epoch++;
    engine.retired_epoch = epoch;
    drop_retired_locked();
    wait_for_threads_locked(epoch);
    empty_retired_cells_locked();
    wait_for_threads_locked(engine.epoch++);
    freed = reuse_retired_locked();
    if (engine.host.trace)
        fprintf(stderr, "elfrun-x86-shadow: %zu banks emptied for reuse (%zu bytes)\n", retired, freed);
    return 1;
}

// The block at guest_rip, translated if needed. A guest fault when guest_rip is not executable.
// NULL when the banks were full and have been emptied (recycle_locked): the caller looks again.
static X86Block *find_or_translate_locked(uint64_t guest_rip, const char *how) {
    X86Block *b = find_block(guest_rip);
    if (b) return b;
    size_t avail = 0;
    unsigned perms = 0;
    if (!exec_region(guest_rip, &avail, &perms)) {
        x86_shadow_unlock();
        if (engine.host.trace)
            fprintf(stderr, "elfrun-x86-shadow: %s to non-executable guest RIP %#llx\n", how,
                    (unsigned long long)guest_rip);
        guest_fault(guest_rip, X86_SHADOW_FAULT_SEGV);
    }
    int full;
    b = translate(guest_rip, &full);
    if (b && engine.host.trace)
        fprintf(stderr, "elfrun-x86-shadow: block %#llx translated at run time\n", (unsigned long long)guest_rip);
    if (!b && full && recycle_locked()) return NULL;
    if (!b) {
        x86_shadow_unlock();
        fprintf(stderr, "elfrun-x86-shadow: translation failed at %#llx\n", (unsigned long long)guest_rip);
        guest_fault(guest_rip, X86_SHADOW_FAULT_INTERNAL);
    }
    return b;
}

enum {
    LINUX_SIGILL = 4,
    LINUX_SIGTRAP = 5,
    LINUX_SIGBUS = 7,
    LINUX_SIGFPE = 8,
    LINUX_SIGSEGV = 11,
    LINUX_SI_KERNEL = 0x80,
    LINUX_ILL_ILLOPN = 2,
    LINUX_FPE_INTDIV = 1,
    LINUX_FPE_FLTDIV = 3,
    LINUX_FPE_FLTOVF = 4,
    LINUX_FPE_FLTUND = 5,
    LINUX_FPE_FLTRES = 6,
    LINUX_FPE_FLTINV = 7,
    LINUX_SEGV_MAPERR = 1,
    LINUX_SEGV_ACCERR = 2,
    LINUX_BUS_ADRALN = 1,
    LINUX_BUS_ADRERR = 2,
};

// Whether guest memory at `address` is mapped at all.
static int guest_mapped(uint64_t address) {
    const GuestMemory *memory = engine.host.memory;
    for (size_t i = 0; i < memory->region_count; ++i)
        if (address - memory->regions[i].start.value < memory->regions[i].size) return 1;
    return 0;
}

// Hands a synchronous signal of the guest instruction at state->saved_rip, whose registers the
// state holds, to the host, which enters the guest's handler or ends the process.
static void raise_guest_signal(X86ThreadState *state, X86ShadowSignal signal) {
    signal.precise = 1;
    engine.host.safe_point(state, &signal);
}

void x86_shadow_raise(X86ThreadState *state, X86ShadowSignal signal) {
    if (!engine.host.safe_point)
        guest_fault(state->saved_rip, signal.signal == LINUX_SIGILL ? X86_SHADOW_FAULT_ILLEGAL : X86_SHADOW_FAULT_SEGV);
    raise_guest_signal(state, signal);
}

uint64_t x86_shadow_xsave_mask(void) { return engine.xsave_mask; }

static int add_patch(uintptr_t patch_site, int32_t orig_rel32, uint64_t target_rip, size_t target_bytes) {
    DirectPatch *p = new_record(sizeof(*p));
    if (!p) return -1;
    p->patch_site = patch_site;
    p->orig_rel32 = orig_rel32;
    p->target_rip = target_rip;
    p->target_bytes = target_bytes;
    p->next = engine.patches;
    engine.patches = p;
    return 0;
}

int x86_shadow_rel32(const unsigned char *site, uintptr_t site_address, uintptr_t target, int32_t *orig_rel32,
                     int32_t *rel32) {
    int64_t delta = (int64_t)target - (int64_t)(site_address + 5);
    if (delta < INT32_MIN || delta > INT32_MAX || site[0] != 0xe9u) return 0;
    memcpy(orig_rel32, site + 1, 4);
    *rel32 = (int32_t)delta;
    return *orig_rel32 != *rel32;
}

// Points the `jmp rel32` at patch_site to block b, remembering how to undo it.
static void link_block(uintptr_t patch_site, const X86Block *b) {
    if (!b->immutable) return; // a mutable target can go away without its page being watched
    unsigned char *site = (unsigned char *)patch_site;
    int32_t orig_rel, new_rel;
    if (!x86_shadow_rel32(site, patch_site, b->shadow_pc, &orig_rel, &new_rel) ||
        add_patch(patch_site, orig_rel, b->guest_rip, b->guest_bytes))
        return;
    memcpy(x86_shadow_writable(site + 1, 4), &new_rel, 4);
    ++engine.stats.direct_patches;
}

// The translation to continue the thread at, at state->saved_rip, linking the direct branch at
// patch_site (or 0) to it. Code the guest cannot execute raises SIGSEGV there when the host takes
// signals (Linux reports the jump's target as the faulting RIP and address); otherwise it ends
// the process.
static uintptr_t continue_at(X86ThreadState *state, uintptr_t patch_site) {
    // Out of the kernel, with no lock held: the time to translate the images the guest mapped.
    x86_shadow_translate_mapped();
    for (;;) {
        uint64_t rip = state->saved_rip;
        size_t avail;
        unsigned permissions;
        x86_shadow_lock();
        ++engine.stats.lookups;
        if (engine.host.safe_point && !find_block(rip) &&
            !exec_region(rip, &avail, &permissions)) {
            int mapped = guest_mapped(rip);
            x86_shadow_unlock();
            raise_guest_signal(state, (X86ShadowSignal){
                .signal = LINUX_SIGSEGV, .code = mapped ? LINUX_SEGV_ACCERR : LINUX_SEGV_MAPERR, .address = rip});
            patch_site = 0; // the thread continues in its handler now
            continue;
        }
        X86Block *b = find_or_translate_locked(rip, patch_site ? "direct branch" : "jump");
        if (!b) { // the banks were emptied for reuse meanwhile: look again
            x86_shadow_unlock();
            continue;
        }
        // The branch is in code the thread ran since it last left the engine, which may have been
        // emptied for reuse since (recycle_locked).
        if (!b->transient) publish_table_slot(rip, b->shadow_pc);
        if (patch_site && state->epoch > engine.retired_epoch && !b->transient) link_block(patch_site, b);
        uintptr_t pc = b->shadow_pc;
        leave_locked(state);
        x86_shadow_unlock();
        return pc;
    }
}

uintptr_t x86_shadow_continue(X86ThreadState *state) { return continue_at(state, 0); }

uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip) {
    __atomic_add_fetch(&engine.stats.indirect_misses, 1, __ATOMIC_RELAXED);
    state->saved_rip = guest_rip;
    return continue_at(state, 0);
}

uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip) {
    state->saved_rip = target_rip;
    return continue_at(state, patch_site);
}

uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info) {
    __atomic_add_fetch(&engine.stats.traps, 1, __ATOMIC_RELAXED);
    if (x86_trap_class(info) == X86_TRAP_SYSTEM) {
        x86_shadow_system(state, guest_rip, info);
        return continue_at(state, 0);
    }
    if (x86_insn_emulate(&engine.host.policy, &engine.host.insn, info, state)) {
        if (engine.host.trace)
            fprintf(stderr, "elfrun-x86-shadow: forbidden instruction at guest RIP %#llx\n",
                    (unsigned long long)guest_rip);
        if (!engine.host.safe_point) guest_fault(guest_rip, X86_SHADOW_FAULT_ILLEGAL);
        // SIGILL at the instruction, as the CPU raises it for an instruction it does not have.
        state->saved_rip = guest_rip;
        raise_guest_signal(state, (X86ShadowSignal){.signal = LINUX_SIGILL, .code = LINUX_ILL_ILLOPN,
                                                    .address = guest_rip});
        return continue_at(state, 0);
    }
    state->saved_rip = guest_rip + x86_trap_length(info);
    return continue_at(state, 0);
}

// ---- Safe points ----------------------------------------------------------------------------------

enum { RFLAGS_TF = 0x100 };

void x86_shadow_request_safe_point(X86ThreadState *state) {
    __atomic_store_n(&state->safe_point, 1, __ATOMIC_SEQ_CST);
}

// Whether `pc` is in a code bank. Without the lock: banks are only ever added (x86_shadow_adopt_bank).
static int in_bank(uintptr_t pc) {
    size_t count = __atomic_load_n(&engine.bank_count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i)
        if (pc - (uintptr_t)engine.banks[i] < X86_BANK_BYTES) return 1;
    return 0;
}

// Whether `pc`, in a code bank, is the entry of a live block, and its guest RIP: the header before
// an entry holds the entry's address and the block's key (shadow_abi.h).
static int block_entry(uintptr_t pc, uint64_t *guest_rip) {
    uint64_t self;
    if (!in_bank(pc - X86_BLOCK_HEADER_BYTES)) return 0;
    memcpy(&self, (const void *)(pc - 8), sizeof(self));
    if (self != pc) return 0;
    uint64_t key = __atomic_load_n((const uint64_t *)(pc - X86_BLOCK_HEADER_BYTES), __ATOMIC_ACQUIRE);
    if (key == X86_TABLE_EMPTY_KEY) return 0; // evicted: the thread runs it out and steps on
    *guest_rip = 0 - key;
    return 1;
}

// Sends the thread, interrupted at `regs`, to x86_64_shadow_interrupt_trampoline with its general
// registers and RFLAGS in `state`, and guest_rip as its RIP.
static void stop_at(X86ThreadState *state, GuestContext *regs, uint64_t guest_rip) {
    regs->rflags &= ~(uint64_t)RFLAGS_TF;
    state->stepping = 0;
    x86_shadow_load_context(state, regs);
    state->saved_rip = guest_rip;
    regs->rip = (uintptr_t)x86_64_shadow_interrupt_trampoline;
    regs->rsp = (uintptr_t)state->dispatch_sp;
    regs->rbx = (uintptr_t)state;
}

// Mirror: arch/aarch64/shadow_emit.c:aarch64_shadow_guest_pc_exact
int x86_shadow_steer(X86ThreadState *state, GuestContext *regs) {
    uintptr_t pc = regs->rip;
    uint64_t guest_rip;
    // The last two instructions of an indirect branch (or of the dispatcher's return into
    // translated code) jump through a slot below RSP, which the exception frame of a single step
    // between them would overwrite on Windows: the thread goes past them here instead.
    int restoring = pc >= (uintptr_t)x86_64_shadow_restore_guest_flags && pc < (uintptr_t)x86_64_shadow_restore_end;
    if ((restoring || in_bank(pc)) && x86_64_staging_jump((const unsigned char *)pc, &regs->rip, &regs->rsp))
        pc = regs->rip;
    if (in_bank(pc)) {
        if (block_entry(pc, &guest_rip)) {
            stop_at(state, regs, guest_rip);
        } else {
            regs->rflags |= RFLAGS_TF;
            state->stepping = 1;
        }
        return 1;
    }
    if (pc >= (uintptr_t)x86_64_shadow_restore_check && pc < (uintptr_t)x86_64_shadow_restore_guest_flags) {
        regs->rip = (uintptr_t)x86_64_shadow_restore_check;
        return 1;
    }
    if (pc >= (uintptr_t)x86_64_shadow_restore_guest_flags && pc < (uintptr_t)x86_64_shadow_restore_end) {
        regs->rflags |= RFLAGS_TF;
        state->stepping = 1;
        return 1;
    }
    if (!state->stepping) return 0;
    // Stepped out of translated code into the engine's, which looks at the request itself.
    regs->rflags &= ~(uint64_t)RFLAGS_TF;
    state->stepping = 0;
    return 1;
}

int x86_shadow_catch_fault(X86ThreadState *state, GuestContext *regs, const X86ShadowSignal *signal) {
    uintptr_t pc = regs->rip;
    if (!engine.host.safe_point || !in_bank(pc)) return 0;
    state->fault_pc = pc;
    state->fault_signal = signal->signal;
    state->fault_code = signal->code;
    state->fault_address = signal->address;
    state->fault_after = signal->after;
    stop_at(state, regs, 0);
    return 1;
}

// The si_code of a floating-point exception, as Linux picks it (fpu__exception_code).
static int32_t fp_code(uint32_t raised) {
    if (raised & 0x01) return LINUX_FPE_FLTINV;
    if (raised & 0x04) return LINUX_FPE_FLTDIV;
    if (raised & 0x08) return LINUX_FPE_FLTOVF;
    if (raised & 0x12) return LINUX_FPE_FLTUND;
    if (raised & 0x20) return LINUX_FPE_FLTRES;
    return LINUX_FPE_FLTINV;
}

// The guest's signal for a processor exception at host PC `pc`, as Linux's trap handlers send it
// (arch/x86/kernel/traps.c, fault.c). A fault whose si_addr is the instruction's address names
// `pc` here; x86_64_shadow_safe_point puts the guest's address there.
static X86ShadowSignal exception_signal(const X86Exception *exception, uintptr_t pc) {
    switch (exception->kind) {
    case X86_EXCEPTION_DIVIDE:
        return (X86ShadowSignal){.signal = LINUX_SIGFPE, .code = LINUX_FPE_INTDIV, .address = pc};
    case X86_EXCEPTION_BREAKPOINT:
        return (X86ShadowSignal){.signal = LINUX_SIGTRAP, .code = LINUX_SI_KERNEL, .after = 1};
    case X86_EXCEPTION_INVALID_OPCODE:
        return (X86ShadowSignal){.signal = LINUX_SIGILL, .code = LINUX_ILL_ILLOPN, .address = pc};
    case X86_EXCEPTION_PAGE_FAULT: {
        if (exception->unbacked)
            return (X86ShadowSignal){.signal = LINUX_SIGBUS, .code = LINUX_BUS_ADRERR, .address = exception->address};
        if (engine.host.lock_memory) engine.host.lock_memory();
        int mapped = guest_mapped(exception->address);
        if (engine.host.unlock_memory) engine.host.unlock_memory();
        return (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = mapped ? LINUX_SEGV_ACCERR : LINUX_SEGV_MAPERR,
                                 .address = exception->address};
    }
    case X86_EXCEPTION_ALIGNMENT:
        return (X86ShadowSignal){.signal = LINUX_SIGBUS, .code = LINUX_BUS_ADRALN, .address = exception->address};
    case X86_EXCEPTION_FLOATING_POINT:
        return (X86ShadowSignal){.signal = LINUX_SIGFPE, .code = fp_code(exception->fp_exceptions), .address = pc};
    case X86_EXCEPTION_GENERAL_PROTECTION:
    default:
        return (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = LINUX_SI_KERNEL};
    }
}

int x86_shadow_catch_exception(X86ThreadState *state, GuestContext *regs, const X86Exception *exception) {
    // Only translated code's exceptions are the guest's; the memory map is looked at for those.
    if (!engine.host.safe_point || !in_bank(regs->rip)) return 0;
    X86ShadowSignal signal = exception_signal(exception, regs->rip);
    return x86_shadow_catch_fault(state, regs, &signal);
}

// The guest instruction whose translation faulted at host PC `pc`, and the guest RIP the fault is
// reported at: the instruction's, or the next one's for a trap reported `after` it. 0 when the
// fault was not at the start of an instruction's translation (there the registers need not be the
// guest's), or when the block is gone. Translates the block again, with the request that made it,
// to find its instructions.
static int find_instruction(const X86ThreadState *state, uintptr_t pc, int after, uint64_t *guest_rip) {
    x86_shadow_lock();
    const X86Block *found = NULL;
    // Code the engine emptied for reuse since the thread ran it is gone (recycle_locked).
    if (state->epoch <= engine.retired_epoch) {
        x86_shadow_unlock();
        return 0;
    }
    for (const X86Block *b = engine.all_blocks; b && !found; b = b->next_all)
        if (pc - (b->shadow_pc - X86_BLOCK_HEADER_BYTES) < b->code_bytes) found = b;
    // A block of a live image that was reached through its links only.
    for (const LoadedImage *loaded = engine.images; loaded && !found; loaded = loaded->next) {
        const X86Image *image = &loaded->image;
        if (loaded->dead || pc - (uintptr_t)image->bank >= X86_BANK_BYTES) continue;
        for (size_t i = 0; i < image->block_count && !found; ++i)
            if (pc - ((uintptr_t)image->bank + image->blocks[i].code_offset) < image->blocks[i].code_bytes)
                found = record_image_block(image, &image->blocks[i]);
    }
    size_t bank_idx = 0;
    while (found && bank_idx < engine.bank_count &&
           found->shadow_pc - (uintptr_t)engine.banks[bank_idx] >= X86_BANK_BYTES)
        ++bank_idx;
    int precise = 0;
    if (found && bank_idx < engine.bank_count) {
        X86InsnBoundary boundaries[X86_MAX_BLOCK_INSNS + 1];
        uintptr_t base = found->shadow_pc - X86_BLOCK_HEADER_BYTES;
        X86TranslateRequest req = block_request(bank_idx, base, found->guest_rip, found->guest_bytes, found->immutable);
        req.boundaries = boundaries;
        X86Relocation relocations[X86_MAX_BLOCK_RELOCATIONS];
        if (found->image_form) {
            req.relocations = relocations;
            req.far_rip_relative = found->image_form == 2;
        }
        X86TranslateResult res;
        if (!x86_64_translate_block(&req, &res)) {
            free(res.code);
            size_t offset = pc - base;
            for (size_t i = 0; i + 1 < res.boundary_count && !precise; ++i) {
                const X86InsnBoundary *at = &boundaries[i], *next = &boundaries[i + 1];
                size_t guest_length = (size_t)next->guest_offset - at->guest_offset;
                if (!after && at->shadow_offset == offset) {
                    *guest_rip = found->guest_rip + at->guest_offset;
                    precise = 1;
                } else if (after && at->shadow_offset + guest_length == offset &&
                           (size_t)next->shadow_offset - at->shadow_offset == guest_length) {
                    // A trap of an instruction copied as it is: the guest's registers are past it.
                    *guest_rip = found->guest_rip + next->guest_offset;
                    precise = 1;
                }
            }
        }
    }
    x86_shadow_unlock();
    return precise;
}

uintptr_t x86_64_shadow_safe_point(X86ThreadState *state) {
    if (state->fault_pc) {
        X86ShadowSignal signal = {.signal = state->fault_signal, .code = state->fault_code,
                                  .address = state->fault_address, .after = state->fault_after};
        uintptr_t pc = state->fault_pc;
        state->fault_pc = 0;
        signal.precise = find_instruction(state, pc, signal.after, &state->saved_rip);
        // A fault whose si_addr is its instruction's address (SIGILL, SIGFPE) was reported with
        // the host's: the guest's is the one it sees.
        if (signal.precise && !signal.after && signal.address == pc) signal.address = state->saved_rip;
        engine.host.safe_point(state, &signal);
    } else {
        __atomic_store_n(&state->safe_point, 0, __ATOMIC_SEQ_CST);
        if (engine.host.safe_point) engine.host.safe_point(state, NULL);
    }
    return continue_at(state, 0);
}

static void invalidate_range_locked(uint64_t start, uint64_t size) {
    if (!size) return;
    uint64_t end = start + size;
    if (end < start) end = UINT64_MAX;
    invalidate_images_locked(start, end);

    if (engine.max_block_end != 0 && start < engine.max_block_end && end > engine.min_block_rip) {
        // 1. Unpatch any direct jumps whose target overlaps [start, end).
        DirectPatch **pslot = &engine.patches;
        while (*pslot) {
            DirectPatch *p = *pslot;
            uint64_t p_end = p->target_rip + p->target_bytes;
            if (p->target_rip < end && p_end > start) {
                memcpy(x86_shadow_writable((unsigned char *)p->patch_site + 1, 4), &p->orig_rel32, 4);
                *pslot = p->next;
                free_record(p, sizeof(*p));
            } else {
                pslot = &p->next;
            }
        }

        // 2. Evict all blocks overlapping [start, end) from exact map and lock-free table.
        X86Block **aslot = &engine.all_blocks;
        while (*aslot) {
            X86Block *b = *aslot;
            uint64_t b_end = b->guest_rip + b->guest_bytes;
            if (b->guest_rip < end && b_end > start) {
                evict_table_slot(b->guest_rip, b->shadow_pc);
                // Cells that point to the block miss from now on.
                __atomic_store_n(
                    (uint64_t *)x86_shadow_writable((unsigned char *)(b->shadow_pc - X86_BLOCK_HEADER_BYTES), 8),
                    (uint64_t)X86_TABLE_EMPTY_KEY, __ATOMIC_RELEASE);
                size_t bkt = block_bucket(b->guest_rip);
                X86Block **bslot = &engine.buckets[bkt];
                while (*bslot && *bslot != b) bslot = &(*bslot)->next_bucket;
                if (*bslot == b) *bslot = b->next_bucket;
                *aslot = b->next_all;
                free_record(b, sizeof(*b));
                ++engine.stats.invalidations;
            } else {
                aslot = &b->next_all;
            }
        }
    }

    page_remove_range(engine.released, &engine.released_count, start, end, NULL);
    // 3. Remove any write-watched pages in [start, end) in O(watched_count), NOT O(size/4096)!
    page_remove_range(engine.watch, &engine.watched_count, start, end, make_writable);
}

// Whether [start, start + size) holds executable guest memory. The callers of the hook (core/mm.c)
// hold the memory locked for writing, with the region list as it was before the change.
static int holds_code(uint64_t start, size_t size) {
    const GuestMemory *memory = engine.host.memory;
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = &memory->regions[i];
        if ((r->permissions & GUEST_EXEC) && r->start.value < start + size && start < r->start.value + r->size)
            return 1;
    }
    return 0;
}

// ExecHooks.invalidate. Everything the engine derives from guest memory, translations, links and
// write watches, comes from executable memory, so a change elsewhere, as most of a program's
// mmap, munmap and mprotect are, leaves it alone without looking at its blocks.
static void invalidate_range(uint64_t start, size_t size) {
    // Any change may add or remove a mapping of the objects shared code comes from.
    if (__atomic_load_n(&engine.shared_state, __ATOMIC_ACQUIRE) != SHARED_NONE) {
        kernel_mutex_lock(&engine.lock);
        drop_shared_locked(0);
        kernel_mutex_unlock(&engine.lock);
    }
    if (!holds_code(start, size)) return;
    kernel_mutex_lock(&engine.lock);
    invalidate_range_locked(start, size);
    kernel_mutex_unlock(&engine.lock);
}

void x86_shadow_reset_all(void) {
    kernel_mutex_lock(&engine.lock);
    x86_shadow_forget_mapped_locked();
    x86_shadow_forget_images_locked();
    forget_images_locked();
    clear_table();
    memset(engine.buckets, 0, sizeof(engine.buckets));
    while (engine.all_blocks) {
        X86Block *next = engine.all_blocks->next_all;
        free_record(engine.all_blocks, sizeof(X86Block));
        engine.all_blocks = next;
    }
    while (engine.patches) {
        DirectPatch *next = engine.patches->next;
        free_record(engine.patches, sizeof(DirectPatch));
        engine.patches = next;
    }
    page_remove_all(engine.watch, &engine.watched_count);
    page_remove_all(engine.released, &engine.released_count);
    engine.shared_count = 0;
    engine.shared_state = SHARED_NONE;
    engine.min_block_rip = 0;
    engine.max_block_end = 0;
    for (size_t i = 0; i < engine.bank_count; ++i) {
        engine.bank_used[i] = X86_BANK_HEADER_BYTES;
        engine.bank_cells[i] = 0;
    }
    engine.stats.shadow_bytes_used = engine.bank_count * X86_BANK_HEADER_BYTES;
    // Image banks are empty too now: all are reused as banks of code translated at run time. The
    // code the calling thread ran is gone (find_instruction).
    for (size_t i = 0; i < engine.bank_count; ++i) {
        engine.bank_runtime[i] = 1;
        engine.bank_guest_relative[i] = 0;
    }
    engine.retired_epoch = engine.epoch++;
    kernel_mutex_unlock(&engine.lock);
}

int x86_shadow_write_fault(uint64_t address) {
    uint64_t page = address & ~(uint64_t)(X86_PAGE_SIZE - 1);
    kernel_mutex_lock(&engine.lock);
    if (engine.shared_state != SHARED_NONE && in_shared_locked(address)) {
        // A write to a writable shared mapping (or a retry of one that faulted with it).
        drop_shared_locked(1);
        kernel_mutex_unlock(&engine.lock);
        return 1;
    }
    int watched = unwatch_page_locked(page);
    if (watched) {
        invalidate_range_locked(page, X86_PAGE_SIZE);
        ++engine.stats.write_watch_faults;
        // A page the host cannot make writable again: the write faults for the guest, which is
        // what the page is like now, rather than forever.
        if (engine.host.protect_page(page, 1)) watched = 0;
        else page_add(engine.released, &engine.released_count, page);
    } else {
        watched = page_slot(engine.released, page)[0] != NULL;
    }
    kernel_mutex_unlock(&engine.lock);
    return watched;
}

X86ShadowStats x86_shadow_stats(void) {
    kernel_mutex_lock(&engine.lock);
    X86ShadowStats stats = engine.stats;
    kernel_mutex_unlock(&engine.lock);
    return stats;
}

void x86_shadow_print_stats(void) {
    X86ShadowStats s = x86_shadow_stats();
    fprintf(stderr,
            "elfrun-x86-shadow: stats blocks=%llu images=%llu image_blocks=%llu image_hits=%llu image_stores=%llu "
            "image_relocations=%llu image_background=%llu image_mapped=%llu direct_patches=%llu invalidations=%llu "
            "watch_faults=%llu shared_drops=%llu traps=%llu lookups=%llu indirect_misses=%llu recycles=%llu "
            "shadow_bytes=%llu "
            "bank_reserved=%llu bank_committed=%llu metadata_bytes=%llu table_bytes=%llu\n",
            (unsigned long long)s.blocks_translated, (unsigned long long)s.images, (unsigned long long)s.image_blocks,
            (unsigned long long)s.image_cache_hits, (unsigned long long)s.image_cache_stores,
            (unsigned long long)s.image_relocations, (unsigned long long)s.image_background,
            (unsigned long long)s.image_bytes_mapped,
            (unsigned long long)s.direct_patches, (unsigned long long)s.invalidations,
            (unsigned long long)s.write_watch_faults, (unsigned long long)s.shared_code_drops,
            (unsigned long long)s.traps, (unsigned long long)s.lookups,
            (unsigned long long)s.indirect_misses, (unsigned long long)s.recycles,
            (unsigned long long)s.shadow_bytes_used,
            (unsigned long long)s.bank_bytes_reserved, (unsigned long long)s.bank_bytes_committed,
            (unsigned long long)s.metadata_bytes, (unsigned long long)sizeof(x86_shadow_table));
    // The host may end the process right after (ExitProcess), with stderr buffered.
    fflush(stderr);
}

void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state) {
    *regs = (GuestContext){
        .r8 = state->saved_r8, .r9 = state->saved_r9, .r10 = state->saved_r10, .r11 = state->saved_r11,
        .r12 = state->saved_r12, .r13 = state->saved_r13, .r14 = state->saved_r14, .r15 = state->saved_r15,
        .rdi = state->saved_rdi, .rsi = state->saved_rsi, .rbp = state->saved_rbp, .rbx = state->saved_rbx,
        .rdx = state->saved_rdx, .rax = state->saved_rax, .rcx = state->saved_rcx, .rsp = state->saved_rsp,
        .rip = state->saved_rip, .rflags = state->saved_rflags,
        .xsave = x86_xsave_area(state), .xsave_size = X86_XSAVE_BYTES, .xsave_features = state->xsave_mask,
    };
}

void x86_shadow_load_context(X86ThreadState *state, const GuestContext *regs) {
    state->saved_r8 = regs->r8;
    state->saved_r9 = regs->r9;
    state->saved_r10 = regs->r10;
    state->saved_r11 = regs->r11;
    state->saved_r12 = regs->r12;
    state->saved_r13 = regs->r13;
    state->saved_r14 = regs->r14;
    state->saved_r15 = regs->r15;
    state->saved_rdi = regs->rdi;
    state->saved_rsi = regs->rsi;
    state->saved_rbp = regs->rbp;
    state->saved_rbx = regs->rbx;
    state->saved_rdx = regs->rdx;
    state->saved_rax = regs->rax;
    state->saved_rcx = regs->rcx;
    state->saved_rsp = regs->rsp;
    state->saved_rip = regs->rip;
    state->saved_rflags = regs->rflags;
}
