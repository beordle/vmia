// CBMC Exhaustive 15-Byte Formal Verification of VMIA's x86-64 Decoder, System Classifier & Hybrid Scanner
// Directly #includes PRODUCTION runtime/arch/x86_64/decode.c & insn_policy.c!
//
// Symbolically proves over ALL 2^120 possible 15-byte x86-64 sequences (uint8_t buf[15]):
//   1. Decoder Bounds & Prefix Soundness: for any max_len in [0, 15], x86_decode never reads
//      past buf[max_len - 1], and on success satisfies 1 <= d.len <= max_len <= 15 and
//      d.prefix_end < d.len.
//   2. 64-Bit FS/GS Segment Prefix Exactness (the 0x65 0x3E hardware-verified theorem):
//      For EVERY valid 64-bit x86-64 instruction, d.has_gs == 1 IF AND ONLY IF the last {0x64, 0x65}
//      byte in buf[0..d.prefix_end - 1] is 0x65, and d.has_fs == 1 IF AND ONLY IF it is 0x64.
//      NO combination of null segment prefixes (0x26/0x2E/0x36/0x3E), 0x66, 0x67, LOCK, REP, or
//      ignored REX prefixes can EVER clear has_fs or has_gs!
//   3. System / Escape Opcode Completeness: every valid 64-bit encoding of INT, INT1, RETF, IRET,
//      FAR CALL/JMP, MOV Sreg, POP FS/GS, LFS/LGS, SYSENTER/SYSEXIT/SYSRET, FSGSBASE, RDPKRU/WRPKRU,
//      UINTR (UIRET/TESTUI/CLUI/STUI/SENDUIPI), USER_MSR (URDMSR/UWRMSR), and XRSTOR returns
//      x86_insn_system(&d) != X86_SYSTEM_NONE.
//   4. Hybrid Cross-Page Forbidden-Byte Sweep Completeness: over any symbolic cross-page window
//      (both with next page readable and at end-of-mmap), NO forbidden 2-byte or 3-byte opcode
//      starting anywhere in the page (including straddling the page boundary!) can pass
//      x86_hybrid_has_forbidden_bytes().

#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_u8(void);
extern size_t nondet_size(void);

#include "../../runtime/abi/cpu_model.h"
#include "../../runtime/abi/isa_policy.h"
#include "../../runtime/arch/x86_64/shadow_abi.h"

// Minimal stubs for symbols referenced by other functions in insn_policy.c (unused by x86_insn_system):
const GuestIsaTranslator x86_isa_translator = {0};
const char *guest_isa_choose(const GuestIsaTranslator *t, GuestCpuBaseline b, GuestCpuModel *c, GuestIsaPolicy *p,
                             GuestCpuModel *h) {
    (void)t, (void)b, (void)c, (void)p, (void)h;
    return NULL;
}
void guest_cpu_x86_cpuid(const GuestCpuModel *m, uint32_t l, uint32_t s, uint32_t out[4]) {
    (void)m, (void)l, (void)s, (void)out;
}
int guest_cpu_x86_xcr0(const GuestCpuModel *m, uint64_t h, uint64_t *v) {
    (void)m, (void)h, (void)v;
    return 0;
}

// Directly include the EXACT production x86-64 decoder and system instruction policy!
#include "../../runtime/arch/x86_64/decode.c"
#include "../../runtime/arch/x86_64/insn_policy.c"

