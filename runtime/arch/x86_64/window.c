// The window mode of the x86-64 translator (window.h).

#include "window.h"

#include <string.h>

int32_t x86_window_state_offset;

enum {
    RSP = 4,
    RDI = 7,
    R11 = 11,
    // Below the guest's red zone, where the mode keeps the registers it borrows for an instruction
    // (RSP is the host address of the guest's stack, which signal frames do not touch: they go to
    // the host's signal stack).
    SLOT0 = -136,
    SLOT1 = -144,
    SLOT2 = -152,
    // For ENTER, below what it pushes (at most 32 frame pointers) as well.
    SLOT_ENTER = -136 - 8 * 33,
    MAX_INSN = 15,
};

static void rex_w(X86Emit *e, unsigned reg, unsigned index, unsigned base) {
    eb(e, (uint8_t)(0x48u | (reg >> 3) << 2 | (index >> 3) << 1 | base >> 3));
}

// rdgsbase r: the window's base. Touches no flags.
static void emit_rdgsbase(X86Emit *e, unsigned r) {
    eb(e, 0xf3u);
    eb(e, (uint8_t)(0x48u | r >> 3));
    eb(e, 0x0fu);
    eb(e, 0xaeu);
    eb(e, (uint8_t)(0xc8u | (r & 7u)));
}

// not r: touches no flags.
static void emit_not(X86Emit *e, unsigned r) {
    eb(e, (uint8_t)(0x48u | r >> 3));
    eb(e, 0xf7u);
    eb(e, (uint8_t)(0xd0u | (r & 7u)));
}

// lea dst, [base + index + disp] (index is not RSP): touches no flags.
static void emit_lea3(X86Emit *e, unsigned dst, unsigned base, unsigned index, int32_t disp) {
    rex_w(e, dst, index, base);
    eb(e, 0x8du);
    eb(e, (uint8_t)(0x84u | (dst & 7u) << 3));
    eb(e, (uint8_t)((index & 7u) << 3 | (base & 7u)));
    eu32(e, (uint32_t)disp);
}

// <op> reg, [rsp + disp]: 0x89 stores reg, 0x8b loads it.
static void emit_rsp_slot(X86Emit *e, uint8_t op, unsigned reg, int32_t disp) {
    rex_w(e, reg, 0, 0);
    eb(e, op);
    eb(e, (uint8_t)(0x84u | (reg & 7u) << 3));
    eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
}

// A chunked window's, and a slot window's: memory operands through a delta in a borrowed register.
static int chunked(const X86Emit *e) { return x86_window_by_delta(e); }
static int slot(const X86Emit *e) { return e->window == X86_WINDOW_SLOT; }

// mov r, gs:[window_slot]: a slot window's base, from the host's thread block.
static void emit_slot_load(X86Emit *e, unsigned r) {
    eb(e, 0x65u);
    rex_w(e, r, 0, 0);
    eb(e, 0x8bu);
    eb(e, (uint8_t)(0x04u | (r & 7u) << 3));
    eb(e, 0x25u);
    eu32(e, (uint32_t)e->window_slot);
}

// mov dst, src (64-bit).
static void emit_mov(X86Emit *e, unsigned dst, unsigned src) {
    rex_w(e, src, 0, dst);
    eb(e, 0x89u);
    eb(e, (uint8_t)(0xc0u | (src & 7u) << 3 | (dst & 7u)));
}

// lea dst, [base + disp] (base is not RSP's absence): touches no flags.
static void emit_lea_disp(X86Emit *e, unsigned dst, unsigned base, int32_t disp) {
    rex_w(e, dst, 0, base);
    eb(e, 0x8du);
    eb(e, (uint8_t)(0x84u | (dst & 7u) << 3));
    eb(e, (uint8_t)(0x20u | (base & 7u))); // no index
    eu32(e, (uint32_t)disp);
}

// rorx dst, src, count (BMI2): touches no flags.
static void emit_rorx(X86Emit *e, unsigned dst, unsigned src, unsigned count) {
    eb(e, 0xc4u);
    eb(e, (uint8_t)((dst >> 3 ? 0 : 0x80u) | 0x40u | (src >> 3 ? 0 : 0x20u) | 0x03u)); // map 0F3A
    eb(e, 0xfbu); // W1, no vvvv, L0, F2
    eb(e, 0xf0u);
    eb(e, (uint8_t)(0xc0u | (dst & 7u) << 3 | (src & 7u)));
    eb(e, (uint8_t)count);
}

// The reverse table's bytes, which lie right below the delta table that GS points to.
static int32_t reverse_bytes(const X86Emit *e) {
    return (int32_t)(UINT64_C(8) << (GUEST_WINDOW_HOST_BITS - e->window_shift));
}

void x86_window_chunk_delta(X86Emit *e, unsigned r, int reverse) {
    x86_window_chunk_index(e, r);
    x86_window_chunk_load(e, r, reverse);
}

void x86_window_chunk_index(X86Emit *e, unsigned r) {
    if (slot(e)) return; // one delta for every address
    emit_rorx(e, r, r, e->window_shift);         // the chunk in the low 32 bits
    if (r >= 8) eb(e, 0x45u);
    eb(e, 0x89u);
    eb(e, (uint8_t)(0xc0u | (r & 7u) << 3 | (r & 7u))); // mov r32, r32: those bits alone
}

