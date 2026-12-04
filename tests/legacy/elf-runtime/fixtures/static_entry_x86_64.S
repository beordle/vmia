.section .rodata
message:
    .ascii "static entry ok\n"
.equ message_size, . - message
exec_name:
    .asciz "./exec_target_x86_64.elf"
missing_name:
    .asciz "./elfrun-missing-exec.elf"
exec_argv0:
    .asciz "replacement"
exec_argv1:
    .asciz "argument with spaces"
exec_env1:
    .asciz "ELFRUN=kept"
exec_reject_message:
    .ascii "exec failure preserved image\n"
.equ exec_reject_size, . - exec_reject_message

.text
.globl _start
.type _start,@function
_start:
    mov (%rsp), %rcx
    cmp $2, %rcx
    je fixed
    cmp $3, %rcx
    jne bad_arguments
    mov 16(%rsp), %rsi
    cmpl $0x6f686365, (%rsi)
    jne bad_arguments
    cmpb $0, 4(%rsi)
    jne bad_arguments
    mov 24(%rsp), %rsi
    xor %edx, %edx
1:
    cmpb $0, (%rsi,%rdx)
    je write
    inc %rdx
    jmp 1b

fixed:
    xor %r13d, %r13d
    mov 16(%rsp), %rsi
    cmpl $0x63657865, (%rsi)
    je exec_argument
    cmpl $0x656a6572, (%rsi)
    je reject_argument
    cmpw $0x6466, (%rsi)
    je fd_argument
    cmpw $0x6b6f, (%rsi)
    jne check_abi_argument
    cmpb $0, 2(%rsi)
    jne bad_arguments
    jmp check_image
check_abi_argument:
    cmpl $0x00696261, (%rsi)
    jne bad_arguments
    mov $1, %r13d
check_image:
    cmpq $37, data_word(%rip)
    jne bad_bss
    cmpq $0, zero_word(%rip)
    jne bad_bss

    lea 8(%rsp,%rcx,8), %rsi
    lea 8(%rsi), %rsi
2:
    lodsq
    test %rax, %rax
    jne 2b
    xor %ebx, %ebx
3:
    lodsq
    mov %rax, %rdi
    lodsq
    test %rdi, %rdi
    je aux_done
    cmp $6, %rdi
    jne 4f
    cmp $4096, %rax
    jne bad_auxv
    or $1, %ebx
4:
    cmp $9, %rdi
    jne 3b
    lea _start(%rip), %rdx
    cmp %rdx, %rax
    jne bad_auxv
    or $2, %ebx
    jmp 3b
aux_done:
    cmp $3, %ebx
    jne bad_auxv

    // These bytes are an immediate, not a syscall instruction.
    mov $0x050f, %eax
    cmp $0x050f, %eax
    jne bad_syscall

    mov $1, %eax
    mov $1, %edi
    xor %esi, %esi
    mov $1, %edx
    stc
    syscall
after_fault:
    setc %r12b
    cmp $-14, %rax
    jne bad_syscall
    test %r13d, %r13d
    je unknown_syscall
    test %r12b, %r12b
    jz bad_syscall
    test $1, %r11
    jz bad_syscall
    lea after_fault(%rip), %rbx
    cmp %rbx, %rcx
    jne bad_syscall

unknown_syscall:
    mov $65535, %eax
    syscall
    cmp $-38, %rax
    jne bad_syscall

    lea message(%rip), %rsi
    mov $message_size, %edx
write:
    mov $1, %edi
    mov $1, %eax
    syscall
    cmp %rdx, %rax
    jne bad_write
    mov $23, %edi
    jmp exit

