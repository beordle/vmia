#ifndef ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H
#define ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H

// Registers. Translated code runs the guest's registers in the host's own, but for four:
//
//   x18  the host platform's register (Darwin and Windows reserve it): never touched; the guest's
//        x18 is virtual, in AArch64ThreadState (FN_VIRT_X18).
//   x26  the engine's scratch: any sequence of translated code may clobber it, and every entry
//        into the bank header and the trampolines passes a guest pc in it. The guest's x26 is
//        virtual (FN_VIRT_X26).
//   x27  fixed_bias (FN_FIXED_BIAS): where guest addresses below 4 GiB are on the host, or a guest
//        window's base (shadow_emit.c, "Guest windows"). Virtual guest x27.
//   x28  the thread's AArch64ThreadState. Virtual guest x28.
//
// A sequence that needs more borrows guest registers and keeps their values in the thread state
// meanwhile: the indirect branch lookup x16 and x17 (FN_SCRATCH0, FN_SCRATCH1, where the bank
// header and the miss trampoline expect them), the bank header's shared tail x15 as well
// (FN_SCRATCH2), the LSE emulation the saved_x slots of the registers it takes.
//
// Calls and returns (shadow_emit.c, "Indirect branches, calls and returns"). The host's return
// address predictor is used as the guest's would be: a guest BL or BLR is a host `bl` to a stub of
// its own, so that the host's x30 and the return address stack hold the host address after the
// `bl`, which is where the translation of the guest's next instruction starts. The stub pushes the
// pair (guest return address, that host address) on the thread's return stack (FN_RET_STACK), sets
// x30 to the guest's return address, which is all the guest ever sees in it, and branches to the
// target. A guest RET is a host `ret`, to the translation of the guest's return address, which the
// predictor has: taken from the return stack when its newest entry is for that address, looked up
// otherwise. x30 is the guest's x30 at the start of every guest instruction's translation; the
// host's return address lives in it only between the `bl` and the stub's first instructions.
// No host shadow stack (Arm GCS) may be enabled for the thread: its `ret`s do not return to its
// `bl`s.
//
// Indirect branches. Each BR, BLR and RET looks its target up in code of its own (a stub after
// the page's code), which ends in its own `br`, `ret` (RET) or `br` after the BLR's `bl`, so each
// branch has its own entry in the host's branch predictor. Only rare cases go on in the bank header
// (FN_BANK_HIT: a page the thread must first synchronise with, or one whose offsets are not
// compact) or to the engine (FN_BANK_MISS: no translation yet). A BR or BLR of a page the guest
// cannot write first compares its target with the first one it took, which a direct `b` the engine
// links reaches (shadow_emit.c, "Inline target sites"; FN_BANK_LEARN).

#ifdef __APPLE__
#define FN_SYM(name) _##name
#define FN_PAGE_SHIFT 14
#else
#define FN_SYM(name) name
#define FN_PAGE_SHIFT 12
#endif

#define FN_PAGE_SIZE (1 << FN_PAGE_SHIFT)
// Translation and dispatch operate on 1 KiB regions. Page protections still use the
// host page size, which is 16 KiB on macOS.
#define FN_CODE_SHIFT 10
#define FN_CODE_SIZE (1 << FN_CODE_SHIFT)
#define FN_CODE_WORDS (FN_CODE_SIZE / 4)
#define FN_OFFSET_GROUP_SHIFT 4
#define FN_OFFSET_GROUP_WORDS (1 << FN_OFFSET_GROUP_SHIFT)
#define FN_OFFSET_GROUP_COUNT (FN_CODE_WORDS / FN_OFFSET_GROUP_WORDS)
#define FN_OFFSET_DELTA_START (2 * FN_OFFSET_GROUP_COUNT)
// Keep the fast lookup's alias distance at 256 MiB so large shared caches (e.g. dyld shared
// cache) avoid direct-mapped table thrashing across active frameworks.
#define FN_TABLE_BITS (28 - FN_CODE_SHIFT)
#define FN_TABLE_SIZE (1 << FN_TABLE_BITS)
// The most code one region's translation takes, its stubs included: 64 words per guest
// instruction (an LSE emulation takes at most 24 in line, a BLR's stub with its inline target site
// 53, 62 in the counting build). The bank keeps this
// much free for each translation, and every branch within one, down to the ±1 MiB of CBZ, CBNZ
// and B.cond, reaches.
#define FN_MAX_TRANSLATION_WORDS (FN_CODE_WORDS * 64)

