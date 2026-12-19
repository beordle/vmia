#include "shadow_abi.h"

.intel_syntax noprefix
.text

// Saves the guest's vector registers into the state, whose buffer then holds them (clears
// X86_VECTOR_LIVE). Uses rax, rdx, r8 and RFLAGS: the guest's RFLAGS are already saved in every
// path that uses this macro.
//
// A guest of AMD's (X86_X87_CAPTURE): an AMD CPU's XSAVE stores no FOP, FIP and FDP while FSW.ES is
// clear, and the CPU itself does not keep them either: the host kernel saves a thread's registers
// with XSAVES when another runs on its CPU and loads them back with XRSTORS, and a signal frame with
// XSAVE, so a context switch or a signal while the guest runs zeroes them (refactor/37-ir.md, 11.6).
// The engine keeps them instead: those the image held when the thread entered (x87_env, FOP at +6,
// FIP at +8, FDP at +16 as in the image, stashed before XSAVE overwrites them; 0 while x87 was
// initial) and those translated code noted since (x87_note), which go into the image; the CPU's are
// never read back. With ES set, or the x87 state initial (XSTATE_BV bit 0 clear), the image is the
// CPU's already.
.macro x86_save_vector state
    lea r8, [\state + X86_XSAVE_BUFFER + 63]
    and r8, -64
    cmp dword ptr [\state + X86_X87_CAPTURE], 0
    je .Lstashed\@
    xor eax, eax
    xor edx, edx
    mov word ptr [\state + X86_X87_ENV + 6], ax
    test byte ptr [r8 + 512], 1
    jz .Lstash\@
    movzx eax, word ptr [r8 + 6]
    mov word ptr [\state + X86_X87_ENV + 6], ax
    mov rax, qword ptr [r8 + 8]
    mov rdx, qword ptr [r8 + 16]
.Lstash\@:
    mov qword ptr [\state + X86_X87_ENV + 8], rax
    mov qword ptr [\state + X86_X87_ENV + 16], rdx
.Lstashed\@:
    mov eax, [\state + X86_XSAVE_MASK]
    mov edx, [\state + X86_XSAVE_MASK + 4]
    cmp dword ptr [\state + X86_USE_XSAVEOPT], X86_SAVE_FXSAVE
    je .Lfxsave\@
    cmp dword ptr [\state + X86_USE_XSAVEOPT], 0
    jne .Lxsaveopt\@
    xsave64 [r8]
    jmp .Lxsave_done\@
.Lxsaveopt\@:
    xsaveopt64 [r8]
    jmp .Lxsave_done\@
// A host without XSAVE (Rosetta 2): FXSAVE for x87 and SSE, the upper halves of ymm0-15 where the
// standard format has them (offset 576) when the mask has AVX, and XSTATE_BV saying all of the
// mask's are there, as XSAVE may leave them (the mask is x87, SSE and AVX at most here).
.Lfxsave\@:
    fxsave64 [r8]
    and eax, 7
    mov qword ptr [r8 + 512], rax
    test al, 4
    jz .Lxsave_done\@
    vextractf128 xmmword ptr [r8 + 576], ymm0, 1
    vextractf128 xmmword ptr [r8 + 592], ymm1, 1
    vextractf128 xmmword ptr [r8 + 608], ymm2, 1
    vextractf128 xmmword ptr [r8 + 624], ymm3, 1
    vextractf128 xmmword ptr [r8 + 640], ymm4, 1
    vextractf128 xmmword ptr [r8 + 656], ymm5, 1
    vextractf128 xmmword ptr [r8 + 672], ymm6, 1
    vextractf128 xmmword ptr [r8 + 688], ymm7, 1
    vextractf128 xmmword ptr [r8 + 704], ymm8, 1
    vextractf128 xmmword ptr [r8 + 720], ymm9, 1
    vextractf128 xmmword ptr [r8 + 736], ymm10, 1
    vextractf128 xmmword ptr [r8 + 752], ymm11, 1
    vextractf128 xmmword ptr [r8 + 768], ymm12, 1
    vextractf128 xmmword ptr [r8 + 784], ymm13, 1
    vextractf128 xmmword ptr [r8 + 800], ymm14, 1
    vextractf128 xmmword ptr [r8 + 816], ymm15, 1
