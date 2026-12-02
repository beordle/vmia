.section .rodata
expected_arg0:
    .asciz "replacement"
expected_arg1:
    .asciz "argument with spaces"
expected_env:
    .asciz "ELFRUN=kept"
message:
    .ascii "exec image replaced\n"
.equ message_size, . - message

.text
.globl _start
.type _start,@function
_start:
    cmpq $2, (%rsp)
    jne failed
    mov 8(%rsp), %rsi
    lea expected_arg0(%rip), %rdi
    call equal
    mov 16(%rsp), %rsi
    lea expected_arg1(%rip), %rdi
    call equal
    mov 32(%rsp), %rsi
    cmpb $'P', (%rsi)
    jne failed
    inc %rsi
    xor %ebx, %ebx
1:
    lodsb
    test %al, %al
    jz 2f
    sub $'0', %al
    cmp $9, %al
    ja failed
    imul $10, %ebx, %ebx
    movzbl %al, %eax
    add %eax, %ebx
    jmp 1b
2:
    mov $39, %eax
    syscall
    cmp %ebx, %eax
    jne failed
    mov 40(%rsp), %rsi
    lea expected_env(%rip), %rdi
    call equal
    cmpq $0, 48(%rsp)
    jne failed
    cmpq $0, zero_word(%rip)
    jne failed

    lea 56(%rsp), %rsi  # The replacement's initial auxiliary vector.
find_vdso:
    mov (%rsi), %rax
    test %rax, %rax
    jz failed
    cmp $33, %rax      # AT_SYSINFO_EHDR
    je check_vdso
    add $16, %rsi
    jmp find_vdso
check_vdso:
    mov 8(%rsi), %rax
    test %rax, %rax
    jz failed
    cmpl $0x464c457f, (%rax)
    jne failed

    mov $72, %eax
    mov $8, %edi
    mov $1, %esi
    syscall
    cmp $-9, %rax
    jne failed
    mov $72, %eax
    mov $7, %edi
    syscall
    test %eax, %eax
    jne failed
    mov $1, %eax
    lea message(%rip), %rsi
    mov $message_size, %edx
    syscall
    cmp $message_size, %eax
    jne failed
    mov $43, %edi
    jmp exit

equal:
    lodsb
    scasb
    jne failed
    test %al, %al
    jne equal
    ret
failed:
    mov $79, %edi
exit:
    mov $60, %eax
    syscall
    ud2
.size _start, . - _start

.data
    .quad 1
.bss
.balign 8
zero_word:
    .skip 8
.section .note.GNU-stack,"",@progbits
