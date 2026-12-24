#include "worker/cross_aarch64_elf.h"

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "core/event/kernel_lock.h"
#include "core/fd/sys_file.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/util/debug_options.h"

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

struct CrossAArch64Thread {
    AArch64CpuEnv env;
    AArch64CpuState st;
    _Alignas(16) unsigned char vbuf[32][16];
    IrJit jit;
    int jit_inited;
    int darwin_mode;
    int direct_mmu;
    GuestMemory *memory;
    _Atomic uint64_t *map_gen;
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

static inline uint64_t a64_strip_tbi(uint64_t addr) {
    return addr & UINT64_C(0x00ffffffffffffff);
}

static int guest_ir_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    addr = a64_strip_tbi(addr);
    return guest_copy_in(mem, addr, out, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_READ);
}

static int guest_ir_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    addr = a64_strip_tbi(addr);
    return guest_copy_out(mem, addr, in, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_WRITE);
}

static void *guest_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    // Strip ARM64 TBI top byte so tagged ObjC/Swift pointers hit the inline 4 KiB software TLB
    // at zero extra JIT cost: delta = host_page - tagged_page_addr wraps cleanly in 64-bit arithmetic.
    page_addr = a64_strip_tbi(page_addr);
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

    if ((r->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)) != (GUEST_READ | GUEST_WRITE))
        return 0;
    if ((r->permissions & GUEST_SHARED) && r->mapping.file) return 0;
    if (r->size < 4096u || r->size > UINT64_MAX - r->start.value) return 0;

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
    const GuestMemory *mem = (const GuestMemory *)ctx;
    size_t avail = guest_memory_prefix(mem, (GuestAddress){pc}, max, GUEST_EXEC);
    if (avail == 0) return 0;
    guest_memory_read(mem, pc, out, avail);
    return avail;
}

static int guest_code_writable(void *ctx, uint64_t pc, size_t len) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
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
        if (guest_region_at(mem, idx)->permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
        if (at > UINT64_MAX - page) break;
    }
    return 0;
}

static int guest_amx_read(void *ctx, uint64_t addr, void *dst, size_t len) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_in(mem, a64_strip_tbi(addr), dst, len) == 0 ? 0 : -1;
}

static int guest_amx_write(void *ctx, uint64_t addr, const void *src, size_t len) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_out(mem, a64_strip_tbi(addr), src, len) == 0 ? 0 : -1;
}

static size_t thread_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const CrossAArch64Thread *t = (const CrossAArch64Thread *)ctx;
    return guest_read_code(t->memory, pc, out, max);
}

static int thread_code_writable(void *ctx, uint64_t pc, size_t len) {
    const CrossAArch64Thread *t = (const CrossAArch64Thread *)ctx;
    return guest_code_writable(t->memory, pc, len);
}

static int thread_lift_a64(void *ctx, IrBlock *b, uint64_t pc) {
    const CrossAArch64Thread *t = (const CrossAArch64Thread *)ctx;
    AArch64LiftSource src = {.ctx = t->memory, .fetch = guest_read_code};
    AArch64LiftOptions opt = {
        .max_insns = 64,
        .no_optimize = 0,
        .superblock = 1,
        .stop_at_call = 1,
        .darwin = t->darwin_mode,
    };
    return aarch64_lift_block(b, pc, &src, &opt);
}

