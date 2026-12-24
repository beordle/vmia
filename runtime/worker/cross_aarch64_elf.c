#include "worker/cross_aarch64_elf.h"

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/aarch32/lift.h"
#include "core/event/kernel_lock.h"
#include "core/fd/sys_file.h"
#include "core/fs/isa_abi.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(sizeof(struct GuestContext) <= CROSS_AARCH64_CONTEXT_WORDS * sizeof(uint64_t),
               "CROSS_AARCH64_CONTEXT_WORDS fits AArch64 GuestContext");

typedef struct {
    const GuestFileDescription *file;
    uint64_t map_gen;
    uint64_t dev, ino, file_size, mtime_ns, ctime_ns;
} CrossAArch64FileMemo;

// Whose code the IR's callbacks read (IrCacheHost.ctx): the memory, and what its address space
// knows of it (NULL for a runner without one).
typedef struct {
    GuestMemory *memory;
    const CrossAArch64Space *space;
} CrossAArch64Code;

struct CrossAArch64Thread {
    AArch64CpuEnv env;
    AArch64CpuState st;
    _Alignas(16) unsigned char vbuf[32][16];
    IrJit jit;
    int jit_inited;
    GuestMemory *memory;
    CrossAArch64Space *space; // the address space's
    CrossAArch64Code code;
    CrossAArch64FileMemo share_memo[4];
    unsigned share_memo_hand;
};

static GuestAbi g_aarch64_abi_4k;
static _Atomic int g_aarch64_abi_4k_ready;

const GuestAbi *cross_aarch64_guest_abi_4k(void) {
    if (!atomic_load_explicit(&g_aarch64_abi_4k_ready, memory_order_acquire)) {
        GuestAbi tmp = guest_abi_aarch64;
        tmp.page_size = 4096u;
        g_aarch64_abi_4k = tmp;
        atomic_store_explicit(&g_aarch64_abi_4k_ready, 1, memory_order_release);
    }
    return &g_aarch64_abi_4k;
}

const IrGuest *cross_aarch64_ir_guest(void) {
    return &aarch64_ir_guest;
}

size_t cross_aarch64_ir_guests(const IrGuest *out[2]) {
    out[0] = &aarch64_ir_guest;
    out[1] = &aarch32_ir_guest;
    return 2;
}

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap) snprintf(buf, cap, "%s", msg);
}

static uint64_t host_cntvct(void *ctx) {
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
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

static int guest_ir_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_in(mem, addr, out, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_READ);
}

static int guest_ir_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_out(mem, addr, in, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_WRITE);
}

static void *guest_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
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
    const GuestMemory *mem = (const GuestMemory *)ctx;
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

static size_t guest_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const GuestMemory *mem = ((const CrossAArch64Code *)ctx)->memory;
    size_t avail = guest_memory_prefix(mem, (GuestAddress){pc}, max, GUEST_EXEC);
    if (avail == 0) return 0;
    guest_memory_read(mem, pc, out, avail);
    return avail;
}

// ---- The address space's kernel knowledge (CrossAArch64Space) -----------------------------------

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

static int shared_file_known(const CrossAArch64Space *space, uint64_t key) {
    if (!space->shared_len) return 0;
    for (uint32_t i = (uint32_t)key & (space->shared_cap - 1u);; i = (i + 1u) & (space->shared_cap - 1u)) {
        if (space->shared_files[i] == key) return 1;
        if (!space->shared_files[i]) return 0;
    }
}

