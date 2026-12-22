#ifndef ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_X86_64_SHADOW_EMIT_H

#include "../window.h"
#include "../code_space.h"
#include "../inline_site.h"
#include "shadow_abi.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

_Static_assert(X86_TABLE_BITS >= 16 && X86_TABLE_BITS <= 20, "table index fits 16-bit movzx or BMI2 shrx");

// The lookup table's index for a guest RIP (shadow_abi.h): a hash of its low 32 bits, which the
// engine and translated code (shadow_emit.c, emit_indirect_jump) compute alike, both with the
// hash the process chose before it translated anything (x86_64_table_hash_select).
//
// - X86_TABLE_HASH_CRC32C, where the host has SSE4.2: the low 16 bits of the CRC32C of the RIP's
//   low 32 bits, from a constant seed (a CRC is linear in its seed and its data together: seeded
//   with the data itself, every RIP would hash alike): `mov ecx, seed; crc32 ecx, eax; movzx ecx,
//   cx`, which leave RFLAGS alone.
// - X86_TABLE_HASH_SWAP otherwise: the RIP's low 16 bits plus its byte-swapped bits 16..31. It is
//   linear, so code laid out at regular strides (a JIT's: 0x...194000 and 0x...154400) lands in the
//   same entry in pairs, which keep evicting each other: in jsc_mt.js 91% of the lookups that went
//   to the dispatcher were of blocks it had (refactor/perf-jsc.md).
typedef enum { X86_TABLE_HASH_SWAP, X86_TABLE_HASH_CRC32C, X86_TABLE_HASH_CRC32C_18 } X86TableHash;
#define X86_TABLE_CRC32C_SEED 0xffffffffu
extern X86TableHash x86_table_hash;
// Chooses the hash: CRC32C where the host has it and `allow_crc32c`. Before anything is
// translated or published in the table: it changes the index of every RIP.
void x86_64_table_hash_select(int allow_crc32c);
// The instruction translated code runs (shadow_emit.c, emit_table_probe), as it is: run only where
// the host has it (x86_64_table_hash_select), whatever the compiler targets. A general register
// instruction, which the no-vector zone may use (core/no_vector.h).
static inline uint32_t x86_64_table_crc32c(uint32_t low) {
    uint32_t crc = X86_TABLE_CRC32C_SEED;
    __asm__("crc32l %1, %0" : "+r"(crc) : "rm"(low));
    return crc;
}
static inline size_t x86_table_index(uint64_t rip) {
    uint32_t low = (uint32_t)rip;
    if (x86_table_hash == X86_TABLE_HASH_CRC32C_18)
        return (size_t)(x86_64_table_crc32c(low) >> (32 - X86_TABLE_BITS));
    if (x86_table_hash == X86_TABLE_HASH_CRC32C) return (size_t)(x86_64_table_crc32c(low) & 0xffffu);
    return (size_t)((low + (__builtin_bswap32(low) & 0xffffu)) & 0xffffu);
}
static inline uint64_t x86_table_key(uint64_t rip) { return 0 - rip; }

// The identity of a block of 32-bit code (compatibility mode, CS 0x23): its address with this bit,
// which no 64-bit RIP has (it is not canonical). Blocks, lookups and branches between blocks use the
// identity, so that 32-bit and 64-bit code at one address are different blocks; the guest's EIP is
// the address alone (arch/x86_64/compat.h).
#define X86_COMPAT_KEY_BIT (UINT64_C(1) << 63)
static inline int x86_rip_compat(uint64_t id) { return (id & X86_COMPAT_KEY_BIT) != 0; }
static inline uint64_t x86_rip_address(uint64_t id) { return id & ~X86_COMPAT_KEY_BIT; }
static inline uint64_t x86_compat_id(uint64_t eip) { return (uint32_t)eip | X86_COMPAT_KEY_BIT; }
// The entry of way `way` of the RIP's index: entries are by index, then by way (shadow_abi.h).
static inline size_t x86_table_slot(uint64_t rip, unsigned way) { return x86_table_index(rip) * X86_TABLE_WAYS + way; }

// The part of a code bank one thread translates into (arch/code_space.h; engine/shadow/x86_64.c,
// "Translating outside the lock"): code upward, the blocks' cells downward.
typedef ShadowCodeSpace X86CodeSpace;

// The guest window modes (X86TranslateRequest.window, arch/x86_64/window.h). X86_WINDOW_SLOT is a
// linear window on a host whose GS is its own thread block (Windows' TEB): the base is the 8 bytes
// at gs:[window_slot] (a TLS slot of the TEB), which each thread holds, and memory operands go
// through a borrowed register as a chunked window's do. X86_WINDOW_REG is a linear window on such a
// host too, whose code keeps the base in r15 and the guest's r15 in the thread block, beside the
// base (shadow_abi.h, X86_WINDOW_WORD_*).
enum { X86_WINDOW_NONE = 0, X86_WINDOW_LINEAR = 1, X86_WINDOW_CHUNKED = 2, X86_WINDOW_SLOT = 3, X86_WINDOW_REG = 4 };

