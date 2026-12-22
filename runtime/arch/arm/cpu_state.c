// The ARM guest's state and the integer helpers of its front end (cpu_state.h).

#include "cpu_state.h"

#include <string.h>

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[16] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
                                        "r8", "r9", "r10", "r11", "r12", "sp", "lr", "r15"};
    static const char *const dreg[32] = {
        "d0",  "d1",  "d2",  "d3",  "d4",  "d5",  "d6",  "d7",  "d8",  "d9",  "d10", "d11", "d12", "d13", "d14", "d15",
        "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23", "d24", "d25", "d26", "d27", "d28", "d29", "d30", "d31",
    };
    if (offset < ARM_SLOT_R(16) && offset % 8 == 0) return gpr[offset / 8];
    if (offset >= ARM_SLOT_D(0) && offset < ARM_SLOT_D(32) && offset % 8 == 0) return dreg[(offset - ARM_SLOT_D(0)) / 8];
    switch (offset) {
    case ARM_SLOT(pc): return "pc";
    case ARM_SLOT(n): return "n";
    case ARM_SLOT(z): return "z";
    case ARM_SLOT(c): return "c";
    case ARM_SLOT(v): return "v";
    case ARM_SLOT(q): return "q";
    case ARM_SLOT(ge): return "ge";
    case ARM_SLOT(fpscr): return "fpscr";
    case ARM_SLOT(tpidruro): return "tpidruro";
    case ARM_SLOT(fn): return "fn";
    case ARM_SLOT(fz): return "fz";
    case ARM_SLOT(fc): return "fc";
    case ARM_SLOT(fv): return "fv";
    case ARM_SLOT(excl_addr): return "excl_addr";
    case ARM_SLOT(excl_val): return "excl_val";
    case ARM_SLOT(excl_size): return "excl_size";
    case ARM_SLOT(scratch): return "scratch";
    default: return NULL;
    }
}

// ---- Helpers --------------------------------------------------------------------------------------

static int64_t clamp(int64_t v, int64_t low, int64_t high, int *q) {
    if (v < low) return *q = 1, low;
    if (v > high) return *q = 1, high;
    return v;
}

// One lane of a parallel addition or subtraction; ge: what GE gets for it.
static uint32_t lane(int64_t x, int64_t y, int sub, unsigned kind, unsigned bits, int *ge) {
    int64_t r = sub ? x - y : x + y;
    int q = 0;
    *ge = 0;
    switch (kind) {
    case 1: *ge = r >= 0; break;
    case 2: r = clamp(r, -(INT64_C(1) << (bits - 1)), (INT64_C(1) << (bits - 1)) - 1, &q); break;
    case 5: *ge = sub ? r >= 0 : r >= INT64_C(1) << bits; break;
    case 6: r = clamp(r, 0, (INT64_C(1) << bits) - 1, &q); break;
    default: r >>= 1; break; // the halving ones
    }
    return (uint32_t)r & ((1u << bits) - 1);
}

static uint64_t helper_parallel(void *state, uint64_t a, uint64_t b, uint64_t how) {
    (void)state;
    unsigned kind = (unsigned)how >> 4, op = (unsigned)how & 15;
    unsigned bits = op & 4 ? 8 : 16;
    uint32_t r = 0, ge = 0;
    for (unsigned i = 0; i < 32 / bits; ++i) {
        // ASX and SAX cross the halves of the second operand: add at one, subtract at the other.
        int sub = op == 3 || op == 7 || (op == 1 && !i) || (op == 2 && i);
        unsigned j = op == 1 || op == 2 ? !i : i;
        uint32_t x = (uint32_t)a >> (i * bits) & ((1u << bits) - 1), y = (uint32_t)b >> (j * bits) & ((1u << bits) - 1);
        int64_t sx = x, sy = y;
        if (kind < 4) {
            uint32_t top = 1u << (bits - 1);
            sx = (int64_t)(x ^ top) - top, sy = (int64_t)(y ^ top) - top;
        }
        int g;
        r |= lane(sx, sy, sub, kind, bits, &g) << (i * bits);
        if (g) ge |= (bits == 8 ? 1u : 3u) << (i * bits / 8);
    }
    return r | (uint64_t)ge << 32;
}

