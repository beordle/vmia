#ifndef VMIA_TESTS_AARCH64_GUEST_DIFFERENTIAL_H
#define VMIA_TESTS_AARCH64_GUEST_DIFFERENTIAL_H

// Run one instruction from the same architectural state on Linux and under
// Shadow, and verify both the results and the declared write set.
#include "guest_runner.h"

#include <inttypes.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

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
static unsigned char *memory;

enum { MEMORY_BYTES = 96, MEMORY_BASE = 32, MEMORY_OFFSET = 16, NO_INDEX = 31 };
typedef struct {
    unsigned base, index;
    unsigned store_offset, store_bytes;
    uint64_t index_value;
    unsigned char *native_memory;
} MemoryCase;
static unsigned checked;
static GuestCpuModel cpu;
static GuestIsaPolicy policy;
static const char *address_path;
static char shadow_case[128];
static size_t shadow_case_bytes;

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
        if (shadow_case_bytes) (void)write(STDERR_FILENO, shadow_case, shadow_case_bytes);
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
    fprintf(stderr, "%s (%s): .inst 0x%08" PRIx32 ", seed %u, %s[%u][%u]%s\n"
                    "  initial=%#" PRIx64 " native=%#" PRIx64 " shadow=%#" PRIx64 "\n",
            name, address_path, insn, seed, field, reg_no, byte, writable ? "" : " (must be preserved)",
            before, hardware, shadow);
    exit(1);
}

static void check_case(const char *name, uint32_t insn, Writes writes, const MemoryCase *mem) {
    static const unsigned seeds[] = {0, 0x80};
    unsigned char *native_memory = mem && mem->native_memory ? mem->native_memory : memory;
    int redirected = native_memory != memory;
    address_path = redirected ? "fixed low window" : "native address";
    int length = snprintf(shadow_case, sizeof(shadow_case), "%s (%s): .inst 0x%08" PRIx32 "\n",
                          name, address_path, insn);
    if (length < 0 || (size_t)length >= sizeof(shadow_case)) unexpected("instruction case description");
    shadow_case_bytes = (size_t)length;
    prepare_native(insn);
    uintptr_t entry = translate(&insn, 1, &cpu, &policy);
    for (unsigned n = 0; n < sizeof(seeds) / sizeof(seeds[0]); ++n) {
        unsigned seed = seeds[n];
        init_registers(seed);
        unsigned char before[MEMORY_BYTES], hardware[MEMORY_BYTES];
        if (mem) {
            uintptr_t base = (uintptr_t)(native_memory + MEMORY_BASE);
            if (mem->base == 31) initial.sp = base;
            else initial.x[mem->base] = base;
            if (mem->index != NO_INDEX) initial.x[mem->index] = mem->index_value;
            for (size_t i = 0; i < MEMORY_BYTES; ++i) before[i] = (unsigned char)(i * 37 + seed);
            memcpy(native_memory, before, MEMORY_BYTES);
        }
        run_native(insn);
        if (mem) {
            memcpy(hardware, native_memory, MEMORY_BYTES);
            memcpy(memory, before, MEMORY_BYTES);
            // A mistaken unredirected access must not see the reference data or
            // write to the reference buffer when Shadow is under test.
            if (redirected)
                for (unsigned i = 0; i < MEMORY_BYTES; ++i) native_memory[i] = before[i] ^ 0xff;
        }
        Registers shadow = run_shadow(insn, entry);
        if (redirected)
            for (unsigned i = 0; i < MEMORY_BYTES; ++i)
                compare_value(name, insn, seed, "native buffer", 0, i, before[i] ^ 0xff,
                              before[i] ^ 0xff, native_memory[i], 0);
        if (mem)
            for (unsigned i = 0; i < MEMORY_BYTES; ++i)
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

static Writes write_gpr(unsigned reg) {
    return (Writes){.gpr = reg == 31 ? 0 : UINT32_C(1) << reg, .vector = NO_VECTOR};
}

static void init_differential(void) {
    init_bank(SHADOW_CODE_BYTES);
    init_native();
    memory = mmap(NULL, MEMORY_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED || (uintptr_t)memory < UINT64_C(0x100000000))
        unexpected("native memory above the fixed low window");
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_AARCH64, &host) ||
        guest_cpu_model_init(&cpu, GUEST_AARCH64, GUEST_CPU_ARMV8, &host, NULL))
        unexpected("ARMv8 CPU model");
    guest_isa_policy_init(&policy, &cpu, &host, &aarch64_isa_translator);
}

#endif
