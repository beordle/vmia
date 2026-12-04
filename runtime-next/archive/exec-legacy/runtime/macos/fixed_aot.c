#include "fixed_aot.h"
#include "jit_publish.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { LOOP_WORDS = 1024, VECTOR_SLOTS = 24, MAX_ITERATIONS = 131072 };
enum { WRAPPER_WORDS = 25 + 2 * VECTOR_SLOTS };
enum { HOST_WORDS = 3 * LOOP_WORDS + WRAPPER_WORDS, CODE_BYTES = FIXED_AOT_LOOP_LIMIT * HOST_WORDS * 4 };
enum { MAX_ZERO = 8 * 1024 * 1024, MAX_NATIVE_STEPS = 4 * 1024 * 1024, MAX_EXIT_WORD = 4096,
       A64_NE = 1, A64_LO = 3, A64_HI = 8 };
enum { REGION_WORDS = 96, REGION_FUEL_EXIT = 1 << 14, REGION_MEMORY_EXIT = 1 << 15 };
enum { AOT_PACK_VERSION = 9 };
_Static_assert(REGION_WORDS * 15 + WRAPPER_WORDS + 16 <= HOST_WORDS, "native region capacity");
static const unsigned char pack_magic[8] = {'E','L','F','A','O','T','6','4'};

// Pack offsets are relative to the initial guest mapping, even for a relocated
// interpreter. Read the header before trusting any size or index in the pack.
typedef struct {
    unsigned char magic[8];
    uint32_t version, page, zero_line, regions, count, reserved;
} PackHeader;

typedef struct { uint32_t region, offset, guest_words, host_words; } PackRecord;

_Static_assert(sizeof(PackHeader) == 32 && sizeof(PackRecord) == 16, "AOT pack layout");

typedef struct {
    uint64_t x[16];
    uint64_t nzcv;
    uintptr_t backing_offsets[16];
    _Alignas(16) uint64_t vectors[VECTOR_SLOTS][2];
    uint64_t guest_page, host_page, fuel;
} LoopRegisters;

struct FixedAotLoop {
    uint64_t entry, exit;
    uint64_t (*code)(LoopRegisters *);
    unsigned counter, position, decrement_step, end_register, stride_register;
    unsigned branches, host_words;
    unsigned anchor, window_permissions, window_shift;
    uint32_t registers, memory_registers, vector_registers;
    uint16_t memory_size[31];
    int32_t memory_stride[31];
    unsigned char memory_permissions[31];
    bool wide, valid, advance_first, exact_count, head_counted, pointer_counted, nested, bitset;
};

struct FixedAot {
    FixedAotLoop loops[FIXED_AOT_LOOP_LIMIT];
    uint32_t *code;
    size_t count, used, zero_line;
    uint64_t entered, invalidated, compile_ns, zero_runs, zero_bytes, region_runs, head_runs;
    uint64_t vector_runs, pointer_runs, scanned_words;
    uint64_t nested_runs, nested_blocks, nested_memory_exits, nested_fuel_exits;
    uint64_t bitset_runs, bitset_blocks;
    const char *pack_status;
};

static bool is_gpr(unsigned reg) { return reg < 31; }
static uint32_t register_bit(unsigned reg) { return reg == 31 ? 0 : 1u << reg; }

static unsigned native_register(const FixedAotLoop *loop, unsigned guest) {
    return guest == 31 ? 31 : (unsigned)__builtin_popcount(loop->registers & ((1u << guest) - 1));
}

typedef struct {
    unsigned dest, source, immediate;
    bool wide, subtract, set_flags;
} AddSubImmediate;

typedef struct { unsigned base, reg, end; bool store; } ScalarMemory;

static bool decode_scalar_memory(uint32_t word, ScalarMemory *op) {
    // Scalar LDR/STR with an unsigned scaled immediate. Other forms stay in Unicorn.
    unsigned code = (word >> 22) & 3, amount = 1u << (word >> 30);
    unsigned base = (word >> 5) & 31, reg = word & 31;
    if ((word & UINT32_C(0x3f000000)) != UINT32_C(0x39000000) || code > 1 || !is_gpr(base)) return false;
    *op = (ScalarMemory){.base = base, .reg = reg, .end = (1 + ((word >> 10) & 4095)) * amount,
                         .store = code == 0};
    return true;
}

static bool decode_add_sub(uint32_t word, AddSubImmediate *op) {
    if ((word & UINT32_C(0x1f800000)) != UINT32_C(0x11000000)) return false;
    *op = (AddSubImmediate){.dest = word & 31, .source = (word >> 5) & 31,
                            .immediate = ((word >> 10) & 4095) << (word & (1u << 22) ? 12 : 0),
                            .wide = word >> 31, .subtract = (word >> 30) & 1, .set_flags = (word >> 29) & 1};
    return true;
}

static int cpu_gpr(unsigned guest_register) {
    if (guest_register < 29) return UC_ARM64_REG_X0 + (int)guest_register;
    return guest_register == 29 ? UC_ARM64_REG_X29 : UC_ARM64_REG_X30;
}

static size_t zero_line_size(uc_engine *cpu) {
    uc_arm64_cp_reg dczid = {.op0 = 3, .op1 = 3, .op2 = 7}; // DCZID_EL0
    if (uc_reg_read(cpu, UC_ARM64_REG_CP_REG, &dczid) || (dczid.val & 16)) return 0;
    return (size_t)4 << (dczid.val & 15);
}

static bool decode_zero_loop(const uint32_t *body, size_t count, size_t line, FixedAotLoop *loop) {
    unsigned advanced = 31, cleared = 31, counter = 31;
    bool advance_first = false;
    for (size_t i = 0; i < count; ++i) {
        uint32_t word = body[i];
        if (word == UINT32_C(0xd503201f)) continue; // NOP
        if ((word & UINT32_C(0xffffffe0)) == UINT32_C(0xd50b7420) && cleared == 31 && (word & 31) != 31) {
            cleared = word & 31; // DC ZVA Xt
            continue;
        }
        AddSubImmediate op;
        if (!decode_add_sub(word, &op) || !op.wide || op.dest == 31 || op.dest != op.source || op.immediate != line)
            return false;
        if (!op.subtract && !op.set_flags && advanced == 31) {
            advanced = op.dest;
            advance_first = cleared == 31;
        } else if (op.subtract && op.set_flags && counter == 31) {
            counter = op.dest;
        } else {
            return false;
        }
    }
    if (cleared == 31 || advanced != cleared || counter == 31 || counter == advanced) return false;
    loop->position = advanced;
    loop->advance_first = advance_first;
    loop->counter = counter;
    return true;
}

// The immediate forms can name SP as register 31, while the register forms
// use XZR/WZR. Keep guest SP accesses on the fallback path.
static bool safe_operation(uint32_t word, unsigned counter, uint32_t *registers) {
    if (word == UINT32_C(0xd503201f)) return true; // NOP
    unsigned dest = word & 31, left = (word >> 5) & 31, right = (word >> 16) & 31;
    if (dest == counter) return false;
    if ((word & UINT32_C(0x1f800000)) == UINT32_C(0x11000000)) {
        if (!is_gpr(dest) || !is_gpr(left)) return false;
        *registers |= register_bit(dest) | register_bit(left);
        return true;
    }
    bool arithmetic = (word & UINT32_C(0x1f200000)) == UINT32_C(0x0b000000);
    bool logical = (word & UINT32_C(0x1f000000)) == UINT32_C(0x0a000000);
    if (!arithmetic && !logical) return false;
    unsigned shift = (word >> 22) & 3, amount = (word >> 10) & 63;
    if ((!(word >> 31) && amount >= 32) || (arithmetic && shift == 3)) return false;
    *registers |= register_bit(dest) | register_bit(left) | register_bit(right);
    return true;
}

