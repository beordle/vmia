// What each aarch64 instruction needs of the CPU (insn_isa.h). Every instruction is looked up here
// and nowhere else, by its encoding group (the Arm ARM's top-level op0 and the class within it).
//
// Granularity: a feature is an AT_HWCAP or AT_HWCAP2 bit, as Linux tells them apart; where several
// bits describe one encoding space (SVE and SVE2's extensions) the table names the broadest, which
// no named baseline has. Everything of ARMv8.0 (integer, FP and Advanced SIMD without half
// precision) needs nothing. Encodings no CPU of the model's vocabulary defines (UDF, the reserved
// groups, LOR, LS64, FEAT_XS, TME) are GUEST_CPU_FEATURE_UNRECORDED: a named baseline forbids them
// as a CPU would. The `host` baseline never looks here.

#include "insn_isa.h"

enum {
    NONE = GUEST_CPU_FEATURE_NONE,
    UNRECORDED = GUEST_CPU_FEATURE_UNRECORDED,
};

static GuestIsaRequirement need(GuestCpuFeature feature) {
    return (GuestIsaRequirement){.feature = feature, .encoding = NONE};
}
// A hint-space instruction: a NOP on a CPU without its feature.
static GuestIsaRequirement hint(GuestCpuFeature feature) {
    return (GuestIsaRequirement){.feature = feature, .encoding = NONE, .legacy = 1};
}
// An LSE atomic, which the translator can emulate.
static GuestIsaRequirement lse(void) {
    return (GuestIsaRequirement){.feature = GUEST_A64_ATOMICS, .encoding = NONE, .op = AARCH64_ISA_OP_LSE};
}

static unsigned bits(uint32_t insn, unsigned low, unsigned count) {
    return (insn >> low) & ((1u << count) - 1u);
}

// A system register by op0:op1:CRn:CRm:op2, as bits 20:5 of MRS and MSR hold it.
#define SYSREG(op0, op1, crn, crm, op2) (((op0) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))

// HINT #imm (NOP's encoding space): the features whose instructions live there.
static GuestIsaRequirement hint_space(unsigned imm) {
    switch (imm) {
    case 6: return hint(GUEST_A64_DGH);
    case 7: case 8: case 10: case 12: case 14: return hint(GUEST_A64_PACA); // XPACLRI, PACIA1716, ...
    case 22: return hint(UNRECORDED);                                         // CLRBHB
    case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: // PACIAZ, PACIASP, ... AUTIBSP
        return hint(GUEST_A64_PACA);
    case 32: case 34: case 36: case 38: return hint(GUEST_A64_BTI);
    default: return need(NONE);
    }
}