typedef struct X86ThreadState {
    uint64_t fs_base;
    void *dispatch_sp;
    uint64_t scratch[4];
    uint64_t saved_rax;
    uint64_t saved_rcx;
    uint64_t saved_rdx;
    uint64_t saved_rbx;
    uint64_t saved_rsp;
    uint64_t saved_rbp;
    uint64_t saved_rsi;
    uint64_t saved_rdi;
    uint64_t saved_r8;
    uint64_t saved_r9;
    uint64_t saved_r10;
    uint64_t saved_r11;
    uint64_t saved_r12;
    uint64_t saved_r13;
    uint64_t saved_r14;
    uint64_t saved_r15;
    uint64_t saved_rflags;
    uint64_t xsave_mask;
    uint64_t saved_rip;
    unsigned char xsave_buffer[X86_XSAVE_BYTES + 63]; // see x86_xsave_area
    // Non-zero when a safe point is wanted (x86_shadow_request_safe_point): the dispatcher stops
    // there before it enters translated code again (shadow_entry.S, L_x86_restore_and_go).
    uint32_t safe_point;
    // Non-zero from when the engine hands the thread a translation to run until it is back in the
    // engine's code (shadow_entry.S clears it there): while it is set, the thread may run code
    // the engine had when it was set (epoch, below), which the engine does not reuse meanwhile.
    uint32_t running;
    // Guest registers that translated code keeps aside while a guest instruction runs that uses
    // RSP, so that they are never below it (shadow_emit.c, emit_scratch_save).
    uint64_t stage[2];
    // The engine's own (engine/shadow/x86_64.c): whether the thread single-steps toward a safe
    // point, and a fault of translated code it is to report, at host PC fault_pc (0: none).
    uint32_t stepping;
    // Set while the engine has diverted the thread's way out of the block it runs, toward its safe
    // point (engine/shadow/x86_64.c, divert_locked), until it gets there.
    uint32_t diverted;
    uintptr_t fault_pc;
    int32_t fault_signal, fault_code;
    uint64_t fault_address;
    int fault_after;
    // Set by the syscall trampoline, which leaves the guest's vector registers live for the
    // no-vector zone (core/no_vector.h): xsave_buffer is stale until the engine saves them
    // (x86_64_shadow_save_vector), which clears it, as every other way out of translated code
    // does; the way back loads them from the buffer only while it is clear.
    uint32_t vector_live;
    // The engine's list of threads (x86_shadow_thread_exit), and the engine's epoch when the
    // thread last left it (running).
    struct X86ThreadState *next_thread;
    int listed;
    uint64_t epoch;
    // The guest's PKRU, which RDPKRU and WRPKRU read and write when the guest's CPU has PKU
    // (engine/shadow/x86_64_system.c): the host's is never the guest's.
    uint32_t pkru;
    uint32_t use_xsaveopt; // the host's save instruction, selected at engine initialization (X86_SAVE_FXSAVE)
    uint64_t gs_base;
    uint16_t segment_selectors[6]; // ES, CS, SS, DS, FS, GS
    uint32_t compat_tls[3][3]; // Linux GDT entries 12–14: base, limit, flags
    // --debug shadow-hybrid (host/linux/shadow_x86_64.c): host TLS FS base, whether hardware FS
    // currently holds the guest's fs_base (X86_NATIVE_FS_*), whether kernel-enabled wrfsbase is
    // available, and scratch save slots for arch_prctl(ARCH_SET_FS) on kernels without FSGSBASE.
    uint64_t host_fs;
    uint32_t in_native_fs;
    uint32_t has_fsgsbase;
    uint64_t hybrid_save[3];
    // Set when the guest's CPU is AMD's (GuestCpuModel.vendor), whose FOP, FIP and FDP change with
    // every non-control x87 instruction and which an AMD CPU's XSAVE does not store while FSW.ES is
    // clear, nor keeps across the host kernel's saves of its registers (a context switch, a signal):
    // the exit stub (shadow_entry.S, x86_save_vector) puts into the image those the image held when
    // the thread entered translated code (stashed in x87_env, which translated code's FNSTENV after
    // FLDENV, FRSTOR and FXRSTOR also uses) or those it noted since (x87_note), never the CPU's,
    // so that they outlive the engine (refactor/37-ir.md, 11.6).
    uint32_t x87_capture;
    unsigned char x87_env[28];
    // The same thread's translated code, after each x87 instruction (X86TranslateRequest.vendor_amd):
    // the guest's FDP, FIP and FOP it left, each with whether it is newer than the thread state's
    // image (the exit stub puts them into the image and clears those), and the segment of FDP's
    // operand (FDS, which the image does not hold); shadow_abi.h, X86_X87_NOTE_*. A host signal's
    // frame, which an AMD host's kernel saves without them, takes them from here
    // (x86_resume_x87_pointers).
    unsigned char x87_note[24];
    // The engine's own (engine/shadow/x86_64.c, "Translating outside the lock"): the part of a
    // code bank the thread translates into.
    X86CodeSpace space;
    // The engine of the guest address space the thread runs in (engine/shadow/x86_64.h), from
    // x86_shadow_thread_init on.
    struct X86ShadowSpace *engine;
    // The kernel's task of the thread, whose system calls the engine may answer in the no-vector
    // zone (core/syscall_fast.h); NULL: every call goes to the host (x86_shadow_host_syscall).
    // The host's to set; a new or cloned state has none.
    struct KernelTask *task;
    // While the thread runs 32-bit code (CS 0x23): the guest's r8 to r15, which 32-bit code cannot
    // name and its translation uses (compat.h). The engine sets them aside when the thread enters
    // 32-bit code and gives them back when it leaves (engine/shadow/x86_64_system.c).
    uint64_t compat_high[8];
    // The processor's exception of the fault at fault_pc (X86ShadowSignal.has_trap, .trapno,
    // .error).
    int fault_has_trap;
    uint32_t fault_trapno, fault_error;
    // Set when on_sigsys redirects a native-page syscall onto the dispatch stack.
    int native_syscall;
    // The block identity the thread's next translation makes one instruction of, transient
    // (X86TranslateRequest.single_instruction); 0 for none.
    uint64_t single_rip;
    // The guest's TF (RFLAGS bit 8), which saved_rflags never has: translated code runs without it,
    // and the engine runs the guest's instructions one at a time while it is set, with a SIGTRAP
    // after each (step_pending: one ran since TF was set at its start).
    uint32_t guest_tf, step_pending;
    // The block identity of the instruction step_pending was set for: a safe point that finds the
    // thread still there was taken before it ran (x86_64_shadow_safe_point).
    uint64_t step_from;
    // The guest's AC (RFLAGS bit 18), which saved_rflags never has either: a host CPU with AC set
    // checks the alignment of the engine's own accesses too, and Windows ends the process on the
    // first before any handler runs. The engine keeps it for PUSHF, IRET and signal frames to read
    // back and does not check the guest's alignment (Linux would, with SIGBUS); while it is set the
    // thread's instructions run one at a time, so that a PUSHF among them reads it.
    uint32_t guest_ac;
    // An int $0x80 the host answers as Linux's IA-32 system call (X86ShadowHost.ia32_syscalls):
    // set by the instruction, which is done (saved_rip after it), for the trap's way out to hand the
    // call to x86_shadow_host_syscall, which clears it.
    uint32_t ia32_call;
    // The guest window the thread runs in (arch/window.h), NULL for none: saved_rsp is then the host
    // address of the guest's stack pointer, whose guest address GuestContext has
    // (engine/shadow/x86_64.c, x86_shadow_save_context).
    const GuestWindow *window;
    // The engine's own too: the part of a shared bank the thread translates code every process of the
    // instance may run into (engine/shadow/x86_64.h, X86SharedBanks), beside `space`.
    X86CodeSpace shared_space;
    // The block identity whose next translation is the process's own, not shared: one that ends
    // where its shared region does (the engine's own too).
    uint64_t private_rip;
    // A thread of an X86_WINDOW_SLOT or X86_WINDOW_REG window: its window words in its thread block
    // (shadow_abi.h, X86_WINDOW_WORD_*), where translated code keeps the registers it borrows
    // (X86_RESTORE_HOLD), and in a reg window (x86_window_reg_slot) its guest r15 while it runs
    // translated code; NULL otherwise. The host's to set before the thread enters translated code.
    uint64_t *window_words;
    // While it steps: the host PC of the instruction the step runs, to see in the step's trap what
    // it was (engine/shadow/x86_64.c, x86_shadow_steer: a PUSHF's image loses the step's TF).
    uintptr_t step_pc;
} X86ThreadState;

