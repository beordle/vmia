// Compare AdvSIMD instructions on ARM64 Linux (or the suite's QEMU ARM CPU) and
// under Shadow. A case is already a single instruction, with a reproducible
// initial state and an independently declared set of registers it may write.

#include "guest_runner.h"

#include <inttypes.h>
#include <signal.h>
#include <ucontext.h>

enum {
    NZCV_MASK = 0xf0000000u, ARM64_FPSIMD_MAGIC = 0x46508001u, ARM64_SVE_MAGIC = 0x53564501u,
    ARM64_EXTRA_MAGIC = 0x45585401u, BRK = 0xd4200000u, NO_VECTOR = 32, NATIVE_CODE_BYTES = 1 << 19, SHADOW_CODE_BYTES = 1 << 26,
};

typedef struct {
    uint64_t x[31], sp, nzcv, fpcr, fpsr;
    unsigned char v[32][16];
} Registers;

typedef struct {
    uint32_t gpr;
    unsigned vector;
    uint16_t bytes; // Bytes that may change in vector, from the low byte upwards.
    int sp;
} Writes;

// The Linux arm64 FPSIMD signal record. Walk extension records so the runner
// does not depend on the order in which Linux supplies them.
typedef struct {
    uint32_t magic, size;
} ContextHeader;
typedef struct {
    ContextHeader head;
    uint32_t fpsr, fpcr;
    unsigned char v[32][16];
} FpsimdContext;
typedef struct {
    ContextHeader head;
    uint16_t vl, flags, reserved[2];
} SveContext;
typedef struct {
    ContextHeader head;
    uint64_t data;
    uint32_t size, reserved[3];
} ExtraContext;

static _Alignas(16) unsigned char signal_stack[1 << 16];
static uint32_t *native_buffer, *native_next, *native_entry;
static Registers initial, native_after, host_before;
static uintptr_t host_resume;
static volatile sig_atomic_t native_running, native_trap;
static _Alignas(16) unsigned char memory[96];

enum { MEMORY_BASE = 32, MEMORY_OFFSET = 16, NO_INDEX = 31 };
typedef struct {
    unsigned base, index;
    unsigned store_offset, store_bytes;
} MemoryCase;
static unsigned checked;
static GuestCpuModel cpu;
static GuestIsaPolicy policy;

static unsigned char *find_record(unsigned char *data, size_t bytes, uint32_t magic, size_t minimum) {
    for (size_t offset = 0; offset + sizeof(ContextHeader) <= bytes;) {
        unsigned char *record = data + offset;
        ContextHeader head;
        memcpy(&head, record, sizeof(head));
        if (head.size < sizeof(head) || head.size > bytes - offset) break;
        if (head.magic == magic && head.size >= minimum) return record;
        offset += head.size;
    }
    return NULL;
}

static unsigned char *sve_record(mcontext_t *context) {
    unsigned char *data = (unsigned char *)context->__reserved;
    size_t bytes = sizeof(context->__reserved);
    unsigned char *record = find_record(data, bytes, ARM64_SVE_MAGIC, sizeof(SveContext));
    if (record) return record;
    unsigned char *extension = find_record(data, bytes, ARM64_EXTRA_MAGIC, sizeof(ExtraContext));
    if (!extension) return NULL;
    ExtraContext extra;
    memcpy(&extra, extension, sizeof(extra));
    // The kernel puts extended records within this thread's alternate signal stack.
    uintptr_t offset = extra.data - (uintptr_t)signal_stack;
    if (offset >= sizeof(signal_stack) || extra.size > sizeof(signal_stack) - offset) return NULL;
    return find_record(signal_stack + offset, extra.size, ARM64_SVE_MAGIC, sizeof(SveContext));
}

// FPSIMD and a live SVE record describe the same low 128 bits. Keep the two
// views coherent for emulators that restore the full SVE record on sigreturn.
static void mirror_sve(mcontext_t *context, const Registers *in) {
    unsigned char *record = sve_record(context);
    if (!record) return;
    SveContext sve;
    memcpy(&sve, record, sizeof(sve));
    unsigned vl = sve.vl;
    if (vl < sizeof(in->v[0]) || sve.head.size < sizeof(sve) + vl * 32u) return;
    for (unsigned i = 0; i < 32; ++i)
        memcpy(record + sizeof(sve) + i * vl, in->v[i], sizeof(in->v[i]));
}

