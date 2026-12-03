// What each x86-64 instruction needs of the CPU (insn_isa.h). Every instruction is looked up here
// and nowhere else: by its opcode map, opcode and mandatory prefix, with ModRM where the opcode is
// a group, and VEX's or EVEX's vector length where it matters.
//
// Granularity: the named baselines are the psABI levels, so the table tells apart exactly what
// decides between them and what lies beyond them. Within AVX-512 it names every subset that
// x86-64-v4 lacks (IFMA, VBMI, VBMI2, VNNI, BITALG, VPOPCNTDQ, BF16, FP16, VP2INTERSECT, GFNI,
// VAES, VPCLMULQDQ, and Xeon Phi's ER, PF, 4VNNIW, 4FMAPS); the five subsets v4 has (F, CD, BW,
// DQ, VL) all count as AVX512F. A baseline with only some of those five would need them told
// apart too. Legacy instructions every x86-64 CPU has need nothing. Prefetch hints (0F 0D, 0F 18
// to 1F) and the hint NOPs CET and CLDEMOTE reuse are NOPs on CPUs without them, and need nothing.

#include "insn_isa.h"

#include <string.h>

enum {
    NONE = GUEST_CPU_FEATURE_NONE,
    UNRECORDED = GUEST_CPU_FEATURE_UNRECORDED,
};

static X86IsaRequirement need(GuestCpuFeature feature) {
    return (X86IsaRequirement){.feature = feature, .encoding = NONE};
}

static unsigned modrm_group(const X86Decoded *d) { return (d->modrm >> 3) & 7u; }
static int has_memory_operand(const X86Decoded *d) { return d->has_modrm && d->modrm >> 6 != 3; }

// One-byte opcodes.
static X86IsaRequirement legacy_map0(const X86Decoded *d) {
    switch (d->opcode) {
    case 0x9e: case 0x9f: return need(GUEST_X86_LAHF_LM); // SAHF, LAHF
    case 0xc6: case 0xc7: // XABORT, XBEGIN
        return need(d->has_modrm && d->modrm == 0xf8u ? GUEST_X86_RTM : NONE);
    case 0xdb: case 0xdd: case 0xdf: // FISTTP
        return need(has_memory_operand(d) && modrm_group(d) == 1 ? GUEST_X86_SSE3 : NONE);
    default: return need(NONE);
    }
}

