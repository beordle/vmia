// Single-vCPU test adapter. Both Wasm modules have independent linear memories.
// Keep all fixture-specific layout and page-table details outside the engine.
#include "worker/external_aarch64.h"
#include "core/guest.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define IMPORT(name) __attribute__((import_module("linux"), import_name(#name)))
IMPORT(read_pte) uint64_t read_pte(uint64_t addr);
IMPORT(copy_in) void copy_in(void *buf, uint64_t addr, unsigned size);
IMPORT(copy_out) void copy_out(uint64_t addr, const void *buf, unsigned size);
IMPORT(interrupted) int interrupted(uint64_t addr);

typedef struct {
    uint64_t base, pgd, pending, budget, count;
    uint32_t reason, access;
    uint64_t address, instruction;
} Cpu;
typedef struct {
    uint64_t x[31], sp, pc;
    uint32_t nzcv, fpcr, fpsr, pad;
    uint64_t tls;
    unsigned char simd[512];
} Regs;
_Static_assert(sizeof(Cpu) == 64 && offsetof(Regs, simd) == 288 && sizeof(Regs) == 800, "guest ABI");

enum { PAGE = 4096, VALID = 1, READ = 2, WRITE = 4, EXEC = 8, USER = 16, ACCESSED = 64, DIRTY = 128 };
typedef struct Frame {
    struct Frame *next;
    uint64_t physical;
    void *data;
    int writable;
} Frame;
typedef struct {
    Cpu cpu;
    Frame *frames;
} Run;

static int pending(void *ctx) {
    Run *run = ctx;
    return run->cpu.pending && interrupted(run->cpu.pending);
}

static int resolve(void *ctx, uint64_t va, enum ExternalAccess op, uintptr_t *frame, unsigned *permissions) {
    Run *run = ctx;
    uint64_t physical = run->cpu.pgd;
    unsigned flags = 0;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t offset = ((va >> shift) & 511) * 8;
        uint64_t pte = read_pte(run->cpu.base + physical + offset);
        if (!(pte & VALID)) return 0;
        flags = pte & 255;
        physical = ((pte >> 10) & ((UINT64_C(1) << 44) - 1)) << 12;
        if (shift > 12 && (flags & (READ | WRITE | EXEC))) return -1; // huge pages unsupported
    }
    unsigned need = USER | ACCESSED | (op == EXT_EXEC ? EXEC : op == EXT_WRITE ? WRITE | DIRTY : READ);
    if ((flags & need) != need) return 0; // let Linux handle demand paging and COW
    *permissions = (flags & READ ? GUEST_READ : 0) |
                   ((flags & (WRITE | DIRTY)) == (WRITE | DIRTY) ? GUEST_WRITE : 0);
    Frame *f = run->frames;
    while (f && f->physical != physical) f = f->next;
    if (!f) {
        f = calloc(1, sizeof(*f));
        if (!f) return -1;
        f->data = aligned_alloc(PAGE, PAGE);
        if (!f->data) { free(f); return -1; }
        f->physical = physical;
        f->next = run->frames;
        run->frames = f;
        copy_in(f->data, run->cpu.base + physical, PAGE);
    }
    if (op != EXT_EXEC && (*permissions & GUEST_WRITE)) f->writable = 1;
    *frame = (uintptr_t)f->data;
    return 1;
}

__attribute__((export_name("run")))
int run_user(uint64_t cpu_addr, uint64_t regs_addr) {
    Run run = {0};
    Regs regs;
    copy_in(&run.cpu, cpu_addr, sizeof(Cpu));
    copy_in(&regs, regs_addr, sizeof(regs));
    AArch64CpuState st;
    aarch64_cpu_state_init(&st, NULL);
    memcpy(st.x, regs.x, sizeof(st.x));
    st.sp = regs.sp;
    st.pc = regs.pc;
    st.tpidr_el0 = regs.tls;
    st.fpcr = regs.fpcr;
    st.fpsr = regs.fpsr;
    aarch64_cpu_state_set_pstate(&st, regs.nzcv);
    memcpy(st.vreg, regs.simd, sizeof(st.vreg));
    ExternalMemory memory = {&run, resolve, pending};
    ExternalExit stop;
    int rc = external_aarch64_run(&st, &memory, run.cpu.budget, &stop);
    while (run.frames) {
        Frame *f = run.frames;
        run.frames = f->next;
        if (!rc && f->writable) copy_out(run.cpu.base + f->physical, f->data, PAGE);
        free(f->data);
        free(f);
    }
    if (rc) return -1;
    memcpy(regs.x, st.x, sizeof(regs.x));
    regs.sp = st.sp;
    regs.pc = st.pc;
    regs.tls = st.tpidr_el0;
    regs.fpcr = st.fpcr;
    regs.fpsr = st.fpsr;
    regs.nzcv = aarch64_cpu_state_pstate(&st);
    memcpy(regs.simd, st.vreg, sizeof(regs.simd));
    run.cpu.budget -= stop.retired;
    run.cpu.count += stop.retired;
    run.cpu.reason = stop.reason;
    run.cpu.access = stop.access;
    run.cpu.address = stop.address;
    run.cpu.instruction = stop.instruction;
    copy_out(regs_addr, &regs, sizeof(regs));
    copy_out(cpu_addr, &run.cpu, sizeof(Cpu));
    return stop.reason;
}