void x86_window_chunk_load(X86Emit *e, unsigned r, int reverse) {
    if (slot(e)) {
        emit_slot_load(e, r);
        if (reverse) { // -base, as ~base + 1, without the flags NEG sets
            emit_not(e, r);
            emit_lea_disp(e, r, r, 1);
        }
        return;
    }
    eb(e, 0x65u);                                // mov r, gs:[r * 8 + disp32]
    rex_w(e, r, r, 0);
    eb(e, 0x8bu);
    eb(e, (uint8_t)(0x04u | (r & 7u) << 3));
    eb(e, (uint8_t)(0xc5u | (r & 7u) << 3));
    eu32(e, (uint32_t)(reverse ? -reverse_bytes(e) : 0));
}

void x86_window_chunk_entry(X86Emit *e, unsigned r, uint64_t guest) {
    if (slot(e)) {
        emit_slot_load(e, r);
        return;
    }
    uint64_t chunk = guest >> e->window_shift, chunks = UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - e->window_shift);
    if (chunk > chunks) chunk = chunks; // the guard
    eb(e, 0x65u);                       // mov r, gs:[disp32]
    rex_w(e, r, 0, 0);
    eb(e, 0x8bu);
    eb(e, (uint8_t)(0x04u | (r & 7u) << 3));
    eb(e, 0x25u);
    eu32(e, (uint32_t)(chunk * 8));
}

void x86_window_to_host(X86Emit *e, unsigned reg, unsigned scratch) {
    if (chunked(e)) {
        emit_mov(e, scratch, reg);
        x86_window_chunk_delta(e, scratch, 0);
    } else {
        emit_rdgsbase(e, scratch);
    }
    emit_lea3(e, reg, reg, scratch, 0);
}

void x86_window_load_thread_state(X86Emit *e, unsigned reg) {
    eb(e, 0x64u); // fs: the host's thread-local storage
    eb(e, (uint8_t)(0x48u | (reg >> 3) << 2));
    eb(e, 0x8bu);
    eb(e, (uint8_t)(0x04u | (reg & 7u) << 3)); // mod 00, rm 100: a SIB
    eb(e, 0x25u);                              // no base, no index: disp32
    eu32(e, (uint32_t)x86_window_state_offset);
}

// r = the guest's RSP + disp, from RSP (r is not RSP): linear, ~base + 1 is -base; chunked, the
// reverse table's entry of RSP's chunk.
void x86_window_guest_rsp(X86Emit *e, unsigned r, int32_t disp) {
    if (chunked(e)) {
        emit_mov(e, r, RSP);
        x86_window_chunk_delta(e, r, 1);
        emit_lea3(e, r, RSP, r, disp);
        return;
    }
    emit_rdgsbase(e, r);
    emit_not(e, r);
    emit_lea3(e, r, RSP, r, disp + 1);
}

void x86_window_subtract_base(X86Emit *e, unsigned reg, unsigned scratch) {
    if (chunked(e)) {
        emit_mov(e, scratch, reg);
        x86_window_chunk_delta(e, scratch, 1);
        emit_lea3(e, reg, reg, scratch, 0);
        return;
    }
    emit_rdgsbase(e, scratch);
    emit_not(e, scratch);
    emit_lea3(e, reg, reg, scratch, 1);
}

// RSP = the host address of r + disp, a guest address (r is not RSP). Chunked, through a borrowed
// register that waits below the red zone, and RSP from a slot there at last.
static void emit_set_rsp(X86Emit *e, unsigned r, int32_t disp) {
    if (chunked(e)) {
        unsigned tmp = r == R11 ? 10 : R11;
        emit_rsp_slot(e, 0x89u, tmp, SLOT0);
        emit_lea_disp(e, tmp, r, disp);
        x86_window_chunk_delta(e, tmp, 0);
        emit_lea3(e, tmp, r, tmp, disp);
        emit_rsp_slot(e, 0x89u, tmp, SLOT1);
        emit_rsp_slot(e, 0x8bu, tmp, SLOT0);
        emit_rsp_slot(e, 0x8bu, RSP, SLOT1);
        return;
    }
    emit_rdgsbase(e, RSP);
    emit_lea3(e, RSP, RSP, r, disp);
}

// ---- Which fields of an instruction name general registers ---------------------------------------

enum { FIELD_REG = 1, FIELD_RM = 2, FIELD_OPCODE = 4 };

