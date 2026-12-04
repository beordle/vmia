.text
.globl _start
.type _start,@function
_start:
    xorl %edi, %edi
    movl $8192, %esi
    xorl %edx, %edx  # PROT_NONE
    movl $0x22, %r10d  # MAP_PRIVATE | MAP_ANONYMOUS
    movq $-1, %r8
    xorl %r9d, %r9d
    movl $9, %eax    # mmap
    syscall
    movl $75, %edi
    testq %rax, %rax
    js 1f
    movq %rax, %r12

    movq %r12, %rdi
    movl $4096, %esi
    movl $3, %edx            # PROT_READ | PROT_WRITE
    movl $10, %eax
    syscall
    movl $82, %edi
    testq %rax, %rax
    jne 1f

    movl $0x000029b8, (%r12)  # mov $41, %eax
    movw $0xc300, 4(%r12)     # ret
    movq %r12, %rdi
    movl $5, %edx             # PROT_READ | PROT_EXEC
    movl $10, %eax            # mprotect
    syscall
    movl $76, %edi
    testq %rax, %rax
    jne 1f
    call *%r12
    movl $77, %edi
    cmpl $41, %eax
    jne 1f

    movq %r12, %rdi
    movl $4096, %esi
    movl $3, %edx
    movl $10, %eax
    syscall
    movl $78, %edi
    testq %rax, %rax
    jne 1f
    movb $42, 1(%r12)
    movq %r12, %rdi
    movl $5, %edx
    movl $10, %eax
    syscall
    movl $79, %edi
    testq %rax, %rax
    jne 1f
    call *%r12
    movl $80, %edi
    cmpl $42, %eax
    jne 1f

    # V8 decommits inaccessible pages before recommitting them for data.
    leaq 4096(%r12), %r13
    movq %r13, %rdi
    movl $3, %edx
    movl $10, %eax
    syscall
    movl $83, %edi
    testq %rax, %rax
    jne 1f
    movb $0xa5, (%r13)
    movq %r13, %rdi
    xorl %edx, %edx
    movl $10, %eax
    syscall
    movl $84, %edi
    testq %rax, %rax
    jne 1f
    movq %r13, %rdi
    movl $4, %edx              # MADV_DONTNEED
    movl $28, %eax
    syscall
    movl $85, %edi
    testq %rax, %rax
    jne 1f
    movq %r13, %rdi
    movl $3, %edx
    movl $10, %eax
    syscall
    movl $86, %edi
    testq %rax, %rax
    jne 1f
    cmpb $0, (%r13)
    jne 1f
    call *%r12
    movl $87, %edi
    cmpl $42, %eax
    jne 1f

    movq %r12, %rdi
    movl $8192, %esi
    movl $11, %eax   # munmap
    syscall
    movl $81, %edi
    testq %rax, %rax
    jne 1f
    xorl %edi, %edi
1:
    movl $231, %eax  # exit_group
    syscall
    ud2
.size _start, . - _start
.section .note.GNU-stack,"",@progbits
