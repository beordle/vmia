// ARM64 integer load/store operands, checked against Linux's native execution.
// Compare the base writeback, X-register contents after W writes, and the store
// footprint, with SP and the zero register in their respective operand roles.

#include "guest_differential.h"

static const unsigned registers[] = {0, 9, 18, 26, 27, 28, 31};
static unsigned char *low_memory;

typedef struct {
    const char *name;
    uint32_t opcode; // Unsigned-immediate form with all operand fields zero.
    unsigned store_bytes;
} Transfer;

static const Transfer transfers[] = {
    {"STRB W", 0x39000000, 1}, {"LDRB W", 0x39400000, 0},
    {"LDRSB X", 0x39800000, 0}, {"LDRSB W", 0x39c00000, 0},
    {"STRH W", 0x79000000, 2}, {"LDRH W", 0x79400000, 0},
    {"LDRSH X", 0x79800000, 0}, {"LDRSH W", 0x79c00000, 0},
    {"STR W", 0xb9000000, 4}, {"LDR W", 0xb9400000, 0}, {"LDRSW X", 0xb9800000, 0},
    {"STR X", 0xf9000000, 8}, {"LDR X", 0xf9400000, 0},
};

static void check_address_modes(const char *name, uint32_t insn, Writes writes, MemoryCase mem) {
    check_case(name, insn, writes, &mem);
    mem.native_memory = low_memory;
    check_case(name, insn, writes, &mem);
}

static void declare_writeback(Writes *writes, unsigned base) {
    if (base == 31) writes->sp = 1;
    else writes->gpr |= UINT32_C(1) << base;
}

static void check_single(const Transfer *op, unsigned rt, unsigned base) {
    static const int offsets[] = {-16, 0, 16};
    uint32_t regs = base << 5 | rt;
    Writes writes = write_gpr(op->store_bytes ? 31 : rt);
    MemoryCase mem = {.base = base, .index = NO_INDEX, .store_offset = MEMORY_BASE,
                      .store_bytes = op->store_bytes};
    check_address_modes(op->name, op->opcode | regs, writes, mem);

    // Writeback aliasing a general transfer register is constrained unpredictable.
    // Encoding 31 is SP in the base field, but ZR in the transfer field.
    if (base == rt && base != 31) return;
    declare_writeback(&writes, base);
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        uint32_t form = (op->opcode & ~UINT32_C(0x01000000)) |
                        ((uint32_t)offsets[i] & 0x1ffu) << 12 | regs;
        check_address_modes(op->name, form | 0x400u, writes, mem); // Post: access the old base.
        mem.store_offset = (unsigned)(MEMORY_BASE + offsets[i]);
        check_address_modes(op->name, form | 0xc00u, writes, mem); // Pre: access the updated base.
        mem.store_offset = MEMORY_BASE;
    }
}

static void check_register_offset(const Transfer *op, unsigned rt, unsigned base, unsigned index) {
    static const struct {
        unsigned option, scaled;
        uint64_t unscaled_value;
        int offset;
    } forms[] = {
        {2, 0, UINT64_C(0xfedcba9800000008), 8},          // UXTW must ignore the input's high half.
        {2, 1, UINT64_C(0xfedcba9800000002), 2},
        {3, 0, 8, 8},                                   // X / LSL #0.
        {3, 1, 2, 2},
        {6, 0, UINT64_C(0x12345678fffffff8), -8},         // SXTW, independent of the high half.
        {6, 1, UINT64_C(0x12345678fffffffe), -2},
        {7, 0, UINT64_C(0xfffffffffffffff8), -8},         // SXTX.
        {7, 1, UINT64_C(0xfffffffffffffffe), -2},
    };
    if (index == base && index != 31) return; // The fixture needs both an address and an offset.
    uint32_t prefix = (op->opcode & ~UINT32_C(0x01000000)) | 0x00200800u |
                      index << 16 | base << 5 | rt;
    Writes writes = write_gpr(op->store_bytes ? 31 : rt);
    unsigned size = op->opcode >> 30;
    for (unsigned i = 0; i < sizeof(forms) / sizeof(forms[0]); ++i) {
        int offset = index == 31 ? 0 : forms[i].offset * (int)(1u << (forms[i].scaled ? size : 0));
        uint32_t insn = prefix | forms[i].option << 13 | forms[i].scaled << 12;
        MemoryCase mem = {.base = base, .index = index, .index_value = forms[i].unscaled_value,
                          .store_offset = (unsigned)(MEMORY_BASE + offset), .store_bytes = op->store_bytes};
        check_address_modes(op->name, insn, writes, mem);
    }
}

