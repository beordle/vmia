/* An x86-64 Linux process with an i386 thread area and in-process far branches. */
.global _start
.text
.code64
_start:
    mov %rsp, %rdi
    and $-4096, %rdi
    mov $4096, %esi
    mov $3, %edx
    mov $0x100022, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE */
    mov $-1, %r8
    xor %r9d, %r9d
    mov $9, %eax
    syscall
    cmp $-17, %rax /* EEXIST */
    jne fail

    /* A 64-bit loader can reserve a 32-bit image without MAP_32BIT. */
    mov $9, %eax
    xor %edi, %edi
    mov $(96 << 20), %esi
    mov $3, %edx
    mov $0x22, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js fail
    mov %rax, %r12
    lea (96 << 20)(%r12), %rax
    mov $0x80000000, %edx
    cmp %rdx, %rax
    ja fail

    mov $25, %eax /* mremap */
    mov %r12, %rdi
    mov $(96 << 20), %esi
    mov $(80 << 20), %edx
    xor %r10d, %r10d
    syscall
    cmp %r12, %rax
    jne fail

    mov $11, %eax /* munmap */
    mov %r12, %rdi
    mov $(80 << 20), %esi
    syscall
    test %eax, %eax
    jnz fail

    mov $9, %eax
    xor %edi, %edi
    mov $12288, %esi
    mov $7, %edx
    mov $0x62, %r10d  /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js fail
    mov %rax, %r12
    lea 4096(%r12), %rdi
    mov $4096, %esi
    mov $11, %eax
    syscall
    test %rax, %rax
    jnz fail
    mov %r12, %rdi
    mov $12288, %esi
    mov $7, %edx
    mov $0x32, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED */
    mov $-1, %r8
    xor %r9d, %r9d
    mov $9, %eax
    syscall
    cmp %r12, %rax
    jne fail
    mov %rax, %rdi
    lea compat(%rip), %rsi
    mov $(compat_end - compat), %ecx
    rep movsb
    lea 0x20(%r12), %rbx
    movl $-1, (%rbx)
    lea 0x40(%r12), %eax
    mov %eax, 4(%rbx)
    movl $0xfffff, 8(%rbx)
    movl $0x51, 12(%rbx)
    movl $0x12345678, 0x40(%r12)
    mov $243, %eax
    int $0x80
    test %eax, %eax
    jnz fail
    mov (%rbx), %eax
    lea 3(,%rax,8), %eax
    mov %ax, %fs
    lea 0x100(%r12), %eax
    mov %eax, 0x50(%r12)
    movw $0x33, 0x54(%r12)
    mov %r12d, 0x58(%r12)
    movw $0x23, 0x5c(%r12)
    lea long(%rip), %rax
    mov %rax, 0x102(%r12)
    movw $0xb849, 0x100(%r12) /* movabs long, %r8; jmp *%r8 */
    movl $0xe0ff41, 0x10a(%r12)
    lea 4096(%r12), %rdi
    mov $4096, %esi
    mov $11, %eax
    syscall
    test %rax, %rax
    jnz fail
    xor %edi, %edi
    mov %rsp, %r14
enter_compat:
    mov %r12d, %ebx
    lea 12288(%r12), %rsp
    ljmp *0x58(%r12)

.code32
compat:
    mov %fs:0, %eax
    mov $4096, %ecx
1:
    inc %eax
    loop 1b
    test %edi, %edi
    jz 2f
    add 4096(%ebx), %eax
2:
    ljmp *0x50(%ebx)
compat_end:

.code64
long:
    mov %r14, %rsp
    cmp $0x12346678, %eax
    jne fail
    /* Filling the hole coalesces with a range the compatibility CPU has cached. */
    lea 4096(%r12), %rdi
    mov $4096, %esi
    mov $7, %edx
    mov $0x100022, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE */
    mov $-1, %r8
    xor %r9d, %r9d
    mov $9, %eax
    syscall
    lea 4096(%r12), %rdi
    cmp %rdi, %rax
    jne fail
    movl $0x20, (%rdi)
    /* Reuse the CPU and the selector, with a new base in the same GDT slot. */
    lea 0x44(%r12), %eax
    mov %eax, 0x24(%r12)
    movl $0x76543210, 0x44(%r12)
    lea 0x20(%r12), %rbx
    mov $243, %eax
    int $0x80
    test %eax, %eax
    jnz fail
    lea long_updated(%rip), %rax
    mov %rax, 0x102(%r12)
    mov $1, %edi
    jmp enter_compat
long_updated:
    mov %r14, %rsp
    cmp $0x76544230, %eax
    jne fail

    /* The host translation cache must leave room for low guest reservations. */
    mov $9, %eax
    xor %edi, %edi
    mov $(1000 << 20), %esi
    xor %edx, %edx
    mov $0x62, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js cache_overlap
    mov %rax, %rdi
    mov $(1000 << 20), %esi
    mov $11, %eax
    syscall
    test %rax, %rax
    jnz fail
    xor %edi, %edi
    jmp exit
cache_overlap:
    mov $2, %edi
    jmp exit
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.section .note.GNU-stack,"",@progbits