.Lxsave_done\@:
    cmp dword ptr [\state + X86_X87_CAPTURE], 0
    je .Lcapture_done\@
    test byte ptr [r8 + 512], 1
    jz .Lnoted\@
    test byte ptr [r8 + 2], 0x80
    jnz .Lnoted\@
    cmp byte ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FIP_SET], 0
    je .Lfip_stashed\@
    movzx eax, word ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FOP]
    mov rdx, qword ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FIP]
    jmp .Lfip\@
.Lfip_stashed\@:
    movzx eax, word ptr [\state + X86_X87_ENV + 6]
    mov rdx, qword ptr [\state + X86_X87_ENV + 8]
.Lfip\@:
    mov word ptr [r8 + 6], ax
    mov qword ptr [r8 + 8], rdx
    mov rax, qword ptr [\state + X86_X87_ENV + 16]
    cmp byte ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FDP_SET], 0
    je .Lfdp\@
    mov rax, qword ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FDP]
.Lfdp\@:
    mov qword ptr [r8 + 16], rax
.Lnoted\@:
    // The image is newer than the note now.
    mov byte ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FDP_SET], 0
    mov byte ptr [\state + X86_X87_NOTE + X86_X87_NOTE_FIP_SET], 0
.Lcapture_done\@:
    mov dword ptr [\state + X86_VECTOR_LIVE], 0
.endm

// Macro: save guest GPRs into X86ThreadState pointed to by rdx.
// Assumes:
//   [rdx + X86_SCRATCH0] holds guest rax
//   [rdx + X86_SCRATCH1] holds guest rdx
//   [rdx + X86_SCRATCH2] holds guest rsp
//   rsp is currently on host dispatch_sp with guest RFLAGS already saved in [rdx + X86_SAVED_RFLAGS]
.macro x86_save_gprs
    mov rax, [rdx + X86_SCRATCH0]
    mov [rdx + X86_SAVED_RAX], rax
    mov rax, [rdx + X86_SCRATCH1]
    mov [rdx + X86_SAVED_RDX], rax
    mov rax, [rdx + X86_SCRATCH2]
    mov [rdx + X86_SAVED_RSP], rax
    mov [rdx + X86_SAVED_RCX], rcx
    mov [rdx + X86_SAVED_RBX], rbx
    mov [rdx + X86_SAVED_RBP], rbp
    mov [rdx + X86_SAVED_RSI], rsi
    mov [rdx + X86_SAVED_RDI], rdi
    mov [rdx + X86_SAVED_R8],  r8
    mov [rdx + X86_SAVED_R9],  r9
    mov [rdx + X86_SAVED_R10], r10
    mov [rdx + X86_SAVED_R11], r11
    mov [rdx + X86_SAVED_R12], r12
    mov [rdx + X86_SAVED_R13], r13
    mov [rdx + X86_SAVED_R14], r14
    mov [rdx + X86_SAVED_R15], r15
#ifndef __APPLE__
    // A reg window's code (X86_WINDOW_REG) has the base in r15, the guest's r15 in its window word.
    movsxd rax, dword ptr [rip + X86_SYM(x86_window_reg_slot)]
    test eax, eax
    jz .Lno_reg_window\@
    mov rax, gs:[rax + X86_WINDOW_WORD_R15]
    mov [rdx + X86_SAVED_R15], rax
.Lno_reg_window\@:
#endif
.endm

// Macro: the thread leaves translated code; save its GPRs and vector state into X86ThreadState
// pointed to by rdx, as x86_save_gprs assumes.
.macro x86_save_body
    mov dword ptr [rdx + X86_RUNNING], 0 // out of translated code
    x86_save_gprs
    mov rcx, rdx
    x86_save_vector rcx
    mov rdx, rcx