static void check_pair(unsigned rt, unsigned rt2, unsigned base) {
    static const struct {
        const char *name;
        uint32_t opcode; // Post-index form, immediate and registers zero.
        unsigned scale, store_bytes;
    } pairs[] = {
        {"STP W", 0x28800000, 2, 8}, {"LDP W", 0x28c00000, 2, 0},
        {"STP X", 0xa8800000, 3, 16}, {"LDP X", 0xa8c00000, 3, 0}, {"LDPSW", 0x68c00000, 2, 0},
    };
    if (base != 31 && (base == rt || base == rt2)) return;
    for (unsigned i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
        if (!pairs[i].store_bytes && rt == rt2) continue; // Duplicate load destinations are unpredictable.
        Writes writes = write_gpr(pairs[i].store_bytes ? 31 : rt);
        if (!pairs[i].store_bytes) writes.gpr |= write_gpr(rt2).gpr;
        declare_writeback(&writes, base);
        uint32_t regs = rt2 << 10 | base << 5 | rt;
        for (int offset = -16; offset <= 16; offset += 16) {
            unsigned imm7 = (unsigned)(offset / (int)(1u << pairs[i].scale)) & 0x7fu;
            uint32_t insn = pairs[i].opcode | imm7 << 15 | regs;
            MemoryCase mem = {.base = base, .index = NO_INDEX, .store_offset = MEMORY_BASE,
                              .store_bytes = pairs[i].store_bytes};
            check_address_modes(pairs[i].name, insn, writes, mem);
            mem.store_offset = (unsigned)(MEMORY_BASE + offset);
            check_address_modes(pairs[i].name, insn | 0x01000000u, writes, mem);
        }
    }
}

// Small, direct regressions for the fixed-window SP bypass and for restoring
// the guest SP after a store/load through the redirected address.
static void check_fixed_sp(void) {
    MemoryCase mem = {.base = 31, .index = NO_INDEX, .store_offset = MEMORY_BASE, .store_bytes = 1,
                      .native_memory = low_memory};
    check_case("STRB W0, [SP]", 0x390003e0u, write_gpr(31), &mem);

    mem.store_offset = MEMORY_BASE - 16;
    mem.store_bytes = 16;
    Writes writeback = {.vector = NO_VECTOR, .sp = 1};
    check_case("STP XZR, X26, [SP, #-16]!", 0xa9bf6bffu, writeback, &mem);

    mem.store_bytes = 0;
    check_case("LDR WZR, [SP], #16", 0xb84107ffu, writeback, &mem);
}

int main(void) {
    init_differential();
    low_memory = mmap((void *)(uintptr_t)0x60000000, FN_PAGE_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (low_memory == MAP_FAILED || (uintptr_t)low_memory + FN_PAGE_SIZE > UINT64_C(0x100000000))
        unexpected("a native mapping in the fixed low window");
    guest_fixed_bias = (uintptr_t)memory - (uintptr_t)low_memory;
    check_fixed_sp();

    const unsigned count = sizeof(registers) / sizeof(registers[0]);
    for (unsigned b = 0; b < count; ++b) {
        for (unsigned t = 0; t < count; ++t) {
            for (unsigned op = 0; op < sizeof(transfers) / sizeof(transfers[0]); ++op) {
                check_single(&transfers[op], registers[t], registers[b]);
                // Rotate the offset through every register as the base and transfer vary.
                unsigned index = registers[(b + t) % count];
                if (index != 31)
                    check_register_offset(&transfers[op], registers[t], registers[b], index);
                if (registers[t] != index && registers[t] != 31)
                    check_register_offset(&transfers[op], registers[t], registers[b], registers[t]);
                check_register_offset(&transfers[op], registers[t], registers[b], 31);
            }
            for (unsigned t2 = 0; t2 < count; ++t2)
                check_pair(registers[t], registers[t2], registers[b]);
        }
    }
    printf("Load/store differential: %u cases passed\n", checked);
    return 0;
}
