// AArch64 and AArch32 programs through the IR (cross_guest.h): an AArch32 program's CPU is the AArch64
// one's in its other execution state (arch/aarch32/lift.h, refactor/58-aarch32.md), so that what
// differs is where the ABI has things and the front end.

#include "worker/cross_guest.h"

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/aarch32/lift.h"
#include "core/fs/isa_abi.h"

#include <string.h>

typedef struct {
    AArch64CpuState st;
    AArch64CpuEnv env;
    uint64_t (*ns_counter)(void *);
    _Alignas(16) unsigned char vbuf[32][16];
} Cpu;

_Static_assert(sizeof(struct GuestContext) <= CROSS_CONTEXT_WORDS * sizeof(uint64_t),
               "CROSS_CONTEXT_WORDS fits AArch64's GuestContext");

static void init(void *cpu, const GuestCpuModel *model, uint64_t (*counter)(void *)) {
    Cpu *c = cpu;
    c->ns_counter = counter;
    c->env = (AArch64CpuEnv){.cpu = model, .cntvct = counter, .cntfrq = UINT64_C(1000000000)};
    aarch64_cpu_state_init(&c->st, &c->env);
}

static uint64_t darwin_counter(void *ctx) {
    const Cpu *c = ctx;
    if (!c || !c->ns_counter) return 0;
    return (uint64_t)((__uint128_t)c->ns_counter(NULL) * 3u / 125u);
}

static void darwin_init(void *cpu, const GuestCpuModel *model, uint64_t (*counter)(void *)) {
    Cpu *c = cpu;
    c->ns_counter = counter;
    // Match Apple Silicon's 24 MHz architectural counter (CNTFRQ_EL0 = 24 MHz,
    // timebase 125/3 ns per tick), which macOS arm64 system libraries hardcode.
    c->env = (AArch64CpuEnv){
        .cpu = model,
        .cntvct = counter ? darwin_counter : NULL,
        .ctx = c,
        .cntfrq = UINT64_C(24000000),
    };
    aarch64_cpu_state_init(&c->st, &c->env);
}

static void copied(void *cpu) {
    Cpu *c = cpu;
    if (c->env.cntvct == darwin_counter) c->env.ctx = c;
    c->st.env = &c->env;
    c->st.amx = NULL; // the other's: a new thread starts without
}

static void destroy(void *cpu) { aarch64_cpu_state_destroy(&((Cpu *)cpu)->st); }

static void start(void *cpu, uint64_t entry, uint64_t sp) {
    ((Cpu *)cpu)->st.pc = entry;
    ((Cpu *)cpu)->st.sp = sp;
}

static void forget_code_sync(AArch64CpuState *st) { st->sync_nlo = st->sync_hi = 0; } // the parent's, taken by the parent

static void clone_returns(void *cpu, uint64_t stack) {
    ((Cpu *)cpu)->st.x[0] = 0;
    forget_code_sync(&((Cpu *)cpu)->st);
    if (stack) ((Cpu *)cpu)->st.sp = stack;
}

static uint64_t get_tls(const void *cpu) { return ((const Cpu *)cpu)->st.tpidr_el0; }
static void set_tls(void *cpu, uint64_t tls) { ((Cpu *)cpu)->st.tpidr_el0 = tls; }

static void clear_exclusive(void *cpu) {
    ((Cpu *)cpu)->st.excl_addr = 0;
    ((Cpu *)cpu)->st.excl_size = 0;
}

static void save(void *cpu, void *context, int for_syscall) {
    Cpu *c = cpu;
    GuestContext *regs = context;
    memset(regs, 0, sizeof(*regs));
    regs->v = c->vbuf;
    aarch64_cpu_state_save(&c->st, regs);
    if (for_syscall) regs->orig_x0 = regs->x[0];
}

static void load(void *cpu, const void *regs) { aarch64_cpu_state_load(&((Cpu *)cpu)->st, regs); }

static uint64_t call(const void *cpu, uint64_t args[6]) {
    const AArch64CpuState *st = &((const Cpu *)cpu)->st;
    for (int i = 0; i < 6; ++i) args[i] = st->x[i];
    return st->x[8];
}