static int guest_lift_a64(void *ctx, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    AArch64LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .stop_at_call = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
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

int cross_aarch64_configure_process(KernelProcess *process, const char *cpu_name,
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
    process->abi = cross_aarch64_guest_abi_4k();
    (void)kernel_signal_set_cpu(process, cpu);
    if (out_aux) guest_cpu_auxv(cpu, out_aux);
    return 0;
}

CrossAArch64Thread *cross_aarch64_thread_new(GuestMemory *memory, _Atomic uint64_t *map_gen,
                                             const GuestCpuModel *cpu,
                                             const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                             void *jit_arena, size_t jit_arena_cap) {
    if (!memory || !map_gen || !emit_fn || !jit_arena || jit_arena_cap < 4096u) return NULL;
    CrossAArch64Thread *t = NULL;
    if (posix_memalign((void **)&t, 64, sizeof(*t)) != 0 || !t) return NULL;
    memset(t, 0, sizeof(*t));
    t->memory = memory;
    t->map_gen = map_gen;
    t->env = (AArch64CpuEnv){
        .cpu = cpu,
        .cntvct = host_cntvct,
        .cntfrq = UINT64_C(1000000000),
        .amx_read = guest_amx_read,
        .amx_write = guest_amx_write,
        .ctx = memory,
    };
    aarch64_cpu_state_init(&t->st, &t->env);
    if (ir_jit_init(&t->jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 17) != 0) {
        free(t);
        return NULL;
    }
    t->jit_inited = 1;
    ir_jit_enable_fast(&t->jit, memory, guest_page_host);
    ir_jit_set_extent_host(&t->jit, guest_extent_host);
    return t;
}

CrossAArch64Thread *cross_aarch64_thread_clone(const CrossAArch64Thread *parent,
                                               const void *parent_opaque_regs,
                                               GuestMemory *memory, _Atomic uint64_t *map_gen,
                                               const GuestCpuModel *cpu,
                                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                               void *jit_arena, size_t jit_arena_cap,
                                               uint64_t stack, uint64_t tls) {
    if (!parent) return NULL;
    CrossAArch64Thread *t = cross_aarch64_thread_new(memory, map_gen, cpu, exec_ops, emit_fn,
                                                     jit_arena, jit_arena_cap);
    if (!t) return NULL;
    t->st = parent->st;
    t->st.amx = NULL;
    t->st.env = &t->env;
    t->darwin_mode = parent->darwin_mode;
    t->direct_mmu = parent->direct_mmu;
    memcpy(t->vbuf, parent->vbuf, sizeof(t->vbuf));
    if (parent_opaque_regs) {
        aarch64_cpu_state_load(&t->st, (const GuestContext *)parent_opaque_regs);
        memcpy(t->vbuf, t->st.vreg, sizeof(t->vbuf));
    }
    t->st.excl_addr = 0;
    t->st.excl_size = 0;
    t->st.x[0] = 0; // clone / fork returns 0 in child
    if (stack) t->st.sp = stack;
    t->st.tpidr_el0 = tls;
    return t;
}

static int cross_aarch64_share_key(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key) {
    CrossAArch64Thread *t = (CrossAArch64Thread *)ctx;
    if (!t || !t->memory || !t->map_gen || !out_key) return 0;
    const GuestMemory *mem = t->memory;
    size_t span = len ? len : 1u;
    if (span > UINT64_MAX - pc) return 0;
    size_t idx = 0;
    if (!mm_find_region(mem, pc, &idx)) return 0;
    const GuestRegion *r = guest_region_at(mem, idx);
    if (pc < r->start.value || span > r->size - (pc - r->start.value)) return 0;
    if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC)
        return 0;
    if (!r->mapping.file) return 0;

    uint64_t cur_gen = atomic_load_explicit(t->map_gen, memory_order_acquire);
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
        .flavor = ((uint64_t)(t->direct_mmu ? 1u : 0u) << 41) |
                  ((uint64_t)(t->darwin_mode ? 1u : 0u) << 40) |
                  ((uint64_t)GUEST_AARCH64 << 32) | (uint64_t)baseline,
    };
    return 1;
}

void cross_aarch64_thread_attach_share(CrossAArch64Thread *t, IrJitShare *share) {
    if (!t || !t->jit_inited) return;
    if (share) ir_jit_attach_share(&t->jit, share, cross_aarch64_share_key, t);
    else ir_jit_attach_share(&t->jit, NULL, NULL, NULL);
}

