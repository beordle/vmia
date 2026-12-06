// Run the same instruction bytes at the same addresses natively and with the
// production Shadow engine. BRK is a checkpoint at the desired side of a
// branch/call/return, so no temporary register is borrowed to take snapshots.

#define ENGINE_TEST_NAME "engine_control_flow_diff"
#include "engine_host.h"
#include "guest_reference.h"

enum { SLOT_BYTES = FN_PAGE_SIZE * 3, MODE_SLOTS = 192, MODE_BYTES = SLOT_BYTES * MODE_SLOTS };
enum { SLOTS = MODE_SLOTS * 2, NO_REGISTER = 32 };

typedef enum { BOTH, CONDITION, NONZERO_W, ZERO_X, BIT63_SET, TWO_TARGETS } Choice;
typedef struct {
    const char *name;
    size_t base;
    unsigned entry, stop[2];
    unsigned target_register, target[2], return_register, return_target, flags_register;
    Choice choose;
    unsigned condition;
    Writes writes;
} Program;

static Program programs[SLOTS];
static unsigned slots[2], count;
static GuestThread thread;
static uint64_t breakpoint_pc;

static void checkpoint(uint64_t pc) {
    breakpoint_pc = pc;
    longjmp(thread.back, 1);
}

static uint32_t *guest_word(const Program *p, unsigned word) {
    return (uint32_t *)(code + p->base) + word;
}

static void emit_word(const Program *p, unsigned word, uint32_t insn) {
    if (word >= SLOT_BYTES / sizeof(uint32_t)) unexpected("program slot overflow");
    ((uint32_t *)(alias + p->base))[word] = insn;
}

static Program *program(const char *name, unsigned mode, unsigned entry, unsigned stop) {
    if (slots[mode] >= MODE_SLOTS) unexpected("program slots");
    Program *p = &programs[count++];
    *p = (Program){.name = name, .base = mode * MODE_BYTES + slots[mode]++ * SLOT_BYTES,
                   .entry = entry, .stop = {stop, stop},
                   .target_register = NO_REGISTER, .return_register = NO_REGISTER, .flags_register = NO_REGISTER,
                   .writes = {.vector = NO_VECTOR}};
    emit_word(p, stop, BRK);
    return p;
}

static uint32_t transfer(uint32_t opcode, unsigned from, unsigned to, uint32_t mask, unsigned shift) {
    return opcode | (((to - from) & mask) << shift);
}

static unsigned condition_holds(unsigned condition, unsigned nzcv) {
    unsigned n = (nzcv >> 3) & 1u, z = (nzcv >> 2) & 1u;
    unsigned c = (nzcv >> 1) & 1u, v = nzcv & 1u;
    const unsigned pairs[] = {z, c, n, v, c && !z, n == v, !z && n == v};
    return condition >= 14 ? 1 : pairs[condition / 2] ^ (condition & 1u);
}

static void add_edge_cases(unsigned mode, unsigned from, unsigned target) {
    static const char *conditions[] = {
        "B.EQ", "B.NE", "B.CS", "B.CC", "B.MI", "B.PL", "B.VS", "B.VC",
        "B.HI", "B.LS", "B.GE", "B.LT", "B.GT", "B.LE", "B.AL", "B.NV",
    };
    for (unsigned cond = 0; cond < sizeof(conditions) / sizeof(conditions[0]); ++cond) {
        Program *p = program(conditions[cond], mode, from, target);
        p->choose = CONDITION;
        p->condition = cond;
        p->stop[0] = from + 1;
        emit_word(p, from + 1, BRK);
        emit_word(p, from, transfer(0x54000000u | cond, from, target, 0x7ffffu, 5));
    }
    // For conditional branches the stop PC distinguishes taken and untaken,
    // even when every architectural register is supposed to remain unchanged.
    static const struct {
        const char *name;
        uint32_t opcode;
        unsigned mask, shift;
        Choice choose;
        unsigned taken_seed;
    } cases[] = {
        {"B",        0x14000000u, 0x3ffffff, 0,  BOTH,      0},
        {"CBNZ W18", 0x35000012u, 0x7ffff,  5,  NONZERO_W, 1},
        {"CBZ X26",  0xb400001au, 0x7ffff,  5,  ZERO_X,    0},
        {"TBNZ X28, #63", 0xb7f8001cu, 0x3fff, 5, BIT63_SET, 1},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        Program *p = program(cases[i].name, mode, from, target);
        p->choose = cases[i].choose;
        if (p->choose != BOTH) p->stop[1 - cases[i].taken_seed] = from + 1;
        emit_word(p, from + 1, BRK);
        emit_word(p, from, transfer(cases[i].opcode, from, target, cases[i].mask, cases[i].shift));
    }

    static const unsigned regs[] = {0, 18, 26, 27, 28, 30};
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); ++i) {
        Program *p = program("BR, alternating target", mode, from, target);
        p->choose = TWO_TARGETS;
        p->target_register = regs[i];
        p->target[0] = target;
        p->target[1] = target + 1;
        p->stop[1] = target + 1;
        emit_word(p, target + 1, BRK);
        emit_word(p, from, 0xd61f0000u | regs[i] << 5);
    }
}

