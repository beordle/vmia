#ifndef ELF_RUNTIME_ARCH_X86_64_COMPAT_H
#define ELF_RUNTIME_ARCH_X86_64_COMPAT_H

// 32-bit code (compatibility mode, CS 0x23) lowered to 64-bit code: what a 32-bit instruction is
// for the translator, and the one x86-64 instruction that does the same for most of them. The
// lowering knows nothing of the host or of the translator's backend; shadow_emit.c emits the
// instructions it classifies as other than plain (the stack, branches), and the engine carries
// out the ones 64-bit mode has no counterpart for (refactor/05-engine.md, "32-bit code").
//
// A plain instruction keeps its operation and operands: its memory operand takes the 0x67
// address-size prefix, so that the address is computed in 32 bits and wraps as in 32-bit code;
// an absolute disp32 (mod 00, r/m 101: RIP-relative in 64-bit mode) becomes a SIB without base
// or index; a MOV with a moffs operand becomes the ModRM form; INC and DEC (40 to 4F, REX in
// 64-bit mode) become FF /0 and FF /1; 82 becomes 80; a VEX, XOP or EVEX prefix names only the
// registers 32-bit code has, and its W is clear where W1 would make a general register operand
// 64-bit (32-bit code ignores W there: BMI1, BMI2, VMOVD, VPINSRD, VPEXTRD, the conversions). Registers keep their numbers: 32-bit code never names r8 to r15, which
// the translation of 32-bit code is therefore free to use.

#include "decode.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_COMPAT_PLAIN,       // x86_compat_lower gives its 64-bit form
    X86_COMPAT_PUSH_REG,    // 50+r, FF /6 with a register operand
    X86_COMPAT_PUSH_IMM,    // 68 id, 6A ib
    X86_COMPAT_PUSH_MEM,    // FF /6 with a memory operand
    X86_COMPAT_POP_REG,     // 58+r, 8F /0 with a register operand
    X86_COMPAT_POP_MEM,     // 8F /0 with a memory operand
    X86_COMPAT_PUSHA,       // 60
    X86_COMPAT_POPA,        // 61
    X86_COMPAT_PUSHF,       // 9C
    X86_COMPAT_POPF,        // 9D
    X86_COMPAT_ENTER,       // C8 iw 00 (other nesting levels are emulated)
    X86_COMPAT_LEAVE,       // C9
    X86_COMPAT_JMP_REL,     // EB, E9
    X86_COMPAT_CALL_REL,    // E8
    X86_COMPAT_JCC,         // 70..7F, 0F 80..8F
    X86_COMPAT_LOOP,        // E0..E3 (with ECX)
    X86_COMPAT_RET,         // C3, C2 iw
    X86_COMPAT_CALL_RM,     // FF /2
    X86_COMPAT_JMP_RM,      // FF /4
    X86_COMPAT_SYSTEM,      // x86_insn_system's (far branches, INT, segment loads of FS and GS)
    // VEX 0F 77: VZEROUPPER, VZEROALL, which in 32-bit code clear ymm0 to ymm7 alone (64-bit mode's
    // clear ymm8 to ymm15 too, which are the 64-bit code's).
    X86_COMPAT_VZERO,
    // The engine carries it out (engine/shadow/x86_64_system.c): DAA, DAS, AAA, AAS, AAM, AAD, SALC,
    // INTO, BOUND, ARPL, LES, LDS, LSS, PUSH and POP of a segment register, ENTER with nesting;
    // FXSAVE, FXRSTOR, XSAVE, XSAVEOPT, XSAVEC, whose images in 32-bit code hold xmm0 to xmm7 only
    // (and ymm0 to ymm7, zmm0 to zmm7), and which leave the others alone (as XRSTOR, a system
    // instruction, does).
    X86_COMPAT_EMULATED,
    X86_COMPAT_INVALID,     // not one the translator runs: SIGILL
} X86CompatKind;

// What the 32-bit instruction `d` (x86_decode_compat) is.
X86CompatKind x86_compat_kind(const X86Decoded *d);

// For a plain instruction: its 64-bit form in out (at most 16 bytes), decoded into *lowered.
// Returns 0, or -1 when it has none (not plain).
int x86_compat_lower(const unsigned char *raw, const X86Decoded *d, unsigned char out[16], X86Decoded *lowered);

// Whether an AMD CPU refuses the plain 32-bit instruction `d` (#UD) where Intel's runs it: VEX.W1
// VPEXTRD and VPINSRD (VPEXTRQ and VPINSRQ, 64-bit mode's alone), whose W Intel's ignores outside
// 64-bit mode. Measured on Zen 4c through compat_fuzz; the other W1 forms whose W widens a general
// register (VMOVD, VCVTSI2SD, the BMI instructions, RORX) it runs as W0, as Intel's do. EVEX's
// forms are not measured (refactor/37-ir.md, 11.6).
int x86_compat_invalid_on_amd(const X86Decoded *d);

#endif
