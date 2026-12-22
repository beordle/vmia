#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_ABI_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_ABI_H

#ifdef __APPLE__
#define X86_SYM(name) _##name
#else
#define X86_SYM(name) name
#endif

// The thread block the GS base points to while a guest thread runs translated code: a pointer
// to the block itself and one to the thread's X86ThreadState. This is the shape of the Win64 TEB
// (NtTib.Self, NtTib.ArbitraryUserPointer); other hosts lay out their own block the same way.
#define X86_THREAD_BLOCK_STATE 0x28
#define X86_THREAD_BLOCK_SELF 0x30

#if defined(__APPLE__) && !defined(__ASSEMBLER__)
#include <stdint.h>
// Byte offset of the pthread TSD slot that holds X86ThreadState on Darwin.
extern uint32_t x86_darwin_state_offset;
#endif

// The host's C calling convention, for the assembly that calls into the engine: argument
// registers and the stack space a callee may use above the return address.
#if defined(_WIN32)
#define X86_ARG1 rcx
#define X86_ARG2 rdx
#define X86_ARG3 r8
#define X86_ARG4 r9
#define X86_CALL_SPACE 32
#else
#define X86_ARG1 rdi
#define X86_ARG2 rsi
#define X86_ARG3 rdx
#define X86_ARG4 rcx
#define X86_CALL_SPACE 0
#endif

// Lock-free block lookup table: 2^16 indexes of X86_TABLE_WAYS entries of 8 bytes, each a block's
// header (below), as a cell holds one. The header's key, not the entry's place, says which guest RIP the block is for: a key
// is the two's complement negation of the guest RIP, so that `lea rcx, [rcx + rip]` is zero on a
// match and translated code can test it with `jrcxz` without touching RFLAGS. So an entry is one
// 8-byte store, which other threads see whole, and a lookup that loads it while the engine refills
// it for another RIP finds that RIP's key and misses. The index is a hash of the RIP's low 32 bits
// (x86_table_index, shadow_emit.h), which translated code computes without touching RFLAGS either.
//
// An entry holds the header's distance from the table's address, where an empty header lies, with
// X86_TABLE_EMPTY_KEY, the key of RIP 2^64 - 1, which no user-space code has; the entries follow
// it, X86_TABLE_ENTRIES bytes on. So an empty entry is 0, and the engine empties the table by
// giving its pages back zero, without writing them (x86_shadow_reset_all), and translated code
// finds the header with one more `lea`.
#define X86_TABLE_BITS 18
// Entries for each index: a lookup probes them in turn, the most recently published first.
#define X86_TABLE_WAYS 2
#define X86_TABLE_SIZE (1 << X86_TABLE_BITS)
#define X86_TABLE_ENTRIES 16