// The fields of a legacy instruction that name general registers, for the instructions that may
// name RSP as a value: the ALU, MOV, LEA, XCHG and their kin, and what takes a register in its
// low opcode bits. VEX-encoded ones (BMI) are left out: none of them is run on RSP in practice, and
// one that is goes as it is, with the host's RSP (not checked).
static unsigned gpr_fields(const X86Decoded *d) {
    if (d->has_vex) return 0;
    uint8_t op = d->opcode;
    if (d->map == 0) {
        if (op < 0x40u && (op & 7u) < 4u) return FIELD_REG | FIELD_RM; // ADD .. CMP r/m, r and r, r/m
        if (op == 0x63u || op == 0x69u || op == 0x6bu) return FIELD_REG | FIELD_RM;
        if (op >= 0x84u && op <= 0x8bu) return FIELD_REG | FIELD_RM; // TEST, XCHG, MOV
        if (op == 0x8du) return FIELD_REG;                           // LEA: its r/m is memory
        if (op == 0x80u || op == 0x81u || op == 0x83u || op == 0x8fu || op == 0xc0u || op == 0xc1u ||
            (op >= 0xd0u && op <= 0xd3u) || op == 0xc6u || op == 0xc7u || op == 0xf6u || op == 0xf7u ||
            op == 0xfeu || op == 0xffu)
            return FIELD_RM;
        if ((op >= 0x50u && op <= 0x5fu) || (op >= 0x91u && op <= 0x97u) || (op >= 0xb8u && op <= 0xbfu))
            return FIELD_OPCODE;
        return 0;
    }
    if (d->map == 1) {
        if (op == 0xafu || (op >= 0x40u && op <= 0x4fu) || op == 0xb6u || op == 0xb7u || op == 0xbeu ||
            op == 0xbfu || op == 0xa3u || op == 0xabu || op == 0xb3u || op == 0xbbu || op == 0xa4u ||
            op == 0xa5u || op == 0xacu || op == 0xadu || op == 0xb0u || op == 0xb1u || op == 0xc0u ||
            op == 0xc1u || op == 0xbcu || op == 0xbdu || op == 0xb8u)
            return FIELD_REG | FIELD_RM;
        if (op == 0xbau || (op >= 0x90u && op <= 0x9fu)) return FIELD_RM;
        if (op >= 0xc8u && op <= 0xcfu) return FIELD_OPCODE;
    }
    return 0;
}

static unsigned rm_reg(const X86Decoded *d) { return (d->modrm & 7u) | (d->ext & 1u) << 3; }
static unsigned opcode_reg(const X86Decoded *d) { return (d->opcode & 7u) | (d->ext & 1u) << 3; }
static int is_register_rm(const X86Decoded *d) { return d->has_modrm && (d->modrm >> 6) == 3; }

// The fields of gpr_fields that name a byte register: without a REX prefix, number 4 there is AH,
// not SPL, and RSP is not in the instruction at all.
static unsigned byte_fields(const X86Decoded *d) {
    uint8_t op = d->opcode;
    if (d->map == 0) {
        if (op < 0x40u && (op & 7u) < 4u) return (op & 1u) ? 0 : FIELD_REG | FIELD_RM;
        if (op == 0x84u || op == 0x86u || op == 0x88u || op == 0x8au) return FIELD_REG | FIELD_RM;
        if (op == 0x80u || op == 0xc0u || op == 0xd0u || op == 0xd2u || op == 0xc6u || op == 0xf6u || op == 0xfeu)
            return FIELD_RM;
        return 0;
    }
    if (op == 0xb6u || op == 0xbeu || (op >= 0x90u && op <= 0x9fu)) return FIELD_RM; // movzx/movsx r, r/m8; setcc
    if (op == 0xb0u || op == 0xc0u) return FIELD_REG | FIELD_RM;                       // cmpxchg, xadd r/m8, r8
    return 0;
}

// The fields of the instruction that name RSP as a value (not as the base of its memory operand).
static unsigned rsp_fields(const X86Decoded *d) {
    unsigned fields = gpr_fields(d), rsp = 0;
    if (!d->has_rex) fields &= ~byte_fields(d);
    if ((fields & FIELD_REG) && d->has_modrm && modrm_reg(d) == RSP) rsp |= FIELD_REG;
    if ((fields & FIELD_RM) && is_register_rm(d) && rm_reg(d) == RSP) rsp |= FIELD_RM;
    if ((fields & FIELD_OPCODE) && opcode_reg(d) == RSP) rsp |= FIELD_OPCODE;
    return rsp;
}

// ---- Memory operands -----------------------------------------------------------------------------

// Whether the instruction accesses memory through its ModRM operand with an address the guest's: a
// base other than RSP (or none), or RIP-relative. LEA and the hint NOPs access nothing.
static int guest_memory_operand(const X86Decoded *d) {
    if (!d->has_modrm || (d->modrm >> 6) == 3) return 0;
    if (!d->has_vex && d->map == 0 && d->opcode == 0x8du) return 0;
    if (!d->has_vex && d->map == 1 && (d->opcode == 0x1fu || d->opcode == 0x18u || d->opcode == 0x0du)) return 0;
    return mem_base(d) != RSP;
}