static bool integer_vector_operation(uint32_t word) {
    // These forms touch only vector data, including for 64-bit arrangements.
    switch (word & UINT32_C(0xbfe0fc00)) {
    case UINT32_C(0x0e201c00): // AND
    case UINT32_C(0x0e601c00): // BIC
    case UINT32_C(0x0ea01c00): // ORR (also MOV)
    case UINT32_C(0x2e201c00): // EOR
    case UINT32_C(0x2e601c00): // BSL
    case UINT32_C(0x2ea01c00): // BIT
        return true;
    }
    if (!(word & (1u << 30)) && ((word >> 22) & 3) == 3) return false;
    switch (word & UINT32_C(0xbf20fc00)) {
    case UINT32_C(0x0e208400): // ADD
    case UINT32_C(0x2e208400): // SUB
    case UINT32_C(0x0e204400): // SSHL
    case UINT32_C(0x2e204400): // USHL
    case UINT32_C(0x2e203400): // CMHI
        return true;
    }
    return false;
}

static unsigned host_vector(unsigned slot) {
    // Darwin preserves the low halves of v8-v15 across a call.
    return slot < 8 ? slot : slot + 8;
}

static uint32_t remap_vector_operand(uint32_t word, const FixedAotLoop *loop, unsigned shift) {
    unsigned guest = (word >> shift) & 31;
    unsigned slot = (unsigned)__builtin_popcount(loop->vector_registers & ((1u << guest) - 1));
    return (word & ~(31u << shift)) | (host_vector(slot) << shift);
}

static uint32_t vector_transfer(uint32_t op, unsigned slot) {
    unsigned offset = offsetof(LoopRegisters, vectors) / 16 + slot;
    return op | (offset << 10) | (16u << 5) | host_vector(slot);
}

static bool register_branch(uint32_t word) {
    unsigned family = word & UINT32_C(0x7e000000);
    return family == UINT32_C(0x34000000) || family == UINT32_C(0x36000000);
}

static unsigned branch_width(uint32_t word) {
    if ((word & UINT32_C(0xfc000000)) == UINT32_C(0x14000000)) {
        return 26;
    } else if ((word & UINT32_C(0xff000010)) == UINT32_C(0x54000000)) {
        return 19;
    } else if ((word & UINT32_C(0x7e000000)) == UINT32_C(0x34000000)) {
        return 19;
    } else if ((word & UINT32_C(0x7e000000)) == UINT32_C(0x36000000)) {
        return 14;
    }
    return 0;
}

static int branch_offset(uint32_t word, unsigned bits) {
    unsigned shift = bits == 26 ? 0 : 5;
    unsigned sign = 1u << (bits - 1);
    unsigned offset = (word >> shift) & ((sign << 1) - 1);
    return (int)(offset ^ sign) - (int)sign;
}

static uint32_t context_pair(uint32_t op, unsigned even) {
    // LDP/STP xN, xN+1, [x16, #8*N].
    return op | (even << 15) | ((even + 1) << 10) | (16 << 5) | even;
}

static uint32_t remap_operand(uint32_t word, const FixedAotLoop *loop, unsigned shift) {
    return (word & ~(31u << shift)) | (native_register(loop, (word >> shift) & 31) << shift);
}

static uint32_t relocate_branch(uint32_t word, unsigned bits, int distance) {
    unsigned shift = bits == 26 ? 0 : 5;
    unsigned mask = (1u << bits) - 1;
    return (word & ~(mask << shift)) | (((unsigned)distance & mask) << shift);
}

static size_t emit_loop(uint32_t *words, const uint32_t *guest, size_t count, const FixedAotLoop *loop) {
    size_t length = 0;
    words[length++] = UINT32_C(0xaa0003f0); // MOV x16, x0 (LoopRegisters *)
    words[length++] = UINT32_C(0xf9404211); // LDR x17, [x16, #128]
    words[length++] = UINT32_C(0xd51b4211); // MSR NZCV, x17
    for (unsigned reg = 0; reg < 16; reg += 2)
        words[length++] = context_pair(UINT32_C(0xa9400000), reg);
    unsigned vectors = (unsigned)__builtin_popcount(loop->vector_registers);
    for (unsigned slot = 0; slot < vectors; ++slot)
        words[length++] = vector_transfer(UINT32_C(0x3dc00000), slot); // LDR Qn, [X16, #offset]
    size_t host_offsets[LOOP_WORDS];
    size_t offset = 0;
    size_t side_count = 0;
    for (size_t i = 0; i < count; ++i) {
        ScalarMemory memory;
        unsigned bits = branch_width(guest[i]);
        host_offsets[i] = offset;
        offset += decode_scalar_memory(guest[i], &memory) ? 3 : 1;
        if (bits && (int)i + branch_offset(guest[i], bits) >= (int)count) ++side_count;
    }
    size_t side_base = length + offset + 2, side = side_base;
    size_t epilogue = side_base + 2 * side_count;
    for (size_t i = 0; i < count; ++i) {
        uint32_t word = guest[i];
        unsigned bits = branch_width(word);
        ScalarMemory memory;
        if (decode_scalar_memory(word, &memory)) {
            // Look up the verified guest-to-host offset and use the live guest base.
            unsigned base = native_register(loop, memory.base);
            unsigned slot = offsetof(LoopRegisters, backing_offsets) / sizeof(uint64_t) + base;
            words[length++] = UINT32_C(0xf9400211) | (slot << 10); // LDR X17, [X16, #slot*8]
            words[length++] = UINT32_C(0x8b000231) | (base << 16); // ADD X17, X17, Xbase
            word = remap_operand((word & ~(31u << 5)) | (17u << 5), loop, 0);
        } else if (bits) {
            size_t target = (size_t)((int)i + branch_offset(word, bits));
            if (target >= count) {
                word = relocate_branch(word, bits, (int)side - (int)length);
                words[side++] = UINT32_C(0xd2800011) | ((uint32_t)target << 5); // MOVZ X17, #guest word
                words[side] = relocate_branch(UINT32_C(0x14000000), 26, (int)epilogue - (int)side);
                ++side;
            } else {
                word = relocate_branch(word, bits, (int)host_offsets[target] - (int)host_offsets[i]);
            }
            if (register_branch(word)) word = remap_operand(word, loop, 0);
        } else if (integer_vector_operation(word)) {
            word = remap_vector_operand(word, loop, 16);
            word = remap_vector_operand(remap_vector_operand(word, loop, 5), loop, 0);
        } else if (word != UINT32_C(0xd503201f)) {
            AddSubImmediate immediate;
            if (!decode_add_sub(word, &immediate)) word = remap_operand(word, loop, 16);
            word = remap_operand(remap_operand(word, loop, 5), loop, 0);
        }
        words[length++] = word;
    }
    words[length++] = UINT32_C(0xd2800011) | ((uint32_t)count << 5); // fallthrough guest word
    words[length] = relocate_branch(UINT32_C(0x14000000), 26, (int)epilogue - (int)length);
    length = epilogue;
    for (unsigned reg = 0; reg < 16; reg += 2)
        words[length++] = context_pair(UINT32_C(0xa9000000), reg);
    for (unsigned slot = 0; slot < vectors; ++slot)
        words[length++] = vector_transfer(UINT32_C(0x3d800000), slot); // STR Qn, [X16, #offset]
    words[length++] = UINT32_C(0xaa1103e0); // MOV X0, X17 (guest resume word)
    words[length++] = UINT32_C(0xd53b4211); // MRS x17, NZCV
    words[length++] = UINT32_C(0xf9004211); // STR x17, [x16, #128]
    words[length++] = UINT32_C(0xd65f03c0); // RET to the worker
    return length;
}