static void read_native(const mcontext_t *context, const FpsimdContext *fp, Registers *out) {
    memcpy(out->x, context->regs, sizeof(out->x));
    out->sp = context->sp;
    out->nzcv = context->pstate & NZCV_MASK;
    out->fpcr = fp->fpcr;
    out->fpsr = fp->fpsr;
    memcpy(out->v, fp->v, sizeof(out->v));
}

static void write_native(mcontext_t *context, FpsimdContext *fp, const Registers *in) {
    memcpy(context->regs, in->x, sizeof(in->x));
    context->sp = in->sp;
    context->pstate = (context->pstate & ~(uint64_t)NZCV_MASK) | in->nzcv;
    fp->fpcr = (uint32_t)in->fpcr;
    fp->fpsr = (uint32_t)in->fpsr;
    memcpy(fp->v, in->v, sizeof(fp->v));
    mirror_sve(context, in);
}

// SIGUSR1 returns into the opcode with all its architectural inputs set. BRK
// captures the result before any register can be borrowed for the return to C.
static void native_signal(int signal, siginfo_t *info, void *opaque) {
    (void)info;
    mcontext_t *context = &((ucontext_t *)opaque)->uc_mcontext;
    unsigned char *record = find_record((unsigned char *)context->__reserved, sizeof(context->__reserved),
                                        ARM64_FPSIMD_MAGIC, sizeof(FpsimdContext));
    if (!record) _Exit(128 + signal);
    FpsimdContext fp;
    memcpy(&fp, record, sizeof(fp));
    if (signal == SIGUSR1 && native_running == 1) {
        read_native(context, &fp, &host_before);
        host_resume = context->pc;
        context->pc = (uintptr_t)native_entry;
        write_native(context, &fp, &initial);
        native_running = 2;
    } else if (native_running == 2) {
        if (signal != SIGTRAP || context->pc != (uintptr_t)(native_entry + 1)) native_trap = signal;
        read_native(context, &fp, &native_after);
        context->pc = host_resume;
        write_native(context, &fp, &host_before);
        native_running = 0;
    } else {
        _Exit(128 + signal);
    }
    memcpy(record, &fp, sizeof(fp));
}

static void init_native(void) {
    native_buffer = mmap(NULL, NATIVE_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (native_buffer == MAP_FAILED) unexpected("native code mapping");
    native_next = native_buffer;
    stack_t stack = {.ss_sp = signal_stack, .ss_size = sizeof(signal_stack)};
    struct sigaction action = {.sa_sigaction = native_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int signals[] = {SIGUSR1, SIGTRAP, SIGILL, SIGSEGV, SIGBUS};
    if (sigaltstack(&stack, NULL)) unexpected("native signal stack");
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i)
        if (sigaction(signals[i], &action, NULL)) unexpected("native signal setup");
}

// A distinct slot for each opcode keeps the native oracle independent of
// rewriting code at an instruction address already executed by this thread.
static void prepare_native(uint32_t insn) {
    if ((size_t)(native_next - native_buffer) + 2 > NATIVE_CODE_BYTES / sizeof(*native_buffer))
        unexpected("native code buffer full");
    native_entry = native_next;
    *native_next++ = insn;
    *native_next++ = BRK;
    __builtin___clear_cache((char *)native_entry, (char *)native_next);
}

static void run_native(uint32_t insn) {
    native_trap = 0;
    native_running = 1;
    if (raise(SIGUSR1) || native_running) unexpected("native opcode did not return");
    if (native_trap) {
        fprintf(stderr, "Native trap on .inst 0x%08" PRIx32 " (signal=%d)\n", insn, (int)native_trap);
        exit(1);
    }
}

static Registers run_shadow(uint32_t insn, uintptr_t entry) {
    reset_registers();
    for (unsigned i = 0; i < 31; ++i) set_reg(i, initial.x[i]);
    state.saved_sp = initial.sp;
    state.saved_nzcv = initial.nzcv;
    state.saved_fpcr = initial.fpcr;
    state.saved_fpsr = initial.fpsr;
    memcpy(state.saved_v, initial.v, sizeof(initial.v));
    if (run_translated(entry) != STOPPED_SVC || stop_pc != (uintptr_t)&guest[2]) {
        fprintf(stderr, "Shadow did not reach the end of .inst 0x%08" PRIx32 " (trap=%" PRIu64 ")\n",
                insn, stop_kind);
        exit(1);
    }
    Registers out = {.sp = state.saved_sp, .nzcv = state.saved_nzcv,
                     .fpcr = state.saved_fpcr, .fpsr = state.saved_fpsr};
    for (unsigned i = 0; i < 31; ++i) out.x[i] = reg(i);
    memcpy(out.v, state.saved_v, sizeof(out.v));
    return out;
}

static void init_registers(unsigned seed) {
    for (unsigned i = 0; i < 31; ++i)
        initial.x[i] = UINT64_C(0x84516a5ca1e382fb) + UINT64_C(0x0019df08958451ab) * i + seed;
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned byte = 0; byte < 16; ++byte)
            initial.v[i][byte] = (unsigned char)(0x9b + 53 * i + 29 * byte + seed);
    initial.sp = (uintptr_t)(guest_stack + 512);
    initial.nzcv = seed ? 0x90000000u : 0x60000000u;
    initial.fpcr = seed ? (1u << 22) : 0;
    initial.fpsr = 1u << 27;
}