typedef enum { CALLEE_ENTRY, BEFORE_RET, AFTER_RET } Checkpoint;

static void add_call(unsigned mode, unsigned from, unsigned callee, unsigned target_reg,
                     unsigned ret_reg, Checkpoint where) {
    unsigned continuation = from + 1;
    unsigned stop = where == CALLEE_ENTRY ? callee : where == BEFORE_RET ? callee + 2 : continuation + 1;
    const char *name = where == CALLEE_ENTRY ? "callee entry" :
                       where == BEFORE_RET ? "before RET" : "after RET and ADC";
    Program *p = program(name, mode, from, stop);
    if (target_reg == NO_REGISTER) {
        emit_word(p, from, transfer(0x94000000u, from, callee, 0x3ffffff, 0));
    } else {
        p->target_register = target_reg;
        p->target[0] = p->target[1] = callee;
        emit_word(p, from, 0xd63f0000u | target_reg << 5);
    }
    p->writes.gpr = UINT32_C(1) << 30;
    if (where == CALLEE_ENTRY) return;

    // Generate flags in the callee and consume carry on both sides of RET.
    // Keep an alternate return register alive until RET reads it.
    unsigned flags_reg = ret_reg == 18 ? 27 : 18;
    unsigned carry_reg = ret_reg == 26 ? 27 : 26;
    emit_word(p, callee, 0x31000400u | flags_reg << 5 | flags_reg); // adds wN, wN, #1
    emit_word(p, callee + 1, 0x9a1f0000u | carry_reg << 5 | carry_reg); // adc xN, xN, xzr
    p->flags_register = flags_reg;
    p->writes.gpr |= (UINT32_C(1) << flags_reg) | (UINT32_C(1) << carry_reg);
    p->writes.nzcv = 1;
    if (where == BEFORE_RET) return;
    if (ret_reg != 30) {
        p->return_register = ret_reg;
        p->return_target = continuation;
    }
    emit_word(p, callee + 2, 0xd65f0000u | ret_reg << 5);
    emit_word(p, continuation, 0x9a1f039cu); // adc x28, x28, xzr
    p->writes.gpr |= UINT32_C(1) << 28;
}

static void add_nested(unsigned mode, unsigned from, unsigned outer, unsigned inner) {
    Program *p = program("nested BL / RET", mode, from, from + 1);
    p->writes.gpr = (UINT32_C(1) << 30) | (UINT32_C(1) << 27) | (UINT32_C(1) << 18);
    p->writes.nzcv = 1;
    p->flags_register = 18;
    emit_word(p, from, transfer(0x94000000u, from, outer, 0x3ffffff, 0));
    emit_word(p, outer, 0xaa1e03fbu); // mov x27, x30
    emit_word(p, outer + 1, transfer(0x94000000u, outer + 1, inner, 0x3ffffff, 0));
    emit_word(p, outer + 2, 0xaa1b03feu); // mov x30, x27
    emit_word(p, outer + 3, RET);
    emit_word(p, inner, 0x31000652u); // adds w18, w18, #1
    emit_word(p, inner + 1, RET);
}

static void add_rewritten_return(unsigned mode, unsigned from, unsigned callee) {
    unsigned continuation = from + 2;
    Program *p = program("RET with rewritten link", mode, from, continuation);
    p->writes.gpr = UINT32_C(1) << 30;
    emit_word(p, from, transfer(0x94000000u, from, callee, 0x3ffffff, 0));
    emit_word(p, from + 1, BRK); // The cached link must not be used.
    uint32_t offset = (continuation - callee) * 4u;
    emit_word(p, callee, 0x1000001eu | ((offset & 3u) << 29) | (((offset >> 2) & 0x7ffffu) << 5));
    emit_word(p, callee + 1, RET);
}

static void init_programs(void) {
    const unsigned block = FN_CODE_WORDS, page = FN_PAGE_SIZE / sizeof(uint32_t);
    static const unsigned targets[] = {NO_REGISTER, 0, 18, 26, 27, 28, 30};
    static const unsigned returns[] = {18, 26, 27, 28};
    for (unsigned mode = 0; mode < 2; ++mode) {
        Program *p = program("linear block boundary", mode, block - 1, block);
        emit_word(p, block - 1, 0xd503201fu);
        p = program("linear page boundary", mode, page - 1, page);
        emit_word(p, page - 1, 0xd503201fu);

        add_edge_cases(mode, 4, 16);
        add_edge_cases(mode, block - 1, block + 8);
        add_edge_cases(mode, block + 3, 8); // Backward cross-block branches.
        add_edge_cases(mode, page - 1, page + 8);

        for (unsigned i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
            for (unsigned where = CALLEE_ENTRY; where <= AFTER_RET; ++where) {
                add_call(mode, block - 1, block + 8, targets[i], 30, (Checkpoint)where);
                add_call(mode, page - 1, page + 8, targets[i], 30, (Checkpoint)where);
            }
        }
        add_call(mode, 4, 16, NO_REGISTER, 30, AFTER_RET);
        for (unsigned i = 0; i < sizeof(returns) / sizeof(returns[0]); ++i)
            add_call(mode, block - 1, page + 8, NO_REGISTER, returns[i], AFTER_RET);
        add_nested(mode, block - 1, page - 2, page + 8);
        add_rewritten_return(mode, block - 1, page + 8);
    }
}

