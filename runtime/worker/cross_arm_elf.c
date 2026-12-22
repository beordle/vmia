// ARM (AArch32, EABI) programs through the IR (cross_guest.h, refactor/58-arm32.md).

#include "worker/cross_guest.h"

#include "arch/arm/cpu_state.h"
#include "arch/arm/lift.h"

#include <string.h>

typedef struct {
    ArmCpuState st;
    ArmCpuEnv env;
    unsigned char dbuf[32][8];
} Cpu;

_Static_assert(sizeof(struct GuestContext) <= CROSS_CONTEXT_WORDS * sizeof(uint64_t),
               "CROSS_CONTEXT_WORDS fits ARM's GuestContext");

static void init(void *cpu, const GuestCpuModel *model, uint64_t (*counter)(void *)) {
    Cpu *c = cpu;
    c->env = (ArmCpuEnv){.cpu = model, .cntvct = counter, .cntfrq = UINT64_C(1000000000)};
    arm_cpu_state_init(&c->st, &c->env);
}

static void copied(void *cpu) { ((Cpu *)cpu)->st.env = &((Cpu *)cpu)->env; }

// An odd entry is Thumb code's, as an address BX takes.
static void start(void *cpu, uint64_t entry, uint64_t sp) {
    ((Cpu *)cpu)->st.pc = arm_pc((uint32_t)entry, (int)(entry & 1), 0);
    ((Cpu *)cpu)->st.r[13] = (uint32_t)sp;
}

static void clone_returns(void *cpu, uint64_t stack) {
    ((Cpu *)cpu)->st.r[0] = 0;
    if (stack) ((Cpu *)cpu)->st.r[13] = (uint32_t)stack;
}

static uint64_t get_tls(const void *cpu) { return ((const Cpu *)cpu)->st.tpidruro; }
static void set_tls(void *cpu, uint64_t tls) { ((Cpu *)cpu)->st.tpidruro = (uint32_t)tls; }

static void clear_exclusive(void *cpu) {
    ((Cpu *)cpu)->st.excl_addr = 0;
    ((Cpu *)cpu)->st.excl_size = 0;
}

static void save(void *cpu, void *context, int for_syscall) {
    Cpu *c = cpu;
    GuestContext *regs = context;
    memset(regs, 0, sizeof(*regs));
    regs->d = c->dbuf;
    arm_cpu_state_save(&c->st, regs);
    if (for_syscall) regs->orig_r0 = regs->r[0];
}

static void load(void *cpu, const void *regs) { arm_cpu_state_load(&((Cpu *)cpu)->st, regs); }

// EABI: the number is r7's.
static uint64_t call(const void *cpu, uint64_t args[6]) {
    const ArmCpuState *st = &((const Cpu *)cpu)->st;
    for (int i = 0; i < 6; ++i) args[i] = (uint32_t)st->r[i];
    return (uint32_t)st->r[7];
}

static void leave(void *cpu, const IrExit *exit, KernelGuestFault *fault) {
    ArmCpuState *st = &((Cpu *)cpu)->st;
    arm_cpu_exit(st, exit);
    *fault = (KernelGuestFault){.signal = (int)st->exit_info[0], .code = (int32_t)st->exit_info[1],
                                .address = st->exit_info[2]};
}

static uint64_t pc_of(const void *cpu) { return ((const Cpu *)cpu)->st.pc; }

static void call_returned(void *cpu, uint64_t value, uint64_t pc) {
    ((Cpu *)cpu)->st.r[0] = (uint32_t)value;
    ((Cpu *)cpu)->st.pc = pc;
}

static int lift(IrBlock *block, uint64_t pc, const CrossLift *from) {
    ArmLiftSource source = {.ctx = from->ctx, .fetch = from->fetch};
    ArmLiftOptions options = {.max_insns = from->max_insns};
    return arm_lift_block(block, pc, &source, &options);
}

const CrossGuest cross_guest_arm = {
    .name = "ARM",
    .abi = &guest_abi_arm,
    .ir = &arm_ir_guest,
    .cpu_bytes = sizeof(Cpu),
    .init = init, .copied = copied, .start = start, .clone_returns = clone_returns,
    .get_tls = get_tls, .set_tls = set_tls, .clear_exclusive = clear_exclusive,
    .save = save, .load = load, .call = call, .exit = leave, .lift = lift, .pc_tags = ~UINT64_C(0xfffffffe),
    .pc = pc_of, .call_returned = call_returned, .align_shift = 1,
};