// 0 once `key` is in the set; -1 without memory for it.
static int shared_file_add(CrossAArch64Space *space, uint64_t key) {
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

int cross_aarch64_space_init(CrossAArch64Space *space) {
    memset(space, 0, sizeof(*space));
    // 2^16 blocks (1 MiB, of which a page costs memory once a block is found in it): a large Android
    // process runs some tens of thousands of the pool's blocks.
    return ir_jit_space_init(&space->jit, 16);
}

void cross_aarch64_space_destroy(CrossAArch64Space *space) {
    ir_jit_space_destroy(&space->jit);
    free(space->shared_files);
    space->shared_files = NULL;
    space->shared_cap = space->shared_len = 0;
}

void cross_aarch64_space_exec(CrossAArch64Space *space) {
    ir_jit_space_reset(&space->jit);
    if (space->shared_files) memset(space->shared_files, 0, space->shared_cap * sizeof(*space->shared_files));
    space->shared_len = 0;
    space->shared_unknown = 0;
}

// Whether [start, end) holds memory guest code runs from now (core/mm tells of a change before it
// makes it). Translations come from executable memory alone (guest_read_code asks for GUEST_EXEC):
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

void cross_aarch64_space_invalidate(CrossAArch64Space *space, const GuestMemory *memory, uint64_t start,
                                    size_t size) {
    uint64_t end = (uint64_t)size > UINT64_MAX - start ? UINT64_MAX : start + size;
    if (end <= start) return;
    // The heap's madvise, munmap and mprotect, which a Java runtime makes all the time, cost each
    // thread the TLB entries of that range and no translation.
    ir_jit_space_memory_changed(&space->jit, start, end);
    if (range_runs_code(memory, start, end)) ir_jit_space_code_changed(&space->jit, start, end);
}

void cross_aarch64_space_shared_view(CrossAArch64Space *space, const GuestMemory *memory, uint64_t start,
                                     size_t size) {
    const GuestRegion *view = size ? guest_region_overlapping(memory, start, start + 1u, NULL) : NULL;
    // Shared anonymous memory has no other view in this address space: code run from it is code a
    // store can change by its own permissions.
    if (view && (view->permissions & GUEST_ANONYMOUS)) return;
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

// Whether a store can change the region's bytes without its mapping changing: the guest's own (a
// writable mapping), another process's or view's (a shared one), or a shared view's of the file a
// private mapping shows (CrossAArch64Space.shared_files).
static int region_code_writable(const CrossAArch64Space *space, const GuestRegion *r) {
    if (r->permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
    if (!space || (r->permissions & GUEST_ANONYMOUS)) return 0;
    uint64_t key = mapping_file_key(&r->mapping);
    if (!key) return 0;
    return space->shared_unknown || shared_file_known(space, key);
}

static int guest_code_writable(void *ctx, uint64_t pc, size_t len) {
    const CrossAArch64Code *code = (const CrossAArch64Code *)ctx;
    const GuestMemory *mem = code->memory;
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
        if (region_code_writable(code->space, guest_region_at(mem, idx))) return 1;
        if (at > UINT64_MAX - page) break;
    }
    return 0;
}

static int guest_lift_a64(void *ctx, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    AArch64LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .stop_at_call = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
}

// An AArch32 thread's blocks (refactor/58-aarch32.md): `pc` is a key, the T bit and ITSTATE in it.
static int guest_lift_a32(void *ctx, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    AArch64LiftOptions opt = {.max_insns = 64};
    return aarch32_lift_block(b, pc, &src, &opt);
}

static int is_mm_syscall(uint64_t nr) {
    // AArch64 asm-generic: shmat(196), shmdt(197), brk(214), munmap(215), mremap(216),
    // mmap(222), mprotect(226), madvise(233).
    return nr == 196 || nr == 197 || nr == 214 || nr == 215 || nr == 216 || nr == 222 || nr == 226 || nr == 233;
}

static void save_a64_context(const AArch64CpuState *st, unsigned char vbuf[32][16],
                             GuestContext *regs, int for_syscall) {
    memset(regs, 0, sizeof(*regs));
    regs->v = vbuf;
    aarch64_cpu_state_save(st, regs);
    if (for_syscall) regs->orig_x0 = regs->x[0];
}

int cross_aarch64_configure_process(KernelProcess *process, GuestMachine program, const char *cpu_name,
                                    GuestCpuModel *out_cpu, GuestCpuAux *out_aux,
                                    char *err_buf, size_t err_cap) {
    if (!process) {
        set_err(err_buf, err_cap, "cross-aarch64: NULL process");
        return -1;
    }
    int baseline = cpu_name && *cpu_name && strcmp(cpu_name, "host") != 0
                       ? guest_cpu_baseline_parse(GUEST_AARCH64, cpu_name)
                       : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "--cpu %s names no AArch64 CPU baseline", cpu_name);
        return -1;
    }
    GuestCpuModel local_cpu;
    GuestCpuModel *cpu = out_cpu ? out_cpu : &local_cpu;
    const char *cpu_err = guest_cpu_model_init(cpu, GUEST_AARCH64, baseline, NULL, NULL);
    if (cpu_err) {
        set_err(err_buf, err_cap, cpu_err);
        return -1;
    }
    process->machine = GUEST_AARCH64;
    (void)kernel_signal_set_cpu(process, cpu);
    cross_aarch64_program_abi(process, program, cpu, out_aux);
    return 0;
}