static uint64_t helper_saturate(void *state, uint64_t a, uint64_t b, uint64_t how) {
    (void)state;
    unsigned kind = (unsigned)how & 0xff, width = (unsigned)(how >> 8);
    int64_t x = (int32_t)(uint32_t)a, y = (int32_t)(uint32_t)b;
    int is_signed = kind != ARM_SAT_USAT && kind != ARM_SAT_USAT16, q = 0;
    int64_t high = (INT64_C(1) << (is_signed ? width - 1 : width)) - 1, low = is_signed ? -high - 1 : 0;
    uint32_t r;
    if (kind == ARM_SAT_SSAT16 || kind == ARM_SAT_USAT16) {
        uint32_t lo = (uint32_t)clamp((int16_t)(uint16_t)a, low, high, &q);
        uint32_t hi = (uint32_t)clamp((int16_t)(uint16_t)(a >> 16), low, high, &q);
        r = (lo & 0xffff) | hi << 16;
    } else {
        if (kind == ARM_SAT_QDADD || kind == ARM_SAT_QDSUB) y = clamp(2 * y, low, high, &q);
        if (kind == ARM_SAT_QADD || kind == ARM_SAT_QDADD) x += y;
        if (kind == ARM_SAT_QSUB || kind == ARM_SAT_QDSUB) x -= y;
        r = (uint32_t)clamp(x, low, high, &q);
    }
    return r | (uint64_t)q << 32;
}

static uint64_t helper_usad8(void *state, uint64_t a, uint64_t b, uint64_t c) {
    (void)state, (void)c;
    uint32_t sum = 0;
    for (unsigned i = 0; i < 32; i += 8) {
        uint32_t x = (uint32_t)a >> i & 0xff, y = (uint32_t)b >> i & 0xff;
        sum += x > y ? x - y : y - x;
    }
    return sum;
}

static uint64_t helper_crc32(void *state, uint64_t a, uint64_t b, uint64_t how) {
    (void)state;
    uint32_t crc = (uint32_t)a, polynomial = how & 16 ? 0x82f63b78u : 0xedb88320u;
    unsigned bits = 8u << (how & 3);
    crc ^= bits == 32 ? (uint32_t)b : (uint32_t)b & ((1u << bits) - 1);
    for (unsigned i = 0; i < bits; ++i) crc = crc >> 1 ^ (crc & 1 ? polynomial : 0);
    return crc;
}

static uint64_t helper_counter(void *state, uint64_t which, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    const ArmCpuEnv *env = ((const ArmCpuState *)state)->env;
    if (which) return env && env->cntfrq ? env->cntfrq : UINT64_C(1000000000);
    return env && env->cntvct ? env->cntvct(env->ctx) : 0;
}

static uint64_t helper_neon(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    return (uint64_t)(int64_t)arm_neon_data(state, (uint32_t)insn);
}
static uint64_t helper_vfp(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    return (uint64_t)(int64_t)arm_vfp_data(state, (uint32_t)insn);
}

// Structures of `n` elements of 1 << size bytes between consecutive memory and registers: element
// k of structure i is element i % per of register d + k * spacing + i / per.
static uint64_t structures(ArmCpuState *s, uint64_t how, int load) {
    unsigned d = how & 31, n = how >> 8 & 7, spacing = how >> 12 & 3, size = how >> 16 & 3, registers = how >> 20 & 7;
    unsigned esize = 1u << size, per = 8 / esize, total = per * registers / n;
    unsigned char *regs = (unsigned char *)s->d;
    for (unsigned i = 0; i < total; ++i)
        for (unsigned k = 0; k < n; ++k) {
            unsigned char *reg = regs + 8 * (d + k * spacing + i / per) + i % per * esize;
            unsigned char *mem = s->scratch + (i * n + k) * esize;
            if (load) memcpy(reg, mem, esize);
            else memcpy(mem, reg, esize);
        }
    return 0;
}
static uint64_t helper_neon_load(void *state, uint64_t how, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    return structures(state, how, 1);
}
static uint64_t helper_neon_store(void *state, uint64_t how, uint64_t b, uint64_t c) {
    (void)b, (void)c;
    return structures(state, how, 0);
}