.endm

// Restore all guest state from rbx (X86ThreadState*) and jump to shadow PC in rax, the entry of
// the block at the state's saved_rip. Never touches guest Red Zone!
//
// A thread asked to stop at a safe point (X86_SAFE_POINT) stops here first: everything after the
// check reads the state again from the start, so a request that arrives later can send the thread
// back to the check (x86_shadow_steer) until the guest's RFLAGS are loaded; after that, guest
// registers are live and the engine single-steps the thread into the block's entry.
#ifdef __APPLE__
// Branches from other Mach-O atoms need a symbol relocation for this entry.
#define L_x86_restore_and_go X86_SYM(x86_64_shadow_restore_and_go)
.private_extern L_x86_restore_and_go
#endif
.p2align 4
L_x86_restore_and_go:
    mov [rbx + X86_SCRATCH3], rax        // target shadow_pc
.globl X86_SYM(x86_64_shadow_restore_check)
X86_SYM(x86_64_shadow_restore_check):
    mov rsp, [rbx + X86_DISPATCH_SP]
    cmp dword ptr [rbx + X86_SAFE_POINT], 0
    jne L_x86_safe_point
    // Vector registers still live (a system call the no-vector zone answered) are the guest's.
    cmp dword ptr [rbx + X86_VECTOR_LIVE], 0
    jne L_x86_vector_live
    lea rcx, [rbx + X86_XSAVE_BUFFER + 63]
    and rcx, -64
    mov eax, [rbx + X86_XSAVE_MASK]
    mov edx, [rbx + X86_XSAVE_MASK + 4]
    cmp dword ptr [rbx + X86_USE_XSAVEOPT], X86_SAVE_FXSAVE
    je L_x86_restore_fxrstor
    xrstor64 [rcx]
    jmp L_x86_vector_live
// A host without XRSTOR (Rosetta 2): what XRSTOR does with the standard format, by hand. FXRSTOR
// loads x87, MXCSR and SSE; a component the header's XSTATE_BV has clear is put in its initial
// state (x87: FNINIT; SSE: the XMM registers zero); the upper halves of ymm0-15 come from offset
// 576, or are zeroed (VZEROUPPER), when the mask has AVX.
L_x86_restore_fxrstor:
    fxrstor64 [rcx]
    test byte ptr [rcx + 512], 1
    jnz L_x86_restore_fx_sse
    fninit
L_x86_restore_fx_sse:
    test byte ptr [rcx + 512], 2
    jnz L_x86_restore_fx_avx
    pxor xmm0, xmm0
    pxor xmm1, xmm1
    pxor xmm2, xmm2
    pxor xmm3, xmm3
    pxor xmm4, xmm4
    pxor xmm5, xmm5
    pxor xmm6, xmm6
    pxor xmm7, xmm7
    pxor xmm8, xmm8
    pxor xmm9, xmm9
    pxor xmm10, xmm10
    pxor xmm11, xmm11
    pxor xmm12, xmm12
    pxor xmm13, xmm13
    pxor xmm14, xmm14
    pxor xmm15, xmm15
L_x86_restore_fx_avx:
    test al, 4
    jz L_x86_vector_live
    test byte ptr [rcx + 512], 4
    jnz L_x86_restore_fx_ymm
    vzeroupper
    jmp L_x86_vector_live