// System instructions: hints, barriers, PSTATE, SYS and MRS/MSR.
static GuestIsaRequirement system(uint32_t insn) {
    if ((insn & 0xfffff01fu) == 0xd503201fu) return hint_space(bits(insn, 5, 7));
    if (insn == 0xd50330ffu) return need(GUEST_A64_SB);
    if (insn == 0xd500401fu) return need(GUEST_A64_FLAGM);                            // CFINV
    if (insn == 0xd500403fu || insn == 0xd500405fu) return need(GUEST_A64_FLAGM2);    // XAFLAG, AXFLAG
    if ((insn & 0xfffff0ffu) == 0xd503403fu) return need(GUEST_A64_SSBS);              // MSR SSBS, #imm
    if ((insn & 0xfffff0ffu) == 0xd503405fu) return need(GUEST_A64_DIT);               // MSR DIT, #imm
    if ((insn & 0xfffff0ffu) == 0xd503407fu) return need(GUEST_A64_SME);               // SMSTART, SMSTOP
    if ((insn & 0xfffff0ffu) == 0xd503409fu) return need(GUEST_A64_MTE);               // MSR TCO, #imm
    if ((insn & 0xffffffc0u) == 0xd5031000u) return need(GUEST_A64_WFXT);              // WFET, WFIT
    if ((insn & 0xfffff0ffu) == 0xd503303fu && (bits(insn, 8, 4) & 3) == 2) return need(UNRECORDED); // DSB nXS
    unsigned reg = bits(insn, 5, 16);
    if (bits(insn, 19, 2) == 1) { // SYS: the DC operations of later extensions
        switch (reg) {
        case SYSREG(1, 3, 7, 12, 1): return need(GUEST_A64_DCPOP);  // DC CVAP
        case SYSREG(1, 3, 7, 13, 1): return need(GUEST_A64_DCPODP); // DC CVADP
        case SYSREG(1, 3, 7, 4, 3): case SYSREG(1, 3, 7, 4, 4):     // DC GVA, DC GZVA
        case SYSREG(1, 3, 7, 10, 3): case SYSREG(1, 3, 7, 10, 5):   // DC CGVAC, CGDVAC
        case SYSREG(1, 3, 7, 12, 3): case SYSREG(1, 3, 7, 12, 5):   // DC CGVAP, CGDVAP
        case SYSREG(1, 3, 7, 13, 3): case SYSREG(1, 3, 7, 13, 5):   // DC CGVADP, CGDVADP
        case SYSREG(1, 3, 7, 14, 3): case SYSREG(1, 3, 7, 14, 5):   // DC CIGVAC, CIGDVAC
            return need(GUEST_A64_MTE);
        case SYSREG(1, 3, 7, 3, 4): case SYSREG(1, 3, 7, 3, 5): case SYSREG(1, 3, 7, 3, 7): // CFP, DVP, CPP RCTX
            return need(UNRECORDED);
        default: return need(NONE);
        }
    }
    if (bits(insn, 20, 1)) { // MRS and MSR (register)
        switch (reg) {
        case SYSREG(3, 3, 2, 4, 0): case SYSREG(3, 3, 2, 4, 1): return need(GUEST_A64_RNG); // RNDR, RNDRRS
        case SYSREG(3, 3, 4, 2, 5): return need(GUEST_A64_DIT);
        case SYSREG(3, 3, 4, 2, 6): return need(GUEST_A64_SSBS);
        case SYSREG(3, 3, 4, 2, 7): return need(GUEST_A64_MTE);                           // TCO
        case SYSREG(3, 3, 4, 2, 2): case SYSREG(3, 3, 13, 0, 5): return need(GUEST_A64_SME); // SVCR, TPIDR2_EL0
        case SYSREG(3, 3, 14, 0, 5): case SYSREG(3, 3, 14, 0, 6): return need(GUEST_A64_ECV); // CNT{P,V}CTSS_EL0
        default: return need(NONE); // the ID registers among them: the translator emulates them
        }
    }
    return need(NONE);
}

// Branches, exception generation and system instructions (op0 101x).
static GuestIsaRequirement branch_system(uint32_t insn) {
    if ((insn & 0xff000000u) == 0x54000000u) return need(bits(insn, 4, 1) ? GUEST_A64_HBC : NONE); // BC.cond
    if ((insn & 0xffc00000u) == 0xd5000000u) return system(insn);
    if ((insn & 0xfe1ff800u) == 0xd61f0800u) return need(GUEST_A64_PACA); // BRAA, BLRAA, RETAA, ...
    return need(NONE);
}

// Data processing, immediate (op0 100x).
static GuestIsaRequirement data_immediate(uint32_t insn) {
    if ((insn & 0x7fc00000u) == 0x11c00000u) return need(GUEST_A64_CSSC); // SMAX, UMIN, ... (immediate)
    if ((insn & 0xbfc00000u) == 0x91800000u) return need(GUEST_A64_MTE);  // ADDG, SUBG
    return need(NONE);
}

