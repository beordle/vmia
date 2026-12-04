.text
.globl _start
.type _start,@function
_start:
    xorl %ebp, %ebp
    movl (%rsp), %esi
    leaq 8(%rsp), %rdx
    leaq main(%rip), %rdi
    xorl %ecx, %ecx
    xorl %r8d, %r8d
    xorl %r9d, %r9d
    andq $-16, %rsp
    call __libc_start_main@PLT
    ud2
.size _start, . - _start
.section .note.GNU-stack,"",@progbits
