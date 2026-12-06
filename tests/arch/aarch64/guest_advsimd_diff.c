// Compare AdvSIMD instructions on ARM64 Linux (or the suite's QEMU ARM CPU) and
// under Shadow. A case is already a single instruction, with a reproducible
// initial state and an independently declared set of registers it may write.

#include "guest_differential.h"

static void check_instruction(const char *name, uint32_t insn, Writes writes) {
    check_case(name, insn, writes, NULL);
}

static Writes write_vector(unsigned reg) {
    return (Writes){.vector = reg, .bytes = UINT16_MAX};
}

static Writes write_lane(unsigned reg, unsigned lane, unsigned bytes) {
    return (Writes){.vector = reg, .bytes = (uint16_t)(((1u << bytes) - 1) << (lane * bytes))};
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
            MemoryCase mem = {.base = base, .index = index, .index_value = MEMORY_OFFSET,
                              .store_offset = MEMORY_BASE + cases[i].address_offset,
                              .store_bytes = cases[i].store_bytes};
            check_case(cases[i].name, insn, writes, &mem);
        }
    }
}

int main(void) {
    init_differential();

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