// Emits `bytes` (d decodes them) with gs: on its memory operand, and a RIP-relative one made the
// absolute guest address it names: X86_WINDOW_EMITTED, or X86_WINDOW_FAR for a guest address beyond
// a disp32, or X86_WINDOW_UNSUPPORTED for an instruction too long for the prefix.
static X86WindowResult emit_with_window(X86Emit *e, const unsigned char *bytes, const X86Decoded *d,
                                        uint64_t guest_next_rip) {
    if (!d->is_rip_rel) {
        if (d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED;
        eb(e, 0x65u);
        ebytes(e, bytes, d->len);
        return X86_WINDOW_EMITTED;
    }
    int32_t disp;
    memcpy(&disp, bytes + d->disp_pos, 4);
    uint64_t target = guest_next_rip + (uint64_t)(int64_t)disp;
    if ((uint64_t)(int64_t)(int32_t)target != target) return X86_WINDOW_FAR;
    if (d->len + 2 > MAX_INSN) return X86_WINDOW_UNSUPPORTED;
    // [disp32] through a SIB with neither base nor index: the index's X bit must be clear, which
    // RIP-relative addressing ignores.
    unsigned char out[MAX_INSN];
    size_t n = 0;
    out[n++] = 0x65u;
    memcpy(out + n, bytes, d->modrm_pos);
    if (d->has_rex) out[n + d->opcode_pos - 1] &= (unsigned char)~2u;
    if (d->has_vex == 3 || d->has_vex == 4) out[n + d->prefix_end + 1] |= 0x40u; // inverted X
    n += d->modrm_pos;
    out[n++] = (unsigned char)((bytes[d->modrm_pos] & 0x38u) | 4u); // its reg field as `bytes` have it
    out[n++] = 0x25u;
    int32_t absolute = (int32_t)target;
    memcpy(out + n, &absolute, 4);
    n += 4;
    memcpy(out + n, bytes + d->disp_pos + 4, d->len - d->disp_pos - 4);
    n += d->len - d->disp_pos - 4;
    ebytes(e, out, n);
    return X86_WINDOW_EMITTED;
}

// ---- RSP as a value ------------------------------------------------------------------------------

// Whether the instruction changes RSP in place in a way the host address keeps right: ADD, SUB, ADC
// and SBB (with an immediate or another register), INC and DEC, AND with a mask whose high bits
// are set (the window's base is aligned well above any such mask's low bits), and LEA from RSP
// itself with a displacement or an index. Only with 64-bit operands (and, for LEA, addresses): a
// narrower one would cut the host's address, not the guest's.
static int arithmetic_in_place(const X86Decoded *d, const unsigned char *raw, unsigned fields) {
    if (d->has_vex || d->map != 0 || !(d->ext & 8u) || d->has_66) return 0;
    if (d->opcode == 0x8du) return fields == FIELD_REG && !d->has_67 && mem_base(d) == RSP;
    uint8_t op = d->opcode;
    unsigned digit = modrm_reg(d) & 7u;
    if (fields == FIELD_RM && (op == 0x81u || op == 0x83u)) {
        if (digit == 0 || digit == 2 || digit == 3 || digit == 5) return 1; // add, adc, sbb, sub
        if (digit == 4) { // and
            int64_t mask = op == 0x83u ? (int8_t)raw[d->imm_pos] : (int32_t)(raw[d->imm_pos] | raw[d->imm_pos + 1] << 8 |
                                                                              raw[d->imm_pos + 2] << 16 |
                                                                              (uint32_t)raw[d->imm_pos + 3] << 24);
            return mask < 0;
        }
        return 0;
    }
    if (fields == FIELD_RM && op == 0xffu && digit <= 1) return 1; // inc, dec
    // add, adc, sbb, sub rsp, r (r not RSP): the destination is the r/m field.
    if (fields == FIELD_RM && (op == 0x01u || op == 0x11u || op == 0x19u || op == 0x29u)) return 1;
    // add, adc, sbb, sub rsp, r/m with the destination in the reg field.
    if (fields == FIELD_REG && (op == 0x03u || op == 0x13u || op == 0x1bu || op == 0x2bu)) return 1;
    return 0;
}

// The instruction with `tmp` in each field of `fields` in place of RSP (a legacy instruction: its
// REX, when it has one, takes tmp's high bit).
static void substitute(unsigned char *bytes, const X86Decoded *d, unsigned fields, unsigned tmp) {
    unsigned char *rex = d->has_rex ? &bytes[d->opcode_pos - 1] : NULL;
    if (fields & FIELD_REG) {
        bytes[d->modrm_pos] = (unsigned char)((bytes[d->modrm_pos] & ~0x38u) | (tmp & 7u) << 3);
        if (rex) *rex = (unsigned char)((*rex & ~4u) | (tmp >> 3) << 2);
    }
    if (fields & FIELD_RM) {
        bytes[d->modrm_pos] = (unsigned char)((bytes[d->modrm_pos] & ~7u) | (tmp & 7u));
        if (rex) *rex = (unsigned char)((*rex & ~1u) | tmp >> 3);
    }
    if (fields & FIELD_OPCODE) {
        size_t at = d->opcode_pos + (d->map == 1 ? 1 : 0);
        bytes[at] = (unsigned char)((bytes[at] & ~7u) | (tmp & 7u));
        if (rex) *rex = (unsigned char)((*rex & ~1u) | tmp >> 3);
    }
}

// Emits an instruction with RSP substituted (bytes), its memory operand, if any, the guest's. Nonzero
// where it cannot: a RIP-relative operand beyond a disp32 would take another register, which the
// mode does not borrow here (not seen in compiled code).
static int emit_substituted(X86Emit *e, const unsigned char *bytes, const X86Decoded *d, int memory,
                            uint64_t guest_next_rip) {
    if (!memory) {
        ebytes(e, bytes, d->len);
        return 0;
    }
    return emit_with_window(e, bytes, d, guest_next_rip) != X86_WINDOW_EMITTED;
}

// A chunked window's instruction that names RSP as a value in its reg field and memory in its r/m
// (`bytes` has `tmp` in RSP's place): tmp = the guest's RSP, the instruction with its memory operand
// as a chunked window's (x86_emit_chunked_operand), and RSP set from tmp after it (the same RSP where
// it only read it). tmp waits further below the red zone than the slots the memory operand's own
// registers take.
enum { SLOT_DEEP0 = -200, SLOT_DEEP1 = -208, SLOT_DEEP2 = -216 };
static X86WindowResult emit_rsp_memory_chunked(X86Emit *e, const unsigned char *bytes, const X86Decoded *d,
                                               unsigned fields, unsigned tmp, uint64_t guest_next_rip) {
    if (fields != FIELD_REG) return X86_WINDOW_UNSUPPORTED;
    X86Decoded sub;
    if (x86_decode(bytes, d->len, &sub) || sub.len != d->len) return X86_WINDOW_UNSUPPORTED;
    emit_rsp_slot(e, 0x89u, tmp, SLOT_DEEP0);
    x86_window_guest_rsp(e, tmp, 0);
    x86_emit_chunked_operand(e, bytes, &sub, guest_next_rip);
    unsigned tmp2 = tmp == R11 ? 10 : R11;
    emit_rsp_slot(e, 0x89u, tmp2, SLOT_DEEP1);
    emit_mov(e, tmp2, tmp);
    x86_window_chunk_delta(e, tmp2, 0);
    emit_lea3(e, tmp2, tmp2, tmp, 0);
    emit_rsp_slot(e, 0x89u, tmp2, SLOT_DEEP2);
    emit_rsp_slot(e, 0x8bu, tmp, SLOT_DEEP0);
    emit_rsp_slot(e, 0x8bu, tmp2, SLOT_DEEP1);
    emit_rsp_slot(e, 0x8bu, RSP, SLOT_DEEP2);
    return X86_WINDOW_EMITTED;
}

// The instruction, which names RSP as a value in `fields`, run on the guest's RSP: in a borrowed
// register, from which RSP is set again after it (base + whatever the instruction left there).
static X86WindowResult emit_rsp_value(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned fields,
                                      uint64_t guest_next_rip) {
    uint8_t op = d->opcode;
    int is_push = !d->has_vex && d->map == 0 && (op == 0x54u || (op == 0xffu && (modrm_reg(d) & 7u) == 6u));
    int is_pop = !d->has_vex && d->map == 0 && (op == 0x5cu || (op == 0x8fu && (modrm_reg(d) & 7u) == 0u));
    // LEA into RSP from RSP (one that arithmetic_in_place leaves: of another size): its base is the
    // guest's RSP as well, tmp in the SIB's base. Not rbp or r13, which without a displacement (mod
    // 00) would name none.
    int lea_from_rsp = !d->has_vex && d->map == 0 && op == 0x8du && mem_base(d) == RSP;
    uint32_t avoid = named_gprs(d) | 1u << RSP;
    if (fields & FIELD_OPCODE) avoid |= 1u << opcode_reg(d);
    if (is_register_rm(d)) avoid |= 1u << rm_reg(d);
    if (lea_from_rsp && (d->modrm >> 6) == 0) avoid |= 1u << 5 | 1u << 13;
    int wide = can_use_r8_r15(d);
    unsigned tmp = pick_free_tmp(avoid, wide);
    unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, 1);
    unsigned char bytes[MAX_INSN];
    memcpy(bytes, raw, d->len);
    substitute(bytes, d, fields, tmp);
    if (lea_from_rsp) {
        bytes[d->modrm_pos + 1] = (unsigned char)((d->sib & ~7u) | (tmp & 7u));
        if (d->has_rex) bytes[d->opcode_pos - 1] = (unsigned char)((bytes[d->opcode_pos - 1] & ~1u) | tmp >> 3);
    }
    int memory = guest_memory_operand(d);
    if (memory && chunked(e)) return emit_rsp_memory_chunked(e, bytes, d, fields, tmp, guest_next_rip);

    if (is_push) { // push the guest's RSP: RSP moves by itself
        emit_rsp_slot(e, 0x89u, tmp, SLOT0);
        x86_window_guest_rsp(e, tmp, 0);
        if (emit_substituted(e, bytes, d, memory, guest_next_rip)) return X86_WINDOW_UNSUPPORTED;
        emit_rsp_slot(e, 0x8bu, tmp, SLOT0 + 8);
        return X86_WINDOW_EMITTED;
    }
    emit_rsp_slot(e, 0x89u, tmp, SLOT0);
    emit_rsp_slot(e, 0x89u, tmp2, SLOT1);
    if (chunked(e)) {
        if (is_pop) emit_rsp_slot(e, 0x8bu, tmp, 0); // pop rsp: RSP becomes the value at the top
        else x86_window_guest_rsp(e, tmp, 0);
        if (!is_pop) ebytes(e, bytes, d->len);
        // RSP = the host address of tmp.
        emit_mov(e, tmp2, tmp);
        x86_window_chunk_delta(e, tmp2, 0);
        emit_lea3(e, tmp2, tmp2, tmp, 0);
    } else {
        if (is_pop) { // pop rsp: RSP becomes the value at the top of the stack
            if (memory) return X86_WINDOW_UNSUPPORTED;
            emit_rsp_slot(e, 0x8bu, tmp, 0);
            emit_rdgsbase(e, tmp2);
            emit_not(e, tmp2);
        } else {
            emit_rdgsbase(e, tmp2);
            emit_not(e, tmp2);
            emit_lea3(e, tmp, RSP, tmp2, 1);
            if (emit_substituted(e, bytes, d, memory, guest_next_rip)) return X86_WINDOW_UNSUPPORTED;
        }
        // RSP = base + tmp: tmp2 holds ~base.
        emit_not(e, tmp2);
        emit_lea3(e, tmp2, tmp2, tmp, 0);
    }
    emit_rsp_slot(e, 0x8bu, tmp, SLOT0);
    emit_rsp_slot(e, 0x89u, tmp2, SLOT2);
    emit_rsp_slot(e, 0x8bu, tmp2, SLOT1);
    emit_rsp_slot(e, 0x8bu, RSP, SLOT2);
    return X86_WINDOW_EMITTED;
}