// The guest's stack pointer, a guest address (in a window, saved_rsp is the host's), which whatever
// reads or sets the guest's RSP outside translated code goes through.
static inline uint64_t x86_guest_rsp(const X86ThreadState *state) {
    return state->window ? guest_window_guest(state->window, (uintptr_t)state->saved_rsp) : state->saved_rsp;
}
static inline void x86_set_guest_rsp(X86ThreadState *state, uint64_t rsp) {
    state->saved_rsp = state->window ? guest_window_host(state->window, rsp) : rsp;
}

_Static_assert(offsetof(X86ThreadState, fs_base) == X86_FS_BASE, "X86_FS_BASE");
_Static_assert(offsetof(X86ThreadState, dispatch_sp) == X86_DISPATCH_SP, "X86_DISPATCH_SP");
_Static_assert(offsetof(X86ThreadState, scratch) == X86_SCRATCH0, "X86_SCRATCH0");
_Static_assert(offsetof(X86ThreadState, saved_rax) == X86_SAVED_RAX, "X86_SAVED_RAX");
_Static_assert(offsetof(X86ThreadState, saved_rsp) == X86_SAVED_RSP, "X86_SAVED_RSP");
_Static_assert(offsetof(X86ThreadState, saved_r15) == X86_SAVED_R15, "X86_SAVED_R15");
_Static_assert(offsetof(X86ThreadState, saved_rflags) == X86_SAVED_RFLAGS, "X86_SAVED_RFLAGS");
_Static_assert(offsetof(X86ThreadState, xsave_mask) == X86_XSAVE_MASK, "X86_XSAVE_MASK");
_Static_assert(offsetof(X86ThreadState, xsave_buffer) == X86_XSAVE_BUFFER, "X86_XSAVE_BUFFER");
_Static_assert(offsetof(X86ThreadState, safe_point) == X86_SAFE_POINT, "X86_SAFE_POINT");
_Static_assert(offsetof(X86ThreadState, running) == X86_RUNNING, "X86_RUNNING");
_Static_assert(offsetof(X86ThreadState, stage) == X86_STAGE, "X86_STAGE");
_Static_assert(offsetof(X86ThreadState, vector_live) == X86_VECTOR_LIVE, "X86_VECTOR_LIVE");
_Static_assert(offsetof(X86ThreadState, use_xsaveopt) == X86_USE_XSAVEOPT, "X86_USE_XSAVEOPT");
_Static_assert(offsetof(X86ThreadState, gs_base) == X86_GS_BASE, "X86_GS_BASE");
_Static_assert(offsetof(X86ThreadState, segment_selectors) + 2 == X86_CODE_SEGMENT, "X86_CODE_SEGMENT");
_Static_assert(offsetof(X86ThreadState, host_fs) == X86_HOST_FS, "X86_HOST_FS");
_Static_assert(offsetof(X86ThreadState, in_native_fs) == X86_IN_NATIVE_FS, "X86_IN_NATIVE_FS");
_Static_assert(offsetof(X86ThreadState, has_fsgsbase) == X86_HAS_FSGSBASE, "X86_HAS_FSGSBASE");
_Static_assert(offsetof(X86ThreadState, hybrid_save) == X86_HYBRID_SAVE, "X86_HYBRID_SAVE");
_Static_assert(offsetof(X86ThreadState, x87_capture) == X86_X87_CAPTURE, "X86_X87_CAPTURE");
_Static_assert(offsetof(X86ThreadState, x87_env) == X86_X87_ENV, "X86_X87_ENV");
_Static_assert(offsetof(X86ThreadState, x87_note) == X86_X87_NOTE, "X86_X87_NOTE");