// 0F xx.
static X86IsaRequirement legacy_0f(const X86Decoded *d) {
    unsigned pp = d->pp, group = modrm_group(d);
    int memory = has_memory_operand(d);
    switch (d->opcode) {
    case 0x01:
        if (!d->has_modrm) return need(NONE);
        switch (d->modrm) {
        case 0xd5: case 0xd6: return need(GUEST_X86_RTM); // XEND, XTEST
        case 0xe8: return need(pp == X86_PP_F2 ? GUEST_X86_TSXLDTRK : GUEST_X86_SERIALIZE);
        case 0xe9: return need(pp == X86_PP_F2 ? GUEST_X86_TSXLDTRK : NONE);
        case 0xec: case 0xed: return need(pp == X86_PP_F3 ? GUEST_X86_UINTR : NONE);
        case 0xee: case 0xef: return need(pp == X86_PP_F3 ? GUEST_X86_UINTR : GUEST_X86_PKU); // or RDPKRU, WRPKRU
        case 0xf9: return need(GUEST_X86_RDTSCP);
        case 0xfa: case 0xfb: return need(GUEST_X86_MONITORX);
        case 0xfc: case 0xfd: return need(UNRECORDED); // CLZERO, RDPRU
        default: return need(NONE);
        }
    case 0x0e: case 0x0f: return need(GUEST_X86_3DNOW); // FEMMS, 3DNow!
    case 0x12: return need(pp == X86_PP_F3 || pp == X86_PP_F2 ? GUEST_X86_SSE3 : NONE); // MOVSLDUP, MOVDDUP
    case 0x16: return need(pp == X86_PP_F3 ? GUEST_X86_SSE3 : NONE);                     // MOVSHDUP
    case 0x2b: return need(pp == X86_PP_F3 || pp == X86_PP_F2 ? GUEST_X86_SSE4A : NONE); // MOVNTSS, MOVNTSD
    case 0x78: case 0x79: return need(pp == X86_PP_66 || pp == X86_PP_F2 ? GUEST_X86_SSE4A : NONE); // EXTRQ, INSERTQ
    case 0x7c: case 0x7d: case 0xd0: // HADD, HSUB, ADDSUB
        return need(pp == X86_PP_66 || pp == X86_PP_F2 ? GUEST_X86_SSE3 : NONE);
    case 0xf0: return need(pp == X86_PP_F2 ? GUEST_X86_SSE3 : NONE); // LDDQU
    case 0xae:
        if (memory) {
            if ((group == 4 || group == 5) && pp == X86_PP_NONE) return need(GUEST_X86_XSAVE); // XSAVE, XRSTOR
            if (group == 6) return need(pp == X86_PP_NONE ? GUEST_X86_XSAVEOPT : pp == X86_PP_66 ? GUEST_X86_CLWB : NONE);
            if (group == 7 && pp == X86_PP_66) return need(GUEST_X86_CLFLUSHOPT);
            return need(NONE);
        }
        if (group <= 3 && pp == X86_PP_F3) return need(GUEST_X86_FSGSBASE); // RD/WR FS/GS BASE
        if (group == 6 && pp != X86_PP_NONE) return need(GUEST_X86_WAITPKG); // UMONITOR, UMWAIT, TPAUSE
        return need(NONE);
    case 0xb8: // POPCNT (without F3: JMPE, which 64-bit mode does not have)
        if (pp != X86_PP_F3) return need(NONE);
        return (X86IsaRequirement){.feature = GUEST_X86_POPCNT, .encoding = NONE, .op = X86_ISA_OP_POPCNT};
    case 0xbc: // TZCNT: BSF where the CPU has no BMI1
        if (pp != X86_PP_F3) return need(NONE);
        return (X86IsaRequirement){.feature = GUEST_X86_BMI1, .encoding = NONE, .legacy = 1};
    case 0xbd: // LZCNT: BSR where the CPU has no LZCNT
        if (pp != X86_PP_F3) return need(NONE);
        return (X86IsaRequirement){.feature = GUEST_X86_LZCNT, .encoding = NONE, .op = X86_ISA_OP_LZCNT, .legacy = 1};
    case 0xc7:
        if (memory) {
            if (group == 1) return need(d->ext & 8u ? GUEST_X86_CX16 : NONE); // CMPXCHG16B, CMPXCHG8B
            if (group == 3 || group == 5) return need(GUEST_X86_XSAVES);      // XRSTORS, XSAVES
            if (group == 4) return need(GUEST_X86_XSAVEC);
            return need(NONE);
        }
        if (group == 6) return need(pp == X86_PP_F3 ? GUEST_X86_UINTR : GUEST_X86_RDRAND); // SENDUIPI
        if (group == 7) return need(pp == X86_PP_F3 ? GUEST_X86_RDPID : GUEST_X86_RDSEED);
        return need(NONE);
    default: return need(NONE);
    }
}

// 0F 38 xx.
static X86IsaRequirement legacy_0f38(const X86Decoded *d) {
    unsigned op = d->opcode, pp = d->pp;
    if (op <= 0x0b || (op >= 0x1c && op <= 0x1e)) return need(GUEST_X86_SSSE3); // with or without 66 (MMX)
    if (op == 0xf0 || op == 0xf1) return need(pp == X86_PP_F2 ? GUEST_X86_SSE4_2 : GUEST_X86_MOVBE); // CRC32
    if (op == 0xfc) return need(GUEST_X86_RAO_INT); // AADD, AAND, AOR, AXOR
    switch (pp) {
    case X86_PP_66:
        if (op == 0x10 || op == 0x14 || op == 0x15 || op == 0x17 || (op >= 0x20 && op <= 0x25) ||
            (op >= 0x28 && op <= 0x2b) || (op >= 0x30 && op <= 0x35) || (op >= 0x38 && op <= 0x41))
            return need(GUEST_X86_SSE4_1);
        if (op == 0x37) return need(GUEST_X86_SSE4_2); // PCMPGTQ
        if (op == 0xcf) return need(GUEST_X86_GFNI);
        if (op >= 0xdb && op <= 0xdf) return need(GUEST_X86_AES);
        if (op == 0xf6) return need(GUEST_X86_ADX); // ADCX
        if (op == 0xf8) return need(GUEST_X86_MOVDIR64B);
        return need(NONE);
    case X86_PP_NONE:
        if (op >= 0xc8 && op <= 0xcd) return need(GUEST_X86_SHA);
        if (op == 0xf9) return need(GUEST_X86_MOVDIRI);
        return need(NONE);
    case X86_PP_F3:
        if ((op >= 0xd8 && op <= 0xdf) || op == 0xfa || op == 0xfb) return need(GUEST_X86_KEYLOCKER);
        if (op == 0xf6) return need(GUEST_X86_ADX); // ADOX
        if (op == 0xf8) return need(GUEST_X86_ENQCMD); // ENQCMDS
        return need(NONE);
    default:
        return need(op == 0xf8 ? GUEST_X86_ENQCMD : NONE);
    }
}