L_x86_restore_fx_ymm:
    vinsertf128 ymm0, ymm0, xmmword ptr [rcx + 576], 1
    vinsertf128 ymm1, ymm1, xmmword ptr [rcx + 592], 1
    vinsertf128 ymm2, ymm2, xmmword ptr [rcx + 608], 1
    vinsertf128 ymm3, ymm3, xmmword ptr [rcx + 624], 1
    vinsertf128 ymm4, ymm4, xmmword ptr [rcx + 640], 1
    vinsertf128 ymm5, ymm5, xmmword ptr [rcx + 656], 1
    vinsertf128 ymm6, ymm6, xmmword ptr [rcx + 672], 1
    vinsertf128 ymm7, ymm7, xmmword ptr [rcx + 688], 1
    vinsertf128 ymm8, ymm8, xmmword ptr [rcx + 704], 1
    vinsertf128 ymm9, ymm9, xmmword ptr [rcx + 720], 1
    vinsertf128 ymm10, ymm10, xmmword ptr [rcx + 736], 1
    vinsertf128 ymm11, ymm11, xmmword ptr [rcx + 752], 1
    vinsertf128 ymm12, ymm12, xmmword ptr [rcx + 768], 1
    vinsertf128 ymm13, ymm13, xmmword ptr [rcx + 784], 1
    vinsertf128 ymm14, ymm14, xmmword ptr [rcx + 800], 1
    vinsertf128 ymm15, ymm15, xmmword ptr [rcx + 816], 1
L_x86_vector_live:
    mov r15, [rbx + X86_SAVED_R15]       // (32-bit code's is the translation's: any value does)
#ifndef __APPLE__
    // A reg window's code (X86_WINDOW_REG) runs with the base in r15, the guest's r15 in its window
    // word (x86_window_reg_slot, the words' place from the GS base; 0: none).
    movsxd rcx, dword ptr [rip + X86_SYM(x86_window_reg_slot)]
    test ecx, ecx
    jz L_x86_restore_no_reg_window
    mov gs:[rcx + X86_WINDOW_WORD_R15], r15
    mov r15, gs:[rcx + X86_WINDOW_WORD_BASE]
L_x86_restore_no_reg_window:
#endif
    push qword ptr [rbx + X86_SAVED_RFLAGS]
    popfq                                // restore guest RFLAGS while still on host dispatch_sp!
.globl X86_SYM(x86_64_shadow_restore_guest_flags)
X86_SYM(x86_64_shadow_restore_guest_flags):
    // 32-bit code (CS 0x23) goes its own way: its stack is the low 4 GiB only, and r8 to r15 are
    // the translation's (arch/x86_64/compat.h). Tested without touching RFLAGS.
    movzx ecx, word ptr [rbx + X86_CODE_SEGMENT]
    lea ecx, [rcx - 0x23]
    jrcxz L_x86_restore_compat
    mov rax, [rbx + X86_SAVED_RAX]
    mov rcx, [rbx + X86_SAVED_RCX]
    mov rdx, [rbx + X86_SAVED_RDX]
    mov rbp, [rbx + X86_SAVED_RBP]
    mov rsi, [rbx + X86_SAVED_RSI]
    mov rdi, [rbx + X86_SAVED_RDI]
    mov r8,  [rbx + X86_SAVED_R8]
    mov r9,  [rbx + X86_SAVED_R9]
    mov r10, [rbx + X86_SAVED_R10]
    mov r11, [rbx + X86_SAVED_R11]
    mov r12, [rbx + X86_SAVED_R12]
    mov r13, [rbx + X86_SAVED_R13]
    mov r14, [rbx + X86_SAVED_R14]
    mov rsp, [rbx + X86_SAVED_RSP]       // switch to guest RSP (Red Zone untouched!)
    // Jump to the shadow PC with every guest register restored and no register to spare: stage
    // the target below the red zone, with RSP below it so that no exception frame lands on it
    // (shadow_emit.c, emit_staging_jump: the same two last instructions, which
    // x86_64_staging_jump steps over). Linux promises the guest nothing below its red zone, and
    // there may be nothing: a thread that unmapped its own stack goes back to the guest to exit
    // (bionic's pthread_exit, musl's __unmapself). A fault from restore_stage to restore_staged,
    // with rbx still the state, is answered by finishing the return without the stack
    // (x86_shadow_catch_fault).
    lea rsp, [rsp - 160]
    // Marks inside the code, not entries: on Mach-O they must not start an atom of their own,
    // which a short jump across them (jrcxz above) could not reach without a relocation.
