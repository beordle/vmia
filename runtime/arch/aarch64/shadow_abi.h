#ifndef ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H
#define ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H

// Registers. Translated code runs the guest's registers in the host's own, but for four:
//
//   x18  the host platform's register (Darwin and Windows reserve it): never touched; the guest's
//        x18 is virtual, in AArch64ThreadState (FN_VIRT_X18).
//   x26  the engine's scratch: any sequence of translated code may clobber it, and every entry
//        into the bank header and the trampolines passes a guest pc in it. The guest's x26 is
//        virtual (FN_VIRT_X26).
//   x27  fixed_bias (FN_FIXED_BIAS): where guest addresses below 4 GiB are on the host. Virtual
//        guest x27.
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
// `bl`, which is where the translation of the guest's next instruction starts. The stub sets x30
// to the guest's return address, which is all the guest ever sees in it, and branches to the
// target. A guest RET is a host `ret`, to the translation of the guest's return address, which the
// predictor has. x30 is the guest's x30 at the start of every guest instruction's translation;
// the host's return address lives in it only between the `bl` and the stub's first instructions.
//
// Indirect branches. Each BR, BLR and RET looks its target up in code of its own (a stub after
// the page's code), which ends in its own `br`, `ret` (RET) or `br` after the BLR's `bl`, so each
// branch has its own entry in the host's branch predictor. Only rare cases go on in the bank header
// (FN_BANK_HIT: a page the thread must first synchronise with, or one whose offsets are not
// compact) or to the engine (FN_BANK_MISS: no translation yet).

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
// Keep the fast lookup's alias distance at 64 MiB as translation regions shrink.
#define FN_TABLE_BITS (26 - FN_CODE_SHIFT)
#define FN_TABLE_SIZE (1 << FN_TABLE_BITS)
// The most code one region's translation takes, its stubs included: 48 words per guest
// instruction (an LSE emulation takes at most 24 in line, a BLR's stub about 40). The bank keeps
// this much free for each translation, and every branch within one, down to the ±1 MiB of CBZ,
// CBNZ and B.cond, reaches.
#define FN_MAX_TRANSLATION_WORDS (FN_CODE_WORDS * 48)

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
// The whole lookup, for a direct branch of a page the guest can write to another region.
#define FN_BANK_INDIRECT 128
#define FN_BANK_HEADER_SIZE FN_PAGE_SIZE

// Trap reason codes passed via FN_TRAP_ARG.
#define FN_TRAP_RAW_SVC 1
#define FN_TRAP_BRK 2
#define FN_TRAP_UNSUPPORTED 3 // an instruction the translator cannot carry
#define FN_TRAP_ILLEGAL 4     // one the guest's CPU model lacks (insn_isa.h): SIGILL, ILL_ILLOPN

#endif
