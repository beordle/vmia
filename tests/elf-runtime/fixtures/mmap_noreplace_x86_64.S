/* A failed fixed anonymous mmap preserves the mapping and reports Linux errno. */
.global _start
.text
_start:
    mov $9, %eax
    xor %edi, %edi
    mov $8192, %esi
    mov $3, %edx
    mov $0x22, %r10d
    mov $-1, %r8d
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js fail
    mov %rax, %r12
    movl $0x12345678, (%r12)
    mov $9, %eax
    mov %r12, %rdi
    mov $4096, %esi
    mov $0x100022, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE */
    syscall
    cmp $-17, %rax
    jne fail
    cmpl $0x12345678, (%r12)
    jne fail

    mov $9, %eax
    mov $8, %edx
    syscall
    cmp $-22, %rax
    jne fail
    mov $9, %eax
    mov $3, %edx
    mov $1, %r9d
    syscall
    cmp $-22, %rax
    jne fail
    mov $9, %eax
    xor %r9d, %r9d
    lea 1(%r12), %rdi
    syscall
    cmp $-22, %rax
    jne fail
    mov $9, %eax
    mov %r12, %rdi
    xor %esi, %esi
    syscall
    cmp $-22, %rax
    jne fail

    /* The vacant page must still take the normal mapping path. */
    mov $11, %eax
    lea 4096(%r12), %rdi
    mov $4096, %esi
    syscall
    test %rax, %rax
    jne fail
    mov $9, %eax
    syscall
    cmp %rdi, %rax
    jne fail
    cmpl $0x12345678, (%r12)
    jne fail
    xor %edi, %edi
    jmp exit
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.section .note.GNU-stack,"",@progbits