// The common moves between RSP and the guest's values, each in a few flagless instructions.
static int emit_rsp_fast(X86Emit *e, const unsigned char *raw, const X86Decoded *d) {
    if (d->has_vex || !(d->ext & 8u) || d->has_66) return 0; // 64-bit operands only
    uint8_t op = d->opcode;
    if (d->map != 0) return 0;
    if (is_register_rm(d) && (op == 0x89u || op == 0x8bu)) {
        unsigned to = op == 0x89u ? rm_reg(d) : modrm_reg(d);
        unsigned from = op == 0x89u ? modrm_reg(d) : rm_reg(d);
        if (from == RSP && to != RSP) { // mov r, rsp
            x86_window_guest_rsp(e, to, 0);
            return 1;
        }
        if (to == RSP && from != RSP) { // mov rsp, r
            emit_set_rsp(e, from, 0);
            return 1;
        }
        return 0;
    }
    if (op == 0x8du && !d->has_sib && !d->is_rip_rel && !d->has_67) { // 64-bit addresses only
        int32_t disp = d->disp_size == 1 ? (int8_t)raw[d->disp_pos] : 0;
        if (d->disp_size == 4) memcpy(&disp, raw + d->disp_pos, 4);
        unsigned base = (unsigned)mem_base(d);
        if (modrm_reg(d) == RSP && base != RSP) { // lea rsp, [r + disp]
            emit_set_rsp(e, base, disp);
            return 1;
        }
    }
    return 0;
}

