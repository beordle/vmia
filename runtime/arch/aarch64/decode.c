// The AArch64 front end (decode.h): translate_insn's classification, moved here from
// shadow_emit.c without a change of what it decides.
#include "decode.h"
#include "insn_isa.h"
#include "shadow_abi.h"

#include <string.h>

enum { FN_LINUX_SVC = 0xd4000001u };

static void plan_add(RegPlan *p, unsigned shift, unsigned reg, unsigned access) {
    if (reg == 31 || !access) return;
    p->fields[p->count++] = (RegField){shift, reg, access};
}

static int vreg_slot(unsigned reg) { return reg == 18 || (reg >= 26 && reg <= 28); }

unsigned aarch64_struct_bytes(uint32_t insn) {
    if (!(insn & 1u << 24)) {
        static const unsigned char registers[16] = {4, 0, 4, 0, 3, 0, 3, 1, 2, 0, 2};
        return registers[(insn >> 12) & 15u] * (insn & 1u << 30 ? 16u : 8u);
    }
    unsigned elements = ((insn >> 13) & 1u) << 1 | ((insn >> 21) & 1u);
    unsigned scale = (insn >> 14) & 3u, size = (insn >> 10) & 3u;
    if (scale == 3) scale = size; // LDnR
    else if (scale == 2 && (size & 1u)) scale = 3;
    return (elements + 1) << scale;
}

static void set(AArch64Decoded *d, AArch64DecodedKind kind) { d->kind = kind; }

static void mem(AArch64Decoded *d, WindowForm form, int writeback) {
    d->kind = AARCH64_DECODED_MEM;
    d->form = form;
    d->writeback = writeback;
}

static void trap(AArch64Decoded *d, unsigned kind) {
    d->kind = AARCH64_DECODED_TRAP;
    d->trap = kind;
}