fd_argument:
    cmpb $0, 2(%rsi)
    jne bad_arguments
    mov $32, %eax
    mov $1, %edi
    syscall
    test %eax, %eax
    js bad_fd
    mov %eax, %r12d
    mov %eax, %edi
    mov $72, %eax
    mov $1, %esi
    syscall
    test %eax, %eax
    jne bad_fd
    mov %r12d, %edi
    mov $3, %eax
    syscall
    test %eax, %eax
    jne bad_fd

    mov $292, %eax
    mov $1, %edi
    mov $7, %esi
    mov $0x80000, %edx
    syscall
    cmp $7, %eax
    jne bad_fd
    mov $72, %eax
    mov $7, %edi
    mov $1, %esi
    syscall
    cmp $1, %eax
    jne bad_fd
    mov $72, %eax
    mov $1, %edi
    syscall
    test %eax, %eax
    jne bad_fd
    mov $72, %eax
    mov $7, %edi
    mov $2, %esi
    xor %edx, %edx
    syscall
    test %eax, %eax
    jne bad_fd
    mov $72, %eax
    mov $1, %esi
    syscall
    test %eax, %eax
    jne bad_fd

    mov $1, %eax
    lea message(%rip), %rsi
    mov $message_size, %edx
    syscall
    cmp $message_size, %eax
    jne bad_fd
    mov $3, %eax
    syscall
    test %eax, %eax
    jne bad_fd
    mov $3, %eax
    syscall
    cmp $-9, %rax
    jne bad_fd
    mov $23, %edi
    jmp exit

exec_argument:
    cmpb $0, 4(%rsi)
    jne bad_arguments
    xor %r14d, %r14d
    jmp exec_setup
reject_argument:
    cmpw $0x7463, 4(%rsi)
    jne bad_arguments
    cmpb $0, 6(%rsi)
    jne bad_arguments
    mov $1, %r14d
exec_setup:
    mov $292, %eax
    mov $1, %edi
    mov $7, %esi
    xor %edx, %edx
    syscall
    cmp $7, %eax
    jne bad_exec
    mov $292, %eax
    mov $8, %esi
    mov $0x80000, %edx
    syscall
    cmp $8, %eax
    jne bad_exec

    sub $48, %rsp
    lea exec_argv0(%rip), %rax
    mov %rax, (%rsp)
    lea exec_argv1(%rip), %rax
    mov %rax, 8(%rsp)
    movq $0, 16(%rsp)
    lea exec_pid(%rip), %rax
    mov %rax, 24(%rsp)
    lea exec_env1(%rip), %rax
    mov %rax, 32(%rsp)
    movq $0, 40(%rsp)
    mov $39, %eax
    syscall
    lea exec_pid+10(%rip), %rdi
    mov $10, %ebx
    mov $10, %ecx
7:
    xor %edx, %edx
    div %ebx
    add $'0', %dl
    mov %dl, (%rdi)
    dec %rdi
    loop 7b

    mov $59, %eax
    lea missing_name(%rip), %rdi
    mov %rsp, %rsi
    lea 24(%rsp), %rdx
    syscall
    cmp $-2, %rax
    jne bad_exec
    call verify_old_image

    mov $59, %eax
    lea exec_name(%rip), %rdi
    mov $1, %esi
    lea 24(%rsp), %rdx
    syscall
    cmp $-14, %rax
    jne bad_exec
    call verify_old_image

    mov $59, %eax
    lea exec_name(%rip), %rdi
    mov %rsp, %rsi
    lea 24(%rsp), %rdx
    syscall
    test %r14d, %r14d
    jz bad_exec
    cmp $-8, %rax
    jne bad_exec
    call verify_old_image
    mov $1, %eax
    mov $7, %edi
    lea exec_reject_message(%rip), %rsi
    mov $exec_reject_size, %edx
    syscall
    cmp $exec_reject_size, %eax
    jne bad_exec
    mov $44, %edi
    jmp exit

verify_old_image:
    cmpq $37, data_word(%rip)
    jne bad_exec
    mov $72, %eax
    mov $7, %edi
    mov $1, %esi
    syscall
    test %eax, %eax
    jne bad_exec
    mov $72, %eax
    mov $8, %edi
    syscall
    cmp $1, %eax
    jne bad_exec
    ret

bad_arguments:
    mov $71, %edi
    jmp exit
bad_bss:
    mov $72, %edi
    jmp exit
bad_write:
    mov $73, %edi
    jmp exit
bad_auxv:
    mov $74, %edi
    jmp exit
bad_syscall:
    mov $75, %edi
    jmp exit
bad_fd:
    mov $76, %edi
    jmp exit
bad_exec:
    mov $78, %edi
exit:
    mov $60, %eax
    syscall
    ud2
.size _start, . - _start

.data
.balign 8
data_word:
    .quad 37
exec_pid:
    .asciz "P0000000000"

.bss
.balign 8
zero_word:
    .skip 8

.section .note.GNU-stack,"",@progbits