// Offsets inside AArch64ThreadState (pointed to by host x28).
#define FN_VIRT_X18 0
#define FN_VIRT_X26 8
#define FN_VIRT_X27 16
#define FN_VIRT_X28 24
#define FN_TLS 32
#define FN_SCRATCH0 40
#define FN_SCRATCH1 48
#define FN_SCRATCH2 56
#define FN_SCRATCH3 64
#define FN_FIXED_BIAS 72
#define FN_DISPATCH_SP 80
#define FN_SEEN_GEN 88
#define FN_TRAP_ARG 96
#define FN_TABLE_BASE 104
#define FN_SAVED_X 112
// FN_SAVED_X holds x0..x30 (31 * 8 = 248 bytes) -> ends at 360.
#define FN_SAVED_SP 360
#define FN_SAVED_NZCV 368
#define FN_SAVED_FPCR 376
#define FN_SAVED_FPSR 384
#define FN_OFFSET_TARGET 392
// 16-byte aligned SIMD register save area (32 * 16 = 512 bytes -> ends at 912).
#define FN_SAVED_V 400
// The target of a BLR x30 between its `bl` and its stub, which the `bl` overwrites x30 for.
#define FN_BRANCH_TARGET 912
// The thread's return stack (shadow_emit.c, "The return stack"): FN_RET_SLOTS entries of 16 bytes
// from FN_RET_STACK, a ring, each the guest's return address of a call and the host address that
// translates it; FN_RET_TOP is the byte offset of the newest entry from FN_RET_STACK, a multiple of
// 16 below FN_RET_MASK + 16. An entry whose guest address is odd (FN_RET_DEAD) matches no return.
#define FN_RET_TOP 920
#define FN_RET_STACK 928
#define FN_RET_SLOTS 256
#define FN_RET_MASK (16 * FN_RET_SLOTS - 16)
#define FN_RET_DEAD 1
// The counting build's counts (shadow_emit.h, AARCH64_SHADOW_COUNTERS): FN_COUNT_SLOTS of 8 bytes,
// the thread's own, which the engine adds up as the thread leaves translated code.
#define FN_COUNTS (FN_RET_STACK + 16 * FN_RET_SLOTS)
#define FN_COUNT_SLOTS 8
// The code the thread named with IC IVAU since it last told the engine (shadow_emit.c, "Cache
// maintenance"): FN_SYNC_HI is the end of the lines named (0: none), FN_SYNC_FLO FN_SYNC_EMPTY
// minus their start, so that both grow with a flag-free maximum and a zeroed state is empty.
#define FN_SYNC_FLO (FN_COUNTS + 8 * FN_COUNT_SLOTS)
#define FN_SYNC_HI (FN_SYNC_FLO + 8)
#define FN_GUEST_APRR (FN_SYNC_HI + 8)
#define FN_CNTVCT_OFFSET (FN_GUEST_APRR + 8)
#define FN_SYNC_EMPTY 0x7fffffffffffffff
// The CTR_EL0 the guest reads: IminLine and DminLine 4 (lines of 16 words, FN_ICACHE_LINE bytes),
// L1Ip PIPT, and DIC and IDC clear, so that a guest must clean the data cache to the point of
// unification (DC CVAU) and invalidate the instruction cache (IC IVAU) for the code it writes,
// and complete both with a DSB, before it runs it: the IC IVAU is what tells the engine which code
// changed (engine/shadow/watch.h, "Trust").
#define FN_CTR_EL0 0x8004c004u
#define FN_ICACHE_LINE (4 << (FN_CTR_EL0 & 15))

// Offsets inside AArch64ShadowPage. The compact offset map is the page's first member, so that the
// inline lookup reads it at the page's own address (FN_PAGE_COMPACT_OFFSETS points at it then).
#define FN_PAGE_COMPACT 0
#define FN_PAGE_GUEST 288
#define FN_PAGE_SHADOW 296
#define FN_PAGE_COMPACT_OFFSETS 304
#define FN_PAGE_OFFSETS16 312
#define FN_PAGE_OFFSETS32 320
#define FN_PAGE_GEN 328
// The generation the inline lookup compares with the thread's seen_gen: the page's own when its
// offset map is compact, FN_LOOKUP_GEN_NEVER otherwise, which no thread has seen, so that the
// lookup goes on in the bank header.
#define FN_PAGE_LOOKUP_GEN 336
#define FN_PAGE_IMMUTABLE 416
#define FN_LOOKUP_GEN_NEVER 0x7fffffffffffffff

// Trampoline offsets inside the header page of each executable code bank.
#define FN_BANK_DIRECT 0
#define FN_BANK_SYSCALL 32
#define FN_BANK_TRAP 64
// The inline lookup's rare cases: x26 = guest target, x16 = its page, guest x16 and x17 in
// FN_SCRATCH0 and FN_SCRATCH1.
#define FN_BANK_HIT 96
// The inline lookup found no translation: x26 = guest target, guest x16 and x17 saved.
#define FN_BANK_MISS 100
// An inline target site's compare missed (shadow_emit.c, "Inline target sites"): x26 = guest
// target, x16 = the site's entry word, guest x16 and x17 in FN_SCRATCH0 and FN_SCRATCH1.
// emit_bank_stub writes 24 bytes (104..127).
#define FN_BANK_LEARN 104
// Shared fast RET-miss lookup in the bank header: x26 = guest target PC, x28 = AArch64ThreadState*.
// Eliminates the 26-instruction inline lookup on every RET stub's cold return-stack miss path,
// shrinking translated code size and I-cache footprint while keeping hot BR/BLR sites inline.
#define FN_BANK_FAST_RET 128
// The whole lookup, for a direct branch of a page the guest can write to another region.
#define FN_BANK_INDIRECT 136
#define FN_BANK_HEADER_SIZE FN_PAGE_SIZE