// 0F 3A xx.
static X86IsaRequirement legacy_0f3a(const X86Decoded *d) {
    unsigned op = d->opcode, pp = d->pp;
    if (op == 0x0f) return need(GUEST_X86_SSSE3); // PALIGNR
    if (pp == X86_PP_NONE) return need(op == 0xcc ? GUEST_X86_SHA : NONE);
    if (pp != X86_PP_66) return need(NONE);
    if ((op >= 0x08 && op <= 0x0e) || (op >= 0x14 && op <= 0x17) || (op >= 0x20 && op <= 0x22) ||
        (op >= 0x40 && op <= 0x42))
        return need(GUEST_X86_SSE4_1);
    if (op == 0x44) return need(GUEST_X86_PCLMULQDQ);
    if (op >= 0x60 && op <= 0x63) return need(GUEST_X86_SSE4_2); // PCMPESTR, PCMPISTR
    if (op == 0xce || op == 0xcf) return need(GUEST_X86_GFNI);
    if (op == 0xdf) return need(GUEST_X86_AES);
    return need(NONE);
}

// A VEX instruction of map 0F whose 256-bit form is an AVX2 integer operation.
static int vex_0f_integer(const X86Decoded *d) {
    unsigned op = d->opcode;
    if (op == 0x70) return d->pp != X86_PP_NONE; // PSHUFD, PSHUFHW, PSHUFLW
    if (d->pp != X86_PP_66) return 0;
    return (op >= 0x60 && op <= 0x6d) || (op >= 0x71 && op <= 0x76) || (op >= 0xd1 && op <= 0xd5) ||
           (op >= 0xd7 && op <= 0xdf) || (op >= 0xe0 && op <= 0xe5) || (op >= 0xe8 && op <= 0xef) ||
           (op >= 0xf1 && op <= 0xfe);
}