// Where in its buffer a thread's XSAVE area is: XSAVE needs 64-byte alignment, which the thread
// state itself need not have.
static inline unsigned char *x86_xsave_area(X86ThreadState *state) {
    return (unsigned char *)(((uintptr_t)state->xsave_buffer + 63) & ~(uintptr_t)63);
}

// A host signal or exception that interrupted the thread, whose CPU state the host resumes from
// `fx` (its FXSAVE64-layout image of the x87 and SSE state, as the host kernel saved it): of a
// guest of AMD's (X86ThreadState.x87_capture), FOP, FIP and FDP, which an AMD host's XSAVE does
// not store while FSW.ES is clear (and the kernel's return loads from `fx`), are put back when
// `fx` has none: those translated code noted since the thread last entered it (x87_note, the
// guest's), else the thread state's image's, which the CPU had since (refactor/37-ir.md, 11.6). Since the
// exit stub no longer reads the CPU's back (x86_save_vector), nothing the engine keeps depends on
// this: it keeps the CPU's the guest's where the kernel would have dropped them.
// Async-signal-safe.
static inline void x86_resume_x87_pointers(const X86ThreadState *state, void *fx) {
    if (!state || !fx || !state->x87_capture) return;
    unsigned char *live = (unsigned char *)fx;
    static const unsigned char none[18];
    if (live[2] & 0x80 || memcmp(live + 6, none, sizeof(none))) return; // ES: the host stored them
    const unsigned char *image = x86_xsave_area((X86ThreadState *)state), *note = state->x87_note;
    uint64_t bv;
    memcpy(&bv, image + 512, 8);
    if (bv & 1) memcpy(live + 6, image + 6, 18); // FOP, FIP, FDP
    if (note[X86_X87_NOTE_FIP_SET]) memcpy(live + 6, note + X86_X87_NOTE_FOP, 2), memcpy(live + 8, note + X86_X87_NOTE_FIP, 8);
    if (note[X86_X87_NOTE_FDP_SET]) memcpy(live + 16, note + X86_X87_NOTE_FDP, 8);
}

