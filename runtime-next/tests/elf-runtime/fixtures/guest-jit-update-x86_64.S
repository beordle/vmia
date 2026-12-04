.text
.globl _start
.type _start,@function
_start:
#ifdef PROBE_MIRROR
    leaq name(%rip), %rdi
    xorl %esi, %esi
    movl $319, %eax       # memfd_create
    syscall
    testq %rax, %rax
    js setup_failed
    movl %eax, %r15d
    movl %eax, %edi
    movl $4096, %esi
    movl $77, %eax        # ftruncate
    syscall
    testq %rax, %rax
    js setup_failed
    xorl %edi, %edi
    movl $4096, %esi
    movl $3, %edx         # MAP_SHARED, RW alias
    movl $1, %r10d
    movl %r15d, %r8d
#else
    xorl %edi, %edi
    movl $4096, %esi
    movl $7, %edx         # PROT_READ | PROT_WRITE | PROT_EXEC
    movl $0x22, %r10d    # MAP_PRIVATE | MAP_ANONYMOUS
    movq $-1, %r8
#endif
    xorl %r9d, %r9d
    movl $9, %eax         # mmap
    syscall
    testq %rax, %rax
    js setup_failed
    movq %rax, %r12       # writer
    movq %rax, %r13       # executor
#ifdef PROBE_MIRROR
    xorl %edi, %edi
    movl $4096, %esi
    movl $5, %edx         # MAP_SHARED, RX alias
    movl $1, %r10d
    movl %r15d, %r8d
    xorl %r9d, %r9d
    movl $9, %eax
    syscall
    testq %rax, %rax
    js setup_failed
    cmpq %r12, %rax
    je setup_failed
    movq %rax, %r13
#endif

    movl $0x000029b8, (%r12)  # mov $41, %eax
    movw $0xc300, 4(%r12)     # ret
    xorl %eax, %eax
    cpuid                    # serialize instruction fetch after the write
    call *%r13
    movl $76, %edi
    cmpl $41, %eax
    jne exit

    movl $42, %r14d
next_version:
    movl %r14d, 1(%r12)
    xorl %eax, %eax
    cpuid
    call *%r13
    movl $77, %edi
    cmpl %r14d, %eax
    jne exit
    incl %r14d
    cmpl $1042, %r14d
    jne next_version

    xorl %edi, %edi
    jmp exit
setup_failed:
    movl $75, %edi
exit:
    movl $231, %eax       # exit_group
    syscall
    ud2

#ifdef PROBE_MIRROR
.section .rodata
name: .asciz "guest-jit-backing"
#endif
.section .note.GNU-stack,"",@progbits
