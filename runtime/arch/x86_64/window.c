// The window mode of the x86-64 translator (window.h).

#include "window.h"

#include <string.h>

int32_t x86_window_state_offset;
int32_t x86_window_reg_slot;

enum {
    RSP = 4,
    RDI = 7,
    R11 = 11,
    R15 = 15,
    // Below the guest's red zone, where the mode keeps the registers it borrows for an instruction
    // (RSP is the host address of the guest's stack, which signal frames do not touch: they go to
    // the host's signal stack). Around an access to the guest's memory, only the GS and chunked
    // windows' (Linux, macOS): the variants with window words keep them there (borrow).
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

// mov dst, src (64-bit).
static void emit_mov(X86Emit *e, unsigned dst, unsigned src);

// X86_WINDOW_REG's: the base in r15 (window.h).
static int reg(const X86Emit *e) { return e->window == X86_WINDOW_REG; }

// rdgsbase r: the window's base (X86_WINDOW_REG: mov r, r15). Touches no flags.
static void emit_rdgsbase(X86Emit *e, unsigned r) {
    if (reg(e)) {
        emit_mov(e, r, R15);
        return;
    }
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

// A chunked window's, and a slot window's: the delta from memory, in a borrowed register. A reg
// window's is in r15, which the linear window's ways take in place of rdgsbase's; where those
// address memory with gs:, it goes the chunked window's way (by_delta).
static int chunked(const X86Emit *e) { return e->window == X86_WINDOW_CHUNKED || e->window == X86_WINDOW_SLOT; }
static int by_delta(const X86Emit *e) { return x86_window_by_delta(e); }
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

// ---- Faults ---------------------------------------------------------------------------------------
//
// Where the mode has guest registers set aside (in slots below RSP, or made host addresses), each
// host instruction that accesses the guest's memory meanwhile gets a fault fixup (X86FaultFixup)
// that puts them back: a fault there is then the guest instruction's, with the guest's registers
// as at its start (arch/window.h). The records cost the translated code nothing: they are made
// only when the engine translates a block again to place a fault.

// What the mode has set aside, in the order the engine puts it back.
typedef struct {
    unsigned count;
    X86FixupRestore restore[X86_FIXUP_RESTORES];
} Held;

static void hold_at(Held *h, unsigned at, unsigned reg, X86RestoreKind kind, int32_t disp) {
    if (h->count == X86_FIXUP_RESTORES) return; // (no rewrite here holds more)
    memmove(&h->restore[at + 1], &h->restore[at], (h->count - at) * sizeof h->restore[0]);
    h->restore[at] = (X86FixupRestore){.reg = (uint8_t)reg, .kind = (uint8_t)kind, .disp = disp};
    ++h->count;
}

// reg waits at [RSP + slot], RSP where the guest instruction found it.
static void hold_slot(Held *h, unsigned reg, int32_t slot) { hold_at(h, h->count, reg, X86_RESTORE_STACK, slot); }

// reg was made a host address by adding `by`, which is held: it is the guest's again by
// subtracting it, before `by` itself comes back.
static void hold_converted(Held *h, unsigned reg, unsigned by) {
    unsigned at = 0;
    while (at < h->count && h->restore[at].reg != by) ++at;
    hold_at(h, at, reg, X86_RESTORE_LESS, (int32_t)by);
}

// RSP as the guest instruction found it is in reg, and comes back first: the slots are counted
// from it.
static void hold_rsp_in(Held *h, unsigned reg) { hold_at(h, 0, RSP, X86_RESTORE_COPY, (int32_t)reg); }

// The fixup of the access emitted next, with RSP `pushed` bytes below where the guest instruction
// found it (NULL or nothing held: none). Slots are counted from that RSP; where RSP itself is held
// (hold_rsp_in), from the one the fixup puts back.
static void emit_held_fixup(X86Emit *e, const Held *h, int32_t pushed) {
    if (!h || !h->count) return;
    int rsp_held = h->restore[0].kind == X86_RESTORE_COPY && h->restore[0].reg == RSP;
    if (rsp_held) pushed = 0;
    X86FaultFixup *f = emit_fixup(e, pushed);
    for (unsigned i = 0; i < h->count; ++i) {
        const X86FixupRestore *r = &h->restore[i];
        fixup_restore(f, r->reg, (X86RestoreKind)r->kind, r->disp + (r->kind == X86_RESTORE_STACK ? pushed : 0));
    }
}

// Whether the variant has window words (X86_WINDOW_SLOT, X86_WINDOW_REG; shadow_abi.h,
// X86_WINDOW_WORD_*). Their hosts (Windows) build an exception frame on the thread's stack, right
// below RSP, which a fault in the access would write over the slots below the red zone: registers
// the mode borrows around an access to the guest's memory wait in the words instead, a gs: store
// and load each as a slot's are, the same code on every host (the Linux worker runs these variants
// too).
static int words(const X86Emit *e) { return e->window == X86_WINDOW_SLOT || e->window == X86_WINDOW_REG; }

// Borrows reg: its guest value waits in window word `word` (words), or else at [RSP + slot], RSP
// where the guest instruction found it; `h` holds it so.
static void borrow(X86Emit *e, Held *h, unsigned reg, int32_t slot, int32_t word) {
    if (words(e)) {
        x86_window_word(e, 1, reg, word);
        hold_at(h, h->count, reg, X86_RESTORE_HOLD, word);
    } else {
        emit_rsp_slot(e, 0x89u, reg, slot);
        hold_slot(h, reg, slot);
    }
}

// reg's guest value back from where borrow put it, RSP now `moved` bytes from where the guest
// instruction found it.
static void give_back(X86Emit *e, unsigned reg, int32_t slot, int32_t word, int32_t moved) {
    if (words(e)) x86_window_word(e, 0, reg, word);
    else emit_rsp_slot(e, 0x8bu, reg, slot - moved);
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
    if (slot(e) || reg(e)) return; // one delta for every address
    emit_rorx(e, r, r, e->window_shift);         // the chunk in the low 32 bits
    if (r >= 8) eb(e, 0x45u);
    eb(e, 0x89u);
    eb(e, (uint8_t)(0xc0u | (r & 7u) << 3 | (r & 7u))); // mov r32, r32: those bits alone
}

void x86_window_chunk_load(X86Emit *e, unsigned r, int reverse) {
    if (slot(e) || reg(e)) {
        if (reg(e)) emit_mov(e, r, R15);
        else emit_slot_load(e, r);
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
    if (slot(e) || reg(e)) {
        x86_window_chunk_load(e, r, 0);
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
// register that waits below the red zone, and RSP from a slot there at last; a slot window's, RSP the
// base from its word first.
static void emit_set_rsp(X86Emit *e, unsigned r, int32_t disp) {
    if (slot(e)) { // mov rsp, gs:[window_slot]; lea rsp, [rsp + r + disp]
        emit_slot_load(e, RSP);
        emit_lea3(e, RSP, RSP, r, disp);
        return;
    }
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
    if (reg(e)) { // lea rsp, [r15 + r + disp]
        emit_lea3(e, RSP, R15, r, disp);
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
// absolute guest address it names, with the fixup of `held` (NULL: none set aside): X86_WINDOW_EMITTED,
// or, emitting nothing, X86_WINDOW_FAR for a guest address beyond a disp32, or X86_WINDOW_UNSUPPORTED
// for an instruction too long for the prefix.
static X86WindowResult emit_with_window(X86Emit *e, const unsigned char *bytes, const X86Decoded *d,
                                        uint64_t guest_next_rip, const Held *held) {
    if (!d->is_rip_rel) {
        if (d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED;
        emit_held_fixup(e, held, 0);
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
    emit_held_fixup(e, held, 0);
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

// Emits an instruction of a linear window with RSP substituted (bytes) and a memory operand, the
// guest's, with the fixup of `held`: X86_WINDOW_EMITTED, or X86_WINDOW_FAR when a RIP-relative
// operand beyond a disp32 was addressed through `far` (held's too, a register the instruction does
// not name), which the caller then makes what it was again; X86_WINDOW_UNSUPPORTED, with nothing
// emitted, where it cannot be.
static X86WindowResult emit_substituted(X86Emit *e, const unsigned char *bytes, const X86Decoded *d,
                                        uint64_t guest_next_rip, unsigned far, const Held *held) {
    X86WindowResult placed = emit_with_window(e, bytes, d, guest_next_rip, held);
    if (placed != X86_WINDOW_FAR) return placed;
    // d decodes the instruction as the guest has it; the borrowed register may need a REX bit
    // it does not have.
    X86Decoded sub;
    if (x86_decode_like(bytes, d->len, &sub, d) || sub.len != d->len) return X86_WINDOW_UNSUPPORTED;
    int32_t disp;
    memcpy(&disp, bytes + d->disp_pos, 4);
    emit_movabs(e, far, guest_next_rip + (uint64_t)(int64_t)disp);
    emit_held_fixup(e, held, 0);
    x86_emit_with_base(e, bytes, &sub, far);
    return X86_WINDOW_FAR;
}

// A chunked window's instruction that names RSP as a value in its reg field and memory in its r/m
// (`bytes` has `tmp` in RSP's place): tmp = the guest's RSP, the instruction with its memory operand
// as a chunked window's (x86_emit_chunked_operand), and RSP set from tmp after it (the same RSP where
// it only read it). tmp waits further below the red zone than the slots the memory operand's own
// registers take, or in a variant with words in X86_WINDOW_WORD_HOLD3, which neither the operand's
// (HOLD2) nor an enclosing renamed r15's (HOLD) takes.
enum { SLOT_DEEP0 = -200, SLOT_DEEP1 = -208, SLOT_DEEP2 = -216 };
static X86WindowResult emit_rsp_memory_chunked(X86Emit *e, const unsigned char *bytes, const X86Decoded *d,
                                               unsigned fields, unsigned tmp, uint64_t guest_next_rip) {
    if (fields != FIELD_REG) return X86_WINDOW_UNSUPPORTED;
    X86Decoded sub;
    if (x86_decode_like(bytes, d->len, &sub, d) || sub.len != d->len) return X86_WINDOW_UNSUPPORTED;
    Held held = {0};
    borrow(e, &held, tmp, SLOT_DEEP0, X86_WINDOW_WORD_HOLD3);
    x86_window_guest_rsp(e, tmp, 0);
    // Its fixups put tmp back as well.
    emit_hold(e, tmp, (X86RestoreKind)held.restore[0].kind, held.restore[0].disp);
    x86_emit_chunked_operand(e, bytes, &sub, guest_next_rip);
    emit_unhold(e);
    if (words(e)) {
        emit_set_rsp(e, tmp, 0);
        give_back(e, tmp, SLOT_DEEP0, X86_WINDOW_WORD_HOLD3, 0);
        return X86_WINDOW_EMITTED;
    }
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
    unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, wide); // it may address a far operand
    unsigned char bytes[MAX_INSN];
    memcpy(bytes, raw, d->len);
    substitute(bytes, d, fields, tmp);
    if (lea_from_rsp) {
        bytes[d->modrm_pos + 1] = (unsigned char)((d->sib & ~7u) | (tmp & 7u));
        if (d->has_rex) bytes[d->opcode_pos - 1] = (unsigned char)((bytes[d->opcode_pos - 1] & ~1u) | tmp >> 3);
    }
    int memory = guest_memory_operand(d);
    if (memory && by_delta(e)) return emit_rsp_memory_chunked(e, bytes, d, fields, tmp, guest_next_rip);
    if (words(e)) {
        // tmp = the guest's RSP, in its word's keeping, the instruction on it (with a fixup: it may
        // fault, a DIV, or a PUSH or POP on a stack that is gone), and RSP = its host address after
        // (but for PUSH, which moves RSP itself): no second register, no slot below RSP.
        Held held = {0};
        borrow(e, &held, tmp, SLOT0, X86_WINDOW_WORD_HOLD3);
        if (is_pop) { // pop rsp: RSP becomes the value at the top of the stack
            emit_held_fixup(e, &held, 0);
            emit_rsp_slot(e, 0x8bu, tmp, 0);
        } else {
            x86_window_guest_rsp(e, tmp, 0);
            emit_held_fixup(e, &held, 0);
            ebytes(e, bytes, d->len);
        }
        if (!is_push) emit_set_rsp(e, tmp, 0);
        give_back(e, tmp, SLOT0, X86_WINDOW_WORD_HOLD3, 0);
        return X86_WINDOW_EMITTED;
    }

    // PUSH and POP name RSP as a value only as a register (rsp_fields): they have no memory operand
    // but the stack.
    Held only_tmp = {0};
    hold_slot(&only_tmp, tmp, SLOT0);
    if (is_push) { // push the guest's RSP: RSP moves by itself
        emit_rsp_slot(e, 0x89u, tmp, SLOT0);
        x86_window_guest_rsp(e, tmp, 0);
        emit_held_fixup(e, &only_tmp, 0);
        ebytes(e, bytes, d->len);
        emit_rsp_slot(e, 0x8bu, tmp, SLOT0 + 8);
        return X86_WINDOW_EMITTED;
    }
    emit_rsp_slot(e, 0x89u, tmp, SLOT0);
    emit_rsp_slot(e, 0x89u, tmp2, SLOT1);
    if (is_pop) { // pop rsp: RSP becomes the value at the top of the stack
        emit_held_fixup(e, &only_tmp, 0);
        emit_rsp_slot(e, 0x8bu, tmp, 0);
    }
    if (chunked(e)) {
        if (!is_pop) { // (one that faults, a DIV, with tmp back: tmp2 is as it was)
            x86_window_guest_rsp(e, tmp, 0);
            emit_held_fixup(e, &only_tmp, 0);
            ebytes(e, bytes, d->len);
        }
        // RSP = the host address of tmp.
        emit_mov(e, tmp2, tmp);
        x86_window_chunk_delta(e, tmp2, 0);
        emit_lea3(e, tmp2, tmp2, tmp, 0);
    } else {
        emit_rdgsbase(e, tmp2);
        emit_not(e, tmp2);
        if (!is_pop) {
            emit_lea3(e, tmp, RSP, tmp2, 1);
            Held both = {0};
            hold_slot(&both, tmp, SLOT0);
            hold_slot(&both, tmp2, SLOT1);
            X86WindowResult placed = X86_WINDOW_EMITTED;
            if (memory) placed = emit_substituted(e, bytes, d, guest_next_rip, tmp2, &both);
            else emit_held_fixup(e, &both, 0), ebytes(e, bytes, d->len); // (one that faults, a DIV)
            if (placed == X86_WINDOW_UNSUPPORTED) return placed;
            if (placed == X86_WINDOW_FAR) { // tmp2 addressed the operand: ~base again
                emit_rdgsbase(e, tmp2);
                emit_not(e, tmp2);
            }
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
// them stays in the piece the host has in one place (arch/window.h). The table's load gets the
// fixup of what is held by then (`held`, which the move adds to). The delta's register waits at
// `slot` or in `word` (borrow).
static void emit_to_host_kept(X86Emit *e, unsigned reg, unsigned delta, int32_t slot, int32_t word, Held *held) {
    borrow(e, held, delta, slot, word);
    emit_mov(e, delta, reg);
    x86_window_chunk_index(e, delta);
    emit_held_fixup(e, held, 0);
    x86_window_chunk_load(e, delta, 0);
    emit_lea3(e, reg, reg, delta, 0);
    hold_converted(held, reg, delta);
}
static void emit_back_kept(X86Emit *e, unsigned reg, unsigned delta, int32_t slot, int32_t word) {
    emit_not(e, delta);
    emit_lea3(e, reg, reg, delta, 1);
    give_back(e, delta, slot, word, 0);
}

static X86WindowResult emit_string(X86Emit *e, const unsigned char *raw, const X86Decoded *d, int rdi, int rsi) {
    if (d->has_67 || d->len + 1 > MAX_INSN) return X86_WINDOW_UNSUPPORTED; // ESI and EDI: not placed
    Held held = {0};
    if (chunked(e)) {
        if (rdi) emit_to_host_kept(e, RDI, R11, SLOT0, X86_WINDOW_WORD_HOLD, &held);
        if (rsi) emit_to_host_kept(e, 6, 10, SLOT1, X86_WINDOW_WORD_HOLD2, &held);
        emit_held_fixup(e, &held, 0);
        ebytes(e, raw, d->len);
        if (rsi) emit_back_kept(e, 6, 10, SLOT1, X86_WINDOW_WORD_HOLD2);
        if (rdi) emit_back_kept(e, RDI, R11, SLOT0, X86_WINDOW_WORD_HOLD);
        return X86_WINDOW_EMITTED;
    }
    if (reg(e)) {
        // RDI and RSI host addresses, by r15, while it runs: back by ~r15 + 1, r15 again after.
        if (rdi) emit_lea3(e, RDI, RDI, R15, 0), hold_at(&held, held.count, RDI, X86_RESTORE_UNBASE, 0);
        if (rsi) emit_lea3(e, 6, 6, R15, 0), hold_at(&held, held.count, 6, X86_RESTORE_UNBASE, 0);
        emit_held_fixup(e, &held, 0);
        ebytes(e, raw, d->len);
        emit_not(e, R15);
        if (rdi) emit_lea3(e, RDI, RDI, R15, 1);
        if (rsi) emit_lea3(e, 6, 6, R15, 1);
        emit_not(e, R15);
        return X86_WINDOW_EMITTED;
    }
    if (rdi) {
        emit_rsp_slot(e, 0x89u, R11, SLOT0);
        emit_rdgsbase(e, R11);
        emit_lea3(e, RDI, RDI, R11, 0);
        hold_slot(&held, R11, SLOT0);
        hold_converted(&held, RDI, R11);
    }
    // A REP instruction that faults partway through has moved RDI, RSI and RCX by what it did:
    // RDI less the base is where it got to.
    emit_held_fixup(e, &held, 0);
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
// the frame; RSP lowered by size. Touches no flags, as ENTER. Each push and load gets the fixup of
// the borrowed registers, with RSP as far below the guest's as the pushes have taken it.
static X86WindowResult emit_enter(X86Emit *e, const unsigned char *raw, const X86Decoded *d) {
    if (d->has_66) return X86_WINDOW_UNSUPPORTED; // 16-bit frames: not placed
    uint16_t size;
    memcpy(&size, raw + d->imm_pos, 2);
    unsigned level = raw[d->imm_pos + 2] & 31u;
    unsigned tmp = R11;
    int nested = by_delta(e) && level > 1; // r10 = the chunk's delta of RBP, the frame pointers' address
    Held held = {0};
    borrow(e, &held, tmp, SLOT_ENTER, X86_WINDOW_WORD_HOLD);
    if (nested) borrow(e, &held, 10, SLOT_ENTER - 8, X86_WINDOW_WORD_HOLD2);
    emit_held_fixup(e, &held, 0);
    eb(e, 0x55u);                       // push rbp
    int32_t pushed = 8;
    x86_window_guest_rsp(e, tmp, 0);    // the frame
    if (nested) {
        emit_mov(e, 10, 5);
        x86_window_chunk_index(e, 10);
        emit_held_fixup(e, &held, pushed);
        x86_window_chunk_load(e, 10, 0);
    }
    for (unsigned i = 1; i < level; ++i, pushed += 8) {
        emit_held_fixup(e, &held, pushed);
        if (nested) { eb(e, 0x42u); eb(e, 0xffu); eb(e, 0xb4u); eb(e, 0x15u); } // push qword [rbp + r10 - 8 * i]
        else { eb(e, 0x65u); eb(e, 0xffu); eb(e, 0xb5u); } // push qword gs:[rbp - 8 * i]
        eu32(e, (uint32_t)(-8 * (int32_t)i));
    }
    if (level) { // push r11
        emit_held_fixup(e, &held, pushed);
        eb(e, 0x41u); eb(e, 0x53u);
        pushed += 8;
    }
    eb(e, 0x4cu); eb(e, 0x89u); eb(e, 0xddu); // mov rbp, r11
    if (size) emit_rsp_slot(e, 0x8du, RSP, -(int32_t)size);
    give_back(e, tmp, SLOT_ENTER, X86_WINDOW_WORD_HOLD, -(pushed + size));
    if (nested) give_back(e, 10, SLOT_ENTER - 8, X86_WINDOW_WORD_HOLD2, -(pushed + size));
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
        Held held = {0};
        emit_to_host_kept(e, 3, R11, SLOT0, X86_WINDOW_WORD_HOLD, &held);
        emit_held_fixup(e, &held, 0);
        ebytes(e, raw, d->len);
        emit_back_kept(e, 3, R11, SLOT0, X86_WINDOW_WORD_HOLD);
        return X86_WINDOW_EMITTED;
    }
    if (masked) {
        Held held = {0};
        emit_to_host_kept(e, RDI, R11, SLOT0, X86_WINDOW_WORD_HOLD, &held);
        emit_held_fixup(e, &held, 0);
        ebytes(e, raw, d->len);
        emit_back_kept(e, RDI, R11, SLOT0, X86_WINDOW_WORD_HOLD);
        return X86_WINDOW_EMITTED;
    }
    if (d->has_vex || d->map != 0 || d->opcode < 0xa0u || d->opcode > 0xa3u) return X86_WINDOW_PLAIN;
    if (d->has_67 || d->has_fs || d->has_gs) return X86_WINDOW_UNSUPPORTED;
    uint64_t address;
    memcpy(&address, raw + d->imm_pos, 8);
    if ((uint64_t)(int64_t)(int32_t)address != address) return X86_WINDOW_UNSUPPORTED;
    // mov r11, the delta; then the move with [r11 + disp32] for its operand: 8A, 8B (loads), 88, 89.
    Held held = {0};
    borrow(e, &held, R11, SLOT0, X86_WINDOW_WORD_HOLD);
    emit_held_fixup(e, &held, 0); // the table's guard, for an address past the guest's
    x86_window_chunk_entry(e, R11, address);
    emit_held_fixup(e, &held, 0);
    if (d->has_66) eb(e, 0x66u);
    eb(e, (uint8_t)(0x41u | (d->ext & 8u))); // REX.B for r11, REX.W as the instruction has it
    static const uint8_t moves[4] = {0x8au, 0x8bu, 0x88u, 0x89u};
    eb(e, moves[d->opcode - 0xa0u]);
    eb(e, 0x83u); // mod 10, reg rax, rm r11
    eu32(e, (uint32_t)address);
    give_back(e, R11, SLOT0, X86_WINDOW_WORD_HOLD, 0);
    return X86_WINDOW_EMITTED;
}

// ---- LEAVE ---------------------------------------------------------------------------------------

// mov r, [base + disp32]
static void emit_load_based(X86Emit *e, unsigned r, unsigned base, int32_t disp) {
    rex_w(e, r, 0, base);
    eb(e, 0x8bu);
    eb(e, (uint8_t)(0x80u | (r & 7u) << 3 | (base & 7u)));
    if ((base & 7u) == RSP) eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
}

// LEAVE: RSP = the host address of RBP, then pop rbp. The pop reads [rbp], which may fault once RSP
// is no longer the guest's: r11 keeps the guest's RSP (a host address) meanwhile, for the fixup,
// and finds the slot it waits in after. In 64-bit code RSP takes all of RBP whatever the operand
// size, which only sizes the pop.
// A variant with words reads [rbp] first, into r11 (its value in its word), while RSP is still the
// guest's: a fault there needs only r11 back. Then RSP = the host address of RBP + the pop's size,
// and RBP (or BP) = r11.
static X86WindowResult emit_leave(X86Emit *e, const X86Decoded *d) {
    Held held = {0};
    if (words(e)) {
        borrow(e, &held, R11, SLOT0, X86_WINDOW_WORD_HOLD);
        unsigned base = R15;
        if (slot(e)) emit_slot_load(e, R11), base = R11;
        emit_held_fixup(e, &held, 0);
        // mov r11, [base + rbp] (mov r11w with 66)
        if (d->has_66) eb(e, 0x66u);
        eb(e, (uint8_t)((d->has_66 ? 0x44u : 0x4cu) | base >> 3)); // REX.R for r11, REX.B for the base
        eb(e, 0x8bu);
        eb(e, (uint8_t)(0x04u | (R11 & 7u) << 3));
        eb(e, (uint8_t)(5u << 3 | (base & 7u)));
        emit_set_rsp(e, 5, d->has_66 ? 2 : 8);
        if (d->has_66) { eb(e, 0x66u); eb(e, 0x44u); eb(e, 0x89u); eb(e, 0xddu); } // mov bp, r11w
        else emit_mov(e, 5, R11);
        give_back(e, R11, SLOT0, X86_WINDOW_WORD_HOLD, 0);
        return X86_WINDOW_EMITTED;
    }
    emit_rsp_slot(e, 0x89u, R11, SLOT0);
    hold_slot(&held, R11, SLOT0);
    if (chunked(e)) {
        // r10 = RBP's chunk's delta, then RSP = RBP + r10.
        emit_rsp_slot(e, 0x89u, 10, SLOT1);
        hold_slot(&held, 10, SLOT1);
        emit_mov(e, R11, RSP);
        emit_mov(e, 10, 5);
        x86_window_chunk_index(e, 10);
        emit_held_fixup(e, &held, 0);
        x86_window_chunk_load(e, 10, 0);
        emit_lea3(e, RSP, 5, 10, 0);
    } else {
        emit_mov(e, R11, RSP);
        emit_set_rsp(e, 5, 0);
    }
    hold_rsp_in(&held, R11);
    emit_held_fixup(e, &held, 0);
    if (d->has_66) eb(e, 0x66u); // pop bp
    eb(e, 0x5du);
    if (chunked(e)) emit_load_based(e, 10, R11, SLOT1);
    emit_load_based(e, R11, R11, SLOT0);
    return X86_WINDOW_EMITTED;
}

// ---- X86_WINDOW_REG: r15 -------------------------------------------------------------------------

void x86_window_word(X86Emit *e, int store, unsigned r, int32_t word) {
    eb(e, 0x65u); // mov r, gs:[window_slot + word] / mov gs:[window_slot + word], r
    rex_w(e, r, 0, 0);
    eb(e, store ? 0x89u : 0x8bu);
    eb(e, (uint8_t)(0x04u | (r & 7u) << 3));
    eb(e, 0x25u);
    eu32(e, (uint32_t)(e->window_slot + word));
}

enum { FIELD_VVVV = 8, FIELD_BASE = 16, FIELD_INDEX = 32 };

// The fields of any instruction that name general registers (gpr_fields has those of the ones
// that may name RSP as a value): ModRM's reg, its r/m where it names a register, VEX's vvvv, and
// the register in the opcode's low bits. A field another instruction has names a vector, mask, x87,
// segment, control or debug register, or nothing. A memory operand's base and index are general
// registers but for a gather's or scatter's vector index (VSIB), and are not counted here.
static unsigned all_gpr_fields(const X86Decoded *d) {
    uint8_t op = d->opcode;
    unsigned pp = d->pp;
    int mod3 = d->has_modrm && (d->modrm >> 6) == 3;
    if (!d->has_vex) {
        if (d->map == 0) {
            if (op == 0x8cu || op == 0x8eu) return FIELD_RM; // MOV r/m, Sreg and Sreg, r/m
            if ((op >= 0xb0u && op <= 0xb7u) || op == 0x90u) return FIELD_OPCODE; // MOV r8, imm8; XCHG r8, rax
            if (op >= 0xd8u && op <= 0xdfu) return 0;                              // x87: ST(i)
            return gpr_fields(d);
        }
        if (d->map == 1) {
            unsigned fields = gpr_fields(d);
            if (fields) return fields;
            switch (op) {
            case 0x01: return d->has_modrm && (((d->modrm >> 3) & 7u) == 4u || ((d->modrm >> 3) & 7u) == 6u) ? FIELD_RM : 0;
            case 0x00: case 0x0du: case 0x18u: case 0x19u: case 0x1au: case 0x1bu: case 0x1cu:
            case 0x1du: case 0x1eu: case 0x1fu: case 0x20u: case 0x21u: case 0x22u: case 0x23u: case 0xc7u:
                return FIELD_RM;
            case 0x02: case 0x03: case 0xb9u: case 0xffu: return FIELD_REG | FIELD_RM;
            case 0x2au: return pp == X86_PP_F3 || pp == X86_PP_F2 ? FIELD_RM : 0;  // CVTSI2SS/SD
            case 0x2cu: case 0x2du: return pp == X86_PP_F3 || pp == X86_PP_F2 ? FIELD_REG : 0; // CVT(T)SS/SD2SI
            case 0x50u: case 0xc5u: case 0xd7u: case 0xb2u: case 0xb4u: case 0xb5u: case 0xc3u: return FIELD_REG;
            case 0x6eu: case 0xc4u: return FIELD_RM;                                  // MOVD/Q to a vector; PINSRW
            case 0x7eu: return pp == X86_PP_F3 ? 0 : FIELD_RM;                        // MOVD/Q from one; MOVQ xmm
            case 0x78u: case 0x79u: return pp == X86_PP_NONE ? FIELD_REG | FIELD_RM : 0; // VMREAD, VMWRITE
            case 0xaeu: return mod3 && pp != X86_PP_NONE ? FIELD_RM : 0;              // RDFSBASE .. UMWAIT
            default: return 0;
            }
        }
        if (d->map == 2) {
            if (op == 0xf0u || op == 0xf1u || op == 0xf6u) return FIELD_REG | FIELD_RM; // MOVBE, CRC32, ADCX, ADOX
            if (op == 0xf8u || op == 0xf9u || op == 0xfcu || (op >= 0x80u && op <= 0x82u)) return FIELD_REG;
            return 0;
        }
        if (d->map == 3) return op == 0x14u || op == 0x15u || op == 0x16u || op == 0x17u || op == 0x20u || op == 0x22u ? FIELD_RM : 0;
        return 0;
    }
    if (d->map == 1) {
        switch (op) {
        case 0x50u: case 0xc5u: case 0xd7u: case 0x93u: return FIELD_REG; // VMOVMSKPS, VPEXTRW, VPMOVMSKB, KMOV r, k
        case 0xc4u: case 0x6eu: case 0x92u: return FIELD_RM;              // VPINSRW, VMOVD/Q, KMOV k, r
        case 0x7eu: return pp == X86_PP_F3 ? 0 : FIELD_RM;
        case 0x2au: case 0x7bu: return pp == X86_PP_F3 || pp == X86_PP_F2 ? FIELD_RM : 0; // VCVT(U)SI2SS/SD
        case 0x2cu: case 0x2du: case 0x78u: case 0x79u: return pp == X86_PP_F3 || pp == X86_PP_F2 ? FIELD_REG : 0;
        default: return 0;
        }
    }
    if (d->map == 2) {
        if (d->has_vex == 4) return op >= 0x7au && op <= 0x7cu ? FIELD_RM : 0; // VPBROADCASTB/W/D/Q from a GPR
        if (op == 0xf2u || op == 0xf5u || op == 0xf6u || op == 0xf7u) return FIELD_REG | FIELD_RM | FIELD_VVVV; // BMI
        if (op == 0xf3u) return FIELD_RM | FIELD_VVVV;                                                        // BLSR ..
        return 0;
    }
    if (d->map == 3) {
        if (op == 0xf0u) return FIELD_REG | FIELD_RM; // RORX
        return op == 0x14u || op == 0x15u || op == 0x16u || op == 0x17u || op == 0x20u || op == 0x22u ? FIELD_RM : 0;
    }
    if (d->map == 9) return op == 0x01u || op == 0x02u || op == 0x12u ? FIELD_RM | FIELD_VVVV : 0; // TBM, LWP
    if (d->map == 10) return op == 0x10u ? FIELD_REG | FIELD_RM : op == 0x12u ? FIELD_RM | FIELD_VVVV : 0; // BEXTR, LWP
    return 0;
}

static int vsib(const X86Decoded *d) {
    if (!d->has_vex || d->map != 2 || !d->has_sib) return 0;
    uint8_t op = d->opcode;
    return (op >= 0x90u && op <= 0x93u) || (op >= 0xa0u && op <= 0xa3u) || op == 0xc6u || op == 0xc7u;
}

// The fields of the instruction that name r15 as a general register.
static unsigned r15_fields(const X86Decoded *d) {
    unsigned fields = all_gpr_fields(d), r15 = 0;
    if ((fields & FIELD_REG) && d->has_modrm && modrm_reg(d) == R15) r15 |= FIELD_REG;
    if ((fields & FIELD_RM) && is_register_rm(d) && rm_reg(d) == R15) r15 |= FIELD_RM;
    if ((fields & FIELD_OPCODE) && opcode_reg(d) == R15) r15 |= FIELD_OPCODE;
    if ((fields & FIELD_VVVV) && d->vvvv == R15) r15 |= FIELD_VVVV;
    if (d->has_modrm && (d->modrm >> 6) != 3 && !d->is_rip_rel) {
        if (mem_base(d) == R15) r15 |= FIELD_BASE;
        if (d->has_sib && !vsib(d) && ((((d->sib >> 3) & 7u) | (d->ext & 2u) << 2)) == R15) r15 |= FIELD_INDEX;
    }
    return r15;
}

// Whether the instruction leaves a register it names in `fields` alone (it only reads it): the common
// ones that do, from the fields their operands take; anything else may write it.
static int reads_only(const X86Decoded *d, unsigned fields) {
    if (!(fields & (FIELD_REG | FIELD_RM | FIELD_OPCODE | FIELD_VVVV))) return 1; // only addresses with it
    if (d->has_vex) return 0;
    uint8_t op = d->opcode;
    unsigned digit = d->has_modrm ? (d->modrm >> 3) & 7u : 0;
    if (d->map == 0) {
        if (fields == FIELD_REG && ((op < 0x40u && (op & 7u) < 2u) || op == 0x84u || op == 0x85u || op == 0x88u ||
                                    op == 0x89u))
            return 1; // ALU r/m, r; TEST; MOV r/m, r
        if (fields == FIELD_RM && ((op < 0x40u && ((op & 7u) == 2u || (op & 7u) == 3u)) || (op >= 0x38u && op <= 0x3bu) ||
                                   op == 0x84u || op == 0x85u || op == 0x8au || op == 0x8bu || op == 0x63u ||
                                   op == 0x69u || op == 0x6bu || ((op >= 0x80u && op <= 0x83u) && digit == 7u) ||
                                   ((op == 0xf6u || op == 0xf7u) && digit <= 1u) || (op == 0xffu && digit == 6u)))
            return 1; // ALU r, r/m; CMP; TEST; MOV r, r/m; MOVSXD; IMUL r, r/m, imm; PUSH r/m
        if (fields == FIELD_OPCODE && op >= 0x50u && op <= 0x57u) return 1; // PUSH
        return 0;
    }
    if (d->map == 1) {
        if (fields == FIELD_REG && (op == 0xa3u || op == 0xabu || op == 0xb3u || op == 0xbbu || op == 0xa4u ||
                                    op == 0xa5u || op == 0xacu || op == 0xadu || op == 0xb0u || op == 0xb1u ||
                                    op == 0xc3u))
            return 1; // BT*, SHLD, SHRD, CMPXCHG r/m, r; MOVNTI
        if (fields == FIELD_RM && (op == 0xafu || (op >= 0x40u && op <= 0x4fu) || op == 0xb6u || op == 0xb7u ||
                                   op == 0xbeu || op == 0xbfu || op == 0xbcu || op == 0xbdu || op == 0xb8u ||
                                   op == 0xa3u || (op == 0xbau && digit == 4u) || op == 0x6eu || op == 0x2au))
            return 1; // IMUL, CMOVcc, MOVZX, MOVSX, BSF, BSR, POPCNT, BT; MOVD/Q to a vector; CVTSI2SS/SD
        return 0;
    }
    return 0;
}

// The register a renamed r15 takes: r8 to r11 or r14, whose numbers share r15's high bit (no prefix
// changes) and none of which an instruction uses implicitly; not r12 or r13, whose low bits mean
// "a SIB" and "no base" as an operand's base. One of those the instruction does not name.
static unsigned r15_stand_in(const X86Decoded *d) {
    static const unsigned candidates[] = {11, 10, 9, 8, 14};
    uint32_t avoid = named_gprs(d);
    unsigned fields = all_gpr_fields(d);
    if ((fields & FIELD_OPCODE) && !d->has_modrm) avoid |= 1u << opcode_reg(d);
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; ++i)
        if (!(avoid & 1u << candidates[i])) return candidates[i];
    return 11; // (never: an instruction names at most four registers)
}

// Whether the instruction sets r15 in `fields` whole, whatever it held: then it need not be loaded
// first.
static int overwrites(const X86Decoded *d, unsigned fields) {
    if (d->has_vex || d->has_66) return 0;
    uint8_t op = d->opcode;
    if (d->map == 0 && fields == FIELD_REG)
        return op == 0x8bu || op == 0x8du || op == 0x63u || op == 0x69u || op == 0x6bu;
    if (d->map == 0 && fields == FIELD_OPCODE) return (op >= 0xb8u && op <= 0xbfu) || (op >= 0x58u && op <= 0x5fu);
    if (d->map == 0 && fields == FIELD_RM) return op == 0xc7u && ((d->modrm >> 3) & 7u) == 0u;
    return d->map == 1 && fields == FIELD_REG && (op == 0xb6u || op == 0xb7u || op == 0xbeu || op == 0xbfu);
}

// X86_R15_MEMORY: whether the legacy instruction, with r15 a register in its r/m, has a memory form
// that does the same to its operand, and whether that writes it (`writes`), as an operand of
// `bits` bits (8: a byte; 0: whatever it writes keeps the rest of the register).
static int memory_form(const X86Decoded *d, int *writes, unsigned *bits) {
    uint8_t op = d->opcode;
    unsigned digit = (d->modrm >> 3) & 7u;
    unsigned size = (d->ext & 8u) ? 64u : d->has_66 ? 16u : 32u;
    *writes = 0;
    *bits = size;
    if (d->map == 0) {
        if (op < 0x40u && (op & 7u) < 4u) {
            *writes = (op & 7u) < 2u && op != 0x38u && op != 0x39u;
            if (!(op & 1u)) *bits = 8;
            return 1;
        }
        if (op == 0x63u || op == 0x69u || op == 0x6bu || op == 0x8au || op == 0x8bu) return 1;
        if (op == 0x84u || op == 0x85u) return *bits = op == 0x84u ? 8 : size, 1;
        if (op >= 0x80u && op <= 0x83u) return *writes = digit != 7u, *bits = op == 0x81u || op == 0x83u ? size : 8, 1;
        if (op == 0x88u || op == 0x89u) return *writes = 1, *bits = op == 0x88u ? 8 : size, 1;
        if (op == 0x8fu && digit == 0u) return *writes = 1, *bits = 64, 1;
        if (op == 0xc0u || op == 0xc1u || (op >= 0xd0u && op <= 0xd3u))
            return *writes = 1, *bits = op == 0xc0u || op == 0xd0u || op == 0xd2u ? 8 : size, 1;
        if ((op == 0xc6u || op == 0xc7u) && digit == 0u) return *writes = 1, *bits = op == 0xc6u ? 8 : size, 1;
        if (op == 0xf6u || op == 0xf7u) return *writes = digit == 2u || digit == 3u, *bits = op == 0xf6u ? 8 : size, 1;
        if ((op == 0xfeu || op == 0xffu) && (digit <= 1u || (op == 0xffu && digit == 6u)))
            return *writes = digit <= 1u, *bits = op == 0xfeu ? 8 : size, 1;
        return 0;
    }
    if (d->map == 1) {
        if ((op >= 0x40u && op <= 0x4fu) || op == 0xafu || op == 0xb6u || op == 0xb7u || op == 0xbeu || op == 0xbfu ||
            op == 0xbcu || op == 0xbdu || op == 0xb8u || op == 0xc4u)
            return 1;
        if (op >= 0x90u && op <= 0x9fu) return *writes = 1, *bits = 8, 1;
        if (op == 0xa4u || op == 0xa5u || op == 0xacu || op == 0xadu || op == 0xc1u) return *writes = 1, 1;
        if (op == 0xc0u) return *writes = 1, *bits = 8, 1;
        if (op == 0xbau && digit >= 4u) return *writes = digit != 4u, 1;
        if (op == 0x6eu) return d->pp == X86_PP_NONE || d->pp == X86_PP_66;
        if (op == 0x7eu) return d->pp != X86_PP_F3 && (*writes = 1, *bits = (d->ext & 8u) ? 64 : 32, 1);
        if (op == 0x2au) return d->pp == X86_PP_F3 || d->pp == X86_PP_F2;
        return 0;
    }
    if (d->map == 3) {
        if (op == 0x20u || op == 0x22u) return 1;
        if (op == 0x16u) return *writes = 1, *bits = (d->ext & 8u) ? 64 : 32, 1; // (66 is its mandatory prefix)
    }
    return 0;
}

// The instruction with gs:[window_slot + X86_WINDOW_WORD_R15] (disp) in place of r15 in `fields`
// (X86_R15_MEMORY), into plan->bytes: 0 when it has no such form.
static int r15_as_memory(const unsigned char *raw, const X86Decoded *d, unsigned fields, int32_t disp,
                         X86R15Plan *plan) {
    if (d->has_vex || d->has_fs || d->has_gs || d->has_67 || rsp_fields(d)) return 0;
    unsigned char *out = plan->bytes;
    size_t n = 0;
    out[n++] = 0x65u;
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u && raw[i] != 0x65u && x86_is_legacy_prefix(raw[i])) out[n++] = raw[i];
    unsigned reg, writes, bits;
    uint8_t opcode = d->opcode;
    if (fields == FIELD_OPCODE && d->map == 0 && !d->has_66 && (opcode == 0x57u || opcode == 0x5fu)) {
        // push r15, pop r15: push and pop their word
        out[n++] = opcode == 0x57u ? 0xffu : 0x8fu;
        reg = opcode == 0x57u ? 6u : 0u;
        writes = opcode == 0x5fu, bits = 64;
    } else if (fields == FIELD_RM && is_register_rm(d)) {
        int w;
        if (!memory_form(d, &w, &bits)) return 0;
        writes = (unsigned)w;
        out[n++] = (unsigned char)(d->rex & ~3u); // no X and B: the SIB names no base and no index
        for (size_t i = d->opcode_pos; i < d->modrm_pos; ++i) out[n++] = raw[i];
        reg = modrm_reg(d);
    } else if (fields == FIELD_REG && is_register_rm(d) && d->map == 0 &&
               ((opcode < 0x40u && (opcode & 7u) < 4u) || (opcode >= 0x84u && opcode <= 0x85u) ||
                (opcode >= 0x88u && opcode <= 0x8bu))) {
        // r15 its reg: the form with the operands the other way, r15 its r/m.
        if (opcode != 0x84u && opcode != 0x85u) opcode ^= 2u;
        unsigned rm = rm_reg(d);
        out[n++] = (unsigned char)((d->rex & 8u) | 0x40u | (rm >> 3) << 2);
        out[n++] = opcode;
        reg = rm;
        writes = !(opcode & 2u) && opcode != 0x38u && opcode != 0x39u && opcode != 0x84u && opcode != 0x85u;
        bits = (opcode & 1u) ? ((d->ext & 8u) ? 64u : d->has_66 ? 16u : 32u) : 8u;
    } else {
        return 0;
    }
    out[n++] = (unsigned char)((reg & 7u) << 3 | 4u); // [disp32], through a SIB with neither base nor index
    out[n++] = 0x25u;
    memcpy(out + n, &disp, 4);
    n += 4;
    for (size_t i = 0; i < d->imm_size; ++i) out[n++] = raw[d->imm_pos + i];
    if (n > MAX_INSN) return 0;
    plan->length = n;
    plan->writes = (int)writes;
    plan->zero_high = writes && bits == 32; // a register's 32-bit result clears its high half
    plan->how = X86_R15_MEMORY;
    return 1;
}

void x86_window_r15_plan(const X86Emit *e, const unsigned char *raw, const X86Decoded *d, X86R15Plan *plan) {
    unsigned fields = r15_fields(d);
    plan->how = X86_R15_NONE;
    plan->base_only = 0;
    if (!fields) return;
    if (r15_as_memory(raw, d, fields, e->window_slot + X86_WINDOW_WORD_R15, plan)) return;
    plan->writes = !reads_only(d, fields);
    plan->loads = !overwrites(d, fields);
    // No memory operand of the guest's (LEA, the hints and RSP's are none), and RSP not a value: the
    // guest's r15 in r15 for the instruction, which goes as it is.
    int lea_from_rsp = !d->has_vex && d->map == 0 && d->opcode == 0x8du && mem_base(d) == RSP;
    if (!(d->has_fs || d->has_gs) && !guest_memory_operand(d) && !rsp_fields(d) && !lea_from_rsp) {
        plan->how = X86_R15_DIRECT;
        return;
    }
    unsigned tmp = r15_stand_in(d);
    memcpy(plan->bytes, raw, d->len);
    unsigned char *b = plan->bytes;
    if (fields & FIELD_REG) b[d->modrm_pos] = (unsigned char)((b[d->modrm_pos] & ~0x38u) | (tmp & 7u) << 3);
    if (fields & (FIELD_RM | FIELD_BASE)) {
        if (d->has_sib && !(fields & FIELD_RM)) b[d->modrm_pos + 1] = (unsigned char)((b[d->modrm_pos + 1] & ~7u) | (tmp & 7u));
        else b[d->modrm_pos] = (unsigned char)((b[d->modrm_pos] & ~7u) | (tmp & 7u));
    }
    if (fields & FIELD_INDEX) b[d->modrm_pos + 1] = (unsigned char)((b[d->modrm_pos + 1] & ~0x38u) | (tmp & 7u) << 3);
    if (fields & FIELD_OPCODE) {
        size_t at = d->opcode_pos + (d->map == 1 ? 1 : 0);
        b[at] = (unsigned char)((b[at] & ~7u) | (tmp & 7u));
    }
    if (fields & FIELD_VVVV) {
        size_t at = d->prefix_end + (d->has_vex == 2 ? 1 : 2); // VEX's byte 1, or byte 2 of the others
        b[at] = (unsigned char)((b[at] & ~0x78u) | ((~tmp & 15u) << 3));
    }
    if (x86_decode_like(b, d->len, &plan->decoded, d) || plan->decoded.len != d->len) return; // (never)
    // r15 in the address alone (not an EVEX one with a disp8, which a LEA would not scale).
    plan->base_only = !(fields & ~(unsigned)(FIELD_BASE | FIELD_INDEX)) && !d->has_fs && !d->has_gs &&
                      guest_memory_operand(d) && !rsp_fields(d) && !vsib(d) && !(d->has_vex == 4 && d->disp_size == 1);
    plan->tmp = tmp;
    plan->how = X86_R15_RENAMED;
}

// ---- X86_WINDOW_REG: memory operands --------------------------------------------------------------

// Whether adding a REX prefix to the instruction, which has none, would change it: a byte register
// in its reg field, where 4 to 7 are AH to BH without one and SPL to DIL with one.
static int rex_changes(const X86Decoded *d) {
    if (d->has_rex || d->has_vex || (modrm_reg(d) & 7u) < 4u) return 0;
    uint8_t op = d->opcode;
    if (d->map == 0) return (op < 0x40u && (op & 7u) < 4u && !(op & 1u)) || op == 0x84u || op == 0x86u || op == 0x88u || op == 0x8au;
    return d->map == 1 && (op == 0xb0u || op == 0xc0u);
}

int x86_window_emit_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned base, int index,
                            unsigned scale, int disp_mode, int32_t disp) {
    unsigned char out[MAX_INSN + 8]; // a REX, a SIB and VEX's third byte more at most
    size_t n = 0;
    unsigned x = index >= 0 ? (unsigned)index >> 3 : 0, b = base >> 3;
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u && raw[i] != 0x65u && raw[i] != 0x67u && x86_is_legacy_prefix(raw[i])) out[n++] = raw[i];
    const unsigned char *lead = raw + d->prefix_end;
    if (d->has_vex == 2) {
        if (x || b) { // the three-byte form, which has X and B
            out[n++] = 0xc4u;
            out[n++] = (unsigned char)((lead[1] & 0x80u) | (!x) << 6 | (!b) << 5 | 0x01u);
            out[n++] = (unsigned char)(lead[1] & 0x7fu); // W 0, vvvv, L, pp
        } else {
            out[n++] = lead[0], out[n++] = lead[1];
        }
    } else if (d->has_vex) {
        out[n++] = lead[0];
        out[n++] = (unsigned char)((lead[1] & ~0x60u) | (!x) << 6 | (!b) << 5);
        for (size_t i = 2; i < (d->has_vex == 4 ? 4u : 3u); ++i) out[n++] = lead[i];
    } else if (d->has_rex) {
        out[n++] = (unsigned char)((d->rex & ~3u) | x << 1 | b);
    } else if (x || b) {
        if (rex_changes(d)) return 0;
        out[n++] = (unsigned char)(0x40u | x << 1 | b);
    }
    for (size_t i = d->opcode_pos; i < d->modrm_pos; ++i) out[n++] = raw[i];
    unsigned mod, size;
    if (disp_mode == X86_OPERAND_KEEP) {
        size = d->disp_size;
        mod = size == 0 ? 0u : size == 1 ? 1u : 2u;
    } else if (disp_mode == X86_OPERAND_DISP32) {
        size = 4, mod = 2;
    } else {
        size = 0, mod = 0;
    }
    int zero_disp8 = mod == 0 && (base & 7u) == 5u; // rbp and r13 as a base need a displacement
    if (zero_disp8) mod = 1;
    unsigned regbits = d->modrm & 0x38u;
    if (index < 0 && (base & 7u) != 4u) {
        out[n++] = (unsigned char)(mod << 6 | regbits | (base & 7u));
    } else {
        out[n++] = (unsigned char)(mod << 6 | regbits | 4u);
        out[n++] = (unsigned char)(scale << 6 | (index < 0 ? 4u : (unsigned)index & 7u) << 3 | (base & 7u));
    }
    if (zero_disp8) {
        out[n++] = 0;
    } else if (disp_mode == X86_OPERAND_KEEP) {
        for (size_t i = 0; i < size; ++i) out[n++] = raw[d->disp_pos + i];
    } else if (size) {
        memcpy(out + n, &disp, 4);
        n += 4;
    }
    for (size_t i = 0; i < d->imm_size; ++i) out[n++] = raw[d->imm_pos + i];
    if (n > MAX_INSN) return 0;
    ebytes(e, out, n);
    return 1;
}

// ---- The instructions ----------------------------------------------------------------------------

X86WindowResult x86_window_emit(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    if (!d->has_vex && d->map == 0 && d->opcode == 0xc9u) { // leave: mov rsp, rbp; pop rbp
        for (size_t i = 0; i < d->prefix_end; ++i)
            if (raw[i] == 0xf0u) return X86_WINDOW_PLAIN; // LOCK: #UD, as the CPU raises it (the others do nothing)
        return emit_leave(e, d);
    }
    if (!d->has_vex && d->map == 0 && d->opcode == 0xc8u) return emit_enter(e, raw, d);
    int rdi, rsi;
    if (string_operands(d, &rdi, &rsi)) return emit_string(e, raw, d, rdi, rsi);
    if (by_delta(e)) {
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
    if (by_delta(e)) return X86_WINDOW_CHUNKED_OPERAND;
    return emit_with_window(e, raw, d, guest_next_rip, NULL);
}
