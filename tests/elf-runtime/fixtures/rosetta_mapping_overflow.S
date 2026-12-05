/* Sparse mappings can exceed the Darwin worker's ELF placement arena. */
.global _start
.text
_start:
    mov $9, %eax
    movabs $0x400000000000, %rdi /* 64-bit placement hint */
    mov $(768 << 20), %esi
    mov $3, %edx
    mov $0x22, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js fail
    mov %rax, %r12
    movl $42, (%r12)
    movl $84, (768 << 20) - 4096(%r12)
    cmpl $84, (768 << 20) - 4096(%r12)
    jne fail

    mov $25, %eax /* mremap, shrinking in place */
    mov %r12, %rdi
    mov $(768 << 20), %esi
    mov $(640 << 20), %edx
    xor %r10d, %r10d
    syscall
    cmp %r12, %rax
    jne fail
    cmpl $42, (%r12)
    jne fail

    mov $11, %eax
    mov %r12, %rdi
    mov $(640 << 20), %esi
    syscall
    test %rax, %rax
    jne fail
    xor %edi, %edi
    jmp exit
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.section .note.GNU-stack,"",@progbits