enum { READS_WRITES = IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE };
static const IrHelper neon = {"arm_neon", helper_neon, READS_WRITES, ARM_HELPER_NEON, 1};
static const IrHelper neon_load = {"arm_neon_load", helper_neon_load, READS_WRITES, ARM_HELPER_NEON_LOAD, 1};
static const IrHelper neon_store = {"arm_neon_store", helper_neon_store, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH,
                                    ARM_HELPER_NEON_STORE, 1};
static const IrHelper vfp = {"arm_vfp", helper_vfp, READS_WRITES, ARM_HELPER_VFP, 1};
static const IrHelper parallel = {"arm_parallel", helper_parallel, 0, ARM_HELPER_PARALLEL, 1};
static const IrHelper saturate = {"arm_saturate", helper_saturate, 0, ARM_HELPER_SATURATE, 1};
static const IrHelper usad8 = {"arm_usad8", helper_usad8, 0, ARM_HELPER_USAD8, 1};
static const IrHelper crc32 = {"arm_crc32", helper_crc32, 0, ARM_HELPER_CRC32, 1};
// Not a function of its arguments: WRITES_STATE keeps the optimizer from joining two of them.
static const IrHelper counter = {"arm_counter", helper_counter, READS_WRITES, ARM_HELPER_COUNTER, 1};

const IrHelper *const arm_ir_helpers[ARM_HELPER_COUNT] = {
    [ARM_HELPER_NEON] = &neon,         [ARM_HELPER_NEON_LOAD] = &neon_load, [ARM_HELPER_NEON_STORE] = &neon_store,
    [ARM_HELPER_VFP] = &vfp,           [ARM_HELPER_PARALLEL] = &parallel,   [ARM_HELPER_SATURATE] = &saturate,
    [ARM_HELPER_USAD8] = &usad8,       [ARM_HELPER_CRC32] = &crc32,         [ARM_HELPER_COUNTER] = &counter,
};

const IrGuest arm_ir_guest = {
    .name = "arm",
    .state_size = sizeof(ArmCpuState),
    .pc_offset = ARM_SLOT(pc),
    .slot_name = slot_name,
    .scratch_offset = ARM_SLOT(scratch),
    .scratch_size = sizeof(((ArmCpuState *)0)->scratch),
    .flags_offset = ARM_SLOT(n),
    .flags_size = 4 * sizeof(uint32_t),
    .helpers = arm_ir_helpers,
    .helper_count = ARM_HELPER_COUNT,
    .pinned_offsets = {ARM_SLOT_R(0), ARM_SLOT_R(1), ARM_SLOT_R(3), ARM_SLOT_R(13)},
    .pinned_count = 4,
    .stack_offsets = {ARM_SLOT_R(13), ARM_SLOT_R(11)},
    .stack_offset_count = 2,
};

// ---- The state ------------------------------------------------------------------------------------

void arm_cpu_state_init(ArmCpuState *s, const ArmCpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->env = env;
}

uint32_t arm_cpu_state_fpscr(const ArmCpuState *s) {
    return s->fpscr | s->fn << 31 | s->fz << 30 | s->fc << 29 | s->fv << 28;
}
void arm_cpu_state_set_fpscr(ArmCpuState *s, uint32_t fpscr) {
    s->fn = fpscr >> 31, s->fz = fpscr >> 30 & 1, s->fc = fpscr >> 29 & 1, s->fv = fpscr >> 28 & 1;
    s->fpscr = fpscr & ARM_FPSCR_WRITABLE;
}

