// Programs of another architecture through the IR's JIT (cross_elf.h).

#include "worker/cross_elf.h"

#include "core/fd/sys_file.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/event/kernel_lock.h"
#include "core/task/clock.h"
#include "core/task/sys_signal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const GuestFileDescription *file;
    uint64_t map_gen;
    uint64_t dev, ino, file_size, mtime_ns, ctime_ns;
} CrossFileMemo;

struct CrossThread {
    const CrossGuest *guest;
    void *cpu; // guest->cpu_bytes: the guest's state, which the IR addresses, first
    const GuestCpuModel *model;
    IrJit jit;
    GuestMemory *memory;
    CrossSpace *space;
    CrossFileMemo share_memo[4];
    unsigned share_memo_hand;
    int direct; // cross_thread_set_direct
};

static uint64_t host_counter(void *ctx) {
    (void)ctx;
    return (uint64_t)host_clock_monotonic_ns();
}

// `bytes` zeroed bytes at 64-byte alignment, which not every host's C library has: the allocation is
// the word before them. NULL without memory.
static void *aligned_new(size_t bytes) {
    enum { ALIGNMENT = 64 };
    unsigned char *whole = calloc(1, bytes + ALIGNMENT + sizeof(void *));
    if (!whole) return NULL;
    uintptr_t at = ((uintptr_t)whole + sizeof(void *) + ALIGNMENT - 1) & ~(uintptr_t)(ALIGNMENT - 1);
    ((void **)at)[-1] = whole;
    return (void *)at;
}

static void aligned_free(void *bytes) {
    if (bytes) free(((void **)bytes)[-1]);
}

static int guest_fault_kind(const GuestMemory *mem, uint64_t addr, size_t size, unsigned req) {
    size_t ok = guest_memory_prefix(mem, (GuestAddress){addr}, size, req);
    uint64_t bad = addr + ok;
    size_t idx = 0;
    if (mm_find_region(mem, bad, &idx)) return IR_FAULT_ACCERR;
    if (mem->stack.size && bad >= mem->stack.start.value && bad - mem->stack.start.value < mem->stack.size)
        return IR_FAULT_ACCERR;
    return IR_FAULT_MAPERR;
}

// The callbacks of the thread's memory (IrMemory, IrJitPageHostFn, IrJitExtentFn), whose context is
// the thread: of the address without the bits its CPU ignores (CrossGuest.data_tags).
static uint64_t data_address(const CrossThread *t, uint64_t addr) { return addr & ~t->guest->data_tags; }

static int guest_ir_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *mem = ((const CrossThread *)ctx)->memory;
    addr = data_address(ctx, addr);
    return guest_copy_in(mem, addr, out, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_READ);
}

static int guest_ir_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *mem = ((const CrossThread *)ctx)->memory;
    addr = data_address(ctx, addr);
    return guest_copy_out(mem, addr, in, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_WRITE);
}

static void *guest_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    const GuestMemory *mem = ((const CrossThread *)ctx)->memory;
    page_addr = data_address(ctx, page_addr);
    unsigned req = write ? (GUEST_READ | GUEST_WRITE) : GUEST_READ;
    if (write && mem->paged && cow_split) *cow_split = 1;
    if (guest_memory_ready(mem, page_addr, 4096u) != 0) return NULL;
    if (guest_memory_piece_prefix(mem, (GuestAddress){page_addr}, 4096u, req) < 4096u) return NULL;
    return guest_memory_data(mem, page_addr);
}

static size_t clamp_size_t(uint64_t n) {
    return n > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)n;
}

