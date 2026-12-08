// x86-64 stores for the write watch's replay (store_decode.h), on the translator's decoder.
#include "store_decode.h"
#include "decode.h"

#include <string.h>

static uint64_t read_le(const unsigned char *at, unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) value |= (uint64_t)at[i] << (8 * i);
    return value;
}

static int64_t read_signed(const unsigned char *at, unsigned size) {
    uint64_t value = read_le(at, size);
    unsigned shift = 64 - 8 * size;
    return size ? (int64_t)(value << shift) >> shift : 0;
}

// The address the ModRM operand names (it is memory: mod is not 3).
static uint64_t effective_address(const unsigned char *code, const X86Decoded *d, const X86StoreRegs *regs) {
    unsigned mod = d->modrm >> 6, rm = d->modrm & 7;
    int64_t disp = read_signed(code + d->disp_pos, d->disp_size);
    if (d->is_rip_rel) return regs->rip + d->len + (uint64_t)disp;
    uint64_t address = (uint64_t)disp;
    if (d->has_sib) {
        unsigned base = (d->sib & 7) | (d->ext & 1) << 3;
        unsigned index = (d->sib >> 3 & 7) | (d->ext & 2) << 2;
        if (index != 4) address += regs->gpr[index] << (d->sib >> 6);
        if (!(mod == 0 && (base & 7) == 5)) address += regs->gpr[base];
    } else {
        address += regs->gpr[rm | (d->ext & 1) << 3];
    }
    return address;
}

int x86_store_decode(const unsigned char *code, size_t max, const X86StoreRegs *regs, ArchStore *out) {
    X86Decoded d;
    if (x86_decode(code, max, &d) || d.has_vex || d.has_fs || (d.has_gs && !regs->window) || d.has_67 || !d.has_modrm ||
        d.modrm >> 6 == 3)
        return -1;
    for (size_t i = 0; i < d.prefix_end; ++i)
        if (code[i] == 0xf0) return -1; // LOCK: not a plain store
    unsigned reg = (d.modrm >> 3 & 7) | (d.ext & 4) << 1, wide = d.ext & 8;
    const unsigned char *vector = regs->xmm ? regs->xmm[reg] : NULL;
    uint64_t value = 0;
    unsigned size = 0;
    const unsigned char *from = NULL; // the bytes, when not `value`
    if (d.map == 0) {
        switch (d.opcode) {
        case 0x88: // MOV r/m8, r8: without REX, 4 to 7 are AH, CH, DH and BH
            size = 1;
            value = d.has_rex || reg < 4 ? regs->gpr[reg] : regs->gpr[reg - 4] >> 8;
            break;
        case 0x89: // MOV r/m, r
            size = wide ? 8 : d.has_66 ? 2 : 4;
            value = regs->gpr[reg];
            break;
        case 0xc6: // MOV r/m8, imm8
            if (reg & 7) return -1;
            size = 1;
            value = read_le(code + d.imm_pos, 1);
            break;
        case 0xc7: // MOV r/m, imm (sign-extended to 64 bits with REX.W)
            if (reg & 7) return -1;
            size = wide ? 8 : d.has_66 ? 2 : 4;
            value = (uint64_t)read_signed(code + d.imm_pos, d.imm_size);
            break;
        default:
            return -1;
        }
    } else if (d.map == 1) {
        switch (d.opcode) {
        case 0xc3: // MOVNTI m, r
            if (d.pp != X86_PP_NONE) return -1;
            size = wide ? 8 : 4;
            value = regs->gpr[reg];
            break;
        case 0x11: // MOVUPS, MOVUPD, MOVSS, MOVSD m, xmm
            size = d.pp == X86_PP_F3 ? 4 : d.pp == X86_PP_F2 ? 8 : 16;
            from = vector;
            break;
        case 0x13: // MOVLPS, MOVLPD m64, xmm
        case 0x17: // MOVHPS, MOVHPD m64, xmm: the high half
            if (d.pp != X86_PP_NONE && d.pp != X86_PP_66) return -1;
            size = 8;
            from = vector ? vector + (d.opcode == 0x17 ? 8 : 0) : NULL;
            break;
        case 0x29: // MOVAPS, MOVAPD
        case 0x2b: // MOVNTPS, MOVNTPD
            if (d.pp != X86_PP_NONE && d.pp != X86_PP_66) return -1;
            size = 16;
            from = vector;
            break;
        case 0x7f: // MOVDQA, MOVDQU (without a prefix: MMX's MOVQ, refused)
        case 0xe7: // MOVNTDQ (MMX's MOVNTQ without 66)
            if (d.pp != X86_PP_66 && !(d.opcode == 0x7f && d.pp == X86_PP_F3)) return -1;
            size = 16;
            from = vector;
            break;
        case 0x7e: // MOVD, MOVQ r/m, xmm (66); F3 0F 7E is a load
        case 0xd6: // MOVQ m64, xmm (66)
            if (d.pp != X86_PP_66) return -1;
            size = d.opcode == 0xd6 || wide ? 8 : 4;
            from = vector;
            break;
        default:
            return -1;
        }
        if (size && !from && d.opcode != 0xc3) return -1; // an SSE store without the XMM registers
    } else {
        return -1;
    }
    *out = (ArchStore){.address = effective_address(code, &d, regs), .size = size, .length = (uint32_t)d.len,
                       .writeback = -1};
    if (from) memcpy(out->bytes, from, size);
    else
        for (unsigned i = 0; i < size; ++i) out->bytes[i] = (unsigned char)(value >> (8 * i));
    return 0;
}