.globl X86_SYM(x86_64_shadow_restore_stage)
#ifdef __APPLE__
.alt_entry X86_SYM(x86_64_shadow_restore_stage)
#endif
X86_SYM(x86_64_shadow_restore_stage):
    mov [rsp + 24], rax
    mov rax, [rbx + X86_SCRATCH3]
    mov [rsp], rax
    mov rax, [rsp + 24]
.globl X86_SYM(x86_64_shadow_restore_staged)
#ifdef __APPLE__
.alt_entry X86_SYM(x86_64_shadow_restore_staged)
#endif
X86_SYM(x86_64_shadow_restore_staged):
    mov rbx, [rbx + X86_SAVED_RBX]
    .byte 0x48, 0x8d, 0xa4, 0x24, 0xa0, 0x00, 0x00, 0x00 // lea rsp, [rsp + 160]
    .byte 0xff, 0xa4, 0x24, 0x60, 0xff, 0xff, 0xff       // jmp qword ptr [rsp - 160]
    // 32-bit code: the guest's eight registers, and the target through r11, below no stack.
L_x86_restore_compat:
    mov rax, [rbx + X86_SAVED_RAX]
    mov rcx, [rbx + X86_SAVED_RCX]
    mov rdx, [rbx + X86_SAVED_RDX]
    mov rbp, [rbx + X86_SAVED_RBP]
    mov rsi, [rbx + X86_SAVED_RSI]
    mov rdi, [rbx + X86_SAVED_RDI]
    mov rsp, [rbx + X86_SAVED_RSP]
    mov r11, [rbx + X86_SCRATCH3]
    mov rbx, [rbx + X86_SAVED_RBX]
    jmp r11
.globl X86_SYM(x86_64_shadow_restore_end)
X86_SYM(x86_64_shadow_restore_end):

// A thread the engine stopped in translated code (x86_shadow_steer): rbx = X86ThreadState *,
// rsp = its dispatch stack; general registers, RFLAGS and guest RIP are in the state, the vector
// registers still live. Saves them, then takes the safe point.
.p2align 4
.globl X86_SYM(x86_64_shadow_interrupt_trampoline)
X86_SYM(x86_64_shadow_interrupt_trampoline):
    x86_save_vector rbx
// A safe point with every guest register in the state (rbx), on the dispatch stack; the vector
// registers maybe still live, after a system call the no-vector zone answered.
L_x86_safe_point:
    cmp dword ptr [rbx + X86_VECTOR_LIVE], 0
    je L_x86_vector_saved
    x86_save_vector rbx
L_x86_vector_saved:
    mov dword ptr [rbx + X86_RUNNING], 0 // out of translated code
    mov X86_ARG1, rbx                    // X86ThreadState *state
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_safe_point)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

// x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc)
.p2align 4
.globl X86_SYM(x86_64_shadow_enter_asm)
X86_SYM(x86_64_shadow_enter_asm):
#ifndef __APPLE__
    mov rax, gs:[X86_THREAD_BLOCK_SELF]
    mov [rax + X86_THREAD_BLOCK_STATE], X86_ARG1
#endif
    mov rbx, X86_ARG1
    mov rax, X86_ARG2
    jmp L_x86_restore_and_go

#ifndef __APPLE__
// x86_64_shadow_enter_window_asm(X86ThreadState *state, uintptr_t shadow_pc): the same for a thread
// of a guest window (arch/x86_64/window.h), whose GS base is the window's: translated code finds the
// state through the host's thread-local storage, which the host set (x86_window_state_offset).
.p2align 4
.globl X86_SYM(x86_64_shadow_enter_window_asm)
X86_SYM(x86_64_shadow_enter_window_asm):
    mov rbx, X86_ARG1
    mov rax, X86_ARG2
    jmp L_x86_restore_and_go
#endif

