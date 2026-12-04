.text
.globl _start
.type _start,@function
_start:
    movl $0x1002, %edi  # ARCH_SET_FS
    leaq tls_slot(%rip), %rsi
    movl $158, %eax    # arch_prctl
    syscall
    testq %rax, %rax
    jne 3f
    movabsq $0x53ceb826147af09d, %r12
    leaq -128(%rsp), %rbx
    xorl %r13d, %r13d
1:
    movq %r12, (%rbx,%r13,8)
    incq %r13
    cmpq $16, %r13
    jne 1b

    movl $39, %eax  # Linux x86-64 getpid
    syscall
    testq %rax, %rax
    jle 3f

    xorl %r13d, %r13d
2:
    cmpq %r12, (%rbx,%r13,8)
    jne 4f
    incq %r13
    cmpq $16, %r13
    jne 2b

    movq %fs:0, %r10
    cmpq %r12, %r10
    jne 6f
    xorl %r13d, %r13d
7:
    cmpq %r12, (%rbx,%r13,8)
    jne 8f
    incq %r13
    cmpq $16, %r13
    jne 7b
    xorl %edi, %edi
    jmp 5f
3:
    movl $65, %edi
    jmp 5f
4:
    # Report the first corrupted eight-byte slot, starting at RSP - 128.
    leal 80(%r13), %edi
    jmp 5f
6:
    movl $66, %edi
    jmp 5f
8:
    leal 96(%r13), %edi
5:
    movl $231, %eax
    syscall
    ud2
.size _start, . - _start
.data
.p2align 3
tls_slot:
    .quad 0x53ceb826147af09d
.section .note.GNU-stack,"",@progbits