static int guest_extent_host(void *ctx, uint64_t addr, IrJitExtent *out, int *is_stack) {
    // Of an address without tags alone: one with some has its pages in the TLB.
    const GuestMemory *mem = ((const CrossThread *)ctx)->memory;
    if (!mem || !out || !is_stack || mem->paged || mem->lazy || mem->swap) return 0;

    const GuestRegion *r = NULL;
    int stk = 0;
    if (mem->stack.size && addr >= mem->stack.start.value &&
        addr - mem->stack.start.value < mem->stack.size) {
        r = &mem->stack;
        stk = 1;
    } else {
        size_t idx = 0;
        if (!mm_find_region(mem, addr, &idx)) return 0;
        r = guest_region_at(mem, idx);
    }

    if (r->size < 4096u || r->size > UINT64_MAX - r->start.value) return 0;
    if ((r->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)) != (GUEST_READ | GUEST_WRITE) ||
        ((r->permissions & GUEST_SHARED) && r->mapping.file)) {
        // The whole region has none, until its mapping changes (IrJitExtentFn).
        out->base = r->start.value;
        out->end = r->start.value + r->size;
        out->limit256 = 0;
        return 0;
    }

    uint64_t r_start = r->start.value;
    uint64_t r_end = r_start + r->size;
    if (addr < r_start || addr >= r_end) return 0;

    uint64_t p_start = r_start;
    uint64_t p_end = 0;
    size_t first_piece = guest_memory_piece(mem, r_start, clamp_size_t(r_end - r_start));
    if (first_piece == 0) return 0;
    if (addr - r_start < (uint64_t)first_piece) {
        p_end = r_start + (uint64_t)first_piece;
    } else {
        size_t tail = guest_memory_piece(mem, addr, clamp_size_t(r_end - addr));
        if (tail == 0) return 0;
        p_end = addr + (uint64_t)tail;
        uint64_t lo = r_start + (uint64_t)first_piece;
        uint64_t hi = addr;
        while (lo < hi) {
            uint64_t mid = lo + ((hi - lo) >> 1);
            if ((mid & ~UINT64_C(0xfff)) > lo) mid &= ~UINT64_C(0xfff);
            size_t mp = guest_memory_piece(mem, mid, clamp_size_t(p_end - mid));
            if (mp == 0) return 0;
            if (mid + (uint64_t)mp == p_end) hi = mid;
            else lo = mid + (uint64_t)mp;
        }
        p_start = lo;
    }

    uint64_t span = p_end - p_start;
    if (span < 4096u) return 0;
    uintptr_t host_ptr = (uintptr_t)guest_memory_data(mem, p_start);
    if (!host_ptr) return 0;
    out->base = p_start;
    out->limit256 = span - IR_JIT_ENV_MAX_SPAN;
    out->delta = host_ptr - (uintptr_t)p_start;
    out->end = p_end;
    *is_stack = stk;
    return 1;
}

static size_t read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    size_t avail = guest_memory_prefix(mem, (GuestAddress){pc}, max, GUEST_EXEC);
    if (avail == 0) return 0;
    guest_memory_read(mem, pc, out, avail);
    return avail;
}

// ---- The address space's kernel knowledge (CrossSpace) -----------------------------------

// A file's identity as a region's mapping gives it, or as the file itself says, hashed (never 0);
// 0 when it has none.
static uint64_t mapping_file_key(const GuestMapping *m) {
    uint64_t dev = m->dev, ino = m->ino;
    if (!dev && !ino) {
        const GuestFdResource *res = m->file ? guest_file_resource(m->file) : NULL;
        KernelStat st = {0};
        if (!res || !res->ops || !res->ops->stat || res->ops->stat(res->metadata, &st) != 0) return 0;
        dev = st.dev;
        ino = st.ino;
        if (!dev && !ino) return 0;
    }
    uint64_t h = (ino ^ (dev * UINT64_C(0x9e3779b97f4a7c15))) * UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 29;
    return h ? h : 1;
}

static int shared_file_known(const CrossSpace *space, uint64_t key) {
    if (!space->shared_len) return 0;
    for (uint32_t i = (uint32_t)key & (space->shared_cap - 1u);; i = (i + 1u) & (space->shared_cap - 1u)) {
        if (space->shared_files[i] == key) return 1;
        if (!space->shared_files[i]) return 0;
    }
}

// 0 once `key` is in the set; -1 without memory for it.
static int shared_file_add(CrossSpace *space, uint64_t key) {
    if (shared_file_known(space, key)) return 0;
    if ((space->shared_len + 1u) * 2u > space->shared_cap) {
        uint32_t cap = space->shared_cap ? space->shared_cap * 2u : 64u;
        uint64_t *grown = calloc(cap, sizeof(*grown));
        if (!grown) return -1;
        for (uint32_t i = 0; i < space->shared_cap; ++i) {
            uint64_t k = space->shared_files[i];
            if (!k) continue;
            uint32_t at = (uint32_t)k & (cap - 1u);
            while (grown[at]) at = (at + 1u) & (cap - 1u);
            grown[at] = k;
        }
        free(space->shared_files);
        space->shared_files = grown;
        space->shared_cap = cap;
    }
    uint32_t at = (uint32_t)key & (space->shared_cap - 1u);
    while (space->shared_files[at]) at = (at + 1u) & (space->shared_cap - 1u);
    space->shared_files[at] = key;
    space->shared_len++;
    return 0;
}