typedef struct {
    const unsigned char *bytes; // Guest bytes starting at guest_rip
    size_t max_bytes;           // Valid executable bytes available starting at guest_rip
    // The block's identity: its guest RIP, or with X86_COMPAT_KEY_BIT the EIP of 32-bit code, which
    // is then translated as such (compat.h). Exits and return addresses are identities too.
    uint64_t guest_rip;
    uintptr_t shadow_base;      // Target host address where emitted block will be placed
    // Where the block's exits jump: x86_64_shadow_dispatch_indirect, _direct_trampoline,
    // _syscall_trampoline and _trap_trampoline, or stubs that jump to them.
    uintptr_t indirect_tramp;
    uintptr_t direct_tramp;
    uintptr_t syscall_tramp;
    uintptr_t trap_tramp;
    // Where an inline target site's stub goes to have the engine learn the site's first target:
    // x86_64_shadow_learn_trampoline, or a stub that jumps to it (shadow_emit.c,
    // emit_inline_compare). Only immutable blocks have such sites.
    uintptr_t learn_tramp;
    // Where a direct exit's and a trap exit's stubs call (emit_handover_stub):
    // x86_64_shadow_exit_trampoline and x86_64_shadow_trap_exit_trampoline, through stubs that
    // jump to them, within reach of a `call rel32` from the block.
    uintptr_t exit_tramp;
    uintptr_t trap_exit_tramp;
    // The address of 8 bytes holding the lookup table's address (shadow_abi.h), for the inline
    // probe of indirect branches. Like the trampolines, it lies in the block's bank.
    uintptr_t table_slot;
    // The address of 8 bytes, in the block's bank too, that are 0 while one thread runs the
    // process's code and nonzero once several may: a lookup's table hit then makes the block its
    // site's cell's only when the cell has none (shadow_emit.c, emit_indirect_jump).
    uintptr_t shared_cells_slot;
    // The block's indirect branch cells (shadow_abi.h): the i-th is the 8 bytes just below
    // cell_top - 8 * i, at most X86_MAX_BLOCK_CELLS of them. The caller points each one it uses
    // to an empty header before the block runs.
    uintptr_t cell_top;
    // At most this many bytes of code (header, stubs and literals included), at least
    // X86_MIN_CODE_BYTES; 0 for X86_MAX_BLOCK_BYTES. A block that would need more ends sooner.
    size_t max_code_bytes;
    // Optional caller-owned buffer of at least `max_code_bytes` (or X86_MAX_BLOCK_BYTES) bytes;
    // when non-NULL, x86_64_translate_block emits directly into it with no malloc/free.
    unsigned char *code_buf;
    // X86InsnAction for each X86InsnClass (arch/x86_64/insn_policy.h); NULL runs every instruction.
    const uint8_t *insn_actions;
    // The instruction set the guest is held to (abi/isa_policy.h); NULL holds it to none.
    const struct GuestIsaPolicy *isa;
    // Non-zero on a host that runs no XSAVE family (X86ShadowSpace.emulate_xsave): the guest's
    // XSAVE, XSAVEOPT, XSAVEC (x86_insn_xsave_family) go to the engine (X86_SYSTEM_XSAVE).
    int emulate_xsave;
    int immutable;              // Non-zero for read-only RX code (allows direct jump patching)
    // Non-zero for a block translated ahead of time (with `immutable`), whose code nothing writes
    // once it is placed, as a host that forbids writing code (iOS) requires: its indirect branches
    // and returns have no inline target site (emit_inline_compare, which the engine learns by
    // rewriting it) and go straight to the lookup, as a mutable block's do; and the stubs of its
    // direct exits look the target up as a mutable block's do (emit_indirect_exit_const) instead
    // of asking the engine to link the exit. The exits are still reported, with their rel32
    // aligned (X86TranslateResult.exits): whoever lays the translations out links them there,
    // before anything runs. Decided as the block is translated: the code of a block without it
    // is the same, byte for byte.
    int ahead_of_time;
    // Code of a guest window (arch/window.h; arch/x86_64/window.h), X86_WINDOW_LINEAR or
    // X86_WINDOW_CHUNKED (0: none): its memory operands address the window, and RSP is the host
    // address of the guest's stack pointer. A chunked window's chunks are 2^window_shift bytes.
    // Decided as the block is translated: the code of a block without it is the same, byte for byte.
    int window;
    unsigned window_shift;
    // Non-zero for code that runs at shadow_base and also anywhere else its bank's distance from
    // everything it reaches is the same (the instance's shared banks mapped again for another engine
    // of the host process; engine/shadow/x86_64.h, X86SharedBanks.view): the code holds no host
    // address but the entry's in its header, which says where the block was translated for. What
    // would name one names it relative to RIP: an inline target site's jumps and the system call
    // stub with `lea`, and a guest RIP-relative operand that would keep a host disp32 (in a guest
    // window: LEA, and the hints that access nothing) as a far one (emit_far_rip_rel), the guest
    // address absolute. Decided as the block is translated: the code of a block without it is the
    // same, byte for byte.
    int position_independent;
    // X86_WINDOW_SLOT and X86_WINDOW_REG: where the window's words are from the GS base (the thread
    // block's TLS slots; shadow_abi.h, X86_WINDOW_WORD_*).
    int32_t window_slot;
    // Non-zero when the host builds exception frames (for faults and single steps) on the
    // thread's own stack, right below the guest's red zone or even in it (Windows): translated
    // code then keeps nothing it still needs below RSP (x86_64_staging_jump). Elsewhere it keeps
    // guest registers below the red zone while it needs them, which costs less.
    int frames_on_stack;
    // The guest is shown an AMD CPU (GuestCpuModel's vendor): after each x87 instruction that
    // changes the x87 pointers, the code notes the guest's into the thread state (emit_x87_note),
    // where a host signal's frame finds them, which an AMD host's kernel saves without them; and
    // 32-bit code's encodings AMD's CPUs refuse raise SIGILL (x86_compat_invalid_on_amd).
    int vendor_amd;
    // Check for a safe point in translated code without a host single-step exception.
    int poll_safe_points;
    // The engine may divert threads out of the block instead (x86_shadow_divert_threads): emit
    // the stubs that takes (emit_hit_stub, which frames_on_stack wants too).
    int divert;
    // Optional, X86_MAX_BLOCK_INSNS + 1 entries: where each guest instruction's translation
    // starts, then where the last one ends (X86TranslateResult.boundary_count of them).
    struct X86InsnBoundary *boundaries;
    // Optional, X86_MAX_BLOCK_FIXUPS entries: the host instructions inside an instruction's
    // translation that may fault on the guest's behalf, and how to have the guest's registers back
    // there (X86FaultFixup; X86TranslateResult.fixup_count of them).
    struct X86FaultFixup *fixups;
    // Non-zero for code nothing watches for writes (engine/shadow/watch.h, "Checked pages"): the
    // block covers at most X86_CHECK_MAX_GUEST_BYTES and, each time it is entered, compares the guest
    // bytes at guest_rip with the ones it was translated from (`bytes`, a copy the caller made) before
    // it runs any of them. When they differ it leaves for x86_64_shadow_handle_trap, with an
    // X86_TRAP_STALE at guest_rip and every guest register intact.
    int check_source;
    // One instruction only, then an exit to the next: the block of an instruction restarted after it
    // wrote the code that follows it in its own block (x86_shadow_write_fault).
    int single_instruction;
    // The guest single-steps (its TF, X86ThreadState.guest_tf) or has AC set (guest_ac): the one
    // instruction's PUSHF and POPF go to the engine, which knows both.
    int step;
    // Optional software breakpoints (vdebug): end block before any matching RIP (after insn 0).
    const uint64_t *breakpoints;
    size_t breakpoint_count;
} X86TranslateRequest;