static X86IsaRequirement vex_requirement(const X86Decoded *d) {
    unsigned op = d->opcode, pp = d->pp, wide = d->vl;
    X86IsaRequirement avx = {.feature = NONE, .encoding = GUEST_X86_AVX};
    X86IsaRequirement r = avx;
    if (d->map == 1) {
        // The opmask instructions AVX-512 adds in VEX encoding (KAND, KMOV, KORTEST, ...).
        if ((op >= 0x41 && op <= 0x4b) || (op >= 0x90 && op <= 0x93) || op == 0x98 || op == 0x99)
            r.feature = GUEST_X86_AVX512F;
        else if (wide && vex_0f_integer(d))
            r.feature = GUEST_X86_AVX2;
        return r;
    }
    if (d->map == 2) {
        switch (op) {
        case 0x13: r.feature = GUEST_X86_F16C; break;
        case 0x16: case 0x36: case 0x45: case 0x46: case 0x47: case 0x58: case 0x59: case 0x5a: case 0x78:
        case 0x79: case 0x8c: case 0x8e: case 0x90: case 0x91: case 0x92: case 0x93:
            r.feature = GUEST_X86_AVX2; // VPERMPS, VPERMD, variable shifts, broadcasts, masked moves, gathers
            break;
        case 0x18: case 0x19: r.feature = has_memory_operand(d) ? NONE : GUEST_X86_AVX2; break; // VBROADCASTSS/SD
        case 0x0c: case 0x0d: case 0x0e: case 0x0f: case 0x17: case 0x1a: case 0x2c: case 0x2d: case 0x2e:
        case 0x2f:
            break; // AVX at either length
        case 0x49: case 0x4b: return need(GUEST_X86_AMX_TILE); // LDTILECFG, TILELOADD, ...
        case 0x5c: return need(pp == X86_PP_F3 ? GUEST_X86_AMX_BF16 : pp == X86_PP_F2 ? GUEST_X86_AMX_FP16 : UNRECORDED);
        case 0x5e: return need(GUEST_X86_AMX_INT8);
        case 0x50: case 0x51: case 0x52: case 0x53:
            r.feature = pp == X86_PP_66 ? GUEST_X86_AVX_VNNI : UNRECORDED; // or AVX-VNNI-INT8, INT16
            break;
        case 0x72: case 0xb0: case 0xb1: r.feature = UNRECORDED; break; // AVX-NE-CONVERT
        case 0xb4: case 0xb5: r.feature = GUEST_X86_AVX_IFMA; break;
        case 0xcb: case 0xcc: case 0xcd: r.feature = pp == X86_PP_F2 ? GUEST_X86_SHA512 : UNRECORDED; break;
        case 0xcf: r.feature = GUEST_X86_GFNI; break;
        case 0xda: r.feature = pp == X86_PP_NONE || pp == X86_PP_66 ? GUEST_X86_SM3 : GUEST_X86_SM4; break;
        case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: r.feature = wide ? GUEST_X86_VAES : GUEST_X86_AES; break;
        case 0xf2: case 0xf3: return need(GUEST_X86_BMI1); // ANDN; BLSR, BLSMSK, BLSI
        case 0xf5: case 0xf6: return need(GUEST_X86_BMI2); // BZHI, PEXT, PDEP; MULX
        case 0xf7: return need(pp == X86_PP_NONE ? GUEST_X86_BMI1 : GUEST_X86_BMI2); // BEXTR; SHLX, SARX, SHRX
        default:
            if (op >= 0xe0 && op <= 0xef) return need(GUEST_X86_CMPCCXADD);
            if ((op >= 0x96 && op <= 0x9f) || (op >= 0xa6 && op <= 0xaf) || (op >= 0xb6 && op <= 0xbf))
                r.feature = GUEST_X86_FMA;
            else if (wide)
                r.feature = GUEST_X86_AVX2; // the integer operations, 256 bits wide
            break;
        }
        return r;
    }
    // Map 0F3A.
    switch (op) {
    case 0x00: case 0x01: case 0x02: case 0x38: case 0x39: case 0x46:
        r.feature = GUEST_X86_AVX2; // VPERMQ, VPERMPD, VPBLENDD, VINSERTI128, VEXTRACTI128, VPERM2I128
        break;
    case 0x0e: case 0x0f: case 0x42: case 0x4c: r.feature = wide ? GUEST_X86_AVX2 : NONE; break;
    case 0x1d: r.feature = GUEST_X86_F16C; break;
    case 0x30: case 0x31: case 0x32: case 0x33: r.feature = GUEST_X86_AVX512F; break; // KSHIFT
    case 0x44: r.feature = wide ? GUEST_X86_VPCLMULQDQ : GUEST_X86_PCLMULQDQ; break;
    case 0x48: case 0x49: r.feature = UNRECORDED; break; // VPERMIL2PS, VPERMIL2PD
    case 0xce: case 0xcf: r.feature = GUEST_X86_GFNI; break;
    case 0xde: r.feature = GUEST_X86_SM3; break;
    case 0xdf: r.feature = GUEST_X86_AES; break;
    case 0xf0: return need(GUEST_X86_BMI2); // RORX
    default:
        if ((op >= 0x5c && op <= 0x5f) || (op >= 0x68 && op <= 0x6f) || (op >= 0x78 && op <= 0x7f))
            r.feature = GUEST_X86_FMA4;
        break;
    }
    return r;
}

// AMD's XOP maps 8 to 10.
static X86IsaRequirement xop_requirement(const X86Decoded *d) {
    unsigned op = d->opcode;
    if ((d->map == 9 && (op == 0x01 || op == 0x02)) || (d->map == 10 && op == 0x10)) return need(GUEST_X86_TBM);
    if ((d->map == 9 || d->map == 10) && op == 0x12) return need(GUEST_X86_LWP);
    return need(GUEST_X86_XOP);
}