// Data processing, register (op0 x101).
static GuestIsaRequirement data_register(uint32_t insn) {
    if ((insn & 0xffe07c10u) == 0xba000400u) return need(GUEST_A64_FLAGM); // RMIF
    if ((insn & 0xffffbc1fu) == 0x3a00080du) return need(GUEST_A64_FLAGM); // SETF8, SETF16
    if ((insn & 0xffe0fc00u) == 0xbac00000u) return need(GUEST_A64_MTE);   // SUBPS
    unsigned opcode = bits(insn, 10, 6);
    if ((insn & 0x5fe00000u) == 0x1ac00000u) { // two sources
        if ((opcode & 0x38) == 0x10) return need(GUEST_A64_CRC32);         // CRC32, CRC32C
        if ((opcode & 0x3c) == 0x18) return need(GUEST_A64_CSSC);          // SMAX, SMIN, UMAX, UMIN
        if (opcode == 0x0c) return need(GUEST_A64_PACG);                   // PACGA
        if (opcode == 0x00 || opcode == 0x04 || opcode == 0x05) return need(GUEST_A64_MTE); // SUBP, IRG, GMI
        return need(NONE);
    }
    if ((insn & 0x5fe00000u) == 0x5ac00000u) { // one source
        if (bits(insn, 16, 5) == 1) return need(GUEST_A64_PACA); // PACIA, AUTDB, XPACI, ...
        if (bits(insn, 16, 5) == 0 && opcode >= 0x06 && opcode <= 0x08) return need(GUEST_A64_CSSC); // CTZ, CNT, ABS
        return need(NONE);
    }
    return need(NONE);
}

// Loads and stores (op0 x1x0).
static GuestIsaRequirement load_store(uint32_t insn) {
    if ((insn & 0x3fa07c00u) == 0x08a07c00u) return lse();                      // CAS
    if ((insn & 0xbfa07c00u) == 0x08207c00u) return lse();                      // CASP
    if ((insn & 0x3fa08000u) == 0x08800000u) return need(UNRECORDED);          // LDLAR, STLLR (LOR)
    if ((insn & 0x3f200c00u) == 0x38200000u) { // atomic memory operations
        unsigned o3 = bits(insn, 15, 1), opc = bits(insn, 12, 3);
        if (!o3 || opc == 0) return lse(); // LDADD ... LDUMIN, SWP
        if (opc == 4 && (insn & 0x00ff0000u) == 0x00bf0000u)
            return (GuestIsaRequirement){.feature = GUEST_A64_LRCPC, .encoding = NONE, .op = AARCH64_ISA_OP_LDAPR}; // LDAPR
        return need(UNRECORDED); // ST64B and the like (LS64)
    }
    if ((insn & 0xff200c00u) == 0x19200000u) return need(GUEST_A64_LSE128);    // LDCLRP, LDSETP, SWPP
    if ((insn & 0xff200000u) == 0xd9200000u) return need(GUEST_A64_MTE);       // STG, LDG, STGM, ...
    if ((insn & 0x3f200c00u) == 0x19000000u) return need(GUEST_A64_ILRCPC);    // LDAPUR, STLUR
    if ((insn & 0x3b200c00u) == 0x19000400u) return need(GUEST_A64_MOPS);      // CPYP, SETP, ...
    if ((insn & 0x3f200c00u) == 0x19000800u) return need(GUEST_A64_LRCPC3);    // LDIAPP, STILP, ...
    uint32_t pair = insn & 0xffc00000u;
    if (pair == 0x68800000u || pair == 0x69000000u || pair == 0x69800000u) return need(GUEST_A64_MTE); // STGP
    if ((insn & 0xff200400u) == 0xf8200400u) return need(GUEST_A64_PACA);      // LDRAA, LDRAB
    return need(NONE);
}