// Indirect branch / RET whose target translated code did not find in the lookup table (the
// emitter's emit_indirect_jump probes it inline): translate the target and continue there.
// Entry contract (set up by the emitter):
//   rax = guest target RIP
//   rdx = X86ThreadState *state
//   [rdx + X86_SCRATCH0] = guest rax
//   [rdx + X86_SCRATCH1] = guest rdx
//   All other GPRs, RFLAGS and vector registers are LIVE guest state!
.p2align 4
.globl X86_SYM(x86_64_shadow_dispatch_indirect)
X86_SYM(x86_64_shadow_dispatch_indirect):
    mov [rdx + X86_SCRATCH2], rsp        // save guest RSP
    mov rsp, [rdx + X86_DISPATCH_SP]     // switch to host stack (Red Zone 100% untouched!)
    pushfq
    pop qword ptr [rdx + X86_SAVED_RFLAGS]
    mov [rdx + X86_SCRATCH3], rax        // save target guest_rip across macro
    x86_save_body
    mov rbx, rdx                         // callee-saved state ptr
    mov X86_ARG1, rbx                    // X86ThreadState *state
    mov X86_ARG2, [rbx + X86_SCRATCH3]   // uint64_t guest_rip
    sub rsp, X86_CALL_SPACE              // rsp stays 16-byte aligned
    cld
    call X86_SYM(x86_64_shadow_resolve_indirect)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

// Direct cross-page/cross-block branch resolver & patcher!
// Entry contract (set up by cold stub):
//   rax = target guest RIP
//   rdx = X86ThreadState *state
//   [rdx + X86_SCRATCH0] = guest rax
//   [rdx + X86_SCRATCH1] = guest rdx
//   [rdx + X86_SCRATCH3] = patch_site: the address of the rel32 of the exit's `jmp` or `jcc`
.p2align 4
.globl X86_SYM(x86_64_shadow_direct_trampoline)
X86_SYM(x86_64_shadow_direct_trampoline):
    mov [rdx + X86_SCRATCH2], rsp
    mov rsp, [rdx + X86_DISPATCH_SP]
    pushfq
    pop qword ptr [rdx + X86_SAVED_RFLAGS]
    push rax                             // save target guest RIP on host stack
    x86_save_body
    mov rbx, rdx                         // callee-saved state ptr
    pop X86_ARG3                         // uint64_t target_rip (may be rdx: after the copy above)
    mov X86_ARG1, rbx                    // X86ThreadState *state
    mov X86_ARG2, [rbx + X86_SCRATCH3]   // uintptr_t patch_site
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_resolve_direct)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

// The way into the engine of a direct exit's stub and a trap exit's (shadow_emit.c,
// emit_handover_stub): the stub lowers RSP past the guest's red zone and calls here through its
// bank's stub, and its data follows the call, where the return address points: two 8-byte words for
// a trap exit (the guest RIP, the trap info), for a direct exit the target and then the 4-byte
// distance of the exit's rel32 from the data. Every other register and RFLAGS are the guest's.
// They go on as the trampolines below want them (rax, rdx, scratch0/1/3) and at the guest's RSP;
// what they keep meanwhile stays above RSP, where the host builds no exception frames.
.macro x86_handover_load_state
#ifdef __APPLE__
    mov edx, dword ptr [rip + X86_SYM(x86_darwin_state_offset)]
    mov rdx, gs:[rdx]                    // Darwin pthread TSD
#else
    mov rdx, gs:[X86_THREAD_BLOCK_SELF]
    mov rdx, [rdx + X86_THREAD_BLOCK_STATE]
#endif
.endm

// The same for translated code of a guest window, whose GS base is the window's (arch/x86_64/
// window.h): the state is the host's thread-local at x86_window_state_offset from the FS base.
.macro x86_handover_load_window_state
    movsxd rdx, dword ptr [rip + X86_SYM(x86_window_state_offset)]
    mov rdx, fs:[rdx]
.endm