static void compare_value(const char *name, uint32_t insn, unsigned seed, const char *field,
                          unsigned reg_no, unsigned byte, uint64_t before, uint64_t hardware,
                          uint64_t shadow, int writable) {
    if (shadow == hardware && (writable || hardware == before)) return;
    fprintf(stderr, "%s: .inst 0x%08" PRIx32 ", seed %u, %s[%u][%u]%s\n"
                    "  initial=%#" PRIx64 " native=%#" PRIx64 " shadow=%#" PRIx64 "\n",
            name, insn, seed, field, reg_no, byte, writable ? "" : " (must be preserved)",
            before, hardware, shadow);
    exit(1);
}

static void check_case(const char *name, uint32_t insn, Writes writes, const MemoryCase *mem) {
    static const unsigned seeds[] = {0, 0x80};
    prepare_native(insn);
    uintptr_t entry = translate(&insn, 1, &cpu, &policy);
    for (unsigned n = 0; n < sizeof(seeds) / sizeof(seeds[0]); ++n) {
        unsigned seed = seeds[n];
        init_registers(seed);
        unsigned char before[sizeof(memory)], hardware[sizeof(memory)];
        if (mem) {
            uintptr_t base = (uintptr_t)(memory + MEMORY_BASE);
            if (mem->base == 31) initial.sp = base;
            else initial.x[mem->base] = base;
            if (mem->index != NO_INDEX) initial.x[mem->index] = MEMORY_OFFSET;
            for (size_t i = 0; i < sizeof(memory); ++i) before[i] = (unsigned char)(i * 37 + seed);
            memcpy(memory, before, sizeof(memory));
        }
        run_native(insn);
        if (mem) {
            memcpy(hardware, memory, sizeof(memory));
            memcpy(memory, before, sizeof(memory));
        }
        Registers shadow = run_shadow(insn, entry);
        if (mem)
            for (unsigned i = 0; i < sizeof(memory); ++i)
                compare_value(name, insn, seed, "memory", 0, i, before[i], hardware[i], memory[i],
                              i >= mem->store_offset && i - mem->store_offset < mem->store_bytes);
        for (unsigned i = 0; i < 31; ++i)
            compare_value(name, insn, seed, "x", i, 0, initial.x[i], native_after.x[i],
                          shadow.x[i], writes.gpr & (UINT32_C(1) << i));
        for (unsigned i = 0; i < 32; ++i)
            for (unsigned byte = 0; byte < 16; ++byte)
                compare_value(name, insn, seed, "v", i, byte, initial.v[i][byte], native_after.v[i][byte],
                              shadow.v[i][byte], i == writes.vector && (writes.bytes & (1u << byte)));
        compare_value(name, insn, seed, "sp", 0, 0, initial.sp, native_after.sp, shadow.sp, writes.sp);
        compare_value(name, insn, seed, "nzcv", 0, 0, initial.nzcv, native_after.nzcv, shadow.nzcv, 0);
        compare_value(name, insn, seed, "fpcr", 0, 0, initial.fpcr, native_after.fpcr, shadow.fpcr, 0);
        compare_value(name, insn, seed, "fpsr", 0, 0, initial.fpsr, native_after.fpsr, shadow.fpsr, 0);
        ++checked;
    }
}

