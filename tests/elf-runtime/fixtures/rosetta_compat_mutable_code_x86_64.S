/* A 64-bit thread rewrites an immediate in code first fetched by its 32-bit CPU. */
.global _start
.set to_compat, 0x1f0
.set to_long, 0x1f8
.set long_stub, 0x100
.set image_size, 4096
.text
.code64
_start:
    mov $9, %eax /* mmap */
    xor %edi, %edi
    mov $image_size, %esi
    mov $7, %edx /* PROT_READ | PROT_WRITE | PROT_EXEC */
    mov $0x62, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js failed
    mov %rax, %r12
    mov %rax, %rdi
    lea compat(%rip), %rsi
    mov $(compat_end - compat), %ecx
    rep movsb
    mov %r12d, to_compat(%r12)
    movw $0x23, to_compat+4(%r12)
    lea long_stub(%r12), %eax
    mov %eax, to_long(%r12)
    movw $0x33, to_long+4(%r12)
    movw $0xb849, long_stub(%r12) /* movabs long_mode, %r8; jmp *%r8 */
    lea long_mode(%rip), %rax
    mov %rax, long_stub+2(%r12)
    movl $0xe0ff41, long_stub+10(%r12)
    mov %rsp, %r14
    mov %r12d, %ebx
    mov $1, %edi
repeat:
    mov %edi, 1(%r12) /* Immediate in the MOV below. */
    lea image_size(%r12), %rsp
    ljmp *to_compat(%r12)

.code32
compat:
    mov $0, %eax
    ljmp *to_long(%ebx)
compat_end:

.code64
long_mode:
    mov %r14, %rsp
    cmp %edi, %eax
    jne failed
    inc %edi
    cmp $4, %edi
    jne repeat
    xor %edi, %edi
    jmp exit
failed:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.section .note.GNU-stack,"",@progbits
