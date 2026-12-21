#ifndef ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H
#define ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H

// What a translating engine does with the guest instructions that reveal or depend on the host
// machine: run them as they are, emulate them, or forbid them (the guest gets SIGILL). The
// translator (shadow_emit.c) ends a block at a policed instruction it does not run and leaves it
// to the engine through x86_64_shadow_trap_trampoline; x86_insn_emulate does the rest. Emulation
// is the basis for hiding host features and for reproducible runs (snapshots, replay); forbidding
// is masking. An engine that runs guest code in place cannot enforce a policy.
//
// What emulated CPUID and XGETBV report is the guest's CPU model (abi/cpu_model.h): a policy
// with a named baseline emulates both (x86_insn_policy_set_cpu), and holds the guest to the
// model's instruction set (insn_isa.h): the translator forbids, or emulates, every other
// instruction the model lacks, through the same trap.
//
// SYSCALL is not policed: it is the guest's kernel boundary, which the translator sends to the
// engine's kernel (x86_64_shadow_handle_syscall). Every other way into a kernel, out of translated
// code, or into the host's thread state is a system instruction (x86_insn_system): the translator
// never copies one, whatever the policy, and the engine does what Linux does for a 64-bit process
// (engine/shadow/x86_64_system.c; refactor/05-engine.md, "Isolation").

#include "shadow_emit.h"
#include "insn_isa.h"
#include "../../abi/cpu_model.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_INSN_CPUID,
    X86_INSN_RDTSC,
    X86_INSN_RDTSCP,
    X86_INSN_RDRAND,
    X86_INSN_RDSEED,
    X86_INSN_XGETBV,
    X86_INSN_CLASS_COUNT,
} X86InsnClass;

typedef enum {
    X86_INSN_RUN = 0, // as the host CPU does it
    X86_INSN_EMULATE, // x86_insn_emulate
    X86_INSN_FORBID,  // SIGILL
} X86InsnAction;

enum { X86_CPUID_OVERRIDES = 16 };

// One change to what emulated CPUID reports: bits cleared, then bits set, in one output register
// (0 EAX, 1 EBX, 2 ECX, 3 EDX) of one leaf and subleaf.
typedef struct {
    uint32_t leaf, subleaf;
    uint8_t reg;
    uint32_t clear, set;
} X86CpuidOverride;

typedef struct X86InsnPolicy {
    uint8_t actions[X86_INSN_CLASS_COUNT]; // X86InsnAction; all-zero runs everything
    X86CpuidOverride cpuid[X86_CPUID_OVERRIDES];
    size_t cpuid_count;
    // The CPU the guest is shown, which the overrides then change. All-zero is the host's.
    GuestCpuModel cpu;
    // The instruction set the translator holds the guest to (from `cpu`); all-zero enforces none.
    GuestIsaPolicy isa;
} X86InsnPolicy;

// What emulation needs from the host. Either may be NULL when the policy does not emulate the
// instructions that use it.
typedef struct {
    uint64_t (*read_tsc)(void);              // RDTSC, RDTSCP: a monotonic counter
    int (*random)(void *buffer, size_t size); // RDRAND, RDSEED: 0 on success
} X86InsnHost;

