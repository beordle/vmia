#ifndef ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H
#define ELF_RUNTIME_ARCH_AARCH64_SHADOW_ABI_H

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

// Offsets inside AArch64ShadowPage.
#define FN_PAGE_GUEST 0
#define FN_PAGE_SHADOW 8
#define FN_PAGE_COMPACT_OFFSETS 16
#define FN_PAGE_OFFSETS16 24
#define FN_PAGE_OFFSETS32 32
#define FN_PAGE_GEN 40
#define FN_PAGE_IMMUTABLE 120

// Trampoline offsets inside the header page of each executable code bank.
#define FN_BANK_DIRECT 0
#define FN_BANK_SYSCALL 32
#define FN_BANK_TRAP 64
#define FN_BANK_INDIRECT 128
#define FN_BANK_HEADER_SIZE FN_PAGE_SIZE

// Trap reason codes passed via FN_TRAP_ARG.
#define FN_TRAP_RAW_SVC 1
#define FN_TRAP_BRK 2
#define FN_TRAP_UNSUPPORTED 3 // an instruction the translator cannot carry
#define FN_TRAP_ILLEGAL 4     // one the guest's CPU model lacks (insn_isa.h): SIGILL, ILL_ILLOPN

#endif