// Group A: Data Processing -- Immediate (op0 = 100x)
static void decode_dp_immediate(uint32_t insn, uint64_t pc, AArch64Decoded *d) {
    unsigned rd = d->rd, rn = d->rn, rm = d->rm;
    RegPlan *plan = &d->plan;
    if ((insn & 0x1f000000u) == 0x10000000u) {
        if (rd == 31) return set(d, AARCH64_DECODED_NOTHING);
        uint32_t imm = (((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3u);
        int64_t off = aarch64_sign_extend(imm, 21);
        d->address = (insn & 0x80000000u) ? ((pc & ~(uint64_t)4095u) + (uint64_t)(off * 4096)) : (pc + (uint64_t)off);
        return set(d, AARCH64_DECODED_ADR);
    }
    if ((insn & 0x1f000000u) == 0x11000000u || (insn & 0x1f800000u) == 0x12000000u) {
        plan_add(plan, 0, rd, RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
        // ADD, SUB (immediate) and the logical immediates (not ADDG, SUBG): with SP, in a window
        int logical = (insn & 0x1f800000u) == 0x12000000u;
        if ((insn & 0x1f800000u) == 0x11000000u || logical) {
            d->logical = logical;
            return set(d, AARCH64_DECODED_DATA_SP);
        }
        return set(d, AARCH64_DECODED_PLAIN);
    }
    if ((insn & 0x1f800000u) == 0x12800000u) {
        unsigned opc = (insn >> 29) & 3u;
        plan_add(plan, 0, rd, opc == 3u ? RU_RW : RU_WRITE);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    if ((insn & 0x1f800000u) == 0x13000000u) {
        unsigned opc = (insn >> 29) & 3u;
        plan_add(plan, 0, rd, opc == 1u ? RU_RW : RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    if ((insn & 0x1f800000u) == 0x13800000u) {
        plan_add(plan, 0, rd, RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 16, rm, RU_READ);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    set(d, AARCH64_DECODED_COPY);
}

// Group B: Branches, Exception Generating, System (op0 = 101x)
static void decode_branch_system(uint32_t insn, uint64_t pc, const GuestCpuModel *cpu, AArch64Decoded *d) {
    unsigned rd = d->rd, rn = d->rn;
    RegPlan *plan = &d->plan;
    if ((insn & 0x7c000000u) == 0x14000000u) {
        d->target = pc + (uint64_t)(aarch64_sign_extend(insn & 0x03ffffffu, 26) * 4);
        return set(d, insn & 0x80000000u ? AARCH64_DECODED_BL : AARCH64_DECODED_B);
    }
    if ((insn & 0xff000000u) == 0x54000000u) { // B.cond, BC.cond
        d->target = pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x7ffffu, 19) * 4);
        return set(d, AARCH64_DECODED_BCOND);
    }
    if ((insn & 0x7e000000u) == 0x34000000u) {
        d->target = pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x7ffffu, 19) * 4);
        return set(d, AARCH64_DECODED_CBZ);
    }
    if ((insn & 0x7e000000u) == 0x36000000u) {
        d->target = pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x3fffu, 14) * 4);
        return set(d, AARCH64_DECODED_TBZ);
    }
    uint32_t ind = insn & 0xfffffc1fu;
    if (ind == 0xd61f0000u) return set(d, AARCH64_DECODED_BR);
    if (ind == 0xd63f0000u) return set(d, AARCH64_DECODED_BLR);
    if (ind == 0xd65f0000u) return set(d, AARCH64_DECODED_RET);
    if ((insn & 0xffe0001fu) == 0xd4000001u) {
        if (insn == FN_LINUX_SVC) return set(d, AARCH64_DECODED_SVC);
        return trap(d, FN_TRAP_RAW_SVC);
    }
    if ((insn & 0xffe0001fu) == 0xd4200000u || (insn & 0xffe0001fu) == 0xd4400000u) return trap(d, FN_TRAP_BRK);
    if ((insn & 0xffc00000u) == 0xd5000000u) {
        uint32_t sysop = insn & ~31u;
        // HINT #imm (NOP, YIELD, WFE, WFI, SEV, SEVL, PACIASP/AUTIASP/BTI in hint space): Rt is 31.
        if ((insn & 0xfffff01fu) == 0xd503201fu)
            return set(d, insn == 0xd503201fu ? AARCH64_DECODED_NOP : AARCH64_DECODED_COPY);
        // DSB (SSBB and PSSBB among them) and ISB (shadow_emit.c, "Cache maintenance").
        uint32_t barrier = insn & 0xfffff0ffu;
        if (barrier == 0xd503309fu || barrier == 0xd50330dfu) {
            d->isb = barrier == 0xd50330dfu;
            return set(d, AARCH64_DECODED_BARRIER);
        }
        // CLREX, DMB, SB: Rt is 31 (no GPR operand).
        if (barrier == 0xd503305fu || barrier == 0xd50330bfu || insn == 0xd50330ffu)
            return set(d, AARCH64_DECODED_COPY);
        // PSTATE immediate writes (CFINV, XAFLAG, AXFLAG, MSR SSBS/DIT/TCO, #imm): Rt is 31.
        if (insn == 0xd500401fu || insn == 0xd500403fu || insn == 0xd500405fu ||
            barrier == 0xd503403fu || barrier == 0xd503405fu || barrier == 0xd503409fu)
            return set(d, AARCH64_DECODED_COPY);
        // WFET, WFIT: read Rd (must remap virtual registers x18/x26..x28).
        if ((insn & 0xffffffc0u) == 0xd5031000u) {
            plan_add(plan, 0, rd, RU_READ);
            return set(d, AARCH64_DECODED_PLAIN);
        }
        if (sysop == 0xd53bd040u) return set(d, rd == 31 ? AARCH64_DECODED_NOTHING : AARCH64_DECODED_READ_TLS);
        if (sysop == 0xd51bd040u) return set(d, AARCH64_DECODED_WRITE_TLS);
        // TPIDRRO_EL0: 0 for 64-bit Linux EL0 tasks; never leak host macOS pthread TSD base!
        if (sysop == 0xd53bd060u) {
            if (rd == 31) return set(d, AARCH64_DECODED_NOTHING);
            d->value = 0;
            return set(d, AARCH64_DECODED_READ_VALUE);
        }
        if (sysop == 0xd53b0020u) {
            if (rd == 31) return set(d, AARCH64_DECODED_NOTHING);
            d->value = FN_CTR_EL0;
            return set(d, AARCH64_DECODED_READ_VALUE);
        }
        // The CPU ID registers Linux lets user code read (S3_0_C0_C{0..7}_{0..7}), which would
        // trap with SIGILL in user mode on Darwin / Windows ARM64: they read what the guest's CPU
        // model says (abi/cpu_model.h), as AT_HWCAP does.
        uint64_t id_val;
        if (!guest_cpu_aarch64_id_register(cpu, sysop, &id_val)) {
            if (rd == 31) return set(d, AARCH64_DECODED_NOTHING);
            d->value = id_val;
            return set(d, AARCH64_DECODED_READ_VALUE);
        }
        if (sysop == 0xd50b7520u) return set(d, AARCH64_DECODED_IC_IVAU);
        // DC CVAU, CIVAC, CVAC, CVAP, CVADP: the host's caches are the host's.
        if (sysop == 0xd50b7b20u || sysop == 0xd50b7e20u || sysop == 0xd50b7a20u || sysop == 0xd50b7c20u ||
            sysop == 0xd50b7d20u)
            return set(d, AARCH64_DECODED_NOP);
        if (sysop == 0xd50b7420u) return set(d, AARCH64_DECODED_DC_ZVA);
        // Strict allowlist of safe EL0 MRS registers (remaps Rd so host x28/x18 are never touched):
        if (sysop == 0xd53b00e0u /* DCZID_EL0 */ ||
            sysop == 0xd53b2400u /* RNDR */      || sysop == 0xd53b2420u /* RNDRRS */ ||
            sysop == 0xd53b4200u /* NZCV */      || sysop == 0xd53b42a0u /* DIT */    ||
            sysop == 0xd53b42c0u /* SSBS */      || sysop == 0xd53b42e0u /* TCO */    ||
            sysop == 0xd53b4400u /* FPCR */      || sysop == 0xd53b4420u /* FPSR */   ||
            sysop == 0xd53be000u /* CNTFRQ_EL0 */|| sysop == 0xd53be040u /* CNTVCT_EL0 */ ||
            sysop == 0xd53be0c0u /* CNTVCTSS_EL0 */) {
            plan_add(plan, 0, rd, RU_WRITE);
            return set(d, AARCH64_DECODED_PLAIN);
        }
        // Strict allowlist of safe EL0 MSR registers (remaps Rd so host x28/x18 are never read):
        if (sysop == 0xd51b4200u /* NZCV */ || sysop == 0xd51b42a0u /* DIT */  ||
            sysop == 0xd51b42c0u /* SSBS */ || sysop == 0xd51b42e0u /* TCO */  ||
            sysop == 0xd51b4400u /* FPCR */ || sysop == 0xd51b4420u /* FPSR */) {
            plan_add(plan, 0, rd, RU_READ);
            return set(d, AARCH64_DECODED_PLAIN);
        }
        return set(d, AARCH64_DECODED_ILLEGAL);
    }
    // Never fall through to raw COPY in Group B (op0 = 101x): any unhandled branch (such as
    // PAC BRAA/BLRAA/RETAA under --cpu host, ERET, DRPS) or exception instruction (HVC, SMC, DCPS)
    // traps cleanly with SIGILL instead of escaping shadow translation.
    (void)rn;
    set(d, AARCH64_DECODED_ILLEGAL);
}

// Group C: Data Processing -- Register (op0 = x101)
static void decode_dp_register(uint32_t insn, AArch64Decoded *d) {
    unsigned rd = d->rd, rn = d->rn, rm = d->rm, ra = d->ra;
    RegPlan *plan = &d->plan;
    if ((insn & 0x1fe00c10u) == 0x1a400000u) {
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 16, rm, RU_READ);
    } else if ((insn & 0x1fe00c10u) == 0x1a400800u) {
        plan_add(plan, 5, rn, RU_READ);
    } else if ((insn & 0x5fe00000u) == 0x5ac00000u) {
        // 1-source PAuth (PACIA/AUTIA/XPACI, 0xdac1xxxx) reads AND writes Rd.
        plan_add(plan, 0, rd, (insn & 0xffff8000u) == 0xdac10000u ? RU_RW : RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
    } else if ((insn & 0x1f000000u) == 0x1b000000u) {
        plan_add(plan, 0, rd, RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 10, ra, RU_READ);
        plan_add(plan, 16, rm, RU_READ);
    } else {
        plan_add(plan, 0, rd, RU_WRITE);
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 16, rm, RU_READ);
        // ADD, SUB (extended register): with SP, in a window
        if ((insn & 0x1f200000u) == 0x0b200000u) {
            d->logical = 0;
            return set(d, AARCH64_DECODED_DATA_SP);
        }
    }
    set(d, AARCH64_DECODED_PLAIN);
}