// The system instructions: what x86_insn_system finds, and what the engine does with each
// (x86_shadow_system), as Linux does for a 64-bit process. With a LOCK prefix every one of them is
// #UD (SIGILL), which the engine raises before anything else.
typedef enum {
    X86_SYSTEM_NONE = 0,
    X86_SYSTEM_INT,      // INT imm8 (CD): 3 and 4 trap (SIGTRAP, SIGSEGV), 0x80 is the 32-bit system
                         // call (-ENOSYS: no IA32 emulation), the rest SIGSEGV
    X86_SYSTEM_INT1,     // INT1, ICEBP (F1): SIGTRAP
    X86_SYSTEM_SYSENTER, // SYSENTER (0F 34), SYSEXIT (0F 35), SYSRET (0F 07): SIGSEGV
    X86_SYSTEM_FAR_CALL, // CALL m16:16/32/64 (FF /3)
    X86_SYSTEM_FAR_JMP,  // JMP m16:16/32/64 (FF /5)
    X86_SYSTEM_RETF,     // RETF, RETF imm16 (CB, CA)
    X86_SYSTEM_IRET,     // IRET, IRETD, IRETQ (CF)
    X86_SYSTEM_SEGMENT,  // MOV Sreg (8C/8E), POP FS, POP GS, LFS, LGS
    X86_SYSTEM_FSGSBASE, // RDFSBASE, RDGSBASE, WRFSBASE, WRGSBASE (F3 0F AE /0 to /3)
    X86_SYSTEM_RDPKRU,   // 0F 01 EE
    X86_SYSTEM_WRPKRU,   // 0F 01 EF
    X86_SYSTEM_XRSTOR,   // XRSTOR (0F AE /5): may load PKRU
    X86_SYSTEM_SEGMENT_BRANCH, // near indirect CALL/JMP through an FS or GS memory operand
    // The guest's TF and AC (X86ThreadState.guest_tf, guest_ac), which translated code never runs
    // with: PUSHF while one is set, POPF of a value that has one or while one is set (the
    // translator's, not x86_insn_system's).
    X86_SYSTEM_FPENV,          // FNSTENV (D9 /6), FNSAVE (DD /6): their FIP is the guest's instruction
    X86_SYSTEM_PUSHF,          // PUSHF (9C)
    X86_SYSTEM_POPF,           // POPF (9D)
    // 32-bit code only (arch/x86_64/compat.h):
    X86_SYSTEM_FAR_CALL_PTR,   // CALL ptr16:32 (9A)
    X86_SYSTEM_FAR_JMP_PTR,    // JMP ptr16:32 (EA)
    X86_SYSTEM_COMPAT,         // what 64-bit mode lacks (X86_COMPAT_EMULATED), and ENTER with nesting
    X86_SYSTEM_FORBIDDEN,      // user-mode interrupt / MSR instructions (UINTR CLUI/STUI/UIRET/TESTUI, SENDUIPI, USER_MSR)
    // XSAVE, XSAVEOPT (0F AE /4, /6), XSAVEC, XSAVES, XRSTORS (0F C7 /4, /5, /3) on a host that runs
    // no XSAVE family: the translator's (X86TranslateRequest.emulate_xsave, x86_insn_xsave_family),
    // not x86_insn_system's.
    X86_SYSTEM_XSAVE,
    // 64-bit code only: MOV with moffs (A0 to A3), the string instructions (A4 to A7, AA to AF),
    // XLAT (D7), INS and OUTS (6C to 6F) with an FS or GS prefix, whose operand has no ModRM for the
    // translator to rewrite.
    X86_SYSTEM_SEGMENT_STRING,
    // A block's first instruction that the CPU cannot fetch: longer than 15 bytes
    // (X86_DECODE_TOO_LONG), #GP(0) at it, or cut short by the end of the bytes the translator had
    // (X86_DECODE_CUT), a page fault at the first byte the guest cannot execute. The translator's,
    // not x86_insn_system's; its length in the trap's info is the bytes it had (at most 15). The
    // engine reads them again and decides.
    X86_SYSTEM_FETCH,
} X86SystemOp;

// Byte-offset sweep across `page_bytes` (with `max_scan >= page_bytes` bytes readable, extending up
// to 15 bytes into the next contiguous executable page when present) for all multi-byte unprivileged
// cross-machine / timer / core-ID / perf-counter / syscall-escape / user-MSR / segment-base opcodes.
// Also rejects trailing 0x0F / 0xCD at the page boundary whenever `max_scan` cannot inspect the
// completion bytes on the next page, preventing cross-page opcode stitching across separate mmaps.
static inline int x86_hybrid_has_forbidden_bytes(const unsigned char *bytes, size_t page_bytes, size_t max_scan) {
    for (size_t i = 0; i < page_bytes; ++i) {
        unsigned char b0 = bytes[i];
        if (b0 == 0x0fu) {
            if (i + 1 >= max_scan) return 1;
            unsigned char b1 = bytes[i + 1];
            if (b1 == 0xa2u || b1 == 0x31u || b1 == 0x33u || b1 == 0x34u || b1 == 0x35u || b1 == 0x07u) return 1;
            if (b1 == 0x01u) {
                if (i + 2 >= max_scan) return 1;
                unsigned char b2 = bytes[i + 2];
                if (b2 == 0xd0u || b2 == 0xd4u || b2 == 0xd7u || (b2 >= 0xecu && b2 <= 0xefu) ||
                    (b2 >= 0xf9u && b2 <= 0xfbu) || b2 == 0xfdu)
                    return 1;
            } else if (b1 == 0x38u) {
                if (i + 2 >= max_scan) return 1;
                if (bytes[i + 2] == 0xf8u) return 1; // Intel USER_MSR (URDMSR/UWRMSR) & ENQCMD
            } else if (b1 == 0xaeu) {
                if (i + 2 >= max_scan) return 1;
                unsigned char b2 = bytes[i + 2];
                if ((b2 >= 0xc0u && b2 <= 0xdfu) || (b2 >= 0xf0u && b2 <= 0xf7u)) return 1;
            } else if (b1 == 0xc7u) {
                if (i + 2 >= max_scan) return 1;
                if (bytes[i + 2] >= 0xf0u) return 1; // SENDUIPI, RDPID, RDRAND/RDSEED
            }
        } else if (b0 == 0xcdu) {
            if (i + 1 >= max_scan || bytes[i + 1] == 0x80u) return 1;
        }
    }
    return 0;
}

// The system instruction the translator decoded, or X86_SYSTEM_NONE.
X86SystemOp x86_insn_system(const X86Decoded *d);
// Whether the instruction stores XSAVE state or loads it in the compacted form: XSAVE, XSAVEOPT,
// XSAVEC, XSAVES, XRSTORS (XRSTOR is X86_SYSTEM_XRSTOR already), which a host without the XSAVE
// family leaves to the engine (X86_SYSTEM_XSAVE).
int x86_insn_xsave_family(const X86Decoded *d);