// Offsets inside X86ThreadState.
#define X86_FS_BASE 0
#define X86_DISPATCH_SP 8
#define X86_SCRATCH0 16
#define X86_SCRATCH1 24
#define X86_SCRATCH2 32
#define X86_SCRATCH3 40
#define X86_SAVED_RAX 48
#define X86_SAVED_RCX 56
#define X86_SAVED_RDX 64
#define X86_SAVED_RBX 72
#define X86_SAVED_RSP 80
#define X86_SAVED_RBP 88
#define X86_SAVED_RSI 96
#define X86_SAVED_RDI 104
#define X86_SAVED_R8 112
#define X86_SAVED_R9 120
#define X86_SAVED_R10 128
#define X86_SAVED_R11 136
#define X86_SAVED_R12 144
#define X86_SAVED_R13 152
#define X86_SAVED_R14 160
#define X86_SAVED_R15 168
#define X86_SAVED_RFLAGS 176
// The guest's x87, SSE, AVX and AVX-512 state, saved while the engine's C code runs:
// the components in the requested-feature mask (edx:eax for XSAVE), stored in the buffer
// from its first 64-byte aligned byte.
#define X86_XSAVE_MASK 184
#define X86_XSAVE_BUFFER 200
#define X86_XSAVE_BYTES 3072
// Non-zero when the thread is to stop at a safe point before it enters translated code again.
#define X86_SAFE_POINT 3336
// Non-zero while the thread may run translated code (X86ThreadState.running); the engine's code
// clears it as the thread enters it.
#define X86_RUNNING 3340
// Two slots for guest registers translated code keeps aside (X86ThreadState.stage).
#define X86_STAGE 3344
// Non-zero while the guest's vector registers are live and the XSAVE buffer stale
// (X86ThreadState.vector_live).
#define X86_VECTOR_LIVE 3396
// Whether to save vector state with XSAVEOPT instead of XSAVE.
#define X86_USE_XSAVEOPT 3428
// X86ThreadState.use_xsaveopt: 0 XSAVE, 1 XSAVEOPT, X86_SAVE_FXSAVE FXSAVE and the upper halves of
// ymm0-15 by vector moves, in XSAVE's standard format, on a host that runs no XSAVE family (Rosetta
// 2; X86ShadowSpace.emulate_xsave, engine/shadow/x86_64_internal.h).
#define X86_SAVE_FXSAVE 2
#define X86_GS_BASE 3432
// The guest's code segment (X86ThreadState.segment_selectors[1]): 0x23 while it runs 32-bit code.
#define X86_CODE_SEGMENT 3442
// Per-thread host FS base, FSGSBASE flag, native-FS state, and scratch save slots for
// --debug shadow-hybrid native entry and signal assembly shells (host/linux/shadow_x86_64.c).
#define X86_HOST_FS 3488
#define X86_IN_NATIVE_FS 3496
// X86ThreadState.in_native_fs: FS is the worker's (0); FS is the guest's, the thread runs native
// guest code or is on its way in or out (1); a signal's shell has made FS the worker's again for
// the handler of a signal that interrupted native guest code (2), until the handler returns.
#define X86_NATIVE_FS_HOST 0
#define X86_NATIVE_FS_GUEST 1
#define X86_NATIVE_FS_SIGNAL 2
#define X86_HAS_FSGSBASE 3500
#define X86_HYBRID_SAVE 3504
// Whether the thread's guest has AMD's x87 pointers (X86ThreadState.x87_capture), and 28 bytes
// for them (x87_env): the exit stub's stash of the image's FOP (+6), FIP (+8) and FDP (+16), and
// FNSTENV's environment after FLDENV, FRSTOR and FXRSTOR in translated code.
#define X86_X87_CAPTURE 3528
#define X86_X87_ENV 3532
// A guest of AMD's: the x87 pointers its translated code's last x87 instruction left
// (X86ThreadState.x87_note, emit_x87_note): FDP (8 bytes) at +0, FIP at +8, whether FDP is set at
// +16 (a byte), the segment register of FDP's operand at +17 (a byte: its number, ES 0 to GS 5,
// plus 1; 0 unknown, as after FLDENV: the guest's DS), FOP (2 bytes) at +20, whether FIP and FOP
// are set at +22 (a byte). The exit stub puts what is set into the image and clears both "set" bytes; the segment stays for the
// engine's FNSTENV, FNSAVE and FXSAVE, which store it as FDS (amd_x87_selectors).
#define X86_X87_NOTE 3560
#define X86_X87_NOTE_FDP 0
#define X86_X87_NOTE_FIP 8
#define X86_X87_NOTE_FDP_SET 16
#define X86_X87_NOTE_FDS 17
#define X86_X87_NOTE_FOP 20
#define X86_X87_NOTE_FIP_SET 22

#define X86_TABLE_EMPTY_KEY 1

// A guest window's words in the thread block, from the GS offset X86TranslateRequest.window_slot
// names (arch/x86_64/window.h), in both variants that have them (X86_WINDOW_SLOT, X86_WINDOW_REG):
// the window's base; for X86_WINDOW_REG, whose code keeps the base in r15, the guest's r15 while
// translated code runs; and three words where the code keeps registers it borrows around an access
// to the guest's memory (X86_RESTORE_HOLD names them by offset), which the hosts of these variants
// cannot keep below RSP (window.c, borrow): HOLD for a renamed r15's own value and for ENTER, LEAVE,
// string instructions and XLAT, MOV moffs and MASKMOVDQU; HOLD2 for a reg window's operand through a
// borrowed register and ENTER's and the string instructions' second; HOLD3 for RSP as a value, which
// may enclose both.
#define X86_WINDOW_WORD_BASE 0
#define X86_WINDOW_WORD_R15 8
#define X86_WINDOW_WORD_HOLD 16
#define X86_WINDOW_WORD_HOLD2 24
#define X86_WINDOW_WORD_HOLD3 32
#define X86_WINDOW_WORDS 5

// Every translated block starts with a header: 8 bytes holding its key (the table's, or
// X86_TABLE_EMPTY_KEY once the block is evicted), then 8 holding the address of its entry, the
// code that follows. The entry's address just before it tells a block entry apart from any other
// address in a code bank (x86_shadow_steer). Each indirect branch site has a cell of its own, 8 bytes away from any code, that
// points to the header of the block the site last went to; the site checks that header's key
// before probing the table (shadow_emit.c, emit_indirect_jump).
#define X86_BLOCK_HEADER_BYTES 16

#endif