static int emit_lea_based(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned reg);

// LEA based on RSP computes from the guest's stack pointer: reg = the guest's RSP, then the LEA with
// reg as its base; or through a borrowed register where reg is the index or the LEA is 16-bit. 0
// when it cannot. (reg is not RSP: that one is arithmetic_in_place's, or emit_rsp_value's.)
static int emit_lea_from_rsp(X86Emit *e, const unsigned char *raw, const X86Decoded *d) {
    unsigned reg = modrm_reg(d);
    unsigned index = ((d->sib >> 3) & 7u) | (d->ext & 2u) << 2;
    // reg is the index, or the LEA writes only its low 16 bits (the rest must stay reg's own).
    if ((index != RSP && index == reg) || d->has_66) {
        // The guest's RSP in a borrowed register, the LEA with that as its base, and the register back.
        unsigned tmp = pick_free_tmp(named_gprs(d), can_use_r8_r15(d));
        emit_rsp_slot(e, 0x89u, tmp, SLOT0);
        x86_window_guest_rsp(e, tmp, 0);
        if (!emit_lea_based(e, raw, d, tmp)) return 0;
        emit_rsp_slot(e, 0x8bu, tmp, SLOT0);
        return 1;
    }
    x86_window_guest_rsp(e, reg, 0);
    return emit_lea_based(e, raw, d, reg);
}

// The LEA, based on RSP, with `base` as its base instead. 0 when it cannot.
static int emit_lea_based(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned reg) {
    unsigned char bytes[MAX_INSN];
    memcpy(bytes, raw, d->len);
    // The SIB's base becomes reg (REX.B its high bit); [rbp] and [r13] as a base need a displacement.
    unsigned mod = d->modrm >> 6;
    if (d->has_rex) bytes[d->opcode_pos - 1] = (unsigned char)((bytes[d->opcode_pos - 1] & ~1u) | reg >> 3);
    else if (reg >= 8) return 0; // no REX to name r8 to r15 with: not taken (pick of the guest's reg)
    bytes[d->modrm_pos + 1] = (unsigned char)((d->sib & ~7u) | (reg & 7u));
    if (mod == 0 && (reg & 7u) == 5) {
        bytes[d->modrm_pos] = (unsigned char)(0x40u | (d->modrm & 0x3fu));
        ebytes(e, bytes, d->modrm_pos + 2);
        eb(e, 0);
        ebytes(e, bytes + d->modrm_pos + 2, d->len - d->modrm_pos - 2);
        return 1;
    }
    ebytes(e, bytes, d->len);
    return 1;
}

// ---- String instructions -------------------------------------------------------------------------