void arm_cpu_state_save(const ArmCpuState *s, GuestContext *ctx) {
    for (unsigned r = 0; r < 15; ++r) ctx->r[r] = (uint32_t)s->r[r];
    unsigned it = arm_pc_itstate(s->pc);
    ctx->r[15] = arm_pc_address(s->pc);
    ctx->cpsr = s->n << 31 | s->z << 30 | s->c << 29 | s->v << 28 | s->q << 27 | s->ge << 16 | ARM_CPSR_USER |
                (arm_pc_thumb(s->pc) ? ARM_CPSR_T : 0) | (it & 3) << 25 | (it >> 2) << 10;
    ctx->fpscr = arm_cpu_state_fpscr(s);
    if (ctx->d) memcpy(ctx->d, s->d, GUEST_ARM_VECTOR_BYTES);
}

void arm_cpu_state_load(ArmCpuState *s, const GuestContext *ctx) {
    for (unsigned r = 0; r < 15; ++r) s->r[r] = ctx->r[r];
    uint32_t cpsr = ctx->cpsr;
    int thumb = (cpsr & ARM_CPSR_T) != 0;
    s->pc = arm_pc(ctx->r[15], thumb, thumb ? (cpsr >> 25 & 3) | (cpsr >> 10 & 0x3f) << 2 : 0);
    s->n = cpsr >> 31, s->z = cpsr >> 30 & 1, s->c = cpsr >> 29 & 1, s->v = cpsr >> 28 & 1;
    s->q = cpsr >> 27 & 1, s->ge = cpsr >> 16 & 15;
    arm_cpu_state_set_fpscr(s, ctx->fpscr);
    if (ctx->d) memcpy(s->d, ctx->d, GUEST_ARM_VECTOR_BYTES);
    // An exception's return clears the monitor.
    s->excl_addr = s->excl_val = 0, s->excl_size = 0;
}

// Linux's numbers, the same for every guest (arch/ knows no host's headers).
enum {
    SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGSEGV_ = 11,
    ILL_ILLOPC_ = 1, TRAP_BRKPT_ = 1, BUS_ADRALN_ = 1, BUS_ADRERR_ = 2, SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2,
};

int arm_cpu_exit(ArmCpuState *s, const IrExit *exit) {
    uint64_t signal = SIGILL_, code = ILL_ILLOPC_, address = arm_pc_address(s->pc), info = 0;
    s->exit_kind = ARM_EXIT_TRAP;
    switch ((IrExitKind)exit->kind) {
    case IR_EXIT_JUMP: s->exit_kind = ARM_EXIT_MISS; return ARM_EXIT_MISS;
    case IR_EXIT_SYSCALL: s->exit_kind = ARM_EXIT_SYSCALL; return ARM_EXIT_SYSCALL;
    case IR_EXIT_FAULT:
        address = exit->info;
        if (exit->fault == IR_FAULT_BUS) signal = SIGBUS_, code = BUS_ADRERR_;
        else signal = SIGSEGV_, code = exit->fault == IR_FAULT_ACCERR ? SEGV_ACCERR_ : SEGV_MAPERR_;
        break;
    case IR_EXIT_TRAP:
        switch ((IrTrapKind)exit->trap) {
        case IR_TRAP_BREAKPOINT: signal = SIGTRAP_, code = TRAP_BRKPT_; break;
        case IR_TRAP_FETCH: signal = SIGSEGV_, code = SEGV_MAPERR_, address = exit->info; break;
        case IR_TRAP_GENERAL: signal = SIGBUS_, code = BUS_ADRALN_, address = exit->info; break; // pc alignment
        default: info = exit->info; break;
        }
        break;
    }
    s->exit_info[0] = signal, s->exit_info[1] = code, s->exit_info[2] = address, s->exit_info[3] = info;
    return ARM_EXIT_TRAP;
}
