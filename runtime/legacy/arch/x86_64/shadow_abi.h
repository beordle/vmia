#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_ABI_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_ABI_H

#ifdef __APPLE__
#define X86_SYM(name) _##name
#else
#define X86_SYM(name) name
#endif

// Win64 TEB->NtTib.ArbitraryUserPointer holds X86ThreadState*.
#define X86_TEB_STATE_OFF 0x28

// Lock-free block lookup table (power-of-two size, 16-byte entries: {guest_rip, shadow_pc}).
#define X86_TABLE_BITS 16
#define X86_TABLE_SIZE (1 << X86_TABLE_BITS)

// Offsets inside X86ThreadState (pointed to by gs:[X86_TEB_STATE_OFF]).
#define X86_FS_BASE 0
#define X86_DISPATCH_SP 8
#define X86_TABLE_BASE 16
#define X86_SCRATCH0 24
#define X86_SCRATCH1 32
#define X86_SCRATCH2 40
#define X86_SCRATCH3 48
#define X86_SAVED_RAX 56
#define X86_SAVED_RCX 64
#define X86_SAVED_RDX 72
#define X86_SAVED_RBX 80
#define X86_SAVED_RSP 88
#define X86_SAVED_RBP 96
#define X86_SAVED_RSI 104
#define X86_SAVED_RDI 112
#define X86_SAVED_R8 120
#define X86_SAVED_R9 128
#define X86_SAVED_R10 136
#define X86_SAVED_R11 144
#define X86_SAVED_R12 152
#define X86_SAVED_R13 160
#define X86_SAVED_R14 168
#define X86_SAVED_R15 176
#define X86_SAVED_RFLAGS 184
// 16-byte aligned XMM0..XMM15 save area (16 * 16 = 256 bytes -> ends at 448).
#define X86_SAVED_XMM 192

// Size and field offsets of X86BlockEntry (16 bytes).
#define X86_ENTRY_GUEST 0
#define X86_ENTRY_SHADOW 8

#endif