// Group D: Data Processing -- Scalar FP & AdvSIMD (op0 = x111)
static void decode_simd_fp(uint32_t insn, AArch64Decoded *d) {
    unsigned rd = d->rd, rn = d->rn;
    RegPlan *plan = &d->plan;
    if ((insn & 0x5f20fc00u) == 0x1e200000u) {
        unsigned opc = (insn >> 16) & 7u;
        if (opc == 2u || opc == 3u || opc == 7u) plan_add(plan, 5, rn, RU_READ);
        else plan_add(plan, 0, rd, RU_WRITE);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    if ((insn & 0x5f200000u) == 0x1e000000u) {
        unsigned opc = (insn >> 16) & 7u;
        if (opc == 2u || opc == 3u) plan_add(plan, 5, rn, RU_READ);
        else plan_add(plan, 0, rd, RU_WRITE);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    // Bit 29 separates vector-to-vector INS from the GPR copies. For vector INS, bits [14:11]
    // select the source lane, not the opcode.
    uint32_t copy = insn & 0xbfe0fc00u;
    if (copy == 0x0e000c00u || copy == 0x0e001c00u) {
        plan_add(plan, 5, rn, RU_READ);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    if (copy == 0x0e002c00u || copy == 0x0e003c00u) {
        plan_add(plan, 0, rd, RU_WRITE);
        return set(d, AARCH64_DECODED_PLAIN);
    }
    set(d, AARCH64_DECODED_COPY);
}

// Group E: Loads and Stores (op0 = x1x0)
static void decode_load_store(uint32_t insn, uint64_t pc, AArch64Decoded *d) {
    unsigned rd = d->rd, rn = d->rn, rm = d->rm, ra = d->ra;
    RegPlan *plan = &d->plan;
    if ((insn & 0x3b000000u) == 0x18000000u) {
        unsigned vec = (insn >> 26) & 1u;
        unsigned opc = insn >> 30;
        if (!vec && opc == 3u) return set(d, AARCH64_DECODED_NOP);
        if (opc == 3u) return set(d, AARCH64_DECODED_COPY); // no LDR literal of SIMD&FP has it
        d->address = pc + (uint64_t)(aarch64_sign_extend((insn >> 5) & 0x7ffffu, 19) * 4);
        return set(d, AARCH64_DECODED_LITERAL);
    }
    if ((insn & 0x3b000000u) == 0x39000000u) {
        unsigned vec = (insn >> 26) & 1u;
        unsigned size = insn >> 30;
        unsigned opc = (insn >> 22) & 3u;
        if (!vec && size == 3u && opc == 2u) return set(d, AARCH64_DECODED_NOP);
        plan_add(plan, 5, rn, RU_READ);
        if (!vec) plan_add(plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
        return mem(d, WINDOW_UNSIGNED, 0);
    }
    if ((insn & 0x3b200000u) == 0x38000000u) {
        unsigned vec = (insn >> 26) & 1u;
        unsigned size = insn >> 30;
        unsigned opc = (insn >> 22) & 3u;
        unsigned mode = (insn >> 10) & 3u;
        if (!vec && size == 3u && opc == 2u && mode == 0u) return set(d, AARCH64_DECODED_NOP);
        int wb = (mode == 1u || mode == 3u);
        plan_add(plan, 5, rn, wb ? RU_RW : RU_READ);
        if (!vec) plan_add(plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
        return mem(d, WINDOW_IMM9, wb);
    }
    if ((insn & 0x3b200c00u) == 0x38200800u) {
        unsigned vec = (insn >> 26) & 1u;
        unsigned size = insn >> 30;
        unsigned opc = (insn >> 22) & 3u;
        if (!vec && size == 3u && opc == 2u) return set(d, AARCH64_DECODED_NOP);
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 16, rm, RU_READ);
        if (!vec) plan_add(plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
        return mem(d, WINDOW_REGISTER, 0);
    }
    if ((insn & 0x3a000000u) == 0x28000000u) {
        unsigned vec = (insn >> 26) & 1u;
        unsigned mode = (insn >> 23) & 3u;
        unsigned is_load = (insn >> 22) & 1u;
        int wb = (mode == 1u || mode == 3u);
        plan_add(plan, 5, rn, wb ? RU_RW : RU_READ);
        if (!vec) {
            plan_add(plan, 0, rd, is_load ? RU_WRITE : RU_READ);
            plan_add(plan, 10, ra, is_load ? RU_WRITE : RU_READ);
        }
        return mem(d, WINDOW_PAIR, wb);
    }
    if ((insn & 0x3f000000u) == 0x08000000u) {
        if ((insn & 0x3fa07c00u) == 0x08a07c00u) {
            plan_add(plan, 16, rm, RU_RW);
            plan_add(plan, 5, rn, RU_READ);
            plan_add(plan, 0, rd, RU_READ);
            return mem(d, WINDOW_PLAIN, 0);
        }
        if ((insn & 0xbfa07c00u) == 0x08207c00u) {
            // A CASP of the engine's registers cannot be rewritten in place: its LL/SC loop can
            // (the emulation, which works on any host).
            if (vreg_slot(rm) || vreg_slot(rm + 1) || vreg_slot(rd) || vreg_slot(rd + 1))
                return set(d, AARCH64_DECODED_LSE_EMULATE);
            plan_add(plan, 5, rn, RU_READ);
            return mem(d, WINDOW_PLAIN, 0);
        }
        unsigned o2 = (insn >> 23) & 1u;
        unsigned is_load = (insn >> 22) & 1u;
        unsigned o1 = (insn >> 21) & 1u;
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 0, rd, is_load ? RU_WRITE : RU_READ);
        if (o1) plan_add(plan, 10, ra, is_load ? RU_WRITE : RU_READ);
        if (!is_load && !o2) plan_add(plan, 16, rm, RU_WRITE);
        return mem(d, WINDOW_PLAIN, 0);
    }
    if ((insn & 0x3f200c00u) == 0x38200000u) {
        unsigned o3 = (insn >> 15) & 1u, opc = (insn >> 12) & 7u;
        int is_ldapr = (insn & 0x3ffffc00u) == 0x38bfc000u;
        if (o3 && opc != 0u && !is_ldapr) return set(d, AARCH64_DECODED_ILLEGAL); // FEAT_LS64 (8-reg) / unallocated
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 0, rd, RU_WRITE);
        if (!is_ldapr) plan_add(plan, 16, rm, RU_READ);
        return mem(d, WINDOW_PLAIN, 0);
    }
    if ((insn & 0x3f200c00u) == 0x19000000u) {
        unsigned opc = (insn >> 22) & 3u;
        plan_add(plan, 5, rn, RU_READ);
        plan_add(plan, 0, rd, opc == 0u ? RU_READ : RU_WRITE);
        return mem(d, WINDOW_RCPC, 0);
    }
    if ((insn & 0xbe000000u) == 0x0c000000u) {
        int post = (insn & 0x00800000u) != 0;
        plan_add(plan, 5, rn, post ? RU_RW : RU_READ);
        if (post && rm != 31u) plan_add(plan, 16, rm, RU_READ);
        return mem(d, WINDOW_STRUCT, post);
    }
    trap(d, FN_TRAP_UNSUPPORTED);
}

void aarch64_decode(uint32_t insn, uint64_t pc, const GuestIsaPolicy *isa, const GuestCpuModel *cpu,
                    AArch64Decoded *d) {
    d->plan.count = 0;
    d->insn = insn;
    d->pc = pc;
    d->rd = insn & 31u;
    d->rn = (insn >> 5) & 31u;
    d->ra = (insn >> 10) & 31u;
    d->rm = (insn >> 16) & 31u;
    // The guest's instruction set (insn_isa.h): enforce for a named baseline, and also emulate
    // host-missing instructions (LSE atomics, LDAPR) when `isa->emulated` is populated (e.g. Darwin
    // binaries running on an ARMv8.0-A host).
    if (isa) {
        if (isa->enforced) {
            GuestIsaRequirement requirement = aarch64_isa_requirement(insn);
            switch (guest_isa_action(isa, &requirement)) {
            case GUEST_ISA_FORBID: return set(d, AARCH64_DECODED_ILLEGAL);
            case GUEST_ISA_LEGACY: return set(d, AARCH64_DECODED_LEGACY);
            case GUEST_ISA_EMULATE:
                if (requirement.op == AARCH64_ISA_OP_LDAPR) {
                    insn = (insn & 0xc00003ffu) | 0x08dffc00u; // LDAPR{B,H,} -> LDAR{B,H,}
                    d->insn = insn;
                    break;
                }
                return set(d, AARCH64_DECODED_LSE_EMULATE);
            case GUEST_ISA_RUN: break;
            }
        } else if (isa->emulated[GUEST_CPU_AARCH64_HWCAP]) {
            GuestIsaRequirement requirement = aarch64_isa_requirement(insn);
            if (requirement.op && guest_cpu_words_have(isa->emulated, requirement.feature)) {
                if (requirement.op == AARCH64_ISA_OP_LDAPR) {
                    insn = (insn & 0xc00003ffu) | 0x08dffc00u; // LDAPR{B,H,} -> LDAR{B,H,}
                    d->insn = insn;
                } else {
                    return set(d, AARCH64_DECODED_LSE_EMULATE);
                }
            } else if (requirement.feature != GUEST_CPU_FEATURE_NONE &&
                       !guest_cpu_words_have(isa->native, requirement.feature)) {
                if (requirement.legacy) return set(d, AARCH64_DECODED_LEGACY);
                // Host lacks this ARMv8.1+ extension: trap directly to safe_point (FN_TRAP_ILLEGAL ->
                // ILL_ILLOPN) so aarch64_advsimd_exec can emulate it without relying on host SIGILL
                // delivery (which vendor Vulkan drivers such as Adreno can reset to SIG_DFL).
                return set(d, AARCH64_DECODED_ILLEGAL);
            }
        }
    }
    unsigned op0 = (insn >> 25) & 0xfu;
    if ((op0 & 0xeu) == 0x8u) return decode_dp_immediate(insn, pc, d);
    if ((op0 & 0xeu) == 0xau) return decode_branch_system(insn, pc, cpu, d);
    if ((op0 & 0x7u) == 0x5u) return decode_dp_register(insn, d);
    if ((op0 & 0x7u) == 0x7u) return decode_simd_fp(insn, d);
    if ((op0 & 0x5u) == 0x4u) return decode_load_store(insn, pc, d);
    // SVE and SME, whose loads and stores a window would have to rewrite ("Guest windows").
    if (op0 == 2 || (op0 == 0 && insn >> 31)) return set(d, AARCH64_DECODED_SVE_SME);
#ifdef __APPLE__
    // Apple Silicon AMX coprocessor instructions (0x00201000 | (op << 5) | rt, op 0..22).
    if ((insn & 0xfffff000u) == 0x00201000u) {
        unsigned amx_op = (insn >> 5) & 0x1fu;
        if (amx_op == 17u) return set(d, AARCH64_DECODED_COPY); // AMX_SET / AMX_CLR
        if (amx_op <= 22u) {
            plan_add(&d->plan, 0, insn & 0x1fu, RU_READ);
            return set(d, AARCH64_DECODED_PLAIN);
        }
    }
#endif
    // Unallocated op0 space (UDF, 0001, 0011): trap cleanly as illegal rather than raw COPY.
    set(d, AARCH64_DECODED_ILLEGAL);
}
