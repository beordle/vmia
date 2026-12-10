// CBMC Exhaustive 32-Bit Formal Verification of VMIA's AArch64 Shadow Decoder
// Directly #includes PRODUCTION runtime/arch/aarch64/decode.c & insn_isa.c & abi/isa_policy.c!
//
// Symbolically proves over ALL 2^32 = 4,294,967,296 possible 32-bit AArch64 instructions,
// across BOTH named CPU baselines (isa.enforced == 1) AND --cpu host (isa.enforced == 0):
//   1. Zero Branch Escape: NO unconditional branch (B/BL), conditional branch (B.cond/BC.cond),
//      compare/test branch (CBZ/CBNZ/TBZ/TBNZ), indirect branch (BR/BLR/RET), PAC branch
//      (BRAA/BRAB/BRAAZ/BRABZ/BLRAA/BLRAB/BLRAAZ/BLRABZ/RETAA/RETAB), or exception return
//      (ERET/ERETAA/ERETAB/DRPS) can EVER decode as COPY or PLAIN.
//   2. Zero Exception-Generation Escape: NO instruction in 0xd4xxxxxx (SVC, HVC, SMC, BRK, HLT,
//      DCPS1/2/3) can EVER decode as COPY or PLAIN.
//   3. Zero Host TLS Leak: MRS/MSR TPIDR_EL0 and TPIDRRO_EL0 NEVER decode as COPY or PLAIN
//      (MRS TPIDRRO_EL0 reads deterministic 0 instead of host macOS pthread TSD; MSR traps ILLEGAL).
//   4. Zero Host Reserved-Register Clobber (x18, x26, x27, x28) in Group B (op0 = 101x):
//      - Every instruction in Group B returning COPY has NO GPR operand (Rt == 31).
//      - Every MRS/MSR/WFET/WFIT returning PLAIN registers Rd in d.plan so shadow_emit remaps
//        x18/x26/x27/x28 instead of touching host x28 (AArch64ThreadState *) or Darwin x18.

#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);
extern int nondet_int(void);

#include "../../runtime/abi/cpu_model.h"

// Exact symbolic over-approximation of guest_cpu_aarch64_id_register() (runtime/abi/cpu_model.c:668):
// matches S3_0_C0_C{0..7}_{0..7} and returns an arbitrary 64-bit model value (proving decode for ALL models).
int guest_cpu_aarch64_id_register(const GuestCpuModel *model, uint32_t mrs, uint64_t *value) {
    (void)model;
    if ((mrs & 0xfffff81fu) != 0xd5380000u) return -1;
    *value = nondet_u64();
    return 0;
}
int guest_cpu_host(GuestMachine a, GuestCpuModel *m) { (void)a, (void)m; return 0; }
const char *guest_cpu_model_init(GuestCpuModel *m, GuestMachine a, GuestCpuBaseline b, const GuestCpuModel *h,
                                 const uint64_t *e) {
    (void)m, (void)a, (void)b, (void)h, (void)e;
    return NULL;
}
const char *guest_cpu_model_check(const GuestCpuModel *m, const GuestCpuModel *h, const uint64_t *e, GuestCpuShortfall *s) {
    (void)m, (void)h, (void)e, (void)s;
    return NULL;
}

// Directly include the EXACT production ISA policy + AArch64 ISA table + AArch64 decoder!
#include "../../runtime/abi/isa_policy.c"
#include "../../runtime/arch/aarch64/insn_isa.c"
#include "../../runtime/arch/aarch64/decode.c"

static int plan_remaps_rd_access(const RegPlan *p, unsigned rd, unsigned need_access) {
    if (rd == 31u) return 1;
    for (unsigned i = 0; i < p->count; ++i) {
        if (p->fields[i].shift == 0u && p->fields[i].reg == rd) {
            if (need_access ? ((p->fields[i].access & need_access) == need_access) : (p->fields[i].access != 0u))
                return 1;
        }
    }
    return 0;
}

static int plan_remaps_rd(const RegPlan *p, unsigned rd) { return plan_remaps_rd_access(p, rd, 0u); }