// A block that checks its source (above): the most guest bytes it covers, and how it reads them.
// It moves RSP down by X86_CHECK_SPILL, past the guest's red zone, and keeps guest RCX at [RSP],
// guest RAX at [RSP + 8] and guest RDX at [RSP + 16] while it reads (X86TranslateResult.check_offset
// to .check_end), so that a fault there (the guest's code unmapped meanwhile) is the first
// instruction's once they are put back.
enum { X86_CHECK_MAX_GUEST_BYTES = 256, X86_CHECK_SPILL = 128 + 24 };

// The most a block's translation takes: its code (header and literals included) and its cells;
// and the most guest instructions it covers.
enum {
    X86_MAX_BLOCK_BYTES = 16384,
    X86_MIN_CODE_BYTES = 8192, // the least X86TranslateRequest.max_code_bytes may be
    X86_MAX_BLOCK_EXITS = 8,
    X86_MAX_BLOCK_CELLS = X86_MAX_BLOCK_EXITS + 1,
    X86_MAX_BLOCK_INSNS = 64,
};

// A guest instruction's place in the block and in its translation, from the block's guest RIP and
// from its header. The registers are the guest's at the first byte of each translation (none of
// them has changed yet), so a fault there is the guest instruction's own.
typedef struct X86InsnBoundary {
    uint16_t guest_offset;
    uint16_t shadow_offset;
} X86InsnBoundary;

// A host instruction past the start of a guest instruction's translation that accesses the
// guest's memory for it (the operand of an fs: or gs: access, a far RIP-relative one, the target
// of `call [mem]` or `jmp [mem]`, and in a guest window whatever window.c emits around one), where
// the translation has guest registers set aside: a fault there is the guest instruction's, with
// these registers put back. The restores go in order, each on the registers as the ones before
// left them (RSP the host's, as the machine had it); then guest RSP = host RSP + rsp_adjust. A fault
// at the start of a translation needs none.
enum { X86_MAX_BLOCK_FIXUPS = 2 * X86_MAX_BLOCK_INSNS, X86_FIXUP_RESTORES = 6 };
typedef enum {
    X86_RESTORE_STACK, // reg = [RSP + disp]
    X86_RESTORE_STAGE, // reg = X86ThreadState.stage[disp]
    X86_RESTORE_LESS,  // reg -= register disp: a guest address that was made a host one by adding it
    X86_RESTORE_COPY,  // reg = register disp, which kept it
    // X86_WINDOW_REG: reg = the thread's window word at byte `disp` (X86ThreadState.window_words),
    // where the code kept it
    X86_RESTORE_HOLD,
    X86_RESTORE_UNBASE, // reg -= the window's base: a guest address made a host one by adding r15
} X86RestoreKind;
typedef struct {
    uint8_t reg; // 0 rax ... 15 r15
    uint8_t kind; // X86RestoreKind
    int32_t disp;
} X86FixupRestore;
typedef struct X86FaultFixup {
    uint16_t guest_offset;
    uint16_t shadow_offset;
    int32_t rsp_adjust;
    uint8_t restore_count;
    X86FixupRestore restore[X86_FIXUP_RESTORES];
} X86FaultFixup;