int cross_space_init(CrossSpace *space, GuestMemory *memory) {
    *space = (CrossSpace){.memory = memory};
    // 2^16 blocks (1 MiB, of which a page costs memory once a block is found in it): a large Android
    // process runs some tens of thousands of the pool's blocks.
    return ir_jit_space_init(&space->jit, 16);
}

void cross_space_destroy(CrossSpace *space) {
    ir_jit_space_destroy(&space->jit);
    free(space->shared_files);
    space->shared_files = NULL;
    space->shared_cap = space->shared_len = 0;
}

void cross_space_exec(CrossSpace *space) {
    ir_jit_space_reset(&space->jit);
    if (space->shared_files) memset(space->shared_files, 0, space->shared_cap * sizeof(*space->shared_files));
    space->shared_len = 0;
    space->shared_unknown = 0;
}

void cross_space_fork(CrossSpace *child, const CrossSpace *parent) {
    if (child != parent) child->shared_unknown = parent->shared_unknown || parent->shared_len != 0;
}

// Whether [start, end) holds memory guest code runs from now (core/mm tells of a change before it
// makes it). Translations come from executable memory alone (read_code asks for GUEST_EXEC):
// a change elsewhere cannot make one stale, and code that becomes executable is translated as it
// then is, its old translations having been read again when it stopped being so.
static int range_runs_code(const GuestMemory *memory, uint64_t start, uint64_t end) {
    for (const GuestRegion *p = guest_region_overlapping(memory, start, end, NULL); p;
         p = guest_region_overlapping(memory, start, end, p))
        if (p->permissions & GUEST_EXEC) return 1;
    const uint64_t stack = memory->stack.start.value;
    return memory->stack.size && (memory->stack.permissions & GUEST_EXEC) && start < stack + memory->stack.size &&
           end > stack;
}

void cross_space_invalidate(CrossSpace *space, uint64_t start, size_t size) {
    uint64_t end = (uint64_t)size > UINT64_MAX - start ? UINT64_MAX : start + size;
    if (end <= start) return;
    // The heap's madvise, munmap and mprotect, which a Java runtime makes all the time, cost each
    // thread the TLB entries of that range and no translation.
    ir_jit_space_memory_changed(&space->jit, start, end);
    if (range_runs_code(space->memory, start, end)) ir_jit_space_code_changed(&space->jit, start, end);
}