static bool publish_loop(FixedAot *aot, FixedAotLoop loop, const uint32_t *words, size_t length, size_t slot) {
    if (!length) {
        aot->loops[slot] = loop;
        if (slot == aot->count) ++aot->count;
        return true;
    }
    if (length > CODE_BYTES / sizeof(*words) - aot->used) return false;
    if (!aot->code) {
        void *mapping = mmap(NULL, CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
        if (mapping == MAP_FAILED) return false;
        aot->code = mapping;
    }
    uint32_t *code = aot->code + aot->used;
    jit_publish(code, words, length * sizeof(*words));
    aot->used += length;
    loop.code = (uint64_t (*)(LoopRegisters *))code;
    loop.host_words = (unsigned)length;
    aot->loops[slot] = loop;
    if (slot == aot->count) ++aot->count;
    return true;
}

static int compare_entry(const void *left, const void *right) {
    const FixedAotLoop *a = left, *b = right;
    return (a->entry > b->entry) - (a->entry < b->entry);
}

static unsigned backedge(uint32_t word) {
    unsigned bits = branch_width(word);
    if (!bits) return 0;
    int offset = branch_offset(word, bits);
    return offset < 0 && offset > -LOOP_WORDS ? (unsigned)-offset : 0;
}

static bool pointer_bound(uint32_t update, uint32_t compare, FixedAotLoop *loop) {
    // ADD Xbase, Xbase, Xstride; CMP Xbase, Xend; B.LO entry.
    if ((update & UINT32_C(0xffe0fc00)) != UINT32_C(0x8b000000) ||
        (compare & UINT32_C(0xffe0fc1f)) != UINT32_C(0xeb00001f)) return false;
    unsigned base = update & 31, stride = (update >> 16) & 31, end = (compare >> 16) & 31;
    if (!is_gpr(base) || !is_gpr(stride) || !is_gpr(end) || base == stride || base == end ||
        ((update >> 5) & 31) != base || ((compare >> 5) & 31) != base) return false;
    loop->pointer_counted = true;
    loop->position = base;
    loop->end_register = end;
    loop->stride_register = stride;
    return true;
}

static bool analyze_loop(const uint32_t *words, size_t count, size_t zero_line,
                         FixedAotLoop *loop, bool *is_zero) {
    size_t tail = count - 1;
    uint32_t back = words[tail];
    if (backedge(back) != tail) return false;
    unsigned condition = back & 15;
    bool conditional = (back & UINT32_C(0xff000010)) == UINT32_C(0x54000000);
    loop->exact_count = condition == A64_NE;
    *is_zero = zero_line && conditional && (condition == A64_NE || condition == A64_HI) && tail >= 3 &&
               decode_zero_loop(words, tail, zero_line, loop);
    if (*is_zero) return true;
    AddSubImmediate decrement = {0};
    size_t decrement_pc = tail - 1;
    // A CBZ at the loop header can prove termination even if the backedge is
    // controlled by data-dependent flags. Every returning path must decrement.
    if (conditional && condition == A64_LO && tail >= 2 && pointer_bound(words[tail - 2], words[tail - 1], loop)) {
        decrement_pc = tail - 2;
        decrement.dest = loop->position;
    } else if ((words[0] & UINT32_C(0x7f000000)) == UINT32_C(0x34000000) &&
        is_gpr(words[0] & 31) && branch_offset(words[0], 19) >= (int)count) {
        unsigned counter = words[0] & 31;
        bool wide = words[0] >> 31;
        for (decrement_pc = 1; decrement_pc < tail; ++decrement_pc) {
            if (decode_add_sub(words[decrement_pc], &decrement) && decrement.subtract &&
                decrement.immediate == 1 && decrement.dest == counter && decrement.source == counter &&
                decrement.wide == wide) break;
        }
        if (decrement_pc == tail) return false;
        loop->head_counted = true;
    } else {
        if (!conditional || condition != A64_NE) return false;
        while (decrement_pc && (integer_vector_operation(words[decrement_pc]) ||
                                words[decrement_pc] == UINT32_C(0xd503201f))) --decrement_pc;
        if (!decode_add_sub(words[decrement_pc], &decrement) || !decrement.subtract ||
            !decrement.set_flags || !decrement.immediate ||
            !is_gpr(decrement.dest) || decrement.source != decrement.dest) return false;
    }
    unsigned written = 1u << decrement.dest, untrackable = written;
    uint32_t invariant = 0;
    if (loop->pointer_counted) {
        invariant = register_bit(loop->end_register) | register_bit(loop->stride_register);
        untrackable = 0;
    }
    loop->registers = written | invariant;
    for (size_t pc = 0; pc <= tail; ++pc) {
        uint32_t word = words[pc];
        if (pc == decrement_pc || (loop->pointer_counted && pc == tail - 1)) continue;
        if (pc == tail) {
            if (register_branch(word)) loop->registers |= register_bit(word & 31);
            continue;
        }
        if (integer_vector_operation(word)) {
            loop->vector_registers |= (1u << (word & 31)) | (1u << ((word >> 5) & 31)) |
                                      (1u << ((word >> 16) & 31));
            continue;
        }
        if (safe_operation(word, decrement.dest, &loop->registers)) {
            if (word == UINT32_C(0xd503201f)) continue;
            unsigned dest = word & 31, bit = 1u << dest;
            if (invariant & bit) return false;
            AddSubImmediate update;
            if (is_gpr(dest) && !(written & bit) && decode_add_sub(word, &update) &&
                update.wide && update.source == dest) {
                int32_t delta = (int32_t)update.immediate;
                loop->memory_stride[dest] = update.subtract ? -delta : delta;
            } else {
                untrackable |= bit;
            }
            written |= bit;
            continue;
        }
        ScalarMemory memory;
        if (decode_scalar_memory(words[pc], &memory)) {
            if (!memory.store && (memory.reg == decrement.dest || (invariant & register_bit(memory.reg)))) return false;
            loop->registers |= register_bit(memory.base) | register_bit(memory.reg);
            if (!memory.store) {
                written |= 1u << memory.reg;
                untrackable |= 1u << memory.reg;
            }
            loop->memory_registers |= 1u << memory.base;
            if (memory.end > loop->memory_size[memory.base]) loop->memory_size[memory.base] = (uint16_t)memory.end;
            loop->memory_permissions[memory.base] |= memory.store ? GUEST_WRITE : GUEST_READ;
            continue;
        }
        unsigned bits = branch_width(word);
        if (!bits || loop->pointer_counted) return false;
        int target = (int)pc + branch_offset(word, bits);
        if (target <= (int)pc || target > MAX_EXIT_WORD || loop->entry > UINT64_MAX - (uint64_t)target * 4 ||
            (pc < decrement_pc && target > (int)decrement_pc && target <= (int)tail) ||
            // A legacy B.NE must still see the flags set by the final SUBS.
            (!loop->head_counted && pc >= decrement_pc)) return false;
        if (register_branch(word)) loop->registers |= register_bit(word & 31);
        ++loop->branches;
    }
    if ((untrackable & loop->memory_registers) || __builtin_popcount(loop->registers) > 16 ||
        __builtin_popcount(loop->vector_registers) > VECTOR_SLOTS) return false;
    loop->counter = decrement.dest;
    loop->decrement_step = decrement.immediate;
    loop->wide = decrement.wide;
    return true;
}

enum { RD = 1, RN = 2, RM = 4, RA = 8 };
static const unsigned operand_shifts[] = {0, 5, 16, 10};

typedef struct {
    unsigned gpr, vector;
    uint32_t memory;
    unsigned width, base, index, shift, offset;
    bool store;
} RegionInstruction;

static bool region_instruction(uint32_t word, RegionInstruction *op) {
    ScalarMemory scalar;
    if (decode_scalar_memory(word, &scalar)) {
        unsigned width = 1u << (word >> 30);
        *op = (RegionInstruction){.gpr = RD, .memory = word & UINT32_C(0xffc0001f),
                                  .width = width, .base = scalar.base, .index = 31,
                                  .offset = scalar.end - width, .store = scalar.store};
        return true;
    }
    uint32_t indexed = word & UINT32_C(0xffe0fc00);
    if (indexed == UINT32_C(0xfc607800) || indexed == UINT32_C(0xfc207800)) {
        unsigned base = (word >> 5) & 31;
        if (!is_gpr(base)) return false;
        bool store = indexed == UINT32_C(0xfc207800);
        *op = (RegionInstruction){.vector = RD, .width = 8, .base = base,
                                  .index = (word >> 16) & 31, .shift = 3, .store = store,
                                  .memory = (store ? UINT32_C(0xfd000000) : UINT32_C(0xfd400000)) | (word & 31)};
        return true;
    }
    if ((word & UINT32_C(0xbffffc00)) == UINT32_C(0x0d408400)) { // LD1 {Vt.D}[lane], [Xn]
        unsigned base = (word >> 5) & 31;
        if (!is_gpr(base)) return false;
        *op = (RegionInstruction){.vector = RD, .memory = word & ~UINT32_C(0x3e0),
                                  .width = 8, .base = base, .index = 31};
        return true;
    }
    *op = (RegionInstruction){0};
    if (word == UINT32_C(0xd503201f)) return true;
    if (integer_vector_operation(word)) {
        op->vector = RD | RN | RM;
        return true;
    }
    if ((word & UINT32_C(0xfffffc00)) == UINT32_C(0x4e080c00)) { // DUP Vd.2D, Xn
        op->gpr = RN;
        op->vector = RD;
        return true;
    }
    if ((word & UINT32_C(0xffeffc00)) == UINT32_C(0x5e080400)) { // DUP Dd, Vn.D[lane]
        op->vector = RD | RN;
        return true;
    }
    if ((word & UINT32_C(0xfff8fc00)) == UINT32_C(0x6f00e400)) { // MOVI Vd.2D, #imm
        op->vector = RD;
        return true;
    }
    AddSubImmediate immediate;
    if (decode_add_sub(word, &immediate)) {
        if (!is_gpr(immediate.source) || (!immediate.set_flags && !is_gpr(immediate.dest))) return false;
        op->gpr = RD | RN;
        return true;
    }
    if ((word & UINT32_C(0x1f800000)) == UINT32_C(0x12800000)) { // MOVN/MOVZ/MOVK
        if (((word >> 29) & 3) == 1 || (!(word >> 31) && (word & (1u << 22)))) return false;
        op->gpr = RD;
        return true;
    }
    if ((word & UINT32_C(0x1f800000)) == UINT32_C(0x12000000)) { // Logical immediate
        unsigned size = (word >> 31) ? 64 : 32;
        unsigned n = (word >> 22) & 1, s = (word >> 10) & 63;
        unsigned pattern = (n << 6) | (s ^ 63);
        if (pattern < 2 || (size == 32 && (n || (word & (1u << 21))))) return false;
        unsigned levels = (1u << (31 - __builtin_clz(pattern))) - 1;
        if ((s & levels) == levels || (!is_gpr(word & 31) && ((word >> 29) & 3) != 3)) return false;
        op->gpr = RD | RN;
        return true;
    }
    if ((word & UINT32_C(0x7fe00000)) == UINT32_C(0x1b000000)) { // MADD/MSUB
        op->gpr = RD | RN | RM | RA;
        return true;
    }
    if ((word & UINT32_C(0x3fe00800)) == UINT32_C(0x1a800000) ||  // CSEL, CSINC, CSINV, CSNEG
        (word & UINT32_C(0x7fe0f800)) == UINT32_C(0x1ac00800)) { // UDIV/SDIV
        op->gpr = RD | RN | RM;
        return true;
    }
    if ((word & UINT32_C(0x1f800000)) == UINT32_C(0x13000000)) { // SBFM/BFM/UBFM
        unsigned wide = word >> 31, n = (word >> 22) & 1;
        if (n != wide || ((word >> 29) & 3) == 3 || (!wide && (word & UINT32_C(0x208000)))) return false;
        op->gpr = RD | RN;
        return true;
    }
    if ((word & UINT32_C(0x1f200000)) == UINT32_C(0x0b200000)) { // ADD/SUB extended register
        if (((word >> 10) & 7) > 4 || !is_gpr((word >> 5) & 31) ||
            (!(word & (1u << 29)) && !is_gpr(word & 31))) return false;
        op->gpr = RD | RN | RM;
        return true;
    }
    uint32_t unary = word & UINT32_C(0x7ffffc00);
    if (unary == UINT32_C(0x5ac00000) || unary == UINT32_C(0x5ac01000)) { // RBIT, CLZ
        op->gpr = RD | RN;
        return true;
    }
    uint32_t registers = 0;
    if (!safe_operation(word, 32, &registers)) return false;
    op->gpr = RD | RN | RM;
    return true;
}

static uint32_t region_registers(uint32_t word, unsigned operands, bool vector) {
    uint32_t registers = 0;
    for (unsigned i = 0; operands; ++i, operands >>= 1) {
        if (!(operands & 1)) continue;
        unsigned reg = (word >> operand_shifts[i]) & 31;
        registers |= vector ? 1u << reg : register_bit(reg);
    }
    return registers;
}

static bool bitset_backedge(const uint32_t *words, size_t count) {
    uint32_t last = words[count - 1];
    if ((last & UINT32_C(0xff00001f)) != UINT32_C(0x54000001)) return false; // B.NE
    // Recognize a bitset walk. This only selects regions. The compiler still
    // checks each operation and the generated block budget limits execution.
    for (size_t pc = 1; pc + 1 < count; ++pc) {
        uint32_t word = words[pc];
        if ((word & UINT32_C(0x7fe0fc00)) != UINT32_C(0x6a000000)) continue; // ANDS with no shift
        unsigned mask = word & 31, left = (word >> 5) & 31, right = (word >> 16) & 31;
        if (!is_gpr(mask) || (mask != left && mask != right) || left == right) continue;
        unsigned temporary = left == mask ? right : left;
        AddSubImmediate decrement;
        if (is_gpr(temporary) && decode_add_sub(words[pc - 1], &decrement) && decrement.subtract &&
            decrement.immediate == 1 && decrement.source == mask && decrement.dest == temporary &&
            decrement.wide == (bool)(word >> 31)) return true;
    }
    return false;
}

static bool analyze_guarded(const uint32_t *words, size_t count, unsigned page_shift, FixedAotLoop *loop) {
    if (count > REGION_WORDS || page_shift < 4 || page_shift > 16) return false;
    bool inner = false;
    uint32_t written = 0, bases = 0;
    for (size_t pc = 0; pc < count; ++pc) {
        uint32_t word = words[pc];
        unsigned bits = branch_width(word);
        if (bits) {
            int target = (int)pc + branch_offset(word, bits);
            if (target < 0 || target > MAX_EXIT_WORD || loop->entry > UINT64_MAX - (uint64_t)target * 4)
                return false;
            if (pc + 1 < count && target <= (int)pc) inner = true;
            if (register_branch(word)) loop->registers |= register_bit(word & 31);
            continue;
        }
        RegionInstruction op;
        if (!region_instruction(word, &op)) return false;
        loop->registers |= region_registers(word, op.gpr, false);
        loop->vector_registers |= region_registers(word, op.vector, true);
        if (op.width) {
            // A guard with no progress at the hooked entry would retry forever.
            if (!pc) return false;
            bases |= register_bit(op.base);
            loop->registers |= register_bit(op.base) | register_bit(op.index);
            loop->window_permissions |= op.store ? GUEST_WRITE : GUEST_READ;
        }
        if ((op.gpr & RD) && !op.store) written |= register_bit(word & 31);
    }
    bool bitset = bitset_backedge(words, count);
    if ((!inner && !bitset) || __builtin_popcount(loop->registers) > 16 ||
        __builtin_popcount(loop->vector_registers) > VECTOR_SLOTS) return false;
    if (bases) {
        uint32_t invariant_bases = bases & ~written;
        if (!invariant_bases) return false;
        loop->anchor = (unsigned)__builtin_ctz(invariant_bases);
    }
    loop->window_shift = page_shift;
    loop->nested = inner;
    loop->bitset = bitset;
    return true;
}

static void region_exit(uint32_t *words, size_t *side, size_t epilogue, unsigned resume) {
    words[(*side)++] = UINT32_C(0xd2800011) | (resume << 5);
    words[*side] = relocate_branch(UINT32_C(0x14000000), 26, (int)epilogue - (int)*side);
    ++*side;
}

static unsigned region_memory_words(const RegionInstruction *op) {
    return 6 + (op->width > 1 ? 2 : 0) + (op->offset > 4095 ? 1 : 0);
}

static uint32_t region_operands(uint32_t word, const RegionInstruction *op, const FixedAotLoop *loop) {
    for (unsigned i = 0; i < sizeof(operand_shifts) / sizeof(operand_shifts[0]); ++i) {
        if (op->gpr & (1u << i)) word = remap_operand(word, loop, operand_shifts[i]);
        if (op->vector & (1u << i)) word = remap_vector_operand(word, loop, operand_shifts[i]);
    }
    return word;
}

static void emit_region_memory(uint32_t *words, size_t *length, const RegionInstruction *op,
                               const FixedAotLoop *loop, size_t miss) {
    unsigned base = native_register(loop, op->base), index = native_register(loop, op->index);
    if (op->shift) {
        words[(*length)++] = UINT32_C(0x8b000011) | (index << 16) | (op->shift << 10) | (base << 5);
    } else {
        if (op->offset > 4095) {
            words[(*length)++] = UINT32_C(0x91400011) | ((op->offset >> 12) << 10) | (base << 5);
            base = 17;
        }
        words[(*length)++] = UINT32_C(0x91000011) | ((op->offset & 4095) << 10) | (base << 5);
    }
    words[(*length)++] = UINT32_C(0xcb130231); // SUB x17, x17, x19 (offset in validated page)
    words[(*length)++] = UINT32_C(0xd340fe36) | (loop->window_shift << 16); // LSR x22, x17, #shift
    words[*length] = relocate_branch(UINT32_C(0xb5000016), 19, (int)miss - (int)*length); // CBNZ x22
    ++*length;
    if (op->width > 1) {
        words[(*length)++] = UINT32_C(0x91000236) | ((op->width - 1) << 10); // ADD x22, x17, #width-1
        words[*length] = relocate_branch(UINT32_C(0x37000016) | (loop->window_shift << 19), 14,
                                         (int)miss - (int)*length); // TBNZ w22, #page_shift
        ++*length;
    }
    words[(*length)++] = UINT32_C(0x8b110291); // ADD x17, x20, x17 (host page + offset)
    words[(*length)++] = region_operands(op->memory, op, loop) | (17u << 5);
}

static size_t emit_guarded(uint32_t *words, const uint32_t *guest, size_t count, const FixedAotLoop *loop) {
    bool leader[REGION_WORDS] = {true};
    for (size_t pc = 0; pc < count; ++pc) {
        unsigned bits = branch_width(guest[pc]);
        if (!bits) continue;
        size_t target = (size_t)((int)pc + branch_offset(guest[pc], bits));
        if (target < count) leader[target] = true;
        if (pc + 1 < count) leader[pc + 1] = true;
    }
    size_t length = 0;
    words[length++] = UINT32_C(0xa9be53f3); // STP x19, x20, [sp, #-32]!
    words[length++] = UINT32_C(0xa9015bf5); // STP x21, x22, [sp, #16]
    words[length++] = UINT32_C(0xaa0003f0); // MOV x16, x0
    words[length++] = UINT32_C(0xf9404211); // LDR x17, [x16, #128]
    words[length++] = UINT32_C(0xd51b4211); // MSR NZCV, x17
    if (loop->window_permissions) {
        words[length++] = UINT32_C(0xf9400213) | ((offsetof(LoopRegisters, guest_page) / 8) << 10);
        words[length++] = UINT32_C(0xf9400214) | ((offsetof(LoopRegisters, host_page) / 8) << 10);
    }
    words[length++] = UINT32_C(0xf9400215) | ((offsetof(LoopRegisters, fuel) / 8) << 10);
    unsigned gprs = (unsigned)__builtin_popcount(loop->registers);
    for (unsigned reg = 0; reg < gprs; reg += 2)
        words[length++] = context_pair(UINT32_C(0xa9400000), reg);
    unsigned vectors = (unsigned)__builtin_popcount(loop->vector_registers);
    for (unsigned slot = 0; slot < vectors; ++slot)
        words[length++] = vector_transfer(UINT32_C(0x3dc00000), slot);

    size_t host[REGION_WORDS], body_end = length, exits = 0;
    for (size_t pc = 0; pc < count; ++pc) {
        host[pc] = body_end;
        if (leader[pc]) { body_end += 2; ++exits; }
        RegionInstruction op = {0};
        unsigned bits = branch_width(guest[pc]);
        if (bits) {
            if ((int)pc + branch_offset(guest[pc], bits) >= (int)count) ++exits;
        } else {
            region_instruction(guest[pc], &op);
            if (op.width) ++exits;
        }
        body_end += op.width ? region_memory_words(&op) : 1;
    }
    size_t side = body_end + 2, epilogue = side + 2 * exits;
    for (size_t pc = 0; pc < count; ++pc) {
        if (leader[pc]) {
            words[length] = relocate_branch(UINT32_C(0xb4000015), 19, (int)side - (int)length); // CBZ x21
            region_exit(words, &side, epilogue, (unsigned)pc | REGION_FUEL_EXIT);
            ++length;
            words[length++] = UINT32_C(0xd10006b5); // SUB x21, x21, #1 without changing NZCV
        }
        uint32_t word = guest[pc];
        unsigned bits = branch_width(word);
        if (bits) {
            size_t target = (size_t)((int)pc + branch_offset(word, bits));
            size_t destination = target < count ? host[target] : side;
            if (target >= count) region_exit(words, &side, epilogue, (unsigned)target);
            word = relocate_branch(word, bits, (int)destination - (int)length);
            if (register_branch(word)) word = remap_operand(word, loop, 0);
            words[length++] = word;
        } else {
            RegionInstruction op;
            region_instruction(word, &op);
            if (op.width) {
                emit_region_memory(words, &length, &op, loop, side);
                region_exit(words, &side, epilogue, (unsigned)pc | REGION_MEMORY_EXIT);
            } else {
                words[length++] = region_operands(word, &op, loop);
            }
        }
    }
    if (length != body_end || side != epilogue) return 0;
    region_exit(words, &length, epilogue, (unsigned)count);
    length = epilogue;
    for (unsigned reg = 0; reg < gprs; reg += 2)
        words[length++] = context_pair(UINT32_C(0xa9000000), reg);
    for (unsigned slot = 0; slot < vectors; ++slot)
        words[length++] = vector_transfer(UINT32_C(0x3d800000), slot);
    words[length++] = UINT32_C(0xf9000215) | ((offsetof(LoopRegisters, fuel) / 8) << 10);
    words[length++] = UINT32_C(0xaa1103e0); // MOV x0, x17 (guest exit)
    words[length++] = UINT32_C(0xd53b4211); // MRS x17, NZCV
    words[length++] = UINT32_C(0xf9004211); // STR x17, [x16, #128]
    words[length++] = UINT32_C(0xa9415bf5); // LDP x21, x22, [sp, #16]
    words[length++] = UINT32_C(0xa8c253f3); // LDP x19, x20, [sp], #32
    words[length++] = UINT32_C(0xd65f03c0); // RET
    return length;
}

static bool immutable_code(GuestRegion region) {
    return (region.permissions & (GUEST_EXEC | GUEST_WRITE)) == GUEST_EXEC;
}

static bool analyze_region(const uint32_t *words, size_t count, size_t zero_line, unsigned page_shift,
                           FixedAotLoop *loop, bool *is_zero) {
    FixedAotLoop geometry = *loop;
    if (analyze_loop(words, count, zero_line, loop, is_zero)) return true;
    if (backedge(words[count - 1]) != count - 1) return false;
    *loop = geometry;
    *is_zero = false;
    return analyze_guarded(words, count, page_shift, loop);
}

static size_t emit_region(uint32_t *output, const uint32_t *guest, size_t count, const FixedAotLoop *loop) {
    return (loop->nested || loop->bitset) ? emit_guarded(output, guest, count, loop) :
           emit_loop(output, guest, count, loop);
}

static bool contains_native_loop(const FixedAotLoop *inners, size_t count, const FixedAotLoop *outer) {
    for (size_t i = 0; i < count; ++i) {
        if (inners[i].entry >= outer->entry && inners[i].exit < outer->exit) return true;
    }
    return false;
}

typedef enum { SCAN_SIMPLE, SCAN_NESTED, SCAN_BITSET } ScanPass;

static void scan_pass(FixedAot *aot, const GuestMemory *memory, size_t limit, ScanPass pass,
                      const FixedAotLoop *inners, size_t inner_count) {
    unsigned page_shift = (unsigned)__builtin_ctzll(memory->page_size);
    for (size_t index = 0; index < memory->region_count && aot->count < limit; ++index) {
        GuestRegion region = memory->regions[index];
        if (!immutable_code(region)) continue;
        const uint32_t *words = guest_memory_data(memory, region.start.value);
        size_t branch = 1;
        for (; branch < region.size / sizeof(*words) && aot->count < limit; ++branch) {
            unsigned back = backedge(words[branch]);
            if (!back || back > branch || (pass != SCAN_SIMPLE && back >= REGION_WORDS)) continue;
            size_t count = back + 1;
            const uint32_t *source = words + branch - back;
            uint64_t pc = region.start.value + (branch - back) * sizeof(*words);
            FixedAotLoop loop = {.entry = pc, .exit = pc + count * sizeof(*words), .valid = true};
            bool is_zero = false;
            if (pass == SCAN_SIMPLE) {
                if (!analyze_loop(source, count, aot->zero_line, &loop, &is_zero)) continue;
            } else {
                if (pass == SCAN_NESTED && !contains_native_loop(inners, inner_count, &loop)) continue;
                if (pass == SCAN_BITSET && !bitset_backedge(source, count)) continue;
                if (!analyze_region(source, count, aot->zero_line, page_shift, &loop, &is_zero) ||
                    (!loop.nested && !loop.bitset)) continue;
            }
            size_t slot = 0;
            while (slot < aot->count && aot->loops[slot].entry != pc) ++slot;
            if (slot < aot->count && loop.exit <= aot->loops[slot].exit) continue;
            uint32_t output[HOST_WORDS];
            size_t length = is_zero ? 0 : emit_region(output, source, count, &loop);
            if (!is_zero && !length) continue;
            if (!publish_loop(aot, loop, output, length, slot)) {
                aot->scanned_words += branch;
                return;
            }
        }
        aot->scanned_words += branch;
    }
}

static void scan_image(FixedAot *aot, const GuestMemory *memory) {
    enum { SIMPLE_LOOP_LIMIT = FIXED_AOT_LOOP_LIMIT / 2 };
    scan_pass(aot, memory, SIMPLE_LOOP_LIMIT, SCAN_SIMPLE, NULL, 0);
    // Reserve the second pass for coalescing already translatable inner
    // loops. Early candidates cannot crowd out basic loops from later images.
    FixedAotLoop inners[SIMPLE_LOOP_LIMIT];
    size_t count = aot->count;
    memcpy(inners, aot->loops, count * sizeof(*inners));
    if (count) scan_pass(aot, memory, FIXED_AOT_LOOP_LIMIT, SCAN_NESTED, inners, count);
    scan_pass(aot, memory, FIXED_AOT_LOOP_LIMIT, SCAN_BITSET, NULL, 0);
}

static bool pack_io(int fd, void *data, size_t size, off_t *offset) {
    unsigned char *cursor = data;
    while (size) {
        ssize_t n = offset ? pread(fd, cursor, size, *offset) : write(fd, cursor, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= (size_t)n;
        cursor += n;
        if (offset) *offset += n;
    }
    return true;
}

static bool load_pack(FixedAot *aot, const GuestMemory *memory, int fd) {
    struct stat info;
    PackHeader header;
    off_t offset = 0;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || !pack_io(fd, &header, sizeof(header), &offset) ||
        memcmp(header.magic, pack_magic, sizeof(pack_magic)) || header.version != AOT_PACK_VERSION ||
        header.page != memory->page_size || header.zero_line != aot->zero_line ||
        header.regions != memory->region_count || header.count > FIXED_AOT_LOOP_LIMIT || header.reserved) return false;
    uint64_t previous = 0;
    for (uint32_t i = 0; i < header.count; ++i) {
        const size_t word_bytes = sizeof(uint32_t);
        PackRecord record;
        if (!pack_io(fd, &record, sizeof(record), &offset) || record.region >= memory->region_count ||
            record.guest_words < 2 || record.guest_words > LOOP_WORDS || (record.offset % word_bytes) ||
            record.host_words > HOST_WORDS) return false;
        GuestRegion region = memory->regions[record.region];
        size_t guest_bytes = record.guest_words * word_bytes;
        if (!immutable_code(region) || record.offset > region.size || guest_bytes > region.size - record.offset)
            return false;
        uint64_t pc = region.start.value + record.offset;
        if (i && pc <= previous) return false;
        previous = pc;
        uint32_t source[LOOP_WORDS];
        if (!pack_io(fd, source, guest_bytes, &offset) || memcmp(source, guest_memory_data(memory, pc), guest_bytes))
            return false;
        FixedAotLoop loop = {.entry = pc, .exit = pc + guest_bytes, .valid = true};
        bool is_zero;
        if (!analyze_region(source, record.guest_words, aot->zero_line, (unsigned)__builtin_ctz(header.page),
                            &loop, &is_zero) ||
            is_zero != !record.host_words) return false;
        uint32_t cached[HOST_WORDS];
        if (!is_zero) {
            uint32_t expected[HOST_WORDS];
            size_t host_words = emit_region(expected, source, record.guest_words, &loop);
            if (host_words != record.host_words) return false;
            size_t host_bytes = host_words * word_bytes;
            // Validate distributed host text against the canonical emitter before MAP_JIT.
            if (!pack_io(fd, cached, host_bytes, &offset) || memcmp(cached, expected, host_bytes)) return false;
        }
        if (!publish_loop(aot, loop, cached, record.host_words, aot->count)) return false;
    }
    return offset == info.st_size;
}

FixedAot *fixed_aot_compile(const GuestMemory *memory, uc_engine *cpu, int pack_fd) {
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    FixedAot *aot = calloc(1, sizeof(*aot));
    if (!aot) return NULL;
    aot->zero_line = zero_line_size(cpu);
    bool hit = pack_fd >= 0 && load_pack(aot, memory, pack_fd);
    aot->pack_status = pack_fd < 0 ? "none" : (hit ? "hit" : "rejected");
    if (!hit) {
        aot->count = aot->used = 0;
        scan_image(aot, memory);
    }
    qsort(aot->loops, aot->count, sizeof(*aot->loops), compare_entry);
    aot->compile_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    return aot;
}

int fixed_aot_write_pack(const FixedAot *aot, const GuestMemory *memory, int fd) {
    if (!aot || memory->region_count > UINT32_MAX) return -1;
    PackHeader header = {.version = AOT_PACK_VERSION, .page = (uint32_t)memory->page_size,
        .zero_line = (uint32_t)aot->zero_line, .regions = (uint32_t)memory->region_count, .count = (uint32_t)aot->count};
    memcpy(header.magic, pack_magic, sizeof(pack_magic));
    if (!pack_io(fd, &header, sizeof(header), NULL)) return -1;
    for (size_t i = 0; i < aot->count; ++i) {
        const FixedAotLoop *loop = &aot->loops[i];
        size_t region_index = 0;
        while (region_index < memory->region_count) {
            GuestRegion region = memory->regions[region_index];
            if (loop->entry >= region.start.value && loop->entry - region.start.value < region.size) break;
            ++region_index;
        }
        if (region_index == memory->region_count) return -1;
        uint64_t offset = loop->entry - memory->regions[region_index].start.value;
        if (offset > UINT32_MAX) return -1;
        uint32_t count = (uint32_t)((loop->exit - loop->entry) / sizeof(uint32_t));
        void *source = guest_memory_data(memory, loop->entry);
        PackRecord record = {.region = (uint32_t)region_index, .offset = (uint32_t)offset, .guest_words = count,
                             .host_words = loop->host_words};
        if (!pack_io(fd, &record, sizeof(record), NULL) ||
            !pack_io(fd, source, count * sizeof(uint32_t), NULL) ||
            (record.host_words && !pack_io(fd, (void *)loop->code, record.host_words * sizeof(uint32_t), NULL))) return -1;
    }
    return 0;
}

void fixed_aot_destroy(FixedAot *aot) {
    if (!aot) return;
    if (aot->code) munmap(aot->code, CODE_BYTES);
    free(aot);
}

size_t fixed_aot_entries(const FixedAot *aot, uint64_t *entries, size_t capacity) {
    if (!aot) return 0;
    if (aot->count <= capacity)
        for (size_t i = 0; i < aot->count; ++i) entries[i] = aot->loops[i].entry;
    return aot->count;
}

static uint64_t zero_length(uint64_t remaining, size_t line) {
    return (remaining + line - 1) & ~(uint64_t)(line - 1);
}

static uint64_t first_zero_address(const FixedAotLoop *loop, uint64_t position, size_t line) {
    return (position & ~(uint64_t)(line - 1)) + (loop->advance_first ? line : 0);
}

static bool in_data_region(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions) {
    if (size > UINT64_MAX - start) return false;
    GuestRegion region = memory->stack;
    for (size_t i = 0; ; ++i) {
        uint64_t offset = start - region.start.value;
        if ((region.permissions & permissions) == permissions &&
            (!(permissions & GUEST_WRITE) || !(region.permissions & GUEST_EXEC)) &&
            offset < region.size && size <= region.size - offset &&
            guest_memory_prefix(memory, (GuestAddress){start}, size, permissions) == size) return true;
        if (i == memory->region_count) return false;
        region = memory->regions[i];
    }
}

static const FixedAotLoop *lookup_entry(const FixedAot *aot, uint64_t pc) {
    if (!aot || !aot->count) return NULL;
    FixedAotLoop key = {.entry = pc};
    return bsearch(&key, aot->loops, aot->count, sizeof(aot->loops[0]), compare_entry);
}

bool fixed_aot_has_entry(const FixedAot *aot, uint64_t pc) {
    // Translation-time hook selection remains stable for the engine lifetime.
    return lookup_entry(aot, pc) != NULL;
}

const FixedAotLoop *fixed_aot_find(const FixedAot *aot, const GuestMemory *memory, uc_engine *cpu, uint64_t pc,
                                  unsigned *blocks) {
    const FixedAotLoop *loop = lookup_entry(aot, pc);
    if (!loop || !loop->valid) return NULL;
    if (loop->nested || loop->bitset) return loop;
    uint64_t remaining;
    if (!loop->code) {
        uint64_t position;
        size_t line = aot->zero_line;
        if (uc_reg_read(cpu, cpu_gpr(loop->counter), &remaining) || remaining < 4 * line || remaining > MAX_ZERO ||
            (loop->exact_count && (remaining & (line - 1))) || uc_reg_read(cpu, cpu_gpr(loop->position), &position))
            return NULL;
        size_t size = zero_length(remaining, line);
        if (position > UINT64_MAX - size ||
            !in_data_region(memory, first_zero_address(loop, position, line), size, GUEST_WRITE)) return NULL;
        *blocks = (unsigned)(size / line);
        return loop;
    }
    uint64_t iterations, position = 0, stride = 0;
    if (loop->pointer_counted) {
        uint64_t end;
        int ids[] = {cpu_gpr(loop->position), cpu_gpr(loop->end_register), cpu_gpr(loop->stride_register)};
        void *values[] = {&position, &end, &stride};
        if (uc_reg_read_batch(cpu, ids, values, 3) || !stride || position >= end) return NULL;
        iterations = 1 + (end - position - 1) / stride;
        if (iterations > (UINT64_MAX - position) / stride) return NULL;
    } else {
        if (uc_reg_read(cpu, cpu_gpr(loop->counter), &remaining)) return NULL;
        if (!loop->wide) remaining = (uint32_t)remaining;
        iterations = remaining / loop->decrement_step;
        if (!iterations || remaining % loop->decrement_step) return NULL;
    }
    uint64_t words = (loop->exit - loop->entry) / sizeof(uint32_t);
    if (iterations > MAX_ITERATIONS || iterations > MAX_NATIVE_STEPS / words) return NULL;
    for (unsigned used = loop->memory_registers; used; used &= used - 1) {
        unsigned reg = (unsigned)__builtin_ctz(used);
        uint64_t address, lower = 0, upper;
        if (loop->pointer_counted && reg == loop->position) {
            address = position;
            upper = stride * (iterations - 1);
        } else {
            if (uc_reg_read(cpu, cpu_gpr(reg), &address)) return NULL;
            // A tracked base can change once per iteration, including on
            // paths that access it after the change.
            int64_t excursion = loop->memory_stride[reg] * (int64_t)iterations;
            lower = excursion < 0 ? (uint64_t)-excursion : 0;
            upper = excursion > 0 ? (uint64_t)excursion : 0;
        }
        uint64_t distance = lower + upper, access = loop->memory_size[reg];
        if (address < lower || distance > UINT64_MAX - access ||
            !in_data_region(memory, address - lower, distance + access, loop->memory_permissions[reg])) return NULL;
    }
    *blocks = (unsigned)iterations * (loop->branches + 1);
    return loop;
}

static uc_err zero_loop(FixedAot *aot, const FixedAotLoop *loop, const GuestMemory *memory, uc_engine *cpu) {
    uint64_t remaining, position, resume = loop->exit;
    int ids[] = {cpu_gpr(loop->counter), cpu_gpr(loop->position), UC_ARM64_REG_NZCV};
    uc_err error = uc_reg_read(cpu, ids[0], &remaining);
    if (!error) error = uc_reg_read(cpu, ids[1], &position);
    if (error) return error;
    size_t size = zero_length(remaining, aot->zero_line);
    uint64_t first = first_zero_address(loop, position, aot->zero_line);
    memset(guest_memory_data(memory, first), 0, size);
    position += size;
    remaining -= size;
    // The last SUBS compares a value in [1,line] with line size. Set Z and C
    // when it is equal, and N when the subtraction borrows.
    uint64_t nzcv = remaining ? UINT64_C(0x80000000) : UINT64_C(0x60000000);
    void *values[] = {&remaining, &position, &nzcv};
    ++aot->zero_runs;
    aot->zero_bytes += size;
    error = uc_reg_write_batch(cpu, ids, values, 3);
    return error ? error : uc_reg_write(cpu, UC_ARM64_REG_PC, &resume);
}

uc_err fixed_aot_run(FixedAot *aot, const FixedAotLoop *loop, const GuestMemory *memory, uc_engine *cpu,
                     uint64_t pc, unsigned budget, unsigned *blocks) {
    // The Unicorn block hook calls before executing the identified block.
    if (pc != loop->entry) return UC_ERR_EXCEPTION;
    if (!loop->code) {
        ++aot->entered;
        return zero_loop(aot, loop, memory, cpu);
    }
    LoopRegisters state = {.x = {0}};
    int ids[17 + VECTOR_SLOTS];
    void *values[17 + VECTOR_SLOTS];
    int count = 0;
    for (unsigned used = loop->registers; used; used &= used - 1) {
        ids[count] = cpu_gpr((unsigned)__builtin_ctz(used));
        values[count] = &state.x[count];
        ++count;
    }
    ids[count] = UC_ARM64_REG_NZCV;
    values[count++] = &state.nzcv;
    unsigned slot = 0;
    for (unsigned used = loop->vector_registers; used; used &= used - 1) {
        ids[count] = UC_ARM64_REG_Q0 + __builtin_ctz(used);
        values[count++] = state.vectors[slot++];
    }
    uc_err error = uc_reg_read_batch(cpu, ids, values, count);
    if (error) return error;
    if (loop->nested || loop->bitset) {
        if (!budget) return UC_ERR_OK;
        if (loop->window_permissions) {
            size_t size = (size_t)1 << loop->window_shift;
            uint64_t base = state.x[native_register(loop, loop->anchor)];
            state.guest_page = base & ~(uint64_t)(size - 1);
            if (!in_data_region(memory, state.guest_page, size, loop->window_permissions)) return UC_ERR_OK;
            state.host_page = (uintptr_t)guest_memory_data(memory, state.guest_page);
        }
        state.fuel = budget;
    }
    for (unsigned used = loop->memory_registers; used; used &= used - 1) {
        unsigned reg = (unsigned)__builtin_ctz(used);
        unsigned slot = native_register(loop, reg);
        state.backing_offsets[slot] = (uintptr_t)guest_memory_data(memory, state.x[slot]) - state.x[slot];
    }
    uint64_t exit = loop->code(&state);
    if (loop->nested || loop->bitset) {
        *blocks = budget - (unsigned)state.fuel;
        if (loop->nested) {
            ++aot->nested_runs;
            aot->nested_blocks += *blocks;
            aot->nested_fuel_exits += (exit & REGION_FUEL_EXIT) != 0;
            aot->nested_memory_exits += (exit & REGION_MEMORY_EXIT) != 0;
        }
        if (loop->bitset) {
            ++aot->bitset_runs;
            aot->bitset_blocks += *blocks;
        }
        exit &= ~(uint64_t)(REGION_FUEL_EXIT | REGION_MEMORY_EXIT);
    }
    uint64_t resume = loop->entry + exit * sizeof(uint32_t);
    ++aot->entered;
    if (loop->branches) ++aot->region_runs;
    if (loop->head_counted) ++aot->head_runs;
    if (loop->vector_registers) ++aot->vector_runs;
    if (loop->pointer_counted) ++aot->pointer_runs;
    error = uc_reg_write_batch(cpu, ids, values, count);
    if (!error) error = uc_reg_write(cpu, UC_ARM64_REG_PC, &resume);
    return error;
}

void fixed_aot_invalidate(FixedAot *aot, uint64_t start, uint64_t size) {
    if (!aot) return;
    for (size_t i = 0; i < aot->count; ++i) {
        FixedAotLoop *loop = &aot->loops[i];
        if (loop->valid && loop->exit > start && (loop->entry < start || loop->entry - start < size)) {
            loop->valid = false;
            ++aot->invalidated;
        }
    }
}

void fixed_aot_report(const FixedAot *aot, int fd) {
    if (aot) dprintf(fd, "elfrun AOT compiled=%zu entered=%llu invalidated=%llu compile_ns=%llu\n"
                     "elfrun AOT zero_runs=%llu zero_bytes=%llu\n"
                     "elfrun AOT pack=%s scanned_words=%llu region_runs=%llu\n"
                     "elfrun AOT head_runs=%llu\n"
                     "elfrun AOT vector_runs=%llu\n"
                     "elfrun AOT pointer_runs=%llu\n"
                     "elfrun AOT nested_runs=%llu nested_blocks=%llu nested_fuel_exits=%llu nested_memory_exits=%llu\n"
                     "elfrun AOT bitset_runs=%llu bitset_blocks=%llu\n",
                     aot->count, aot->entered,
                     aot->invalidated, aot->compile_ns, aot->zero_runs, aot->zero_bytes, aot->pack_status,
                     aot->scanned_words, aot->region_runs, aot->head_runs, aot->vector_runs, aot->pointer_runs,
                     aot->nested_runs, aot->nested_blocks, aot->nested_fuel_exits, aot->nested_memory_exits,
                     aot->bitset_runs, aot->bitset_blocks);
}