// An inline target site's compare (shadow_emit.c, emit_inline_compare) adds D to the target: D
// holds an unlearned value, which matches no address user code can run, until the engine learns
// the site's first target, and then that target negated. The compare of a block below
// X86_INLINE_NARROW_LIMIT is narrow, its D the disp32 of a `lea`, X86_INLINE_NARROW_D_BACK bytes
// before the site's jump A; any other's is wide, its D an 8-byte literal, its code from
// X86_INLINE_WIDE_BACK bytes before A. Each D lies at a boundary of its size, so that one store
// changes it whole for the threads that read it.
enum { X86_INLINE_NARROW_D_BACK = 7, X86_INLINE_WIDE_BACK = 31 };
#define X86_INLINE_UNLEARNED_NARROW INT32_MAX
#define X86_INLINE_UNLEARNED INT64_MIN
#define X86_INLINE_NARROW_LIMIT (UINT64_C(1) << 31)

// The compare of the inline target site whose jump A is at learn_jump: the 4-byte word, at a
// 4-byte boundary, that holds its first two bytes (x86_64_inline_skip), and its D, 8 bytes if
// wide, else 4.
typedef struct {
    uintptr_t word;
    uintptr_t d;
    int wide;
} X86InlineCompare;
X86InlineCompare x86_64_inline_compare(uintptr_t learn_jump);

// The value of that word that makes its first two bytes a `jmp rel8` over the compare to the
// lookup after B (whose jump is at link_jump), its other bytes as they are, and the word's
// address: 0 when the compare is skipped already.
int x86_64_inline_skip(uintptr_t learn_jump, uintptr_t link_jump, uintptr_t *word, int32_t *value);

// A branch out of the block to a known guest address.
typedef struct {
    uint64_t target_rip;
    // For an immutable block: the offset from the block's entry of the rel32 of the `jmp` or
    // `jcc` that x86_64_shadow_resolve_direct patches to reach the target's translation directly.
    size_t patch_offset;
    int patchable;
} X86BlockExit;

// The counting build (X86_SHADOW_COUNTERS=1, tests/perf/README.md): translated code counts how
// each indirect branch found its target, by the kind of branch. The counts are global and their
// increments plain (a thread's may overwrite another's): they give hit rates, not exact numbers.
// Translated code of a counting build is slower; it measures nothing but these.
#ifndef X86_SHADOW_COUNTERS
#define X86_SHADOW_COUNTERS 0
#endif
typedef enum {
    X86_SITE_RET,  // ret, ret imm16
    X86_SITE_CALL, // call r/m64
    X86_SITE_JMP,  // jmp r/m64
    X86_SITE_EXIT, // a direct branch out of a mutable block, which is looked up as an indirect one
    X86_SITE_KINDS,
} X86SiteKind;
typedef enum {
    X86_FOUND_INLINE, // the site's own target, compared inline
    X86_FOUND_CELL,   // the site's cell
    X86_FOUND_TABLE,  // the lookup table
    X86_FOUND_MISS,   // neither: the dispatcher
    X86_FOUND_WAYS,
} X86FoundWay;
#if X86_SHADOW_COUNTERS
extern uint64_t x86_64_site_counts[X86_SITE_KINDS][X86_FOUND_WAYS];
#endif

typedef struct {
    // Emitted x86-64 shadow block (caller frees): its header (X86_BLOCK_HEADER_BYTES), then the
    // code its entry starts.
    unsigned char *code;
    size_t code_bytes;
    size_t guest_bytes;         // Guest byte span covered [guest_rip, guest_rip + guest_bytes)
    X86BlockExit exits[X86_MAX_BLOCK_EXITS];
    size_t exit_count;
    // When the block ends in a call: the address the callee returns to; otherwise 0.
    uint64_t return_rip;
    size_t cell_count; // how many of the request's cells the block uses
    size_t boundary_count; // filled in request->boundaries
    size_t fixup_count;    // filled in request->fixups
    // Where the parts of the code start, from its first byte: the guest's instructions from 0,
    // then the inline lookup of the indirect branch that ends the block (lookup_offset; 0 when
    // none), then the exit stubs and literals (stub_offset). For profilers only.
    size_t lookup_offset;
    size_t stub_offset;
    // The inline target site's jumps A and B and the stub for B (emit_inline_compare,
    // emit_hit_stub), from the code's first byte; 0 when the block has none (the hit stub: when B
    // leads to the lookup while it is not linked).
    size_t inline_learn_offset;
    size_t inline_link_offset;
    size_t inline_hit_stub_offset;
    // A block that checks its source: where it reads the guest's bytes, from the code's first byte
    // (X86_CHECK_SPILL); 0 for others.
    size_t check_offset, check_end;
} X86TranslateResult;