static void shared_view(void *backend, uint64_t start, size_t size) {
    CrossSpace *space = backend;
    const GuestMemory *memory = space->memory;
    const GuestRegion *view = size ? guest_region_overlapping(memory, start, start + 1u, NULL) : NULL;
    // Shared anonymous memory, and an object's of the instance (guest_region_backing), has no private
    // mapping elsewhere: code run from it is code a store can change by its own permissions.
    if (view && ((view->permissions & GUEST_ANONYMOUS) || guest_region_backing(memory, view))) return;
    // A view that is not writable and that mprotect cannot make so (the file was not opened for
    // writing) writes nothing.
    if (view && !(view->permissions & GUEST_WRITE) &&
        (view->permissions & (GUEST_SHARED_NO_WRITE | (GUEST_WRITE << GUEST_MAY_NOT_SHIFT))))
        return;
    uint64_t key = view ? mapping_file_key(&view->mapping) : 0;
    if (!key || shared_file_add(space, key) != 0) {
        // No telling which file it shows: any private executable mapping of a file may show it too.
        space->shared_unknown = 1;
        ir_jit_space_code_changed(&space->jit, 0, UINT64_MAX);
        return;
    }
    // The private executable mappings of the same file: what was translated from them is read again,
    // and is from now on code a store can change (guest_code_writable).
    for (const GuestRegion *p = guest_region_overlapping(memory, 0, UINT64_MAX, NULL); p;
         p = guest_region_overlapping(memory, 0, UINT64_MAX, p)) {
        if ((p->permissions & (GUEST_EXEC | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC) continue;
        if (mapping_file_key(&p->mapping) != key) continue;
        uint64_t lo = p->start.value;
        ir_jit_space_code_changed(&space->jit, lo, p->size > UINT64_MAX - lo ? UINT64_MAX : lo + p->size);
    }
}

static void invalidate(void *backend, uint64_t start, size_t size) { cross_space_invalidate(backend, start, size); }

// What a guest said it changed in code it may run, without an instruction to say it with: AArch32's
// cacheflush (core/syscall_aarch32.c), told as an AArch64 thread's IC IVAU is.
static void code_sync(void *backend, uint64_t start, size_t size) {
    ir_code_sync_note(&((CrossSpace *)backend)->code_sync, start,
                      size > UINT64_MAX - start ? UINT64_MAX : start + size);
}

static void no_host_scope(void *backend) { (void)backend; }

const ExecHooks cross_exec_hooks = {
    .invalidate = invalidate,
    .shared_view = shared_view,
    .code_sync = code_sync,
    .host_block = no_host_scope,
    .host_unblock = no_host_scope,
};

// Whether a store can change the region's bytes without its mapping changing: the guest's own (a
// writable mapping), another process's or view's (a shared one), or a shared view's of the file a
// private mapping shows (CrossSpace.shared_files).
static int region_code_writable(const CrossSpace *space, const GuestRegion *r) {
    if (r->permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
    if (r->permissions & GUEST_ANONYMOUS) return 0;
    uint64_t key = mapping_file_key(&r->mapping);
    if (!key) return 0;
    return space->shared_unknown || shared_file_known(space, key);
}

static int guest_code_writable(const CrossSpace *space, uint64_t pc, size_t len) {
    const GuestMemory *mem = space->memory;
    if (len == 0) return 0;
    if (len > UINT64_MAX - pc) return 1;
    size_t page = mem->page_size ? mem->page_size : 4096u;
    for (uint64_t at = pc & ~(uint64_t)(page - 1u); at < pc + len; at += page) {
        uint64_t probe = at < pc ? pc : at;
        size_t idx = 0;
        if (!mm_find_region(mem, probe, &idx)) {
            if (mem->stack.size && probe >= mem->stack.start.value && probe - mem->stack.start.value < mem->stack.size) {
                if (mem->stack.permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
                continue;
            }
            return 1;
        }
        if (region_code_writable(space, guest_region_at(mem, idx))) return 1;
        if (at > UINT64_MAX - page) break;
    }
    return 0;
}

static int share_key(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key) {
    CrossThread *t = (CrossThread *)ctx;
    if (!t || !out_key) return 0;
    const GuestMemory *mem = t->memory;
    // An AArch32 block's pc is its key, the address with the instruction set and IT state beside it
    // (arch/aarch32/lift.h): the file offset keeps them, so that the code of one address lifted in
    // another state is another entry.
    uint64_t at = pc & ~t->guest->pc_tags;
    size_t span = len ? len : 1u;
    if (span > UINT64_MAX - at) return 0;
    size_t idx = 0;
    if (!mm_find_region(mem, at, &idx)) return 0;
    const GuestRegion *r = guest_region_at(mem, idx);
    if (at < r->start.value || span > r->size - (at - r->start.value)) return 0;
    if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC)
        return 0;
    if (!r->mapping.file || region_code_writable(t->space, r)) return 0;

    uint64_t cur_gen = atomic_load_explicit(&t->space->jit.code.count, memory_order_acquire);
    const CrossFileMemo *hit = NULL;
    for (unsigned i = 0; i < 4u; ++i) {
        if (t->share_memo[i].file == r->mapping.file && t->share_memo[i].map_gen == cur_gen) {
            hit = &t->share_memo[i];
            break;
        }
    }
    CrossFileMemo fresh;
    if (!hit) {
        const GuestFdResource *res = guest_file_resource(r->mapping.file);
        KernelStat st = {0};
        if (!res || !res->ops || !res->ops->stat || res->ops->stat(res->metadata, &st) != 0) return 0;
        fresh = (CrossFileMemo){
            .file = r->mapping.file,
            .map_gen = cur_gen,
            .dev = st.dev ? st.dev : r->mapping.dev,
            .ino = st.ino ? st.ino : r->mapping.ino,
            .file_size = (uint64_t)st.size,
            .mtime_ns = (uint64_t)st.mtime.sec * UINT64_C(1000000000) + (uint64_t)st.mtime.nsec,
            .ctime_ns = (uint64_t)st.ctime.sec * UINT64_C(1000000000) + (uint64_t)st.ctime.nsec,
        };
        unsigned slot = (t->share_memo_hand++) & 3u;
        t->share_memo[slot] = fresh;
        hit = &t->share_memo[slot];
    }

    uint32_t baseline = t->model ? (uint32_t)t->model->baseline : 0u;
    *out_key = (IrJitShareKey){
        .dev = hit->dev,
        .ino = hit->ino,
        .file_size = hit->file_size,
        .mtime_ns = hit->mtime_ns,
        .ctime_ns = hit->ctime_ns,
        .file_offset = r->mapping.offset + (pc - r->start.value), // with the bits above the address
        .pc = pc,
        .flavor = ((uint64_t)(t->direct != 0) << 63) | ((uint64_t)t->guest->variant << 40) | ((uint64_t)t->guest->abi->machine << 32) |
                  (uint64_t)baseline,
    };
    return 1;
}

// IrCacheHost's callbacks: the thread.
static size_t thread_read_code(void *ctx, uint64_t at, unsigned char *out, size_t max) {
    return read_code(((CrossThread *)ctx)->memory, at, out, max);
}
static int thread_same_code(void *ctx, uint64_t at, const unsigned char *code, size_t len) {
    const GuestMemory *mem = ((CrossThread *)ctx)->memory;
    if (guest_memory_prefix(mem, (GuestAddress){at}, len, GUEST_EXEC) < len) return 0;
    if (guest_memory_piece(mem, at, len) >= len) {
        const void *host_ptr = guest_memory_data(mem, at);
        if (host_ptr) return memcmp(host_ptr, code, len) == 0;
    }
    unsigned char buf[256];
    for (size_t off = 0; off < len; ) {
        size_t chunk = len - off;
        if (chunk > sizeof(buf)) chunk = sizeof(buf);
        guest_memory_read(mem, at + off, buf, chunk);
        if (memcmp(buf, code + off, chunk) != 0) return 0;
        off += chunk;
    }
    return 1;
}
static int thread_writable(void *ctx, uint64_t at, size_t len) {
    return guest_code_writable(((CrossThread *)ctx)->space, at, len);
}
static int thread_lift(IrCodeCopy *code, IrBlock *block, uint64_t pc) {
    const CrossThread *t = code->ctx;
    const CrossLift from = {.ctx = code, .fetch = ir_code_fetch, .max_insns = 64, .stop_at_call = 1};
    int error = t->guest->lift(block, pc, &from);
    block->direct = t->direct != 0;
    return error;
}

void cross_thread_attach_share(CrossThread *t, IrJitShare *jit_share) {
    if (jit_share) ir_jit_attach_share(&t->jit, jit_share, share_key, t);
    else ir_jit_attach_share(&t->jit, NULL, NULL, NULL);
}

// The thread's CPU, of `guest`, reset. 0 or -1 without memory, with the thread as it was.
static void drop_guest(CrossThread *t) {
    if (t->guest && t->guest->destroy) t->guest->destroy(t->cpu);
}

static int take_guest(CrossThread *t, const CrossGuest *guest) {
    if (t->guest != guest) {
        void *cpu = aligned_new(guest->cpu_bytes);
        if (!cpu) return -1;
        drop_guest(t);
        aligned_free(t->cpu);
        t->cpu = cpu;
        t->guest = guest;
    } else {
        drop_guest(t);
    }
    memset(t->cpu, 0, guest->cpu_bytes);
    ir_jit_set_data_tags(&t->jit, guest->data_tags);
    guest->init(t->cpu, t->model, host_counter);
    return 0;
}

void cross_thread_count_exits(CrossThread *t, int on) { ir_jit_count_exits(&t->jit, on); }

void cross_thread_take_counts(CrossThread *t, _Atomic uint64_t into[CROSS_EXIT_COUNTS]) {
    IrJitStats *st = &t->jit.stats;
    uint64_t *more[CROSS_JIT_COUNTS] = {
        &st->exit_ras_hits, &st->jit_compiled, &st->shared_hits, &st->jit_executed,
        &st->smc_invalidations, &st->arena_flushes, &st->chain_flushes, &st->links_made,
        &st->lookups, &st->revalidations, &st->evictions, &st->space_hits, &st->unshared,
    };
    for (unsigned i = 0; i < CROSS_EXIT_COUNTS; ++i) {
        uint64_t *n = i < IR_JIT_EXIT_KINDS ? &st->exits[i]
                      : i < 2 * IR_JIT_EXIT_KINDS ? &st->exit_misses[i - IR_JIT_EXIT_KINDS]
                                                  : more[i - 2 * IR_JIT_EXIT_KINDS];
        if (*n) atomic_fetch_add_explicit(&into[i], *n, memory_order_relaxed);
        *n = 0;
    }
}

CrossThread *cross_thread_new(const CrossGuest *guest, CrossSpace *space, const GuestCpuModel *model,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn, void *jit_arena,
                              size_t jit_arena_cap) {
    if (!space || !emit_fn || !jit_arena || jit_arena_cap < 4096u) return NULL;
    CrossThread *t = aligned_new(sizeof(*t));
    if (!t) return NULL;
    t->memory = space->memory;
    t->space = space;
    t->model = model;
    if (ir_jit_init(&t->jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 16) != 0) {
        aligned_free(t);
        return NULL;
    }
    if (take_guest(t, guest)) {
        cross_thread_free(t);
        return NULL;
    }
    ir_jit_enable_fast(&t->jit, t, guest_page_host);
    ir_jit_set_extent_host(&t->jit, guest_extent_host);
    ir_jit_attach_space(&t->jit, &space->jit);
    return t;
}

CrossThread *cross_thread_clone(const CrossThread *parent, const void *regs, CrossSpace *space,
                                const GuestCpuModel *model, const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                void *jit_arena, size_t jit_arena_cap, uint64_t stack, uint64_t tls) {
    const CrossGuest *guest = parent->guest;
    CrossThread *t = cross_thread_new(guest, space, model, exec_ops, emit_fn, jit_arena, jit_arena_cap);
    if (!t) return NULL;
    t->direct = parent->direct; // the address space, or a copy of it
    memcpy(t->cpu, parent->cpu, guest->cpu_bytes);
    guest->copied(t->cpu);
    if (regs) guest->load(t->cpu, regs);
    guest->clear_exclusive(t->cpu);
    guest->clone_returns(t->cpu, stack); // 0, on its own stack when it has one
    guest->set_tls(t->cpu, tls);
    return t;
}

void cross_thread_free(CrossThread *t) {
    if (!t) return;
    ir_jit_destroy(&t->jit);
    drop_guest(t);
    aligned_free(t->cpu);
    aligned_free(t);
}

int cross_thread_start(CrossThread *t, const CrossGuest *guest, uint64_t entry, uint64_t sp, uint64_t tls,
                       void *regs) {
    memset(t->share_memo, 0, sizeof(t->share_memo));
    ir_jit_flush(&t->jit);
    if (take_guest(t, guest)) return -LINUX_ENOMEM;
    guest->start(t->cpu, entry, sp);
    guest->set_tls(t->cpu, tls);
    if (regs) guest->save(t->cpu, regs, 0);
    return 0;
}

void cross_thread_set_direct(CrossThread *t, int direct) {
    if (t->direct != (direct != 0)) ir_jit_flush(&t->jit);
    t->direct = direct != 0;
}

uint64_t cross_thread_get_tls(const CrossThread *t) { return t->guest->get_tls(t->cpu); }
void cross_thread_set_tls(CrossThread *t, uint64_t tls) { t->guest->set_tls(t->cpu, tls); }
void *cross_thread_cpu(CrossThread *t) { return t->cpu; }
void cross_thread_call_returned(CrossThread *t, int64_t value) {
    t->guest->call_returned(t->cpu, (uint64_t)value, t->guest->pc(t->cpu));
}

void cross_thread_save_regs(CrossThread *t, void *regs, int for_syscall) { t->guest->save(t->cpu, regs, for_syscall); }

void cross_thread_load_regs(CrossThread *t, const void *regs, uint64_t tls) {
    t->guest->load(t->cpu, regs);
    t->guest->set_tls(t->cpu, tls);
}

int cross_thread_run_slice(CrossThread *t, uint64_t max_blocks, IrExit *out_ex, uint64_t *out_nr,
                           uint64_t out_args[6], KernelGuestFault *out_fault) {
    const CrossGuest *guest = t->guest;
    IrMemory ir_mem = {.ctx = t, .read = guest_ir_read, .write = guest_ir_write};
    IrCacheHost host = {
        .ctx = t,
        .guest = guest->ir,
        .read_code = thread_read_code,
        .same_code = thread_same_code,
        .lift = thread_lift,
        .generation = &t->space->jit.code.count,
        .writable = thread_writable,
        .owner = (uint64_t)(uintptr_t)t,
        .code_sync = &t->space->code_sync,
    };
    uint64_t ran = 0;
    if (ir_jit_run(&t->jit, &host, t->cpu, &ir_mem, max_blocks, &ran, out_ex) != 0) return -1;
    if (out_ex->kind != IR_EXIT_JUMP) guest->clear_exclusive(t->cpu);
    if (out_ex->kind == IR_EXIT_SYSCALL) {
        *out_nr = guest->call(t->cpu, out_args);
    } else if (out_ex->kind == IR_EXIT_FAULT || out_ex->kind == IR_EXIT_TRAP) {
        guest->exit(t->cpu, out_ex, out_fault);
        if (out_ex->kind == IR_EXIT_TRAP && out_ex->trap == IR_TRAP_FETCH &&
            guest_fault_kind(t->memory, out_ex->info, 1, GUEST_EXEC) == IR_FAULT_ACCERR)
            out_fault->code = 2; // SEGV_ACCERR
        out_fault->precise = out_fault->signal > 0;
        if (out_fault->signal <= 0) out_fault->signal = 11;
    }
    return 0;
}

_Noreturn void cross_thread_run(CrossThread *t, KernelTask *task, const CrossRunHost *host, void *context) {
    _Alignas(64) uint64_t regs_words[CROSS_CONTEXT_WORDS];
    GuestContext *regs = (GuestContext *)(void *)regs_words;
    for (;;) {
        if (host->interrupted(context) || task->exiting ||
            atomic_load_explicit(&task->process->freezing, memory_order_acquire) || kernel_signal_deliverable(task)) {
            t->guest->save(t->cpu, regs, 0);
            host->safe_point(context, regs, NULL);
            t->guest->load(t->cpu, regs);
        }

        IrExit ex;
        KernelGuestFault fault = {0};
        // A 32-bit thread's calls are its ABI's (core/syscall_aarch32.c).
        GuestSyscall call = {.regs = regs, .abi = t->guest->abi->machine == GUEST_AARCH32 ? GUEST_AARCH32 : 0};
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        const KernelTask *first = task->process->tasks;
        uint64_t budget = first && first->next_task ? 2048u : 4095u; // others wait for the lock
        int error = cross_thread_run_slice(t, budget, &ex, &call.number, call.args, &fault);
        kernel_lock_release(task);
        if (host->ran) host->ran(context);

        if (error) {
            fprintf(stderr, "vmia: IR JIT execution failed\n");
            host->failed(context);
        }
        switch (ex.kind) {
        case IR_EXIT_JUMP: break;
        case IR_EXIT_SYSCALL:
            t->guest->save(t->cpu, regs, 1);
            host->syscall(context, &call);
            t->guest->load(t->cpu, regs);
            break;
        case IR_EXIT_FAULT:
        case IR_EXIT_TRAP:
            t->guest->save(t->cpu, regs, 0);
            host->safe_point(context, regs, &fault);
            t->guest->load(t->cpu, regs);
            break;
        default:
            fprintf(stderr, "vmia: guest stopped (kind=%u trap=%u fault=%u pc=%#llx addr=%#llx)\n", ex.kind, ex.trap,
                    ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
            host->failed(context);
        }
    }
}

const char *cross_cpu_model(const char *cpu_name, GuestCpuModel *cpu, char *error, size_t capacity) {
    const GuestMachine machine = GUEST_AARCH64;
    int baseline = cpu_name && *cpu_name && strcmp(cpu_name, "host") != 0
                       ? guest_cpu_baseline_parse(machine, cpu_name)
                       : (int)guest_cpu_default_baseline(machine);
    if (baseline < 0) {
        snprintf(error, capacity, "--cpu %s names no AArch64 CPU baseline", cpu_name);
        return error;
    }
    return guest_cpu_model_init(cpu, machine, (GuestCpuBaseline)baseline, NULL, NULL);
}

const char *cross_configure_process(KernelProcess *process, const char *cpu_name, GuestCpuModel *cpu,
                                    char *error, size_t capacity) {
    const char *why = cross_cpu_model(cpu_name, cpu, error, capacity);
    if (why) return why;
    process->machine = GUEST_AARCH64;
    process->compat = KERNEL_COMPAT_AARCH32;
    process->abi = cross_guest_aarch64.abi;
    return kernel_signal_set_cpu(process, cpu) ? "the guest's CPU has no signal frame layout" : NULL;
}