static void fault_of(const AArch64CpuState *st, KernelGuestFault *fault) {
    *fault = (KernelGuestFault){.signal = (int)st->exit_info[0], .code = (int32_t)st->exit_info[1],
                                .address = st->exit_info[2], .esr = (uint32_t)st->exit_info[3]};
}

static void leave(void *cpu, const IrExit *exit, KernelGuestFault *fault) {
    AArch64CpuState *st = &((Cpu *)cpu)->st;
    aarch64_cpu_exit(st, exit);
    fault_of(st, fault);
}

static uint64_t pc_of(const void *cpu) { return ((const Cpu *)cpu)->st.pc; }

static void call_returned(void *cpu, uint64_t value, uint64_t pc) {
    ((Cpu *)cpu)->st.x[0] = value;
    ((Cpu *)cpu)->st.pc = pc;
}

static int lift_with(IrBlock *block, uint64_t pc, const CrossLift *from, int darwin) {
    AArch64LiftSource source = {.ctx = from->ctx, .fetch = from->fetch};
    AArch64LiftOptions options = {.max_insns = from->max_insns, .superblock = 1, .stop_at_call = from->stop_at_call,
                                  .darwin = darwin, .cuts = from->cuts};
    return aarch64_lift_block(block, pc, &source, &options);
}

static int lift(IrBlock *block, uint64_t pc, const CrossLift *from) { return lift_with(block, pc, from, 0); }

const CrossGuest cross_guest_aarch64 = {
    .name = "AArch64",
    .abi = &guest_abi_aarch64_4k,
    .ir = &aarch64_ir_guest,
    .cpu_bytes = sizeof(Cpu),
    .init = init, .copied = copied, .destroy = destroy, .start = start, .clone_returns = clone_returns,
    .get_tls = get_tls, .set_tls = set_tls, .clear_exclusive = clear_exclusive,
    .save = save, .load = load, .call = call, .exit = leave, .lift = lift,
    .pc = pc_of, .call_returned = call_returned, .align_shift = 2,
};

// ---- AArch64 as Darwin's programs have it ------------------------------------------------------------

static uint64_t darwin_call(const void *cpu, uint64_t args[6]) {
    (void)call(cpu, args);
    return ((const Cpu *)cpu)->st.x[16];
}

static int darwin_lift(IrBlock *block, uint64_t pc, const CrossLift *from) { return lift_with(block, pc, from, 1); }

const CrossGuest cross_guest_aarch64_darwin = {
    .name = "AArch64 (Darwin)",
    .abi = &guest_abi_aarch64_4k,
    .ir = &aarch64_ir_guest,
    .cpu_bytes = sizeof(Cpu),
    .variant = 1,
    .init = darwin_init, .copied = copied, .destroy = destroy, .start = start, .clone_returns = clone_returns,
    .get_tls = get_tls, .set_tls = set_tls, .clear_exclusive = clear_exclusive,
    .save = save, .load = load, .call = darwin_call, .exit = leave, .lift = darwin_lift,
    .data_tags = UINT64_C(0xff) << 56,
    .pc = pc_of, .call_returned = call_returned, .align_shift = 2,
};

// ---- AArch32 ----------------------------------------------------------------------------------------

static void a32_init(void *cpu, const GuestCpuModel *model, uint64_t (*counter)(void *)) {
    init(cpu, model, counter);
    ((Cpu *)cpu)->st.aarch32 = 1;
}

// In the instruction set its entry names (bit 0: Thumb), r13 its stack, its registers 0 (arm64's
// compat start_thread).
static void a32_start(void *cpu, uint64_t entry, uint64_t sp) {
    ((Cpu *)cpu)->st.pc = aarch32_key((uint32_t)entry, (int)(entry & 1u), 0);
    ((Cpu *)cpu)->st.x[13] = (uint32_t)sp;
}

static void a32_clone_returns(void *cpu, uint64_t stack) {
    ((Cpu *)cpu)->st.x[0] = 0;
    forget_code_sync(&((Cpu *)cpu)->st);
    if (stack) ((Cpu *)cpu)->st.x[13] = (uint32_t)stack;
}