// MOVS, CMPS, STOS, LODS and SCAS: whether they address ES:RDI, and DS:RSI.
static int string_operands(const X86Decoded *d, int *rdi, int *rsi) {
    if (d->has_vex || d->map != 0) return 0;
    uint8_t op = d->opcode;
    if (op < 0xa4u || op > 0xafu || op == 0xa8u || op == 0xa9u) return 0;
    *rdi = op != 0xacu && op != 0xadu;
    *rsi = op <= 0xa7u || op == 0xacu || op == 0xadu;
    return 1;
}

// A chunked window's: RDI and RSI moved to their host addresses by their chunks' deltas, which
// r11 and r10 keep while the instruction runs, and back by the same: whatever the instruction did to
// them stays in the piece the host has in one place (arch/window.h).
static void emit_to_host_kept(X86Emit *e, unsigned reg, unsigned delta, int32_t slot) {
    emit_rsp_slot(e, 0x89u, delta, slot);
    emit_mov(e, delta, reg);
    x86_window_chunk_delta(e, delta, 0);
    emit_lea3(e, reg, reg, delta, 0);
}
static void emit_back_kept(X86Emit *e, unsigned reg, unsigned delta, int32_t slot) {
    emit_not(e, delta);
    emit_lea3(e, reg, reg, delta, 1);
    emit_rsp_slot(e, 0x8bu, delta, slot);
}