void cross_aarch64_thread_free(CrossAArch64Thread *t) {
    if (!t) return;
    aarch64_cpu_state_destroy(&t->st);
    if (t->jit_inited) {
        ir_jit_destroy(&t->jit);
        t->jit_inited = 0;
    }
    free(t);
}

void cross_aarch64_thread_start(CrossAArch64Thread *t, uint64_t entry, uint64_t sp,
                                uint64_t tls, void *opaque_regs) {
    if (!t) return;
    memset(t->share_memo, 0, sizeof(t->share_memo));
    if (t->jit_inited) ir_jit_flush(&t->jit);
    aarch64_cpu_state_init(&t->st, &t->env);
    t->st.pc = entry;
    t->st.sp = sp;
    t->st.tpidr_el0 = tls;
    memset(t->vbuf, 0, sizeof(t->vbuf));
    if (opaque_regs) save_a64_context(&t->st, t->vbuf, (GuestContext *)opaque_regs, 0);
}

uint64_t cross_aarch64_thread_get_tls(const CrossAArch64Thread *t) {
    return t ? t->st.tpidr_el0 : 0;
}

void cross_aarch64_thread_set_tls(CrossAArch64Thread *t, uint64_t tls) {
    if (t) t->st.tpidr_el0 = tls;
}

void cross_aarch64_thread_save_regs(CrossAArch64Thread *t, void *opaque_regs, int for_syscall) {
    if (!t || !opaque_regs) return;
    save_a64_context(&t->st, t->vbuf, (GuestContext *)opaque_regs, for_syscall);
}

void cross_aarch64_thread_load_regs(CrossAArch64Thread *t, const void *opaque_regs, uint64_t tls) {
    if (!t || !opaque_regs) return;
    aarch64_cpu_state_load(&t->st, (const GuestContext *)opaque_regs);
    t->st.tpidr_el0 = tls;
}

void cross_aarch64_thread_set_darwin(CrossAArch64Thread *t, int darwin) {
    if (!t) return;
    int want = darwin ? 1 : 0;
    if (t->darwin_mode != want) {
        t->darwin_mode = want;
        if (t->jit_inited) ir_jit_flush(&t->jit);
    }
}

void cross_aarch64_thread_set_direct_mmu(CrossAArch64Thread *t, int direct_mmu) {
    if (!t) return;
    t->direct_mmu = direct_mmu ? 1 : 0;
}

void cross_aarch64_thread_sync_direct_gpins(CrossAArch64Thread *t, const uint64_t gpins[4]) {
    if (!t || !gpins) return;
    // Matches aarch64_ir_guest.pinned_offsets: {X0, X1, X30, SP}.
    t->st.x[0] = gpins[0];
    t->st.x[1] = gpins[1];
    t->st.x[30] = gpins[2];
    t->st.sp = gpins[3];
}

void cross_aarch64_darwin_load_start(CrossAArch64Thread *t, const DarwinThreadStart *start) {
    if (!t || !start) return;
    t->darwin_mode = 1;
    GuestContext regs = {.sp = start->sp, .pc = start->pc};
    memcpy(regs.x, start->registers, sizeof(start->registers));
    memset(t->vbuf, 0, sizeof(t->vbuf));
    regs.v = t->vbuf;
    aarch64_cpu_state_load(&t->st, &regs);
    t->st.tpidr_el0 = start->tls;
}

void cross_aarch64_darwin_recover_pc(KernelTask *task, void *opaque_regs) {
    if (!task || !opaque_regs) return;
    GuestContext *regs = (GuestContext *)opaque_regs;
    regs->pc = kernel_darwin_recover_pc(task, regs->pc);
}