static void check_instruction(const char *name, uint32_t insn, Writes writes) {
    check_case(name, insn, writes, NULL);
}

static Writes write_vector(unsigned reg) {
    return (Writes){.vector = reg, .bytes = UINT16_MAX};
}

static Writes write_lane(unsigned reg, unsigned lane, unsigned bytes) {
    return (Writes){.vector = reg, .bytes = (uint16_t)(((1u << bytes) - 1) << (lane * bytes))};
}

static Writes write_gpr(unsigned reg) {
    return (Writes){.gpr = reg == 31 ? 0 : UINT32_C(1) << reg, .vector = NO_VECTOR};
}

static void check_copy_pair(unsigned rd, unsigned rn) {
    for (unsigned size = 0; size < 4; ++size) {
        unsigned bytes = 1u << size;
        unsigned lanes = 16u / bytes;
        uint32_t regs = rn << 5 | rd;
        for (unsigned lane = 0; lane < lanes; ++lane) {
            uint32_t selector = ((lane << 1) | 1u) << (16 + size);
            check_instruction("INS (general)", 0x4e001c00u | selector | regs, write_lane(rd, lane, bytes));
            check_instruction("DUP (scalar element)", 0x5e000400u | selector | regs, write_vector(rd));
            check_instruction("DUP (vector element Q=1)", 0x4e000400u | selector | regs, write_vector(rd));
            if (size < 3)
                check_instruction("DUP (vector element Q=0)", 0x0e000400u | selector | regs, write_vector(rd));
            check_instruction("UMOV", (size == 3 ? 0x4e003c00u : 0x0e003c00u) | selector | regs,
                              write_gpr(rd));
            if (size < 2)
                check_instruction("SMOV (W)", 0x0e002c00u | selector | regs, write_gpr(rd));
            if (size < 3)
                check_instruction("SMOV (X)", 0x4e002c00u | selector | regs, write_gpr(rd));
            for (unsigned src = 0; src < lanes; ++src)
                check_instruction("INS (element)", 0x6e000400u | selector | (src << (11 + size)) | regs,
                                  write_lane(rd, lane, bytes));
        }
        check_instruction("DUP (general Q=1)", 0x4e000c00u | (bytes << 16) | regs, write_vector(rd));
        if (size < 3)
            check_instruction("DUP (general Q=0)", 0x0e000c00u | (bytes << 16) | regs, write_vector(rd));
    }
}

static void check_moves(unsigned rd, unsigned rn) {
    uint32_t regs = rn << 5 | rd;
    check_instruction("FMOV W, S", 0x1e260000u | regs, write_gpr(rd));
    check_instruction("FMOV S, W", 0x1e270000u | regs, write_vector(rd));
    check_instruction("FMOV X, D", 0x9e660000u | regs, write_gpr(rd));
    check_instruction("FMOV D, X", 0x9e670000u | regs, write_vector(rd));
    check_instruction("FMOV X, V.D[1]", 0x9eae0000u | regs, write_gpr(rd));
    check_instruction("FMOV V.D[1], X", 0x9eaf0000u | regs, write_lane(rd, 1, 8));
}

static void check_vector_only(unsigned rd, unsigned rn, unsigned rm) {
    uint32_t regs = rm << 16 | rn << 5 | rd;
    Writes writes = write_vector(rd);
    check_instruction("ADD (vector)", 0x4e208400u | regs, writes);
    check_instruction("UZP1", 0x4e401800u | regs, writes);
    check_instruction("EXT #7", 0x6e003800u | regs, writes);
    check_instruction("TBL", 0x4e000000u | regs, writes);
    check_instruction("TBX", 0x4e001000u | regs, writes);
}