// The cryptographic extensions, wherever their encodings lie.
static int crypto(uint32_t insn, GuestIsaRequirement *r) {
    GuestCpuFeature f = NONE;
    if ((insn & 0xffffcc00u) == 0x4e284800u) {
        f = GUEST_A64_AES; // AESE, AESD, AESMC, AESIMC
    } else if ((insn & 0xff208c00u) == 0x5e000000u) {
        unsigned opcode = bits(insn, 12, 3);
        f = opcode < 4 ? GUEST_A64_SHA1 : opcode < 7 ? GUEST_A64_SHA2 : UNRECORDED;
    } else if ((insn & 0xffffcc00u) == 0x5e280800u) {
        unsigned opcode = bits(insn, 12, 5);
        f = opcode < 2 ? GUEST_A64_SHA1 : opcode == 2 ? GUEST_A64_SHA2 : UNRECORDED;
    } else if ((insn & 0xffe0b000u) == 0xce608000u) {
        unsigned opcode = bits(insn, 10, 2);
        if (!bits(insn, 14, 1)) f = opcode < 3 ? GUEST_A64_SHA512 : GUEST_A64_SHA3; // SHA512H..SU1, RAX1
        else f = opcode < 2 ? GUEST_A64_SM3 : opcode == 2 ? GUEST_A64_SM4 : UNRECORDED; // SM3PARTW1/2, SM4EKEY
    } else if ((insn & 0xfffff800u) == 0xcec08000u) {
        f = bits(insn, 10, 1) ? GUEST_A64_SM4 : GUEST_A64_SHA512; // SM4E, SHA512SU0
    } else if ((insn & 0xff808000u) == 0xce000000u) {
        unsigned op = bits(insn, 21, 2);
        f = op < 2 ? GUEST_A64_SHA3 : op == 2 ? GUEST_A64_SM3 : UNRECORDED; // EOR3, BCAX, SM3SS1
    } else if ((insn & 0xffe00000u) == 0xce800000u) {
        f = GUEST_A64_SHA3; // XAR
    } else if ((insn & 0xffe0c000u) == 0xce408000u) {
        f = GUEST_A64_SM3; // SM3TT1A ... SM3TT2B
    } else if ((insn & 0xbf20fc00u) == 0x0e20e000u && bits(insn, 22, 2) == 3) {
        f = GUEST_A64_PMULL; // PMULL{2} .1Q
    } else {
        return 0;
    }
    *r = need(f);
    return 1;
}

// Scalar floating point (M 0 S 11110 ...).
static GuestIsaRequirement scalar_fp(uint32_t insn) {
    if ((insn & 0xfffffc00u) == 0x1e7e0000u) return need(GUEST_A64_JSCVT); // FJCVTZS
    if ((insn & 0xfffffc00u) == 0x1e634000u) return need(GUEST_A64_BF16);  // BFCVT
    unsigned ftype = bits(insn, 22, 2), opcode = bits(insn, 15, 6);
    int one_source = bits(insn, 21, 1) && bits(insn, 10, 5) == 0x10;
    if (one_source && ftype < 2 && (opcode & 0x3c) == 0x10) return need(GUEST_A64_FRINT); // FRINT32Z ... FRINT64X
    // Half precision, except FCVT from it, which ARMv8.0 has.
    if (ftype == 3 && !(one_source && (opcode & 0x3c) == 0x04)) return need(GUEST_A64_FPHP);
    return need(NONE);
}