void cross_aarch64_program_abi(KernelProcess *process, GuestMachine program, const GuestCpuModel *cpu,
                               GuestCpuAux *out_aux) {
    process->abi = program == GUEST_ARM ? &guest_abi_arm32 : cross_aarch64_guest_abi_4k();
    if (out_aux) cross_aarch64_auxv(process, cpu, out_aux);
}

void cross_aarch64_auxv(const KernelProcess *process, const GuestCpuModel *cpu, GuestCpuAux *out) {
    if (process->abi && process->abi->machine == GUEST_ARM)
        *out = (GuestCpuAux){.hwcap = aarch32_hwcap(), .hwcap2 = aarch32_hwcap2(), .platform = AARCH32_PLATFORM};
    else
        guest_cpu_auxv(cpu, out);
}

CrossAArch64Thread *cross_aarch64_thread_new(GuestMemory *memory, CrossAArch64Space *space,
                                             const GuestCpuModel *cpu,
                                             const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                             void *jit_arena, size_t jit_arena_cap) {
    if (!memory || !space || !emit_fn || !jit_arena || jit_arena_cap < 4096u) return NULL;
    CrossAArch64Thread *t = NULL;
    if (posix_memalign((void **)&t, 64, sizeof(*t)) != 0 || !t) return NULL;
    memset(t, 0, sizeof(*t));
    t->memory = memory;
    t->space = space;
    t->code = (CrossAArch64Code){.memory = memory, .space = space};
    t->env = (AArch64CpuEnv){
        .cpu = cpu,
        .cntvct = host_cntvct,
        .cntfrq = UINT64_C(1000000000),
        .ctx = NULL,
    };
    aarch64_cpu_state_init(&t->st, &t->env);
    if (ir_jit_init(&t->jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 15) != 0) {
        free(t);
        return NULL;
    }
    t->jit_inited = 1;
    ir_jit_enable_fast(&t->jit, memory, guest_page_host);
    ir_jit_set_extent_host(&t->jit, guest_extent_host);
    ir_jit_attach_space(&t->jit, &space->jit);
    return t;
}

// The thread's TLS register, the one CLONE_SETTLS sets: TPIDR_EL0, or an AArch32 thread's
// TPIDRURO (TPIDRRO_EL0, arm64's compat clone and its set_tls). TPIDRURW (TPIDR_EL0) an AArch32
// program sets itself.
static uint64_t *thread_tls(AArch64CpuState *st) {
    return st->aarch32 ? &st->tpidrro_el0 : &st->tpidr_el0;
}

CrossAArch64Thread *cross_aarch64_thread_clone(const CrossAArch64Thread *parent,
                                               const void *parent_opaque_regs,
                                               GuestMemory *memory, CrossAArch64Space *space,
                                               const GuestCpuModel *cpu,
                                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                               void *jit_arena, size_t jit_arena_cap,
                                               uint64_t stack, uint64_t tls) {
    if (!parent) return NULL;
    CrossAArch64Thread *t = cross_aarch64_thread_new(memory, space, cpu, exec_ops, emit_fn,
                                                     jit_arena, jit_arena_cap);
    if (!t) return NULL;
    t->st = parent->st;
    t->st.env = &t->env;
    memcpy(t->vbuf, parent->vbuf, sizeof(t->vbuf));
    if (parent_opaque_regs) {
        aarch64_cpu_state_load(&t->st, (const GuestContext *)parent_opaque_regs);
        memcpy(t->vbuf, t->st.vreg, sizeof(t->vbuf));
    }
    t->st.excl_addr = 0;
    t->st.excl_size = 0;
    t->st.sync_nlo = t->st.sync_hi = 0; // the parent's, taken by the parent
    t->st.x[0] = 0; // clone / fork returns 0 in child
    if (t->st.aarch32) {
        if (stack) t->st.x[13] = (uint32_t)stack; // an AArch32 child's stack is r13
        tls = (uint32_t)tls;
    } else if (stack) {
        t->st.sp = stack;
    }
    *thread_tls(&t->st) = tls;
    return t;
}

