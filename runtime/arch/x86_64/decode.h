#ifndef ELF_RUNTIME_ARCH_X86_64_DECODE_H
#define ELF_RUNTIME_ARCH_X86_64_DECODE_H

// The x86-64 instruction decoder of the translator (shadow_emit.c): an instruction's length and
// the fields the translator rewrites or looks up by (its prefixes, opcode map and opcode, ModRM,
// SIB, displacement and immediate). It does not tell valid instructions from invalid ones beyond
// what their length needs; the CPU still decides that when the translation runs. What an
// instruction needs of the CPU is looked up from these fields (insn_isa.h).

#include <stddef.h>
#include <stdint.h>

// Mandatory prefixes, in VEX's pp numbering.
enum { X86_PP_NONE = 0, X86_PP_66 = 1, X86_PP_F3 = 2, X86_PP_F2 = 3 };

typedef struct {
    size_t len;
    size_t prefix_end;   // index right after legacy prefixes
    size_t opcode_pos;   // index of first opcode byte (after REX/VEX)
    size_t modrm_pos;    // index of ModRM byte (if has_modrm)
    size_t disp_pos;     // index of disp (if disp_size > 0)
    size_t imm_pos;      // index of imm (if imm_size > 0)
    uint8_t rex;         // the REX byte itself, when has_rex
    uint8_t has_rex;
    // 2 or 3: a VEX prefix of that many bytes (C5, C4), or with 3 also AMD's XOP (8F, decoded as
    // AMD's CPUs do: X86_DECODE_AS_AMD), which has the layout of the three-byte VEX; 4: EVEX (62 P0
    // P1 P2).
    uint8_t has_vex;
    // The W, R, X and B bits as REX has them (8, 4, 2, 1), whichever prefix carries them: REX, or
    // the (inverted) fields of a VEX, XOP or EVEX prefix. Everything that needs a register number
    // takes the extension bits from here.
    uint8_t ext;
    uint8_t vvvv;        // VEX, XOP or EVEX: the register vvvv names (without EVEX's V')
    uint8_t has_66;
    uint8_t has_67;
    // The segment override that applies (the last one among the prefixes): fs, or gs. The others
    // do nothing in 64-bit mode.
    uint8_t has_fs;
    uint8_t has_gs;
    // The mandatory prefix (X86_PP_*): VEX's, XOP's or EVEX's pp field, or for a legacy
    // instruction the last F2 or F3 among its prefixes, else 66.
    uint8_t pp;
    // The vector length field: VEX's and XOP's L (0 or 1), EVEX's L'L (0 to 3).
    uint8_t vl;
    uint8_t evex_b;      // EVEX: the b bit (broadcast, or rounding control with register operands)
    uint8_t map;         // 0=1-byte, 1=0F, 2=0F38, 3=0F3A, 5 and 6 EVEX's FP16 maps, 8 to 10 XOP's
    uint8_t opcode;
    uint8_t has_modrm;
    uint8_t modrm;
    uint8_t has_sib;
    uint8_t sib;
    uint8_t disp_size;
    uint8_t imm_size;
    uint8_t is_rip_rel;
    // Decoded as 32-bit code (x86_decode_compat): mod 00 r/m 101 is then an absolute disp32, not
    // RIP-relative, and 40 to 4F are INC and DEC.
    uint8_t compat;
    // Decoded as an AMD CPU does (X86_DECODE_AS_AMD): 8F with an XOP map after it is XOP.
    uint8_t amd;
} X86Decoded;

int x86_is_legacy_prefix(uint8_t b);

// x86_decode's results other than 0 and -1, as the CPU decides them before whether the
// instruction is valid (decode.c says how it measures an invalid one's length):
//   X86_DECODE_TOO_LONG: longer than 15 bytes, which the CPU refuses with #GP(0) at the instruction
//     whatever its opcode and prefixes say (LOCK's #UD included): the first 15 bytes, all
//     readable, do not end it. Prefixes the CPU ignores (legacy ones repeated, a REX followed by
//     another prefix) count. Some CPUs fetch the 16th byte first, a page fault there where it
//     cannot be executed: the engines ask the guest's model (guest_cpu_x86_fetches_16th_byte).
//   X86_DECODE_CUT: the `max_len` bytes, fewer than 15, end before the instruction does. Where
//     they end at memory the guest cannot execute, that is the CPU's page fault there, also where
//     the bytes it has are no instruction.
// The result never depends on bytes past the instruction's end: fewer bytes than that give CUT
// (TOO_LONG from 15 on), and any more give the same result and length. The shadow engine relies on
// it, decoding an instruction once from its block's bytes and again from 15 (X86_SYSTEM_FETCH):
// two different answers would translate it again for ever. test_decode_fuzz checks it.
enum { X86_DECODE_TOO_LONG = -2, X86_DECODE_CUT = -3 };

// Decodes the instruction at `buf`, of which `max_len` bytes are readable. Returns 0,
// X86_DECODE_TOO_LONG, X86_DECODE_CUT, or -1 when it is invalid (#UD) or not one the translator
// knows how to take.
int x86_decode(const unsigned char *buf, size_t max_len, X86Decoded *d);

// The same for 32-bit code (compatibility mode, CS 0x23), as an IA-32 CPU decodes it: 40 to 4F
// are INC and DEC, C4, C5 and 62 are LES, LDS and BOUND unless their next byte has mod 11, D4 and
// D5 take an imm8, 9A and EA a ptr16:32, and B8 to BF an imm32. An address-size prefix (16-bit
// addressing) is not one the translator knows (-1).
int x86_decode_compat(const unsigned char *buf, size_t max_len, X86Decoded *d);

// How x86_decode_as decodes: as 32-bit code (x86_decode_compat), and as an AMD CPU does where an
// Intel one decodes otherwise: 8F followed by a byte with an XOP map field (8 to 10) is AMD's XOP
// prefix, and on an Intel CPU, which has no XOP, POP r/m with a reg that is not 0 (#UD, a ModRM's
// length). x86_decode and x86_decode_compat decode as an Intel CPU does. The shadow engine decodes
// as its guest's vendor (GuestCpuModel), the IR, whose CPUs have no XOP, always as Intel's; an
// instruction decoded once is decoded again in its mode (x86_decode_mode), so that its rewritten
// forms have its length.
enum { X86_DECODE_AS_COMPAT = 1u, X86_DECODE_AS_AMD = 2u };
int x86_decode_as(const unsigned char *buf, size_t max_len, X86Decoded *d, unsigned mode);
unsigned x86_decode_mode(const X86Decoded *d);
// 64-bit code, decoded as `like`'s vendor decoded it (`like` may be `d`): the rewritten or lowered
// form of an instruction decoded before.
int x86_decode_like(const unsigned char *buf, size_t max_len, X86Decoded *d, const X86Decoded *like);

#endif