GuestSyscallResult cross_aarch64_darwin_syscall(KernelTask *task, const DarwinHost *host,
                                                void *opaque_regs, uint64_t *tls_io,
                                                int64_t *out_number, uint64_t *out_second,
                                                DarwinThreadStart *out_cont, uint64_t *out_saved_pc) {
    GuestContext *regs = (GuestContext *)opaque_regs;
    int64_t number = (int64_t)regs->x[16];
    uint64_t second_result = regs->x[1];
    uint64_t saved_pc = regs->pc;
    DarwinThreadStart continuation = {0};
    GuestSyscallResult result = kernel_darwin_syscall(
        task, host, number, regs->x, tls_io, &second_result, &continuation);
    if (number == 2 && result.value >= 0) second_result = (result.value == 0);
    if (out_number) *out_number = number;
    if (out_second) *out_second = second_result;
    if (out_cont) *out_cont = continuation;
    if (out_saved_pc) *out_saved_pc = saved_pc;
    return result;
}

void cross_aarch64_darwin_apply_result(void *opaque_regs, uint64_t saved_pc, int64_t number,
                                       GuestSyscallResult result, uint64_t second_result,
                                       const DarwinThreadStart *cont, uint64_t *tls_io) {
    GuestContext *regs = (GuestContext *)opaque_regs;
    if (regs->pc == saved_pc) {
        kernel_darwin_apply_syscall_result(
            number, result, second_result, cont,
            regs->x, &regs->sp, &regs->pstate, tls_io, &regs->pc);
    }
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
    IrCacheHost host = {
        .ctx = t,
        .guest = &aarch64_ir_guest,
        .read_code = thread_read_code,
        .same_code = NULL,
        .lift = thread_lift_a64,
        .generation = t->map_gen,
        .writable = thread_code_writable,
        .owner = (uint64_t)(uintptr_t)t,
    };
    uint64_t ran = 0;
    if (ir_jit_run(&t->jit, &host, &t->st, &ir_mem, max_blocks, &ran, out_ex) != 0) return -1;
    if (out_ex->kind != IR_EXIT_JUMP) {
        t->st.excl_addr = 0;
        t->st.excl_size = 0;
    }
    if (out_ex->kind == IR_EXIT_SYSCALL) {
        if (out_nr) *out_nr = t->darwin_mode ? t->st.x[16] : t->st.x[8];
        if (out_args) {
            for (int i = 0; i < 6; ++i) out_args[i] = t->st.x[i];
        }
    } else if (out_ex->kind == IR_EXIT_FAULT || out_ex->kind == IR_EXIT_TRAP) {
        if (t->darwin_mode &&
            (debug_option("darwin-service-trace") ||
             (out_ex->kind == IR_EXIT_TRAP &&
              (out_ex->trap == IR_TRAP_UNIMPLEMENTED || out_ex->trap == IR_TRAP_ILLEGAL)))) {
            uint32_t raw_insn = 0;
            (void)guest_ir_read(t->memory, out_ex->pc, &raw_insn, 4);
            fprintf(stderr, "vmia a64-ir kind=%u trap=%u fault=%u pc=%#llx insn=%#010x info=%#llx sp=%#llx x0=%#llx x30=%#llx\n",
                    out_ex->kind, out_ex->trap, out_ex->fault,
                    (unsigned long long)out_ex->pc, raw_insn, (unsigned long long)out_ex->info,
                    (unsigned long long)t->st.sp, (unsigned long long)t->st.x[0],
                    (unsigned long long)t->st.x[30]);
        }
        aarch64_cpu_exit(&t->st, out_ex);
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
    if (ir_jit_init(&jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 12) != 0) {
        set_err(err_buf, err_cap, "cross-aarch64: cannot initialize IR JIT");
        return 125;
    }
    ir_jit_enable_fast(&jit, memory, guest_page_host);
    ir_jit_set_extent_host(&jit, guest_extent_host);

    _Atomic uint64_t map_gen = 1;
    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = memory,
        .guest = &aarch64_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_a64,
        .generation = &map_gen,
        .writable = guest_code_writable,
        .owner = 1,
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