// Parses a comma-separated policy such as
//   cpuid=emulate,rdtsc=emulate,rdrand=forbid,cpuid-clear=1:0:ecx:0x80000000
// Classes: cpuid rdtsc rdtscp rdrand rdseed xgetbv; actions: run emulate forbid. cpuid-clear and
// cpuid-set take LEAF:SUBLEAF:REG:MASK. Returns NULL, or a message about the first bad item.
const char *x86_insn_policy_parse(const char *text, X86InsnPolicy *policy);
// Shows the guest `cpu` and holds it to `isa` (guest_isa_choose or guest_isa_restore gave both).
// Unless the model is the host's, CPUID and XGETBV are emulated (or stay forbidden), since running
// them would show the host.
void x86_insn_policy_set_cpu(X86InsnPolicy *policy, const GuestCpuModel *cpu, const GuestIsaPolicy *isa);
// What an x86-64 worker shows its guest of baseline `baseline` on this host: the model in *cpu,
// emulating what of the baseline the host lacks where it can (x86_isa_translator), and `policy`
// set to show and enforce it (x86_insn_policy_set_cpu). Returns NULL, or a message.
const char *x86_insn_policy_choose_cpu(X86InsnPolicy *policy, GuestCpuBaseline baseline, GuestCpuModel *cpu);
// Nonzero when every class runs as the host does it.
int x86_insn_policy_is_default(const X86InsnPolicy *policy);
// Nonzero when the host provides what emulating this policy needs.
int x86_insn_policy_supported(const X86InsnPolicy *policy, const X86InsnHost *host);

// The class of the instruction the translator decoded, or -1 when it is not policed.
// `modrm` is meaningful only for the opcodes that have one.
int x86_insn_classify(unsigned map, unsigned opcode, int has_modrm, unsigned modrm);

// The operand of a trapped instruction, as the translator packs it for the engine:
//   bits 0..7 class, 8..15 instruction length, 16..19 destination register, 20..21 width
//   (0 32-bit, 1 16-bit, 2 64-bit), 24..31 X86IsaOp.
// Besides the X86InsnClass values, the class is one of the instruction set's (insn_isa.h): an
// instruction the guest's CPU lacks (SIGILL), or one the engine emulates for a host that lacks
// it. The translator has already loaded such an instruction's source operand into its destination
// register (a `mov` with the same operand), so the emulation works on that register alone.
enum { X86_TRAP_WIDTH_32 = 0, X86_TRAP_WIDTH_16 = 1, X86_TRAP_WIDTH_64 = 2 };
// X86_TRAP_SYSTEM is a system instruction (x86_insn_system), its X86SystemOp in bits 24..31.
// X86_TRAP_STALE is no instruction's: a block that checks its source found it changed
// (X86TranslateRequest.check_source), at its first instruction.
enum { X86_TRAP_ISA_MISSING = 0x80, X86_TRAP_ISA_EMULATE = 0x81, X86_TRAP_SYSTEM = 0x82, X86_TRAP_STALE = 0x83 };
static inline uint64_t x86_trap_info(unsigned cls, unsigned length, unsigned reg, unsigned width) {
    return cls | length << 8 | (reg & 15u) << 16 | (width & 3u) << 20;
}
static inline uint64_t x86_trap_info_op(unsigned length, unsigned reg, unsigned width, X86IsaOp op) {
    return x86_trap_info(X86_TRAP_ISA_EMULATE, length, reg, width) | (uint64_t)(op & 0xffu) << 24;
}
static inline uint64_t x86_trap_info_system(unsigned length, X86SystemOp op) {
    return x86_trap_info(X86_TRAP_SYSTEM, length, 0, 0) | (uint64_t)(op & 0xffu) << 24;
}
static inline unsigned x86_trap_class(uint64_t info) { return info & 0xffu; }
static inline unsigned x86_trap_op(uint64_t info) { return (info >> 24) & 0xffu; }
static inline unsigned x86_trap_length(uint64_t info) { return (info >> 8) & 0xffu; }

// The address of the instruction's ModRM memory operand, from the guest registers in `state`:
// with the guest's fs base for an fs: operand, and none for any other segment (gs: included, see
// x86_insn_system); `next_rip` is where the instruction ends, for a RIP-relative operand.
uint64_t x86_insn_operand_address(const X86Decoded *d, const unsigned char *raw, const X86ThreadState *state,
                                  uint64_t next_rip);

// Carries out one trapped instruction on the saved guest registers. Returns 0, or -1 when the
// instruction must raise SIGILL (forbidden, or emulation failed). Not for X86_TRAP_SYSTEM.
int x86_insn_emulate(const X86InsnPolicy *policy, const X86InsnHost *host, uint64_t info,
                     X86ThreadState *state);

#endif