// TPIDRURO, which CLONE_SETTLS and set_tls set (arm64 keeps it in TPIDRRO_EL0). TPIDRURW (TPIDR_EL0)
// the program sets itself.
static uint64_t a32_get_tls(const void *cpu) { return ((const Cpu *)cpu)->st.tpidrro_el0; }
static void a32_set_tls(void *cpu, uint64_t tls) { ((Cpu *)cpu)->st.tpidrro_el0 = (uint32_t)tls; }

// EABI's svc #0: the number is r7's.
static uint64_t a32_call(const void *cpu, uint64_t args[6]) {
    const AArch64CpuState *st = &((const Cpu *)cpu)->st;
    for (int i = 0; i < 6; ++i) args[i] = (uint32_t)st->x[i];
    return (uint32_t)st->x[7];
}

static void a32_leave(void *cpu, const IrExit *exit, KernelGuestFault *fault) {
    AArch64CpuState *st = &((Cpu *)cpu)->st;
    aarch32_cpu_exit(st, exit);
    fault_of(st, fault);
}

static void a32_call_returned(void *cpu, uint64_t value, uint64_t pc) { call_returned(cpu, (uint32_t)value, pc); }

static int a32_lift(IrBlock *block, uint64_t pc, const CrossLift *from) {
    AArch64LiftSource source = {.ctx = from->ctx, .fetch = from->fetch};
    AArch64LiftOptions options = {.max_insns = from->max_insns, .cuts = from->cuts};
    return aarch32_lift_block(block, pc, &source, &options);
}

const CrossGuest cross_guest_aarch32 = {
    .name = "AArch32",
    .abi = &guest_abi_aarch32,
    .ir = &aarch32_ir_guest,
    .cpu_bytes = sizeof(Cpu),
    .init = a32_init, .copied = copied, .destroy = destroy, .start = a32_start, .clone_returns = a32_clone_returns,
    .get_tls = a32_get_tls, .set_tls = a32_set_tls, .clear_exclusive = clear_exclusive,
    .save = save, .load = load, .call = a32_call, .exit = a32_leave, .lift = a32_lift,
    .pc_tags = ~UINT64_C(0xfffffffe),
    .pc = pc_of, .call_returned = a32_call_returned, .align_shift = 1,
};

const CrossGuest *cross_guest(GuestMachine machine) {
    return machine == GUEST_AARCH32 ? &cross_guest_aarch32 : &cross_guest_aarch64;
}

// ---- AArch64 code on a thread of another architecture's process (refactor/60-native-bridge.md) ------

void cross_aarch64_isa_load(void *cpu, const struct vmia_isa_run *run) {
    Cpu *c = cpu;
    memcpy(c->vbuf, run->v, sizeof(c->vbuf));
    GuestContext regs = {.sp = run->sp, .pc = run->pc, .pstate = run->pstate & 0xf0000000u,
                         .fpsr = run->fpsr, .fpcr = run->fpcr, .v = c->vbuf};
    memcpy(regs.x, run->x, sizeof(regs.x));
    aarch64_cpu_state_load(&c->st, &regs);
    c->st.tpidr_el0 = run->tpidr_el0;
}

void cross_aarch64_isa_save(const void *cpu, struct vmia_isa_run *run) {
    const Cpu *c = cpu;
    GuestContext regs = {.v = run->v};
    aarch64_cpu_state_save(&c->st, &regs);
    memcpy(run->x, regs.x, sizeof(run->x));
    run->sp = regs.sp;
    run->pc = regs.pc;
    run->pstate = regs.pstate & 0xf0000000u;
    run->fpcr = regs.fpcr;
    run->fpsr = regs.fpsr;
    run->tpidr_el0 = c->st.tpidr_el0;
}

int cross_aarch64_hvc(void *cpu, const IrExit *exit, uint32_t *imm) {
    enum { HVC = 0xd4000002u, HVC_MASK = 0xffe0001fu };
    AArch64CpuState *st = &((Cpu *)cpu)->st;
    // The front end has no hvc: an undefined instruction's trap, with its word (aarch64_cpu_exit).
    uint32_t insn = (uint32_t)st->exit_info[3];
    if (exit->kind != IR_EXIT_TRAP || exit->trap != IR_TRAP_ILLEGAL || (insn & HVC_MASK) != HVC) return 0;
    *imm = insn >> 5 & 0xffffu;
    st->pc += 4;
    return 1;
}