int main(void) {
    uint32_t insn = nondet_u32();
    uint64_t pc = nondet_u64() & ~(uint64_t)3u;
    int enforced = nondet_int();

    GuestIsaPolicy policy;
    memset(&policy, 0, sizeof(policy));
    if (enforced) {
        policy.enforced = 1;
        policy.native[0] = nondet_u64();
        policy.native[1] = nondet_u64();
        policy.emulated[0] = aarch64_isa_translator.emulated[0] & ~policy.native[0];
    }

    AArch64Decoded d;
    aarch64_decode(insn, pc, enforced ? &policy : NULL, NULL, &d);
#ifdef INJECT_AARCH64_PAC_BUG
    if (!enforced && insn == 0xd65f0bffu /* retaa */) d.kind = AARCH64_DECODED_COPY;
#endif

    __CPROVER_assert(d.plan.count <= 4u, "RegPlan never overflows 4 fields");
    int raw_exec = (d.kind == AARCH64_DECODED_COPY || d.kind == AARCH64_DECODED_PLAIN ||
                    d.kind == AARCH64_DECODED_DATA_SP);

    // 1. ALL branches (B, BL, B.cond, BC.cond, CBZ/CBNZ, TBZ/TBNZ, BR/BLR/RET, PAC BRAA/BLRAA/RETAA, ERET, DRPS)
    //    MUST NEVER execute raw (COPY / PLAIN / DATA_SP), even under --cpu host (!enforced)!
    int is_b_bl = (insn & 0x7c000000u) == 0x14000000u;
    int is_bcond = (insn & 0xfe000000u) == 0x54000000u;
    int is_cbz = (insn & 0x7e000000u) == 0x34000000u;
    int is_tbz = (insn & 0x7e000000u) == 0x36000000u;
    int is_uncond_reg_branch = (insn & 0xfe000000u) == 0xd6000000u; // BR, BLR, RET, PAC BRAA/BLRAA/RETAA, ERET, DRPS
    if (is_b_bl || is_bcond || is_cbz || is_tbz || is_uncond_reg_branch) {
        __CPROVER_assert(!raw_exec, "NO AArch64 branch (incl. PAC BRAA/BLRAA/RETAA & ERET) may EVER execute raw");
    }

    // Explicitly check PAC indirect branch encodings under --cpu host (!enforced):
    if (!enforced && ((insn & 0xfe1ff800u) == 0xd61f0800u || (insn & ~0x400u) == 0xd65f0bffu)) {
        __CPROVER_assert(d.kind == AARCH64_DECODED_ILLEGAL, "PAC indirect branch under --cpu host MUST trap ILLEGAL");
    }

    // 2. ALL exception-generating instructions (0xd4xxxxxx: SVC, HVC, SMC, BRK, HLT, DCPS1/2/3)
    //    MUST NEVER execute raw!
    if ((insn & 0xff000000u) == 0xd4000000u) {
        __CPROVER_assert(!raw_exec, "NO AArch64 SVC/HVC/SMC/BRK/HLT/DCPS instruction may EVER execute raw");
    }

    // 3. System / MRS / MSR space (0xd5000000..0xd53fffff):
    if ((insn & 0xffc00000u) == 0xd5000000u) {
        uint32_t sysop = insn & ~31u;
        unsigned rd = insn & 31u;

        // Host TLS registers TPIDR_EL0 and TPIDRRO_EL0 MUST NEVER execute raw!
        if (sysop == 0xd53bd040u || sysop == 0xd51bd040u || sysop == 0xd53bd060u || sysop == 0xd51bd060u) {
            __CPROVER_assert(!raw_exec, "TPIDR_EL0 / TPIDRRO_EL0 MUST NEVER execute raw on host CPU");
        }
        if (!enforced && sysop == 0xd53bd060u && rd != 31u) {
            __CPROVER_assert(d.kind == AARCH64_DECODED_READ_VALUE && d.value == 0u,
                             "MRS Xt, TPIDRRO_EL0 on Linux guest MUST return deterministic 0 (no macOS TSD leak)");
        }
        if (!enforced && sysop == 0xd51bd060u) {
            __CPROVER_assert(d.kind == AARCH64_DECODED_ILLEGAL, "MSR TPIDRRO_EL0, Xt MUST trap ILLEGAL");
        }

        // 4. In Group B system space, COPY is ONLY permitted for Rt == 31 instructions (hints,
        //    CLREX/DMB/SB, PSTATE-imm), so host x28 (AArch64ThreadState *) & x18 are NEVER touched!
        if (d.kind == AARCH64_DECODED_COPY) {
            __CPROVER_assert(rd == 31u, "Group B COPY instruction MUST have Rt == 31 (no unremapped GPR)");
        }
        // And every PLAIN instruction in Group B MUST register Rd in d.plan for virtual register remapping!
        if (d.kind == AARCH64_DECODED_PLAIN) {
            __CPROVER_assert(plan_remaps_rd(&d.plan, rd),
                             "Group B PLAIN instruction MUST remap virtual registers x18/x26/x27/x28");
        }
    }

    // 5. Throughout ALL of Group B (op0 = 101x), NOTHING outside 0xd5000000..0xd53fffff may return COPY or PLAIN!
    if (((insn >> 25) & 0xeu) == 0xau && (insn & 0xffc00000u) != 0xd5000000u) {
        __CPROVER_assert(!raw_exec, "Group B non-system space MUST NEVER return COPY or PLAIN");
    }

    // 6. 1-source PAuth (PACIA/AUTIA/XPACI, 0xdac1xxxx) MUST mark Rd as RU_RW (both read and write).
    if (!enforced && (insn & 0xffff8000u) == 0xdac10000u) {
        __CPROVER_assert(d.kind == AARCH64_DECODED_PLAIN && plan_remaps_rd_access(&d.plan, d.rd, RU_RW),
                         "1-source PAuth MUST remap Rd as RU_RW");
    }

    // 7. FEAT_LS64 (LD64B/ST64B) & unallocated op0 (0 with bit31=0, 1, 3) MUST trap ILLEGAL.
    if (!enforced && (insn & 0x3f200c00u) == 0x38200000u) {
        unsigned o3 = (insn >> 15) & 1u, opc = (insn >> 12) & 7u;
        if (o3 && opc != 0u && (insn & 0x3ffffc00u) != 0x38bfc000u) {
            __CPROVER_assert(d.kind == AARCH64_DECODED_ILLEGAL, "FEAT_LS64 8-reg op MUST trap ILLEGAL");
        }
    }
    unsigned op0 = (insn >> 25) & 0xfu;
    if (!enforced && ((op0 == 0u && !(insn >> 31)) || op0 == 1u || op0 == 3u)) {
        __CPROVER_assert(d.kind == AARCH64_DECODED_ILLEGAL, "Unallocated op0 (UDF/0001/0011) MUST trap ILLEGAL");
    }

    return 0;
}
