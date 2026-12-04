.section .rodata
single_message:
    .ascii "x86-64 TLS preserved\n"
.equ single_size, . - single_message
multi_message:
    .ascii "x86-64 thread TLS and join OK\n"
.equ multi_size, . - multi_message

.text
.globl _start
.type _start,@function
_start:
    cmpq $2, (%rsp)
    jne fail
    mov 16(%rsp), %r14
    lea main_tls(%rip), %r12
    mov $158, %eax
    mov $0x1002, %edi
    mov %r12, %rsi
    syscall
    test %rax, %rax
    jne fail
    call verify_base
    mov %fs:-8, %rax
    cmp $13, %rax
    jne fail
    mov $17, %r13d
    cmpb $'m', (%r14)
    je multi
    cmpb $'s', (%r14)
    jne fail
    call exercise_tls
    lea child_tls(%rip), %r12
    mov $158, %eax
    mov $0x1002, %edi
    mov %r12, %rsi
    syscall
    test %eax, %eax
    jne fail
    call verify_base
    mov %fs:8, %rax
    cmp $71, %rax
    jne fail
    lea single_message(%rip), %rsi
    mov $single_size, %edx
    jmp success

multi:
    mov $56, %eax
    mov $0x13d0f00, %edi
    lea child_stack_end(%rip), %rsi
    lea parent_tid(%rip), %rdx
    lea child_tid(%rip), %r10
    lea child_tls(%rip), %r8
    syscall
    test %eax, %eax
    js fail
    jz child
    cmp %eax, parent_tid(%rip)
    jne fail
    mov %eax, %r15d
1:
    pause
    mov child_tid(%rip), %eax
    test %eax, %eax
    je 1b
    cmp %r15d, %eax
    jne fail
    movl $1, gate(%rip)
7:
    pause
    cmpl $1, wait_ready(%rip)
    jne 7b
8:
    mov $202, %eax
    lea wait_word(%rip), %rdi
    mov $1, %esi
    mov $1, %edx
    syscall
    test %eax, %eax
    jne fail
    mov $202, %eax
    mov $129, %esi
    syscall
    test %eax, %eax
    je 8b
    cmp $1, %eax
    jne fail
    call exercise_tls
2:
    mov child_tid(%rip), %edx
    test %edx, %edx
    je 3f
    mov $202, %eax
    lea child_tid(%rip), %rdi
    xor %esi, %esi
    xor %r10d, %r10d
    syscall
    test %eax, %eax
    je 2b
    cmp $-11, %eax
    je 2b
    jne fail
3:
    cmpq $71, child_tls+8(%rip)
    jne fail
    call verify_base
    lea multi_message(%rip), %rsi
    mov $multi_size, %edx
    jmp success

child:
    lea child_tls(%rip), %r12
    call verify_base
    mov $186, %eax
    syscall
    cmp %eax, child_tid(%rip)
    jne fail
    cmp %eax, parent_tid(%rip)
    jne fail
4:
    pause
    cmpl $1, gate(%rip)
    jne 4b
    movl $1, wait_ready(%rip)
    mov $202, %eax
    lea wait_word(%rip), %rdi
    mov $128, %esi
    xor %edx, %edx
    xor %r10d, %r10d
    syscall
    test %eax, %eax
    jne fail
    mov $71, %r13d
    call exercise_tls
    mov $60, %eax
    xor %edi, %edi
    syscall
    ud2

verify_base:
    sub $16, %rsp
    mov $158, %eax
    mov $0x1003, %edi
    mov %rsp, %rsi
    syscall
    test %eax, %eax
    jne fail
    cmp (%rsp), %r12
    jne fail
    add $16, %rsp
    ret

exercise_tls:
    mov %r13, %rax
    mov %rax, %fs:8
    mov $96, %ebx
5:
    mov $128, %ecx
6:
    pause
    loop 6b
    mov %fs:8, %rax
    cmp %r13, %rax
    jne fail
    dec %ebx
    jne 5b
    ret

success:
    mov $1, %eax
    mov $1, %edi
    syscall
    cmp %rdx, %rax
    jne fail
    mov $46, %edi
    jmp terminate
fail:
    mov $82, %edi
terminate:
    mov $231, %eax
    syscall
    ud2
.size _start, . - _start

.data
.balign 8
    .quad 13
main_tls:
    .quad 0, 19
child_tls:
    .quad 0, 71
.bss
.balign 16
parent_tid:
    .skip 4
child_tid:
    .skip 4
gate:
    .skip 4
wait_ready:
    .skip 4
wait_word:
    .skip 4
.balign 16
child_stack:
    .skip 131072
child_stack_end:
.section .note.GNU-stack,"",@progbits