// Advanced SIMD (vector and scalar).
static GuestIsaRequirement advanced_simd(uint32_t insn) {
    unsigned u = bits(insn, 29, 1), size = bits(insn, 22, 2);
    // Half precision.
    if ((insn & 0x9f60c400u) == 0x0e400400u || (insn & 0xdf60c400u) == 0x5e400400u || // three same
        (insn & 0x9f7e0c00u) == 0x0e780800u || (insn & 0xdf7e0c00u) == 0x5e780800u || // two-register misc
        (insn & 0xbff8fc00u) == 0x0f00fc00u)                                            // FMOV (vector, half)
        return need(GUEST_A64_ASIMDHP);
    if ((insn & 0xbf3e0c00u) == 0x0e300800u || (insn & 0xff3e0c00u) == 0x5e300800u) { // across lanes, pairwise
        unsigned opcode = bits(insn, 12, 5);
        int vector = !bits(insn, 30, 1) || !bits(insn, 28, 1);
        if (opcode == 0x0c || opcode == 0x0f || (!vector && opcode == 0x0d)) return need(GUEST_A64_ASIMDHP);
        return need(NONE);
    }
    if ((insn & 0x9f200400u) == 0x0e200400u) { // three same
        unsigned opcode = bits(insn, 11, 5);
        if ((size == 0 || size == 2) && ((!u && opcode == 0x1d) || (u && opcode == 0x19)))
            return need(GUEST_A64_ASIMDFHM); // FMLAL, FMLSL, FMLAL2, FMLSL2
        return need(NONE);
    }
    if ((insn & 0x9f208400u) == 0x0e008400u) { // three same, extension
        unsigned opcode = bits(insn, 11, 4);
        if (opcode <= 1) return need(u ? GUEST_A64_ASIMDRDM : UNRECORDED); // SQRDMLAH, SQRDMLSH
        if (opcode == 2 && size == 2) return need(GUEST_A64_ASIMDDP);       // SDOT, UDOT
        if (opcode == 3 && size == 2 && !u) return need(GUEST_A64_I8MM);    // USDOT
        if ((opcode == 4 || opcode == 5) && size == 2) return need(GUEST_A64_I8MM); // SMMLA, UMMLA, USMMLA
        if (u && (opcode & 0xc) == 0x8) return need(GUEST_A64_FCMA);        // FCMLA
        if (u && (opcode == 12 || opcode == 14)) return need(GUEST_A64_FCMA); // FCADD
        if (u && ((opcode == 13 && size == 1) || (opcode == 15 && (size == 1 || size == 3))))
            return need(GUEST_A64_BF16); // BFMMLA, BFDOT, BFMLALB, BFMLALT
        return need(UNRECORDED);
    }
    if ((insn & 0xdf208400u) == 0x5e008400u) // scalar three same, extension
        return need(bits(insn, 11, 4) <= 1 && u ? GUEST_A64_ASIMDRDM : UNRECORDED);
    if ((insn & 0x9f000400u) == 0x0f000000u || (insn & 0xdf000400u) == 0x5f000000u) { // by element
        unsigned opcode = bits(insn, 12, 4);
        int vector = !bits(insn, 28, 1);
        if (size == 0 && (opcode == 1 || opcode == 5 || opcode == 9)) return need(GUEST_A64_ASIMDHP);
        if (u && (opcode == 13 || opcode == 15)) return need(GUEST_A64_ASIMDRDM); // SQRDMLAH, SQRDMLSH
        if (!vector) return need(NONE);
        if (opcode == 14 && size == 2) return need(GUEST_A64_ASIMDDP); // SDOT, UDOT
        if (!u && opcode == 15) return need(size & 1 ? GUEST_A64_BF16 : GUEST_A64_I8MM); // BFDOT, BFMLAL; SUDOT, USDOT
        if (u && (opcode & 1) && opcode < 8) return need(GUEST_A64_FCMA); // FCMLA
        if (size == 2 && ((!u && (opcode == 0 || opcode == 4)) || (u && (opcode == 8 || opcode == 12))))
            return need(GUEST_A64_ASIMDFHM); // FMLAL, FMLSL, FMLAL2, FMLSL2
        return need(NONE);
    }
    if ((insn & 0x9f3e0c00u) == 0x0e200800u) { // two-register misc
        unsigned opcode = bits(insn, 12, 5);
        if (opcode >= 0x1e && size < 2) return need(GUEST_A64_FRINT); // FRINT32Z ... FRINT64X
        if (!u && opcode == 0x16 && size == 2) return need(GUEST_A64_BF16); // BFCVTN
        return need(NONE);
    }
    return need(NONE);
}