static GuestCpuFeature evex_feature(const X86Decoded *d) {
    unsigned op = d->opcode, pp = d->pp;
    int w0 = !(d->ext & 8u);
    if (d->map == 5 || d->map == 6) return GUEST_X86_AVX512FP16;
    if (d->map == 3) {
        if (pp == X86_PP_NONE) return GUEST_X86_AVX512FP16; // VCMPPH, VRNDSCALEPH, VGETMANTPH, ...
        if (op == 0x44) return GUEST_X86_VPCLMULQDQ;
        if (op == 0xce || op == 0xcf) return GUEST_X86_GFNI;
        if (op >= 0x70 && op <= 0x73) return GUEST_X86_AVX512VBMI2; // VPSHLD, VPSHRD
        return NONE;
    }
    if (d->map != 2) return NONE;
    switch (pp) {
    case X86_PP_F2:
        if (op == 0x52 || op == 0x53) return GUEST_X86_AVX512_4VNNIW;
        if (op == 0x9a || op == 0x9b || op == 0xaa || op == 0xab) return GUEST_X86_AVX512_4FMAPS;
        if (op == 0x68) return GUEST_X86_AVX512VP2INTERSECT;
        if (op == 0x72) return GUEST_X86_AVX512BF16; // VCVTNE2PS2BF16
        return NONE;
    case X86_PP_F3:
        if (op == 0x52 || op == 0x72) return GUEST_X86_AVX512BF16; // VDPBF16PS, VCVTNEPS2BF16
        return NONE;
    case X86_PP_NONE: return UNRECORDED; // AVX10.2's additions
    default: break;
    }
    switch (op) {
    case 0x50: case 0x51: case 0x52: case 0x53: return GUEST_X86_AVX512VNNI;
    case 0x54: case 0x8f: return GUEST_X86_AVX512BITALG; // VPOPCNTB/W, VPSHUFBITQMB
    case 0x55: return GUEST_X86_AVX512VPOPCNTDQ;
    case 0x62: case 0x63: case 0x70: case 0x71: case 0x72: case 0x73:
        return GUEST_X86_AVX512VBMI2; // VPEXPAND/VPCOMPRESS B/W, VPSHLDV, VPSHRDV
    case 0x75: case 0x7d: case 0x8d: return w0 ? GUEST_X86_AVX512VBMI : NONE; // VPERMI2B, VPERMT2B, VPERMB
    case 0x83: return GUEST_X86_AVX512VBMI;                                    // VPMULTISHIFTQB
    case 0xb4: case 0xb5: return GUEST_X86_AVX512IFMA;
    case 0xc6: case 0xc7: return GUEST_X86_AVX512PF; // gather and scatter prefetches
    case 0xc8: case 0xca: case 0xcb: case 0xcc: case 0xcd: return GUEST_X86_AVX512ER;
    case 0xcf: return GUEST_X86_GFNI;
    case 0xdc: case 0xdd: case 0xde: case 0xdf: return GUEST_X86_VAES;
    default: return NONE;
    }
}

X86IsaRequirement x86_isa_requirement(const X86Decoded *d) {
    if (d->has_vex == 4)
        return (X86IsaRequirement){.feature = evex_feature(d), .encoding = GUEST_X86_AVX512F};
    if (d->has_vex) return d->map >= 8 ? xop_requirement(d) : vex_requirement(d);
    switch (d->map) {
    case 0: return legacy_map0(d);
    case 1: return legacy_0f(d);
    case 2: return legacy_0f38(d);
    case 3: return legacy_0f3a(d);
    default: return need(NONE);
    }
}

void x86_isa_emulated(uint64_t words[GUEST_CPU_WORDS]) {
    memset(words, 0, GUEST_CPU_WORDS * sizeof(words[0]));
    static const GuestCpuFeature emulated[] = {GUEST_X86_POPCNT, GUEST_X86_LZCNT};
    for (size_t i = 0; i < sizeof(emulated) / sizeof(emulated[0]); ++i)
        words[emulated[i] / 64] |= UINT64_C(1) << (emulated[i] % 64);
}

void x86_isa_policy_init(X86IsaPolicy *policy, const GuestCpuModel *guest, const GuestCpuModel *host) {
    memset(policy, 0, sizeof(*policy));
    if (guest->machine != GUEST_X86_64 || guest->baseline == GUEST_CPU_HOST) return;
    policy->enforced = 1;
    uint64_t emulable[GUEST_CPU_WORDS];
    x86_isa_emulated(emulable);
    for (size_t i = 0; i < GUEST_CPU_WORDS; ++i) {
        uint64_t have = host ? host->words[i] : ~UINT64_C(0);
        policy->native[i] = guest->words[i] & have;
        policy->emulated[i] = guest->words[i] & ~have & emulable[i];
    }
}

X86IsaAction x86_isa_action(const X86IsaPolicy *policy, const X86IsaRequirement *r) {
    if (!policy || !policy->enforced) return X86_ISA_RUN;
    // No encoding needs an emulated feature: the emulated ones are scalar extensions.
    if (!guest_cpu_words_have(policy->native, r->encoding)) return X86_ISA_FORBID;
    if (guest_cpu_words_have(policy->native, r->feature)) return X86_ISA_RUN;
    if (guest_cpu_words_have(policy->emulated, r->feature)) return r->op ? X86_ISA_EMULATE : X86_ISA_FORBID;
    return r->legacy ? X86_ISA_LEGACY : X86_ISA_FORBID; // the guest's CPU lacks it
}
