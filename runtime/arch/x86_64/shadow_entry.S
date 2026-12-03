#include "shadow_abi.h"

.intel_syntax noprefix
.text

// Macro: save guest GPRs + XMMs into X86ThreadState pointed to by rdx.
// Assumes:
//   [rdx + X86_SCRATCH0] holds guest rax
//   [rdx + X86_SCRATCH1] holds guest rdx
//   [rdx + X86_SCRATCH2] holds guest rsp
//   rsp is currently on host dispatch_sp with guest RFLAGS already saved in [rdx + X86_SAVED_RFLAGS]
.macro x86_save_body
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
    movdqa [rdx + X86_SAVED_XMM +  0 * 16], xmm0
    movdqa [rdx + X86_SAVED_XMM +  1 * 16], xmm1
    movdqa [rdx + X86_SAVED_XMM +  2 * 16], xmm2
    movdqa [rdx + X86_SAVED_XMM +  3 * 16], xmm3
    movdqa [rdx + X86_SAVED_XMM +  4 * 16], xmm4
    movdqa [rdx + X86_SAVED_XMM +  5 * 16], xmm5
    movdqa [rdx + X86_SAVED_XMM +  6 * 16], xmm6
    movdqa [rdx + X86_SAVED_XMM +  7 * 16], xmm7
    movdqa [rdx + X86_SAVED_XMM +  8 * 16], xmm8
    movdqa [rdx + X86_SAVED_XMM +  9 * 16], xmm9
    movdqa [rdx + X86_SAVED_XMM + 10 * 16], xmm10
    movdqa [rdx + X86_SAVED_XMM + 11 * 16], xmm11
    movdqa [rdx + X86_SAVED_XMM + 12 * 16], xmm12
    movdqa [rdx + X86_SAVED_XMM + 13 * 16], xmm13
    movdqa [rdx + X86_SAVED_XMM + 14 * 16], xmm14
    movdqa [rdx + X86_SAVED_XMM + 15 * 16], xmm15
.endm

// Restore all guest state from rbx (X86ThreadState*) and jump to shadow PC in rax.
// Never touches guest Red Zone!
.p2align 4
L_x86_restore_and_go:
    mov [rbx + X86_SCRATCH3], rax        // target shadow_pc
    mov rsp, [rbx + X86_DISPATCH_SP]
    movdqa xmm0,  [rbx + X86_SAVED_XMM +  0 * 16]
    movdqa xmm1,  [rbx + X86_SAVED_XMM +  1 * 16]
    movdqa xmm2,  [rbx + X86_SAVED_XMM +  2 * 16]
    movdqa xmm3,  [rbx + X86_SAVED_XMM +  3 * 16]
    movdqa xmm4,  [rbx + X86_SAVED_XMM +  4 * 16]
    movdqa xmm5,  [rbx + X86_SAVED_XMM +  5 * 16]
    movdqa xmm6,  [rbx + X86_SAVED_XMM +  6 * 16]
    movdqa xmm7,  [rbx + X86_SAVED_XMM +  7 * 16]
    movdqa xmm8,  [rbx + X86_SAVED_XMM +  8 * 16]
    movdqa xmm9,  [rbx + X86_SAVED_XMM +  9 * 16]
    movdqa xmm10, [rbx + X86_SAVED_XMM + 10 * 16]
    movdqa xmm11, [rbx + X86_SAVED_XMM + 11 * 16]
    movdqa xmm12, [rbx + X86_SAVED_XMM + 12 * 16]
    movdqa xmm13, [rbx + X86_SAVED_XMM + 13 * 16]
    movdqa xmm14, [rbx + X86_SAVED_XMM + 14 * 16]
    movdqa xmm15, [rbx + X86_SAVED_XMM + 15 * 16]
    push qword ptr [rbx + X86_SAVED_RFLAGS]
    popfq                                // restore guest RFLAGS while still on host dispatch_sp!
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
    mov r15, [rbx + X86_SAVED_R15]
    mov rsp, [rbx + X86_SAVED_RSP]       // switch to guest RSP (Red Zone untouched!)
    // Jump to the shadow PC with every guest register restored and no register to spare: stage
    // the target just below the red zone ([rsp - 144]; [rsp - 136] holds guest rax meanwhile).
    // The guest stack is valid here, except after a munmap of it, which only __unmapself does,
    // and that is answered as a thread exit in C before coming back.
    mov [rsp - 136], rax
    mov rax, [rbx + X86_SCRATCH3]
    mov [rsp - 144], rax
    mov rax, [rsp - 136]
    mov rbx, [rbx + X86_SAVED_RBX]
    jmp qword ptr [rsp - 144]