GuestIsaRequirement aarch64_isa_requirement(uint32_t insn) {
    unsigned op0 = bits(insn, 25, 4);
    switch (op0) {
    case 0x0: return need(bits(insn, 31, 1) ? GUEST_A64_SME : UNRECORDED); // SME; UDF
    case 0x2: return need(GUEST_A64_SVE);
    case 0x1: case 0x3: return need(UNRECORDED);
    case 0x8: case 0x9: return data_immediate(insn);
    case 0xa: case 0xb: return branch_system(insn);
    case 0x5: case 0xd: return data_register(insn);
    case 0x7: case 0xf: {
        GuestIsaRequirement r;
        if (crypto(insn, &r)) return r;
        return bits(insn, 28, 1) && !bits(insn, 30, 1) ? scalar_fp(insn) : advanced_simd(insn);
    }
    default: return load_store(insn); // x1x0
    }
}

#undef WORD_BIT
#define WORD_BIT(feature) (UINT64_C(1) << ((feature) % 64))
#define HWCAP(feature) [GUEST_CPU_AARCH64_HWCAP] = WORD_BIT(feature)
const GuestIsaTranslator aarch64_isa_translator = {
    .machine = GUEST_AARCH64,
    .emulated = {[GUEST_CPU_AARCH64_HWCAP] = WORD_BIT(GUEST_A64_ATOMICS) | WORD_BIT(GUEST_A64_LRCPC)},
    .carried =
        {
            [GUEST_CPU_AARCH64_HWCAP] =
                WORD_BIT(GUEST_A64_FP) | WORD_BIT(GUEST_A64_ASIMD) | WORD_BIT(GUEST_A64_AES) |
                WORD_BIT(GUEST_A64_PMULL) | WORD_BIT(GUEST_A64_SHA1) | WORD_BIT(GUEST_A64_SHA2) |
                WORD_BIT(GUEST_A64_CRC32) | WORD_BIT(GUEST_A64_ATOMICS) | WORD_BIT(GUEST_A64_FPHP) |
                WORD_BIT(GUEST_A64_ASIMDHP) | WORD_BIT(GUEST_A64_CPUID) | WORD_BIT(GUEST_A64_ASIMDRDM) |
                WORD_BIT(GUEST_A64_JSCVT) | WORD_BIT(GUEST_A64_FCMA) | WORD_BIT(GUEST_A64_LRCPC) |
                WORD_BIT(GUEST_A64_DCPOP) | WORD_BIT(GUEST_A64_SHA3) | WORD_BIT(GUEST_A64_SM3) |
                WORD_BIT(GUEST_A64_SM4) | WORD_BIT(GUEST_A64_ASIMDDP) | WORD_BIT(GUEST_A64_SHA512) |
                WORD_BIT(GUEST_A64_ASIMDFHM) | WORD_BIT(GUEST_A64_DIT) | WORD_BIT(GUEST_A64_USCAT) |
                WORD_BIT(GUEST_A64_ILRCPC) | WORD_BIT(GUEST_A64_FLAGM) | WORD_BIT(GUEST_A64_SSBS) |
                WORD_BIT(GUEST_A64_SB),
            [GUEST_CPU_AARCH64_HWCAP2] =
                WORD_BIT(GUEST_A64_DCPODP) | WORD_BIT(GUEST_A64_FLAGM2) | WORD_BIT(GUEST_A64_FRINT) |
                WORD_BIT(GUEST_A64_I8MM) | WORD_BIT(GUEST_A64_BF16) | WORD_BIT(GUEST_A64_DGH) |
                WORD_BIT(GUEST_A64_RNG) | WORD_BIT(GUEST_A64_ECV) | WORD_BIT(GUEST_A64_AFP) |
                WORD_BIT(GUEST_A64_RPRES) | WORD_BIT(GUEST_A64_EBF16) | WORD_BIT(GUEST_A64_CSSC) |
                WORD_BIT(GUEST_A64_RPRFM) | WORD_BIT(GUEST_A64_HBC),
        },
};
#undef HWCAP
#undef WORD_BIT