.macro x86_exit_trampoline load
    push rdx                             // guest rdx
    push rax                             // guest rax
    mov rax, [rsp + 16]                  // the stub's data
    movsxd rdx, dword ptr [rax + 8]
    lea rdx, [rax + rdx]                 // patch site
    push rdx
    mov rax, [rax]                       // target guest RIP
    \load
    pop qword ptr [rdx + X86_SCRATCH3]
    pop qword ptr [rdx + X86_SCRATCH0]
    pop qword ptr [rdx + X86_SCRATCH1]
    lea rsp, [rsp + 136]                 // the return address and the red zone: the guest's RSP
    jmp X86_SYM(x86_64_shadow_direct_trampoline)
.endm

.macro x86_trap_exit_trampoline load
    push rdx                             // guest rdx
    push rax                             // guest rax
    mov rax, [rsp + 16]                  // the stub's data
    push qword ptr [rax + 8]             // trap info
    mov rax, [rax]                       // guest RIP
    \load
    pop qword ptr [rdx + X86_SCRATCH3]
    pop qword ptr [rdx + X86_SCRATCH0]
    pop qword ptr [rdx + X86_SCRATCH1]
    lea rsp, [rsp + 136]
    jmp X86_SYM(x86_64_shadow_trap_trampoline)
.endm

.p2align 4
.globl X86_SYM(x86_64_shadow_exit_trampoline)
X86_SYM(x86_64_shadow_exit_trampoline):
    x86_exit_trampoline x86_handover_load_state

.p2align 4
.globl X86_SYM(x86_64_shadow_trap_exit_trampoline)
X86_SYM(x86_64_shadow_trap_exit_trampoline):
    x86_trap_exit_trampoline x86_handover_load_state

#ifndef __APPLE__
.p2align 4
.globl X86_SYM(x86_64_shadow_exit_window_trampoline)
X86_SYM(x86_64_shadow_exit_window_trampoline):
    x86_exit_trampoline x86_handover_load_window_state

.p2align 4
.globl X86_SYM(x86_64_shadow_trap_exit_window_trampoline)
X86_SYM(x86_64_shadow_trap_exit_window_trampoline):
    x86_trap_exit_trampoline x86_handover_load_window_state
#endif

// An inline target site whose first target the engine has not learned yet (shadow_emit.c,
// emit_learn_stub).
// Entry contract (set up by the site's stub):
//   rax = target guest RIP
//   rdx = X86ThreadState *state
//   [rdx + X86_SCRATCH0] = guest rax
//   [rdx + X86_SCRATCH1] = guest rdx
//   [rdx + X86_SCRATCH3] = the site's jump A
//   [rdx + X86_STAGE] = the site's jump B
.p2align 4
.globl X86_SYM(x86_64_shadow_learn_trampoline)
X86_SYM(x86_64_shadow_learn_trampoline):
    mov [rdx + X86_SCRATCH2], rsp
    mov rsp, [rdx + X86_DISPATCH_SP]
    pushfq
    pop qword ptr [rdx + X86_SAVED_RFLAGS]
    push rax                             // target guest RIP
    push qword ptr [rdx + X86_STAGE]     // jump B; two pushes keep rsp 16-byte aligned
    x86_save_body
    mov rbx, rdx                         // callee-saved state ptr
    pop X86_ARG3                         // uintptr_t link_jump (may be rdx: after the copy above)
    pop X86_ARG4                         // uint64_t target_rip
    mov X86_ARG1, rbx                    // X86ThreadState *state
    mov X86_ARG2, [rbx + X86_SCRATCH3]   // uintptr_t learn_jump
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_resolve_learn)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

