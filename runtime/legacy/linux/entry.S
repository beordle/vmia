// A guest and the static host runtime use different thread pointers on this thread.
// Switch before entering C. The kernel's signal frame restores the interrupted registers.
#include "thread_abi.h"

.text
#if defined(__aarch64__)
.global vmia_linux_signal_entry
.type vmia_linux_signal_entry,%function
vmia_linux_signal_entry:
    stp x29, x30, [sp, #-32]!
    str x19, [sp, #16]
    mov x29, sp
    // The alternate stack and its context occupy one aligned span.
    mov x19, sp
    and x19, x19, #-VMIA_LINUX_SIGNAL_STACK_SIZE
    mrs x9, tpidr_el0
    str x9, [x19, #VMIA_LINUX_GUEST_TLS]
    ldr x9, [x19, #VMIA_LINUX_HOST_TLS]
    msr tpidr_el0, x9
    bl vmia_linux_syscall_signal
    ldr x9, [x19, #VMIA_LINUX_GUEST_TLS]
    msr tpidr_el0, x9
    ldr x19, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
.size vmia_linux_signal_entry, .-vmia_linux_signal_entry

.global vmia_linux_enter
.type vmia_linux_enter,%function
vmia_linux_enter:
    mov sp, x1
    mov x16, x0
    mov x0, xzr
    mov x1, xzr
    mov x2, xzr
    mov x29, xzr
    mov x30, xzr
    msr tpidr_el0, xzr
    br x16
.size vmia_linux_enter, .-vmia_linux_enter

#elif defined(__x86_64__)
.global vmia_linux_signal_entry
.type vmia_linux_signal_entry,@function
vmia_linux_signal_entry:
    push %rbx
    sub $32, %rsp
    mov %rsp, %rbx
    and $-VMIA_LINUX_SIGNAL_STACK_SIZE, %rbx
    mov %rdi, 0(%rsp)
    mov %rsi, 8(%rsp)
    mov %rdx, 16(%rsp)
    mov $158, %eax
    mov $0x1003, %edi
    lea VMIA_LINUX_GUEST_TLS(%rbx), %rsi
    syscall
    test %rax, %rax
    jne .Lbad_tls
    mov $158, %eax
    mov $0x1002, %edi
    mov VMIA_LINUX_HOST_TLS(%rbx), %rsi
    syscall
    test %rax, %rax
    jne .Lbad_tls
    mov 0(%rsp), %rdi
    mov 8(%rsp), %rsi
    mov 16(%rsp), %rdx
    call vmia_linux_syscall_signal
    mov $158, %eax
    mov $0x1002, %edi
    mov VMIA_LINUX_GUEST_TLS(%rbx), %rsi
    syscall
    test %rax, %rax
    jne .Lbad_tls
    add $32, %rsp
    pop %rbx
    ret
.Lbad_tls:
    ud2
.size vmia_linux_signal_entry, .-vmia_linux_signal_entry

.global vmia_linux_enter
.type vmia_linux_enter,@function
vmia_linux_enter:
    mov %rdi, %r8
    mov %rsi, %r9
    mov $158, %eax
    mov $0x1002, %edi
    xor %esi, %esi
    syscall
    test %rax, %rax
    jne .Lbad_tls
    mov %r9, %rsp
    xor %ebp, %ebp
    xor %edx, %edx
    jmp *%r8
.size vmia_linux_enter, .-vmia_linux_enter
#endif
.section .note.GNU-stack,"",%progbits
