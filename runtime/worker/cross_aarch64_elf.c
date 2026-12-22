// AArch64 programs through the IR's JIT (cross_elf.h).

#include "worker/cross_elf.h"

#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"

#include <string.h>

typedef struct {
    AArch64CpuState st;
    AArch64CpuEnv env;
    _Alignas(16) unsigned char vbuf[32][16];
} Cpu;

_Static_assert(sizeof(struct GuestContext) <= CROSS_CONTEXT_WORDS * sizeof(uint64_t),
               "CROSS_CONTEXT_WORDS fits AArch64's GuestContext");

static void init(void *cpu, const GuestCpuModel *model) {
    Cpu *c = cpu;
    c->env = (AArch64CpuEnv){.cpu = model, .cntvct = cross_counter, .cntfrq = UINT64_C(1000000000)};
    aarch64_cpu_state_init(&c->st, &c->env);
}

static void copied(void *cpu) { ((Cpu *)cpu)->st.env = &((Cpu *)cpu)->env; }

static void start(void *cpu, uint64_t entry, uint64_t sp) {
    ((Cpu *)cpu)->st.pc = entry;
    ((Cpu *)cpu)->st.sp = sp;
}

static void clone_returns(void *cpu, uint64_t stack) {
    ((Cpu *)cpu)->st.x[0] = 0;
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

static void leave(void *cpu, const IrExit *exit, KernelGuestFault *fault) {
    AArch64CpuState *st = &((Cpu *)cpu)->st;
    aarch64_cpu_exit(st, exit);
    *fault = (KernelGuestFault){.signal = (int)st->exit_info[0], .code = (int32_t)st->exit_info[1],
                                .address = st->exit_info[2], .esr = (uint32_t)st->exit_info[3]};
}

static int lift(void *memory, IrBlock *block, uint64_t pc) {
    AArch64LiftSource source = {.ctx = memory, .fetch = cross_read_code};
    AArch64LiftOptions options = {.max_insns = 64, .superblock = 1, .stop_at_call = 1};
    return aarch64_lift_block(block, pc, &source, &options);
}

static uint64_t address(uint64_t pc) { return pc; }

const CrossGuest cross_guest_aarch64 = {
    .name = "AArch64",
    .abi = &guest_abi_aarch64_4k,
    .ir = &aarch64_ir_guest,
    .cpu_bytes = sizeof(Cpu),
    .init = init, .copied = copied, .start = start, .clone_returns = clone_returns,
    .get_tls = get_tls, .set_tls = set_tls, .clear_exclusive = clear_exclusive,
    .save = save, .load = load, .call = call, .exit = leave, .lift = lift, .address = address,
};