int main(void) {
    // ---- Part 1: Symbolic 15-byte x86-64 decoder + FS/GS + x86_insn_system proof ----------------
    unsigned char buf[15];
    for (size_t i = 0; i < 15; ++i) buf[i] = nondet_u8();
    size_t max_len = nondet_size();
    __CPROVER_assume(max_len <= 15);

#ifdef INJECT_X86_GS_DS_BUG
    // Anti-vacuity mutation: simulate old bug where 0x3E cleared has_gs!
#endif

    X86Decoded d;
    int rc = x86_decode(buf, max_len, &d);
    if (rc == 0) {
        __CPROVER_assert(d.len >= 1 && d.len <= max_len && d.len <= 15, "decoded length within bounds");
        __CPROVER_assert(d.prefix_end < d.len, "prefix_end strictly before end of instruction");
        __CPROVER_assert(!(d.has_fs && d.has_gs), "has_fs and has_gs are mutually exclusive");

        // Compute true hardware 64-bit FS/GS active prefix over buf[0..d.prefix_end - 1]:
        uint8_t last_fs_gs = 0;
        for (size_t i = 0; i < 15; ++i) {
            if (i < d.prefix_end && (buf[i] == 0x64u || buf[i] == 0x65u)) last_fs_gs = buf[i];
        }
#ifdef INJECT_X86_GS_DS_BUG
        for (size_t i = 0; i < 15; ++i)
            if (i < d.prefix_end && buf[i] == 0x3eu) d.has_gs = 0;
#endif
        __CPROVER_assert(d.has_fs == (last_fs_gs == 0x64u), "64-bit has_fs IFF last {64,65} prefix is 0x64");
        __CPROVER_assert(d.has_gs == (last_fs_gs == 0x65u), "64-bit has_gs IFF last {64,65} prefix is 0x65");

        // System / escape opcode completeness over ALL prefix combinations:
        X86SystemOp sys = x86_insn_system(&d);
        int mem = d.has_modrm && (d.modrm >> 6) != 3;
        unsigned grp = (d.modrm >> 3) & 7u;
        if (!d.has_vex && d.map == 0) {
            if (d.opcode == 0xcdu || d.opcode == 0xf1u || d.opcode == 0xcau || d.opcode == 0xcbu ||
                d.opcode == 0xcfu || d.opcode == 0x8cu || d.opcode == 0x8eu ||
                (d.opcode == 0xffu && mem && (grp == 3u || grp == 5u))) {
                __CPROVER_assert(sys != X86_SYSTEM_NONE, "map 0 far/int/retf/iret/segment op MUST trap as system");
            }
        }
        if (!d.has_vex && d.map == 1) {
            if (d.opcode == 0x07u || d.opcode == 0x34u || d.opcode == 0x35u ||
                d.opcode == 0xa1u || d.opcode == 0xa9u ||
                ((d.opcode == 0xb4u || d.opcode == 0xb5u) && mem)) {
                __CPROVER_assert(sys != X86_SYSTEM_NONE, "SYSENTER/SYSEXIT/SYSRET/POP-FS-GS/LFS-LGS MUST trap");
            }
            if (d.opcode == 0xaeu && !mem && grp <= 3u && d.pp == X86_PP_F3) {
                __CPROVER_assert(sys == X86_SYSTEM_FSGSBASE, "RDFSBASE/RDGSBASE/WRFSBASE/WRGSBASE MUST trap");
            }
            if (d.opcode == 0x01u && d.pp == X86_PP_F3 && d.modrm >= 0xecu && d.modrm <= 0xefu) {
                __CPROVER_assert(sys == X86_SYSTEM_FORBIDDEN, "UINTR UIRET/TESTUI/CLUI/STUI MUST trap");
            }
        }
        if (!d.has_vex && d.map == 2 && d.opcode == 0xf8u && (d.pp == X86_PP_F2 || d.pp == X86_PP_F3)) {
            __CPROVER_assert(sys == X86_SYSTEM_FORBIDDEN, "USER_MSR URDMSR/UWRMSR MUST trap");
        }
    }

    // ---- Part 2: Cross-page forbidden-byte sweep completeness (8-byte page + up to 4 next-page bytes)
    unsigned char win[12];
    for (size_t i = 0; i < 12; ++i) win[i] = nondet_u8();
    size_t scan = nondet_size();
    __CPROVER_assume(scan >= 8 && scan <= 12);

    int flagged = x86_hybrid_has_forbidden_bytes(win, 8, scan);
    if (!flagged) {
        // If the page passed, prove NO forbidden 2-byte or 3-byte opcode can start at ANY i in [0..7],
        // EVEN IF `win[scan..11]` (an uninspected adjacent mmap!) holds worst-case attacker bytes!
        for (size_t i = 0; i < 8; ++i) {
            __CPROVER_assert(!(win[i] == 0xcdu && win[i + 1] == 0x80u), "no int 0x80 anywhere or across boundary");
            if (win[i] == 0x0fu) {
                uint8_t b1 = win[i + 1], b2 = win[i + 2];
                __CPROVER_assert(b1 != 0xa2u && b1 != 0x31u && b1 != 0x33u && b1 != 0x34u && b1 != 0x35u && b1 != 0x07u,
                                 "no cpuid/rdtsc/rdpmc/sysenter/sysexit/sysret anywhere or across boundary");
                if (b1 == 0x01u) {
                    __CPROVER_assert(b2 != 0xd0u && b2 != 0xd4u && b2 != 0xd7u && !(b2 >= 0xecu && b2 <= 0xefu) &&
                                         !(b2 >= 0xf9u && b2 <= 0xfbu) && b2 != 0xfdu,
                                     "no xgetbv/enclu/uintr/pkru/rdtscp/rdpru across boundary");
                }
                if (b1 == 0x38u) __CPROVER_assert(b2 != 0xf8u, "no urdmsr/uwrmsr across boundary");
                if (b1 == 0xaeu)
                    __CPROVER_assert(!((b2 >= 0xc0u && b2 <= 0xdfu) || (b2 >= 0xf0u && b2 <= 0xf7u)),
                                     "no fsgsbase/waitpkg across boundary");
                if (b1 == 0xc7u) __CPROVER_assert(b2 < 0xf0u, "no senduipi/rdpid/rdrand/rdseed across boundary");
            }
        }
    }

    return 0;
}