// Assembly entrypoints in shadow_entry.S
extern void x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
// Code of a guest window (X86TranslateRequest.window, arch/x86_64/window.h) finds the state of the
// thread that runs at this offset from the host's FS base: an initial-exec thread-local the host
// keeps pointed at it, and sets the offset of before it translates anything for a window.
extern int32_t x86_window_state_offset;
// The threads of an X86_WINDOW_REG window keep their window words (shadow_abi.h,
// X86_WINDOW_WORD_*) at this offset from the GS base, their thread block: the dispatcher's way into
// translated code puts the guest's r15 in its word and the base in r15, and the ways out take it
// back into the state. 0: no thread runs code of such a window. The host's to set before one does.
extern int32_t x86_window_reg_slot;
// The same for a thread of a guest window, whose GS base is the window's (arch/x86_64/window.h).
extern void x86_64_shadow_enter_window_asm(X86ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern void x86_64_shadow_dispatch_indirect(void);
extern void x86_64_shadow_direct_trampoline(void);
extern void x86_64_shadow_syscall_trampoline(void);
extern void x86_64_shadow_syscall_window_trampoline(void); // a guest window's (not on macOS)
extern void x86_64_shadow_trap_trampoline(void);
extern void x86_64_shadow_learn_trampoline(void);
extern void x86_64_shadow_exit_trampoline(void);
extern void x86_64_shadow_trap_exit_trampoline(void);
extern void x86_64_shadow_exit_window_trampoline(void);      // a guest window's (not on macOS)
extern void x86_64_shadow_trap_exit_window_trampoline(void); // a guest window's (not on macOS)
// Where a thread that the engine stopped in translated code continues (x86_shadow_steer): rbx is
// its X86ThreadState, rsp its dispatch stack, and the state holds its general registers, RFLAGS and
// guest RIP; the vector registers are still live. It calls x86_64_shadow_safe_point.
extern void x86_64_shadow_interrupt_trampoline(void);
// The part of the dispatcher's return into translated code that comes after its safe-point check
// (shadow_entry.S): before restore_guest_flags it can start again at restore_check, with rbx the
// thread's state; after it, guest registers are live and the next instruction past restore_end is
// a block entry.
extern const unsigned char x86_64_shadow_restore_check[], x86_64_shadow_restore_guest_flags[],
    x86_64_shadow_restore_end[];
// From restore_stage to restore_staged the return stages its target below the guest's red zone
// with rbx still the state and every other guest register live: a fault there (no stack there)
// is finished without it (x86_shadow_catch_fault).
extern const unsigned char x86_64_shadow_restore_stage[], x86_64_shadow_restore_staged[];
// Saves the guest's vector registers into `state` while they are live after the syscall
// trampoline (X86ThreadState.vector_live), nothing otherwise: the no-vector zone's way out
// (core/no_vector.h). Uses only what a C call may change.
extern void x86_64_shadow_save_vector(X86ThreadState *state);

// Host callbacks implemented by Windows (or other OS) worker
uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip);
uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip);
// A system call (the syscall trampoline), with the guest's vector registers still live and the
// thread still running (engine/shadow/x86_64_syscall.c, in the no-vector zone).
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip);
// An inline target site (shadow_emit.c, emit_inline_compare) went to the guest's target_rip
// before the engine learned the site's first target: `learn_jump` and `link_jump` are the
// addresses of its jumps A and B. Returns the shadow PC to continue at.
uintptr_t x86_64_shadow_resolve_learn(X86ThreadState *state, uintptr_t learn_jump, uintptr_t link_jump,
                                      uint64_t target_rip);
// A policed instruction at guest_rip that does not run as it is (insn_policy.h). `info` is
// x86_trap_info. Returns the shadow PC to continue at, normally that of the next instruction.
uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info);
// A safe point, or a fault the engine caught in translated code: called from the dispatcher with
// every guest register in `state`. Returns the shadow PC to continue at.
uintptr_t x86_64_shadow_safe_point(X86ThreadState *state);

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out);

// With frames_on_stack, translated code keeps nothing it still needs below the guest's RSP, except
// across the last two instructions of an indirect branch, which raise RSP back to the guest's and
// then jump through the slot just below it (`lea rsp, [rsp + 160]; jmp [rsp - 160]`; the
// dispatcher's return into translated code ends the same way). Whoever single-steps translated
// code must not step those (x86_shadow_steer): when `pc` is at either of them, this sets *rip to
// where the jump goes and *rsp to the guest's RSP after it, reading the slot, and returns 1;
// otherwise it returns 0. Without frames_on_stack the jump alone ends an indirect branch.
int x86_64_staging_jump(const unsigned char *pc, uint64_t *rip, uint64_t *rsp);

#endif