// x86_64_shadow_enter_asm(X86ThreadState *state, uintptr_t shadow_pc)
.p2align 4
.globl X86_SYM(x86_64_shadow_enter_asm)
X86_SYM(x86_64_shadow_enter_asm):
    mov rax, gs:[X86_THREAD_BLOCK_SELF]
    mov [rax + X86_THREAD_BLOCK_STATE], X86_ARG1
    mov rbx, X86_ARG1
    mov rax, X86_ARG2
    jmp L_x86_restore_and_go

// Fast lock-free indirect branch / RET dispatcher!
// Entry contract (set up by emitter):
//   rax = guest target RIP
//   rdx = X86ThreadState *state
//   [rdx + X86_SCRATCH0] = guest rax
//   [rdx + X86_SCRATCH1] = guest rdx
//   All other GPRs + RFLAGS + XMMs are LIVE guest state!
.p2align 4
.globl X86_SYM(x86_64_shadow_dispatch_indirect)
X86_SYM(x86_64_shadow_dispatch_indirect):
    mov [rdx + X86_SCRATCH2], rsp        // save guest RSP
    mov rsp, [rdx + X86_DISPATCH_SP]     // switch to host stack (Red Zone 100% untouched!)
    pushfq                               // save guest RFLAGS on host stack
    mov [rdx + X86_SCRATCH3], rcx        // borrow rcx briefly
    // Hash guest RIP in rax: ((rax ^ (rax >> 12)) & (X86_TABLE_SIZE - 1)) * 16
    mov rcx, rax
    shr rcx, 12
    xor rcx, rax
    and rcx, (X86_TABLE_SIZE - 1)
    shl rcx, 4
    add rcx, [rdx + X86_TABLE_BASE]
    cmp [rcx + X86_ENTRY_GUEST], rax
    jne L_ind_miss
    mov rcx, [rcx + X86_ENTRY_SHADOW]
    test rcx, rcx
    jz L_ind_miss
    mov rax, rcx
    // Fast HIT!
    mov rcx, [rdx + X86_SCRATCH3]        // restore guest rcx
    popfq                                // restore guest RFLAGS
    mov rsp, [rdx + X86_SCRATCH2]        // restore guest RSP
    mov [rsp - 144], rax                 // target shadow_pc outside Red Zone
    mov rax, [rdx + X86_SCRATCH0]        // restore guest rax
    mov rdx, [rdx + X86_SCRATCH1]        // restore guest rdx
    jmp qword ptr [rsp - 144]

L_ind_miss:
    mov rcx, [rdx + X86_SCRATCH3]        // restore guest rcx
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
//   [rdx + X86_SCRATCH3] = patch_site address (pointing to 5-byte `jmp rel32`)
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
//   All other GPRs + RSP + RFLAGS + XMMs are LIVE guest state!
.p2align 4
.globl X86_SYM(x86_64_shadow_syscall_trampoline)
X86_SYM(x86_64_shadow_syscall_trampoline):
    mov r11, gs:[X86_THREAD_BLOCK_SELF]
    mov r11, [r11 + X86_THREAD_BLOCK_STATE] // X86ThreadState *state
    mov [r11 + X86_SCRATCH0], rax
    mov [r11 + X86_SCRATCH1], rdx
    mov [r11 + X86_SCRATCH2], rsp
    mov rsp, [r11 + X86_DISPATCH_SP]     // switch to host stack BEFORE pushfq (Red Zone untouched!)
    pushfq
    pop rax
    mov [r11 + X86_SAVED_RFLAGS], rax
    mov rdx, r11                         // rdx = state for x86_save_body
    mov r11, rax                         // Linux syscall ABI: R11 = RFLAGS!
    x86_save_body
    mov rbx, rdx                         // callee-saved state ptr
    mov X86_ARG1, rbx                    // X86ThreadState *state
    mov X86_ARG2, [rbx + X86_SAVED_RCX]  // uint64_t next_rip
    sub rsp, X86_CALL_SPACE
    cld
    call X86_SYM(x86_64_shadow_handle_syscall)
    add rsp, X86_CALL_SPACE
    jmp L_x86_restore_and_go

#if defined(__linux__) && defined(__ELF__)
    .section .note.GNU-stack,"",@progbits
#endif