// A policed instruction the engine emulates or forbids (insn_policy.h).
// Entry contract (set up by the emitter's trap exit):
//   rax = guest RIP of the instruction
//   rdx = X86ThreadState *state
//   [rdx + X86_SCRATCH0] = guest rax
//   [rdx + X86_SCRATCH1] = guest rdx
//   [rdx + X86_SCRATCH3] = trap info (x86_trap_info)
.p2align 4
.globl X86_SYM(x86_64_shadow_trap_trampoline)
X86_SYM(x86_64_shadow_trap_trampoline):
    mov [rdx + X86_SCRATCH2], rsp
    mov rsp, [rdx + X86_DISPATCH_SP]
    pushfq
    pop qword ptr [rdx + X86_SAVED_RFLAGS]
    push rax                             // guest RIP
    push qword ptr [rdx + X86_SCRATCH3]  // trap info; two pushes keep rsp 16-byte aligned
    x86_save_body
    mov rbx, rdx                         // callee-saved state ptr
    pop X86_ARG3                         // uint64_t info (may be rdx: after the copy above)
    pop X86_ARG2                         // uint64_t guest_rip
    mov X86_ARG1, rbx                    // X86ThreadState *state
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_handle_trap)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

// Linux x86-64 SYSCALL trampoline: no host trap, no red-zone access.
// Entry contract (set up by emitter for `syscall` at guest_rip):
//   rcx = next_guest_rip (Linux syscall ABI sets RCX = RIP + 2)
//   r11 = clobbered (Linux syscall ABI sets R11 = RFLAGS)
//   All other GPRs, RSP, RFLAGS and vector registers are LIVE guest state!
// The vector registers stay live (X86_VECTOR_LIVE), and the thread stays running: the call goes
// to the no-vector zone (engine/shadow/x86_64_syscall.c), which saves them and leaves translated
// code only where its way leaves the zone.
.p2align 4
.globl X86_SYM(x86_64_shadow_syscall_trampoline)
X86_SYM(x86_64_shadow_syscall_trampoline):
#ifdef __APPLE__
    mov r11d, dword ptr [rip + X86_SYM(x86_darwin_state_offset)]
    mov r11, gs:[r11]                   // Darwin pthread TSD
#else
    mov r11, gs:[X86_THREAD_BLOCK_SELF]
    mov r11, [r11 + X86_THREAD_BLOCK_STATE] // X86ThreadState *state
#endif
L_x86_syscall_state:
    mov [r11 + X86_SCRATCH0], rax
    mov [r11 + X86_SCRATCH1], rdx
    mov [r11 + X86_SCRATCH2], rsp
    mov rsp, [r11 + X86_DISPATCH_SP]     // switch to host stack BEFORE pushfq (Red Zone untouched!)
    pushfq
    pop rax
    mov [r11 + X86_SAVED_RFLAGS], rax
    mov rdx, r11                         // rdx = state for x86_save_gprs
    mov r11, rax                         // Linux syscall ABI: R11 = RFLAGS!
    x86_save_gprs
    mov dword ptr [rdx + X86_VECTOR_LIVE], 1
    mov rbx, rdx                         // callee-saved state ptr
    mov X86_ARG1, rbx                    // X86ThreadState *state
    mov X86_ARG2, [rbx + X86_SAVED_RCX]  // uint64_t next_rip
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_handle_syscall)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

#ifndef __APPLE__
// The same for translated code of a guest window, whose GS base is the window's (arch/x86_64/
// window.h): the state is the host's thread-local at x86_window_state_offset from the FS base.
.p2align 4
.globl X86_SYM(x86_64_shadow_syscall_window_trampoline)
X86_SYM(x86_64_shadow_syscall_window_trampoline):
    movsxd r11, dword ptr [rip + X86_SYM(x86_window_state_offset)]
    mov r11, fs:[r11]
    jmp L_x86_syscall_state
#endif

// x86_64_shadow_save_vector(X86ThreadState *state): the way out of the no-vector zone. Saves the
// guest's vector registers into the state while they are live (X86_VECTOR_LIVE); nothing
// otherwise. A C function as far as its callers know: it uses only registers a call may change.
.p2align 4
.globl X86_SYM(x86_64_shadow_save_vector)
X86_SYM(x86_64_shadow_save_vector):
    cmp dword ptr [X86_ARG1 + X86_VECTOR_LIVE], 0
    je L_x86_save_vector_done
    x86_save_vector X86_ARG1
L_x86_save_vector_done:
    ret

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