static int cross_aarch64_share_key(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key) {
    CrossAArch64Thread *t = (CrossAArch64Thread *)ctx;
    if (!t || !t->memory || !t->space || !out_key) return 0;
    const GuestMemory *mem = t->memory;
    size_t span = len ? len : 1u;
    // An AArch32 block's pc is its key, the address with the instruction set and IT state above it
    // (arch/aarch32/lift.h): the file offset keeps them, so that the code of one address lifted in
    // another state is another entry.
    uint64_t addr = t->st.aarch32 ? aarch32_key_address(pc) : pc;
    if (span > UINT64_MAX - addr) return 0;
    size_t idx = 0;
    if (!mm_find_region(mem, addr, &idx)) return 0;
    const GuestRegion *r = guest_region_at(mem, idx);
    if (addr < r->start.value || span > r->size - (addr - r->start.value)) return 0;
    if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC)
        return 0;
    if (!r->mapping.file || region_code_writable(t->space, r)) return 0;

    uint64_t cur_gen = atomic_load_explicit(&t->space->jit.code.count, memory_order_acquire);
    const CrossAArch64FileMemo *hit = NULL;
    for (unsigned i = 0; i < 4u; ++i) {
        if (t->share_memo[i].file == r->mapping.file && t->share_memo[i].map_gen == cur_gen) {
            hit = &t->share_memo[i];
            break;
        }
    }
    CrossAArch64FileMemo fresh;
    if (!hit) {
        const GuestFdResource *res = guest_file_resource(r->mapping.file);
        KernelStat st = {0};
        if (!res || !res->ops || !res->ops->stat || res->ops->stat(res->metadata, &st) != 0) return 0;
        fresh = (CrossAArch64FileMemo){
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

    uint32_t baseline = t->env.cpu ? (uint32_t)t->env.cpu->baseline : 0u;
    *out_key = (IrJitShareKey){
        .dev = hit->dev,
        .ino = hit->ino,
        .file_size = hit->file_size,
        .mtime_ns = hit->mtime_ns,
        .ctime_ns = hit->ctime_ns,
        .file_offset = r->mapping.offset + (pc - r->start.value),
        .pc = pc,
        .flavor = ((uint64_t)(t->st.aarch32 ? GUEST_ARM : GUEST_AARCH64) << 32) | (uint64_t)baseline,
    };
    return 1;
}

void cross_aarch64_thread_attach_share(CrossAArch64Thread *t, IrJitShare *share) {
    if (!t || !t->jit_inited) return;
    if (share) ir_jit_attach_share(&t->jit, share, cross_aarch64_share_key, t);
    else ir_jit_attach_share(&t->jit, NULL, NULL, NULL);
}

void cross_aarch64_thread_count_exits(CrossAArch64Thread *t, int on) {
    if (t && t->jit_inited) ir_jit_count_exits(&t->jit, on);
}

void cross_aarch64_thread_take_counts(CrossAArch64Thread *t, _Atomic uint64_t into[CROSS_AARCH64_EXIT_COUNTS]) {
    if (!t || !t->jit_inited) return;
    IrJitStats *st = &t->jit.stats;
    uint64_t *more[CROSS_AARCH64_JIT_COUNTS] = {
        &st->exit_ras_hits, &st->jit_compiled, &st->shared_hits, &st->jit_executed,
        &st->smc_invalidations, &st->arena_flushes, &st->chain_flushes, &st->links_made,
        &st->lookups, &st->revalidations, &st->evictions, &st->space_hits, &st->unshared,
    };
    for (unsigned i = 0; i < CROSS_AARCH64_EXIT_COUNTS; ++i) {
        uint64_t *n = i < IR_JIT_EXIT_KINDS ? &st->exits[i]
                      : i < 2 * IR_JIT_EXIT_KINDS ? &st->exit_misses[i - IR_JIT_EXIT_KINDS]
                                                  : more[i - 2 * IR_JIT_EXIT_KINDS];
        if (*n) atomic_fetch_add_explicit(&into[i], *n, memory_order_relaxed);
        *n = 0;
    }
}

void cross_aarch64_thread_free(CrossAArch64Thread *t) {
    if (!t) return;
    if (t->jit_inited) {
        ir_jit_destroy(&t->jit);
        t->jit_inited = 0;
    }
    free(t);
}

void cross_aarch64_thread_start(CrossAArch64Thread *t, uint64_t entry, uint64_t sp,
                                uint64_t tls, void *opaque_regs, int aarch32) {
    if (!t) return;
    memset(t->share_memo, 0, sizeof(t->share_memo));
    if (t->jit_inited) ir_jit_flush(&t->jit);
    aarch64_cpu_state_init(&t->st, &t->env);
    if (aarch32) {
        // An AArch32 program starts in the instruction set its entry names (bit 0: Thumb), r13 its
        // stack, its registers 0 (arm64's compat start_thread).
        t->st.aarch32 = 1;
        t->st.pc = aarch32_key((uint32_t)entry, (int)(entry & 1u), 0);
        t->st.x[13] = (uint32_t)sp;
        tls = (uint32_t)tls;
    } else {
        t->st.pc = entry;
        t->st.sp = sp;
    }
    *thread_tls(&t->st) = tls;
    memset(t->vbuf, 0, sizeof(t->vbuf));
    if (opaque_regs) save_a64_context(&t->st, t->vbuf, (GuestContext *)opaque_regs, 0);
}

uint64_t cross_aarch64_thread_get_tls(const CrossAArch64Thread *t) {
    return !t ? 0 : t->st.aarch32 ? t->st.tpidrro_el0 : t->st.tpidr_el0;
}

void cross_aarch64_thread_set_tls(CrossAArch64Thread *t, uint64_t tls) {
    if (t) *thread_tls(&t->st) = t->st.aarch32 ? (uint32_t)tls : tls;
}

int cross_aarch64_thread_aarch32(const CrossAArch64Thread *t) {
    return t && t->st.aarch32;
}

void cross_aarch64_thread_save_regs(CrossAArch64Thread *t, void *opaque_regs, int for_syscall) {
    if (!t || !opaque_regs) return;
    save_a64_context(&t->st, t->vbuf, (GuestContext *)opaque_regs, for_syscall);
}

void cross_aarch64_thread_load_regs(CrossAArch64Thread *t, const void *opaque_regs, uint64_t tls) {
    if (!t || !opaque_regs) return;
    aarch64_cpu_state_load(&t->st, (const GuestContext *)opaque_regs);
    *thread_tls(&t->st) = t->st.aarch32 ? (uint32_t)tls : tls;
}

void cross_aarch64_thread_isa_load(CrossAArch64Thread *t, const struct vmia_isa_run *run) {
    memcpy(t->vbuf, run->v, sizeof(t->vbuf));
    GuestContext regs = {.sp = run->sp, .pc = run->pc, .pstate = run->pstate & 0xf0000000u,
                         .fpsr = run->fpsr, .fpcr = run->fpcr, .v = t->vbuf};
    memcpy(regs.x, run->x, sizeof(regs.x));
    aarch64_cpu_state_load(&t->st, &regs);
    t->st.tpidr_el0 = run->tpidr_el0;
}

void cross_aarch64_thread_isa_save(const CrossAArch64Thread *t, struct vmia_isa_run *run) {
    GuestContext regs = {.v = run->v};
    aarch64_cpu_state_save(&t->st, &regs);
    memcpy(run->x, regs.x, sizeof(run->x));
    run->sp = regs.sp;
    run->pc = regs.pc;
    run->pstate = regs.pstate & 0xf0000000u;
    run->fpcr = regs.fpcr;
    run->fpsr = regs.fpsr;
    run->tpidr_el0 = t->st.tpidr_el0;
}

void cross_aarch64_thread_syscall_result(CrossAArch64Thread *t, int64_t value) { t->st.x[0] = (uint64_t)value; }

int cross_aarch64_thread_hvc(CrossAArch64Thread *t, const IrExit *ex, uint32_t *imm) {
    enum { HVC = 0xd4000002u, HVC_MASK = 0xffe0001fu };
    // The front end has no hvc: an undefined instruction's trap, with its word (aarch64_cpu_exit).
    uint32_t insn = (uint32_t)t->st.exit_info[3];
    if (ex->kind != IR_EXIT_TRAP || ex->trap != IR_TRAP_ILLEGAL || (insn & HVC_MASK) != HVC) return 0;
    *imm = insn >> 5 & 0xffffu;
    t->st.pc += 4;
    return 1;
}

int cross_aarch64_thread_run_slice(CrossAArch64Thread *t, uint64_t max_blocks, IrExit *out_ex,
                                   uint64_t *out_nr, uint64_t out_args[6],
                                   KernelGuestFault *out_fault) {
    if (!t || !out_ex) return -1;
    IrMemory ir_mem = {
        .ctx = t->memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    int a32 = t->st.aarch32 != 0;
    IrCacheHost host = {
        .ctx = &t->code,
        .guest = a32 ? &aarch32_ir_guest : &aarch64_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = a32 ? guest_lift_a32 : guest_lift_a64,
        .generation = &t->space->jit.code.count,
        .writable = guest_code_writable,
        .owner = (uint64_t)(uintptr_t)t,
        .code_sync = &t->space->code_sync,
    };
    uint64_t ran = 0;
    if (ir_jit_run(&t->jit, &host, &t->st, &ir_mem, max_blocks, &ran, out_ex) != 0) return -1;
    if (out_ex->kind != IR_EXIT_JUMP) {
        t->st.excl_addr = 0;
        t->st.excl_size = 0;
    }
    if (out_ex->kind == IR_EXIT_SYSCALL) {
        // AArch32's number is r7 (svc #0, EABI), AArch64's x8.
        if (out_nr) *out_nr = a32 ? (uint32_t)t->st.x[7] : t->st.x[8];
        if (out_args) {
            for (int i = 0; i < 6; ++i) out_args[i] = t->st.x[i];
        }
    } else if (out_ex->kind == IR_EXIT_FAULT || out_ex->kind == IR_EXIT_TRAP) {
        if (a32) aarch32_cpu_exit(&t->st, out_ex);
        else aarch64_cpu_exit(&t->st, out_ex);
        if (out_ex->kind == IR_EXIT_TRAP && out_ex->trap == IR_TRAP_FETCH &&
            guest_fault_kind(t->memory, out_ex->info, 1, GUEST_EXEC) == IR_FAULT_ACCERR) {
            t->st.exit_info[1] = 2; // SEGV_ACCERR
        }
        if (out_fault) {
            int sig = (int)t->st.exit_info[0];
            *out_fault = (KernelGuestFault){
                .signal = sig > 0 ? sig : 11,
                .code = (int32_t)t->st.exit_info[1],
                .address = t->st.exit_info[2],
                .esr = (uint32_t)t->st.exit_info[3],
                .precise = sig > 0,
            };
        }
    }
    return 0;
}

int cross_aarch64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                               void *jit_arena, size_t jit_arena_cap,
                               char *err_buf, size_t err_cap) {
    if (!task || !task->process || !memory || !emit_fn || !jit_arena || jit_arena_cap < 4096u) {
        set_err(err_buf, err_cap, "cross-aarch64: invalid runner arguments");
        return 125;
    }

    GuestCpuModel cpu;
    int baseline = (int)guest_cpu_default_baseline(GUEST_AARCH64);
    const char *cpu_err = guest_cpu_model_init(&cpu, GUEST_AARCH64, baseline, NULL, NULL);
    if (cpu_err) {
        set_err(err_buf, err_cap, cpu_err);
        return 125;
    }

    AArch64CpuEnv env = {
        .cpu = &cpu,
        .cntvct = host_cntvct,
        .cntfrq = UINT64_C(1000000000),
        .ctx = NULL,
    };
    AArch64CpuState st;
    aarch64_cpu_state_init(&st, &env);
    st.pc = entry;
    st.sp = sp;
    _Alignas(16) unsigned char vbuf[32][16];
    memset(vbuf, 0, sizeof(vbuf));

    IrJit jit;
    if (ir_jit_init(&jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 15) != 0) {
        set_err(err_buf, err_cap, "cross-aarch64: cannot initialize IR JIT");
        return 125;
    }
    ir_jit_enable_fast(&jit, memory, guest_page_host);
    ir_jit_set_extent_host(&jit, guest_extent_host);

    _Atomic uint64_t map_gen = 1;
    IrCodeSync code_sync = {0}; // this one process's
    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    CrossAArch64Code code = {.memory = memory, .space = NULL};
    IrCacheHost host = {
        .ctx = &code,
        .guest = &aarch64_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_a64,
        .generation = &map_gen,
        .writable = guest_code_writable,
        .owner = 1,
        .code_sync = &code_sync,
    };

    GuestMachine saved_machine = task->process->machine;
    const GuestAbi *saved_abi = task->process->abi;
    GuestAbi a64_abi = *cross_aarch64_guest_abi_4k();
    if (memory->page_size) a64_abi.page_size = memory->page_size;
    KernelTask *saved_current = kernel_current;
    task->process->machine = GUEST_AARCH64;
    task->process->abi = &a64_abi;
    (void)kernel_signal_set_cpu(task->process, &cpu);
    kernel_current = task;

    int exit_code = 125;
    for (;;) {
        IrExit ex;
        uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &ir_mem, 4096, &ran, &ex) != 0) {
            set_err(err_buf, err_cap, "cross-aarch64: IR JIT execution failed");
            exit_code = 125;
            break;
        }
        if (ex.kind == IR_EXIT_JUMP) continue;
        st.excl_addr = 0;
        st.excl_size = 0;

        if (ex.kind == IR_EXIT_SYSCALL) {
            uint64_t nr = st.x[8];
            if (nr == 220 || nr == 435 || nr == 221 || nr == 281 || nr == 117) {
                st.x[0] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
                continue;
            }

            GuestContext regs;
            save_a64_context(&st, vbuf, &regs, 1);
            task->regs = &regs;
            GuestSyscall call = {
                .number = nr,
                .args = {st.x[0], st.x[1], st.x[2], st.x[3], st.x[4], st.x[5]},
                .regs = &regs,
            };
            GuestSyscallResult result = linux_aarch64_syscall(task, &call);
            if (result.exited) {
                task->regs = NULL;
                kernel_lock_release(task);
                exit_code = (nr == 93 || nr == 94) ? (int)(st.x[0] & 0xffu) : (int)(result.value & 0xffu);
                break;
            }
            task->regs = &regs;
            (void)kernel_syscall_exit(task, nr, result.value);
            task->regs = NULL;
            kernel_lock_release(task);
            aarch64_cpu_state_load(&st, &regs);
            if (is_mm_syscall(nr)) {
                atomic_fetch_add_explicit(&map_gen, 1, memory_order_release);
            }
            if (task->exiting) {
                exit_code = 0;
                break;
            }
            continue;
        }

        if (ex.kind == IR_EXIT_FAULT || ex.kind == IR_EXIT_TRAP) {
            aarch64_cpu_exit(&st, &ex);
            if (ex.kind == IR_EXIT_TRAP && ex.trap == IR_TRAP_FETCH &&
                guest_fault_kind(memory, ex.info, 1, GUEST_EXEC) == IR_FAULT_ACCERR) {
                st.exit_info[1] = 2; // SEGV_ACCERR
            }
            int sig = (int)st.exit_info[0];
            if (sig > 0 && kernel_signal_delivers(task->process)) {
                GuestContext regs;
                save_a64_context(&st, vbuf, &regs, 0);
                kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
                task->regs = &regs;
                task->fault_esr = (uint32_t)st.exit_info[3];
                kernel_signal_fault(task, sig, (int32_t)st.exit_info[1], st.exit_info[2]);
                task->regs = NULL;
                int ending = task->exiting || kernel_process_ending(task->process) >= 0;
                kernel_lock_release(task);
                if (ending) {
                    exit_code = 128 + sig;
                    break;
                }
                aarch64_cpu_state_load(&st, &regs);
                continue;
            }
        }

        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "cross-aarch64: guest stopped (kind=%u trap=%u fault=%u pc=0x%llx addr=0x%llx)",
                     ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
        }
        exit_code = 125;
        break;
    }

    kernel_current = saved_current;
    task->process->abi = saved_abi;
    task->process->machine = saved_machine;
    ir_jit_destroy(&jit);
    return exit_code;
}
