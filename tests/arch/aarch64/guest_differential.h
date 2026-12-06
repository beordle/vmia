#ifndef VMIA_TESTS_AARCH64_GUEST_DIFFERENTIAL_H
#define VMIA_TESTS_AARCH64_GUEST_DIFFERENTIAL_H

// Run one instruction from the same architectural state on Linux and under
// Shadow, and verify both the results and the declared write set.
#include "guest_runner.h"

#include "guest_reference.h"

enum { NATIVE_CODE_BYTES = 1 << 19, SHADOW_CODE_BYTES = 1 << 26 };
static uint32_t *native_buffer, *native_next;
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
// A distinct slot for each opcode keeps the native oracle independent of
// rewriting code at an instruction address already executed by this thread.
static uint32_t *prepare_native(uint32_t insn) {
    if ((size_t)(native_next - native_buffer) + 2 > NATIVE_CODE_BYTES / sizeof(*native_buffer))
        unexpected("native code buffer full");
    uint32_t *entry = native_next;
    *native_next++ = insn;
    *native_next++ = BRK;
    __builtin___clear_cache((char *)entry, (char *)native_next);
    return entry;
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

static void check_case(const char *name, uint32_t insn, Writes writes, const MemoryCase *mem) {
    static const unsigned seeds[] = {0, 0x80};
    unsigned char *native_memory = mem && mem->native_memory ? mem->native_memory : memory;
    int redirected = native_memory != memory;
    describe_case(name, redirected ? "fixed low window" : "native address", insn);
    uint32_t *native = prepare_native(insn);
    uintptr_t entry = translate(&insn, 1, &cpu, &policy);
    for (unsigned n = 0; n < sizeof(seeds) / sizeof(seeds[0]); ++n) {
        unsigned seed = seeds[n];
        init_registers(seed, (uintptr_t)(guest_stack + 512));
        unsigned char before[MEMORY_BYTES], hardware[MEMORY_BYTES];
        if (mem) {
            uintptr_t base = (uintptr_t)(native_memory + MEMORY_BASE);
            if (mem->base == 31) initial.sp = base;
            else initial.x[mem->base] = base;
            if (mem->index != NO_INDEX) initial.x[mem->index] = mem->index_value;
            for (size_t i = 0; i < MEMORY_BYTES; ++i) before[i] = (unsigned char)(i * 37 + seed);
            memcpy(native_memory, before, MEMORY_BYTES);
        }
        run_native(insn, native, native + 1);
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
        compare_registers(name, insn, seed, writes, &shadow);
        ++checked;
    }
}

static Writes write_gpr(unsigned reg) {
    return (Writes){.gpr = reg == 31 ? 0 : UINT32_C(1) << reg, .vector = NO_VECTOR};
}

static void init_differential(void) {
    init_bank(SHADOW_CODE_BYTES);
    init_reference();
    native_buffer = mmap(NULL, NATIVE_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (native_buffer == MAP_FAILED) unexpected("native code mapping");
    native_next = native_buffer;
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
