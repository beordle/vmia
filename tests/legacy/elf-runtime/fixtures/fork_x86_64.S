.section .rodata
message:
    .ascii "fork state preserved\n"
.equ message_size, . - message

.text
.globl _start
.type _start,@function
_start:
    cmpq $2, (%rsp)
    jne failed
    mov $257, %eax
    mov $-100, %edi
    mov 16(%rsp), %rsi
    xor %edx, %edx
    syscall
    test %eax, %eax
    js failed
    mov %eax, %r13d

    // A private pointer saved before fork must retain its numeric address.
    sub $32, %rsp
    lea 8(%rsp), %r12
    mov %r12, (%rsp)
    movq $17, (%r12)
    mov $9, %eax
    xor %edi, %edi
    mov $4096, %esi
    mov $3, %edx
    mov $0x21, %r10d // MAP_SHARED | MAP_ANONYMOUS
    mov $-1, %r8d
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js failed
    mov %rax, %r14
    movq $10, (%r14)
    mov $57, %eax
    syscall
    test %rax, %rax
    js failed
    jz child

    mov %eax, %edi
    mov %eax, %r15d
    mov $61, %eax
    lea 16(%rsp), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    syscall
    cmp %r15d, %eax
    jne failed
    cmpl $0x2500, 16(%rsp)
    jne failed
    cmpq $17, (%r12)
    jne failed
    cmpq $89, (%r14)
    jne failed
    call read_next
    cmpb $'B', 24(%rsp)
    jne failed
    mov $1, %eax
    mov $1, %edi
    lea message(%rip), %rsi
    mov $message_size, %edx
    syscall
    cmp $message_size, %eax
    jne failed
    mov $45, %edi
    jmp exit

child:
    mov (%rsp), %rax
    cmp %r12, %rax
    jne failed
    cmpq $17, (%rax)
    jne failed
    movq $93, (%rax)
    movq $89, (%r14)
    call read_next
    cmpb $'A', 24(%rsp)
    jne failed
    mov $37, %edi
    jmp exit

read_next:
    xor %eax, %eax
    mov %r13d, %edi
    lea 32(%rsp), %rsi // caller's byte slot, above the return address
    mov $1, %edx
    syscall
    cmp $1, %eax
    jne failed
    ret
failed:
    mov $80, %edi
exit:
    mov $60, %eax
    syscall
    ud2
.size _start, . - _start
.section .note.GNU-stack,"",@progbits