static void seed_program(const Program *p, unsigned seed) {
    init_registers(seed, (uintptr_t)(thread.guest_stack + sizeof(thread.guest_stack)));
    if (p->choose == NONZERO_W) initial.x[18] = UINT64_C(0x8000000000000000) | (seed != 0);
    if (p->choose == ZERO_X) initial.x[26] = seed != 0;
    if (p->choose == BIT63_SET) initial.x[28] = seed ? UINT64_C(1) << 63 : 1;
    if (p->flags_register != NO_REGISTER && p->target_register != p->flags_register)
        initial.x[p->flags_register] = seed ? UINT64_C(0x8b5e1d97ffffffff) : UINT64_C(0x8b5e1d9700000001);
    if (p->target_register != NO_REGISTER)
        initial.x[p->target_register] = (uintptr_t)guest_word(p, p->target[seed != 0]);
    if (p->return_register != NO_REGISTER)
        initial.x[p->return_register] = (uintptr_t)guest_word(p, p->return_target);
}

static Registers run_in_shadow(const Program *p, const uint32_t *stop) {
    AArch64ThreadState *state = &thread.state;
    memcpy(state->saved_x, initial.x, sizeof(initial.x));
    state->virt_x[0] = initial.x[18];
    state->virt_x[1] = initial.x[26];
    state->virt_x[2] = initial.x[27];
    state->virt_x[3] = initial.x[28];
    state->saved_sp = initial.sp;
    state->saved_nzcv = initial.nzcv;
    state->saved_fpcr = initial.fpcr;
    state->saved_fpsr = initial.fpsr;
    memcpy(state->saved_v, initial.v, sizeof(initial.v));

    breakpoint_pc = 0;
    run_configured(&thread, (uintptr_t)guest_word(p, p->entry));
    if (breakpoint_pc != (uintptr_t)stop) {
        fprintf(stderr, "%s (%s): .inst 0x%08" PRIx32 ", expected checkpoint %+td, reached %+td bytes from entry\n",
                p->name, comparison_path, *guest_word(p, p->entry),
                (ptrdiff_t)((uintptr_t)stop - (uintptr_t)guest_word(p, p->entry)),
                (ptrdiff_t)(breakpoint_pc - (uintptr_t)guest_word(p, p->entry)));
        exit(1);
    }

    Registers out = {.sp = state->saved_sp, .nzcv = state->saved_nzcv,
                     .fpcr = state->saved_fpcr, .fpsr = state->saved_fpsr};
    memcpy(out.x, state->saved_x, sizeof(out.x));
    out.x[18] = state->virt_x[0];
    out.x[26] = state->virt_x[1];
    out.x[27] = state->virt_x[2];
    out.x[28] = state->virt_x[3];
    memcpy(out.v, state->saved_v, sizeof(out.v));
    return out;
}

int main(void) {
    engine_host_map(2 * MODE_BYTES);
    init_programs();
    GuestRegion regions[] = {
        {.start = {(uintptr_t)code}, .size = MODE_BYTES, .permissions = GUEST_READ | GUEST_EXEC},
        {.start = {(uintptr_t)code + MODE_BYTES}, .size = MODE_BYTES,
         .permissions = GUEST_READ | GUEST_EXEC | GUEST_WRITE},
    };
    engine_host_start(regions, sizeof(regions) / sizeof(regions[0]));
    stop_on_breakpoint = checkpoint;
    init_reference();

    unsigned checkpoints = 0;
    for (unsigned i = 0; i < count; ++i) {
        const Program *p = &programs[i];
        const uint32_t *entry = guest_word(p, p->entry);
        unsigned conditional = p->choose == CONDITION;
        unsigned visits = conditional ? 16 : 2;
        unsigned rounds = conditional ? 2 : 3;
        for (unsigned j = 0; j < visits * rounds; ++j) {
            unsigned sample = j % visits;
            unsigned seed = conditional ? sample : sample * 0x80u;
            seed_program(p, seed);
            if (conditional) initial.nzcv = (uint64_t)sample << 28;
            unsigned side = conditional ? condition_holds(p->condition, sample) : sample;
            const uint32_t *stop = guest_word(p, p->stop[side]);
            int writable = p->base >= MODE_BYTES;
            const char *path = writable ? (j < visits ? "writable, first pass" : "writable, warm") :
                                          (j < visits ? "immutable, first pass" : "immutable, warm");
            describe_case(p->name, path, *entry);
            run_native(*entry, entry, stop);
            Registers shadow = run_in_shadow(p, stop);
            compare_registers(p->name, *entry, seed, p->writes, &shadow);
            ++checkpoints;
        }
    }
    printf("Control-flow differential: %u programs, %u checkpoints passed\n", count, checkpoints);
    return 0;
}
