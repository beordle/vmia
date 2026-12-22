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
    _Atomic uint64_t *map_gen;
    CrossFileMemo share_memo[4];
    unsigned share_memo_hand;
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

static size_t read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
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

static int share_key(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key) {
    CrossThread *t = (CrossThread *)ctx;
    if (!t || !t->memory || !t->map_gen || !out_key) return 0;
    const GuestMemory *mem = t->memory;
    uint64_t at = pc & ~t->guest->pc_tags;
    size_t span = len ? len : 1u;
    if (span > UINT64_MAX - at) return 0;
    size_t idx = 0;
    if (!mm_find_region(mem, at, &idx)) return 0;
    const GuestRegion *r = guest_region_at(mem, idx);
    if (at < r->start.value || span > r->size - (at - r->start.value)) return 0;
    if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC)
        return 0;
    if (!r->mapping.file) return 0;

    uint64_t cur_gen = atomic_load_explicit(t->map_gen, memory_order_acquire);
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
        .file_offset = r->mapping.offset + (at - r->start.value),
        .pc = pc,
        .flavor = ((uint64_t)t->guest->abi->machine << 32) | (uint64_t)baseline,
    };
    return 1;
}

// IrCacheHost's callbacks: the thread.
static size_t thread_read_code(void *ctx, uint64_t at, unsigned char *out, size_t max) {
    return read_code(((CrossThread *)ctx)->memory, at, out, max);
}
static int thread_writable(void *ctx, uint64_t at, size_t len) {
    return guest_code_writable(((CrossThread *)ctx)->memory, at, len);
}
static int thread_lift(void *ctx, IrBlock *block, uint64_t pc) {
    const CrossThread *t = ctx;
    const CrossLift from = {.ctx = t->memory, .fetch = read_code, .max_insns = 64, .stop_at_call = 1};
    return t->guest->lift(block, pc, &from);
}

void cross_thread_attach_share(CrossThread *t, IrJitShare *jit_share) {
    if (jit_share) ir_jit_attach_share(&t->jit, jit_share, share_key, t);
    else ir_jit_attach_share(&t->jit, NULL, NULL, NULL);
}

// The thread's CPU, of `guest`, reset. 0 or -1 without memory, with the thread as it was.
static int take_guest(CrossThread *t, const CrossGuest *guest) {
    if (t->guest != guest) {
        void *cpu = aligned_new(guest->cpu_bytes);
        if (!cpu) return -1;
        aligned_free(t->cpu);
        t->cpu = cpu;
        t->guest = guest;
    }
    memset(t->cpu, 0, guest->cpu_bytes);
    guest->init(t->cpu, t->model, host_counter);
    return 0;
}

CrossThread *cross_thread_new(const CrossGuest *guest, GuestMemory *memory, _Atomic uint64_t *map_gen,
                              const GuestCpuModel *model, const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap) {
    if (!memory || !map_gen || !emit_fn || !jit_arena || jit_arena_cap < 4096u) return NULL;
    CrossThread *t = aligned_new(sizeof(*t));
    if (!t) return NULL;
    t->memory = memory;
    t->map_gen = map_gen;
    t->model = model;
    if (take_guest(t, guest) ||
        ir_jit_init(&t->jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 12) != 0) {
        aligned_free(t->cpu);
        aligned_free(t);
        return NULL;
    }
    ir_jit_enable_fast(&t->jit, memory, guest_page_host);
    ir_jit_set_extent_host(&t->jit, guest_extent_host);
    return t;
}

CrossThread *cross_thread_clone(const CrossThread *parent, const void *regs, GuestMemory *memory,
                                _Atomic uint64_t *map_gen, const GuestCpuModel *model, const IrJitExecOps *exec_ops,
                                IrJitEmitFn emit_fn, void *jit_arena, size_t jit_arena_cap, uint64_t stack,
                                uint64_t tls) {
    const CrossGuest *guest = parent->guest;
    CrossThread *t = cross_thread_new(guest, memory, map_gen, model, exec_ops, emit_fn, jit_arena, jit_arena_cap);
    if (!t) return NULL;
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

uint64_t cross_thread_get_tls(const CrossThread *t) { return t->guest->get_tls(t->cpu); }
void cross_thread_set_tls(CrossThread *t, uint64_t tls) { t->guest->set_tls(t->cpu, tls); }

void cross_thread_save_regs(CrossThread *t, void *regs, int for_syscall) { t->guest->save(t->cpu, regs, for_syscall); }

void cross_thread_load_regs(CrossThread *t, const void *regs, uint64_t tls) {
    t->guest->load(t->cpu, regs);
    t->guest->set_tls(t->cpu, tls);
}

// Up to `max_blocks` of the JIT's blocks, with the address space held (KSYS_LOCK_MM_READ). 0, with
// *out_ex how they ended, a system call's number and arguments, a fault's or trap's signal; -1 when
// the JIT cannot go on.
static int run_slice(CrossThread *t, uint64_t max_blocks, IrExit *out_ex, uint64_t *out_nr,
                     uint64_t out_args[6], KernelGuestFault *out_fault) {
    const CrossGuest *guest = t->guest;
    IrMemory ir_mem = {.ctx = t->memory, .read = guest_ir_read, .write = guest_ir_write};
    IrCacheHost host = {
        .ctx = t,
        .guest = guest->ir,
        .read_code = thread_read_code,
        .lift = thread_lift,
        .generation = t->map_gen,
        .writable = thread_writable,
        .owner = (uint64_t)(uintptr_t)t,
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
        GuestSyscall call = {.regs = regs};
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        const KernelTask *first = task->process->tasks;
        uint64_t budget = first && first->next_task ? 256u : 1024u; // others wait for the lock
        int error = run_slice(t, budget, &ex, &call.number, call.args, &fault);
        kernel_lock_release(task);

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
    process->compat32 = GUEST_ARM;
    process->abi = cross_guest_aarch64.abi;
    return kernel_signal_set_cpu(process, cpu) ? "the guest's CPU has no signal frame layout" : NULL;
}