static void check_memory(unsigned vector, unsigned base) {
    // Vector, base and register offset fields start at bits 0, 5 and 16.
    static const struct {
        const char *name;
        uint32_t opcode;
        uint16_t vector_bytes;
        unsigned store_bytes, address_offset, writeback;
        int indexed;
    } cases[] = {
        {"LDR Q",        0x3dc00000u, 0xffff, 0, 0,              0, 0},
        {"STR Q",        0x3d800000u, 0,     16, 0,              0, 0},
        {"LDR Q pre",    0x3cc10c00u, 0xffff, 0, 0,             16, 0},
        {"STR Q post",   0x3c810400u, 0,     16, 0,             16, 0},
        {"LDR Q index",  0x3ce06800u, 0xffff, 0, 0,              0, 1},
        {"STR Q index",  0x3ca06800u, 0,     16, MEMORY_OFFSET,  0, 1},
        {"LD1 post",     0x4cdf7000u, 0xffff, 0, 0,             16, 0},
        {"ST1 post",     0x4c9f7000u, 0,     16, 0,             16, 0},
        {"LD1 reg post", 0x4cc07000u, 0xffff, 0, 0,             16, 1},
        {"ST1 reg post", 0x4c807000u, 0,     16, 0,             16, 1},
        {"LD1 lane",     0x0ddf1c00u, 1u << 7, 0, 0,            1, 0},
        {"ST1 lane",     0x0d9f1c00u, 0,      1, 0,              1, 0},
        {"LD1R reg post", 0x4dc0c000u, 0xffff, 0, 0,             16, 1},
    };
    static const unsigned index_regs[] = {9, 18, 26, 27, 28};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        // Keep SP aligned throughout the test, including after writeback.
        if (base == 31 && cases[i].writeback % 16) continue;
        Writes writes = {.vector = vector, .bytes = cases[i].vector_bytes};
        if (cases[i].writeback) {
            if (base == 31) writes.sp = 1;
            else writes.gpr = UINT32_C(1) << base;
        }
        unsigned offset_count = cases[i].indexed ? sizeof(index_regs) / sizeof(index_regs[0]) : 1;
        for (unsigned j = 0; j < offset_count; ++j) {
            unsigned index = cases[i].indexed ? index_regs[j] : NO_INDEX;
            // A single GPR cannot hold both the test address and offset.
            if (cases[i].indexed && index == base) continue;
            uint32_t insn = cases[i].opcode | base << 5 | vector;
            if (cases[i].indexed) insn |= index << 16;
            MemoryCase mem = {.base = base, .index = index,
                              .store_offset = MEMORY_BASE + cases[i].address_offset,
                              .store_bytes = cases[i].store_bytes};
            check_case(cases[i].name, insn, writes, &mem);
        }
    }
}

int main(void) {
    init_bank(SHADOW_CODE_BYTES);
    init_native();
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_AARCH64, &host) ||
        guest_cpu_model_init(&cpu, GUEST_AARCH64, GUEST_CPU_ARMV8, &host, NULL))
        unexpected("ARMv8 CPU model");
    guest_isa_policy_init(&policy, &cpu, &host, &aarch64_isa_translator);

    // Include the four virtualized GPR numbers in both operand positions,
    // ordinary registers, and encoding 31 (ZR in a GPR operand, v31 in SIMD).
    static const unsigned regs[] = {0, 9, 18, 26, 27, 28, 31};
    for (unsigned d = 0; d < sizeof(regs) / sizeof(regs[0]); ++d) {
        for (unsigned n = 0; n < sizeof(regs) / sizeof(regs[0]); ++n) {
            check_copy_pair(regs[d], regs[n]);
            check_moves(regs[d], regs[n]);
            check_memory(regs[d], regs[n]);
            for (unsigned m = 0; m < sizeof(regs) / sizeof(regs[0]); ++m)
                check_vector_only(regs[d], regs[n], regs[m]);
        }
    }
    printf("AdvSIMD differential: %u cases passed\n", checked);
    return 0;
}