// The frame the threaded tier runs one guest instruction in (threaded.c, AArch64ThreadedFrame;
// threaded_exec.S): the library's general registers x0..x7, NZCV, FPCR, FPSR, then v0..v7.
#define FN_TFRAME_X 0
#define FN_TFRAME_NZCV 64
#define FN_TFRAME_FPCR 72
#define FN_TFRAME_FPSR 80
#define FN_TFRAME_V 96
#define FN_TFRAME_SIZE 224

// Trap reason codes passed via FN_TRAP_ARG.
#define FN_TRAP_RAW_SVC 1
#define FN_TRAP_BRK 2
#define FN_TRAP_UNSUPPORTED 3 // an instruction the translator cannot carry
#define FN_TRAP_ILLEGAL 4     // one the guest's CPU model lacks (insn_isa.h): SIGILL, ILL_ILLOPN
#define FN_TRAP_SYNC 5        // a DSB or ISB with code named (FN_SYNC_HI): the engine drops it
#define FN_TRAP_DEBUG_BREAK 6 // software breakpoint set by vdebug (GDB/LLDB RSP)
#define FN_TRAP_DEBUG_STEP 7  // single-step completion trap for vdebug (GDB/LLDB RSP)

#define FN_TRAP_SP_ALIGNMENT 9 // misaligned SP used as a memory base: SIGBUS, BUS_ADRALN
#define FN_TRAP_AMX 10         // Apple Silicon AMX instruction (software-emulated when host_amx == 0)

// ESR_EL1 for an AArch64 SP alignment fault: EC 0x26, IL set, ISS zero.
#define FN_ESR_SP_ALIGNMENT 0x9a000000

#ifdef __ASSEMBLER__
// Save guest registers into AArch64ThreadState pointed to by x28.
// Expects guest x16 already saved in [x28, #FN_SCRATCH0] and guest x17 in [x28, #FN_SCRATCH1].
// Preserves x28 (state) and x27 (fixed_bias). Does not modify x26 (caller arg).
.macro fn_save_guest
    stp x0, x1, [x28, #(FN_SAVED_X + 0 * 8)]
    stp x2, x3, [x28, #(FN_SAVED_X + 2 * 8)]
    stp x4, x5, [x28, #(FN_SAVED_X + 4 * 8)]
    stp x6, x7, [x28, #(FN_SAVED_X + 6 * 8)]
    stp x8, x9, [x28, #(FN_SAVED_X + 8 * 8)]
    stp x10, x11, [x28, #(FN_SAVED_X + 10 * 8)]
    stp x12, x13, [x28, #(FN_SAVED_X + 12 * 8)]
    stp x14, x15, [x28, #(FN_SAVED_X + 14 * 8)]
    ldp x0, x1, [x28, #FN_SCRATCH0]
    stp x0, x1, [x28, #(FN_SAVED_X + 16 * 8)]
    str x19, [x28, #(FN_SAVED_X + 19 * 8)]
    stp x20, x21, [x28, #(FN_SAVED_X + 20 * 8)]
    stp x22, x23, [x28, #(FN_SAVED_X + 22 * 8)]
    stp x24, x25, [x28, #(FN_SAVED_X + 24 * 8)]
    stp x29, x30, [x28, #(FN_SAVED_X + 29 * 8)]
    mov x0, sp
    mrs x1, nzcv
    mrs x2, fpcr
    mrs x3, fpsr
    stp x0, x1, [x28, #FN_SAVED_SP]
    stp x2, x3, [x28, #FN_SAVED_FPCR]
    add x0, x28, #FN_SAVED_V
    stp q0, q1, [x0, #(0 * 16)]
    stp q2, q3, [x0, #(2 * 16)]
    stp q4, q5, [x0, #(4 * 16)]
    stp q6, q7, [x0, #(6 * 16)]
    stp q8, q9, [x0, #(8 * 16)]
    stp q10, q11, [x0, #(10 * 16)]
    stp q12, q13, [x0, #(12 * 16)]
    stp q14, q15, [x0, #(14 * 16)]
    stp q16, q17, [x0, #(16 * 16)]
    stp q18, q19, [x0, #(18 * 16)]
    stp q20, q21, [x0, #(20 * 16)]
    stp q22, q23, [x0, #(22 * 16)]
    stp q24, q25, [x0, #(24 * 16)]
    stp q26, q27, [x0, #(26 * 16)]
    stp q28, q29, [x0, #(28 * 16)]
    stp q30, q31, [x0, #(30 * 16)]
.endm
#endif

#endif