static X86WindowResult emit_string(X86Emit *e, const unsigned char *raw, const X86Decoded *d, int rdi, int rsi) {
    if (d->has_67 || d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED; // ESI and EDI: not placed
    if (chunked(e)) {
        if (rdi) emit_to_host_kept(e, RDI, R11, SLOT0);
        if (rsi) emit_to_host_kept(e, 6, 10, SLOT1);
        ebytes(e, raw, d->len);
        if (rsi) emit_back_kept(e, 6, 10, SLOT1);
        if (rdi) emit_back_kept(e, RDI, R11, SLOT0);
        return X86_WINDOW_EMITTED;
    }
    if (rdi) {
        emit_rsp_slot(e, 0x89u, R11, SLOT0);
        emit_rdgsbase(e, R11);
        emit_lea3(e, RDI, RDI, R11, 0);
    }
    if (rsi) eb(e, 0x65u);
    ebytes(e, raw, d->len);
    if (rdi) {
        emit_not(e, R11);
        emit_lea3(e, RDI, RDI, R11, 1);
        emit_rsp_slot(e, 0x8bu, R11, SLOT0);
    }
    return X86_WINDOW_EMITTED;
}

// ---- ENTER ---------------------------------------------------------------------------------------

// ENTER size, level: push rbp; the frame (the guest's RSP) in a borrowed register; the level - 1
// frame pointers below rbp, which are guest addresses, pushed; the frame pushed (level > 0); rbp =
// the frame; RSP lowered by size. Touches no flags, as ENTER.
static X86WindowResult emit_enter(X86Emit *e, const unsigned char *raw, const X86Decoded *d) {
    if (d->has_66) return X86_WINDOW_UNSUPPORTED; // 16-bit frames: not placed
    uint16_t size;
    memcpy(&size, raw + d->imm_pos, 2);
    unsigned level = raw[d->imm_pos + 2] & 31u;
    unsigned tmp = R11;
    int nested = chunked(e) && level > 1; // r10 = the chunk's delta of RBP, the frame pointers' address
    emit_rsp_slot(e, 0x89u, tmp, SLOT_ENTER);
    if (nested) emit_rsp_slot(e, 0x89u, 10, SLOT_ENTER - 8);
    eb(e, 0x55u);                       // push rbp
    x86_window_guest_rsp(e, tmp, 0);    // the frame
    if (nested) {
        emit_mov(e, 10, 5);
        x86_window_chunk_delta(e, 10, 0);
    }
    for (unsigned i = 1; i < level; ++i) {
        if (nested) { eb(e, 0x42u); eb(e, 0xffu); eb(e, 0xb4u); eb(e, 0x15u); } // push qword [rbp + r10 - 8 * i]
        else { eb(e, 0x65u); eb(e, 0xffu); eb(e, 0xb5u); } // push qword gs:[rbp - 8 * i]
        eu32(e, (uint32_t)(-8 * (int32_t)i));
    }
    if (level) { eb(e, 0x41u); eb(e, 0x53u); } // push r11
    eb(e, 0x4cu); eb(e, 0x89u); eb(e, 0xddu); // mov rbp, r11
    if (size) emit_rsp_slot(e, 0x8du, RSP, -(int32_t)size);
    int32_t pushed = 8 + (level ? 8 * (int32_t)level : 0);
    emit_rsp_slot(e, 0x8bu, tmp, SLOT_ENTER + pushed + size);
    if (nested) emit_rsp_slot(e, 0x8bu, 10, SLOT_ENTER - 8 + pushed + size);
    return X86_WINDOW_EMITTED;
}

// ---- Implicit operands in a chunked window ---------------------------------------------------------

// XLAT ([rbx + al]), MOV moffs ([imm64]), MASKMOVQ, MASKMOVDQU and VMASKMOVDQU ([rdi]): the register
// moved to its host address and back around the instruction, and moffs's address through r11.
// X86_WINDOW_PLAIN: none of them.
static X86WindowResult emit_implicit_chunked(X86Emit *e, const unsigned char *raw, const X86Decoded *d) {
    int masked = d->map == 1 && d->opcode == 0xf7u;
    if (!d->has_vex && d->map == 0 && d->opcode == 0xd7u) {
        if (d->has_67) return X86_WINDOW_UNSUPPORTED; // [ebx + al]: not placed
        emit_to_host_kept(e, 3, R11, SLOT0);
        ebytes(e, raw, d->len);
        emit_back_kept(e, 3, R11, SLOT0);
        return X86_WINDOW_EMITTED;
    }
    if (masked) {
        emit_to_host_kept(e, RDI, R11, SLOT0);
        ebytes(e, raw, d->len);
        emit_back_kept(e, RDI, R11, SLOT0);
        return X86_WINDOW_EMITTED;
    }
    if (d->has_vex || d->map != 0 || d->opcode < 0xa0u || d->opcode > 0xa3u) return X86_WINDOW_PLAIN;
    if (d->has_67 || d->has_fs || d->has_gs) return X86_WINDOW_UNSUPPORTED;
    uint64_t address;
    memcpy(&address, raw + d->imm_pos, 8);
    if ((uint64_t)(int64_t)(int32_t)address != address) return X86_WINDOW_UNSUPPORTED;
    // mov r11, the delta; then the move with [r11 + disp32] for its operand: 8A, 8B (loads), 88, 89.
    emit_rsp_slot(e, 0x89u, R11, SLOT0);
    x86_window_chunk_entry(e, R11, address);
    if (d->has_66) eb(e, 0x66u);
    eb(e, (uint8_t)(0x41u | (d->ext & 8u))); // REX.B for r11, REX.W as the instruction has it
    static const uint8_t moves[4] = {0x8au, 0x8bu, 0x88u, 0x89u};
    eb(e, moves[d->opcode - 0xa0u]);
    eb(e, 0x83u); // mod 10, reg rax, rm r11
    eu32(e, (uint32_t)address);
    emit_rsp_slot(e, 0x8bu, R11, SLOT0);
    return X86_WINDOW_EMITTED;
}

// ---- The instructions ----------------------------------------------------------------------------

X86WindowResult x86_window_emit(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    if (!d->has_vex && d->map == 0 && d->opcode == 0xc9u) { // leave: mov rsp, rbp; pop rbp
        for (size_t i = 0; i < d->prefix_end; ++i)
            if (raw[i] == 0xf0u) return X86_WINDOW_PLAIN; // LOCK: #UD, as the CPU raises it (the others do nothing)
        // In 64-bit code RSP takes all of RBP whatever the operand size, which only sizes the pop.
        if (chunked(e) && !d->has_66) {
            // RBP is the pop's: it takes the delta, and RSP the guest's address meanwhile.
            emit_mov(e, RSP, 5);
            x86_window_chunk_delta(e, 5, 0);
            emit_lea3(e, RSP, RSP, 5, 0);
            eb(e, 0x5du);
            return X86_WINDOW_EMITTED;
        }
        emit_set_rsp(e, 5, 0);
        if (d->has_66) eb(e, 0x66u); // pop bp
        eb(e, 0x5du);
        return X86_WINDOW_EMITTED;
    }
    if (!d->has_vex && d->map == 0 && d->opcode == 0xc8u) return emit_enter(e, raw, d);
    int rdi, rsi;
    if (string_operands(d, &rdi, &rsi)) return emit_string(e, raw, d, rdi, rsi);
    if (chunked(e)) {
        X86WindowResult implicit = emit_implicit_chunked(e, raw, d);
        if (implicit != X86_WINDOW_PLAIN) return implicit;
    }
    // Implicit DS operands: XLAT, MOV moffs, MASKMOVQ and MASKMOVDQU (DS:RDI).
    if (!d->has_vex && ((d->map == 0 && (d->opcode == 0xd7u || (d->opcode >= 0xa0u && d->opcode <= 0xa3u))) ||
                        (d->map == 1 && d->opcode == 0xf7u))) {
        if (d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED;
        eb(e, 0x65u);
        ebytes(e, raw, d->len);
        return X86_WINDOW_EMITTED;
    }
    if (d->has_vex && d->map == 1 && d->opcode == 0xf7u) { // VMASKMOVDQU
        if (d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED;
        eb(e, 0x65u);
        ebytes(e, raw, d->len);
        return X86_WINDOW_EMITTED;
    }
    // lea r, [rsp + ...] (r not RSP): RSP read as a value.
    if (!d->has_vex && d->map == 0 && d->opcode == 0x8du && mem_base(d) == RSP && modrm_reg(d) != RSP)
        return emit_lea_from_rsp(e, raw, d) ? X86_WINDOW_EMITTED : X86_WINDOW_UNSUPPORTED;
    unsigned fields = rsp_fields(d);
    if (fields && !arithmetic_in_place(d, raw, fields)) {
        if (emit_rsp_fast(e, raw, d)) return X86_WINDOW_EMITTED;
        return emit_rsp_value(e, raw, d, fields, guest_next_rip);
    }
    if (!guest_memory_operand(d)) return X86_WINDOW_PLAIN;
    if (chunked(e)) return X86_WINDOW_CHUNKED_OPERAND;
    return emit_with_window(e, raw, d, guest_next_rip);
}
