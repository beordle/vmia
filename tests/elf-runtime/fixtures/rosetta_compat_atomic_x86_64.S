/* Two x86 threads must update shared memory atomically across compatibility mode. */
.global _start
.set counter, 4096
.set child_ready, 4100
.set parent_ready, 4104
.set child_done, 4108
.set exchange_guard, 4112
.set exchange_count, 4116
.set unaligned, 12287
.set child_stack_top, 16384
.set to_long, 0x900
.set to_compat, 0x908
.set long_stub, 0x910
.set cold_page, 0x920
.set iterations, 1000000
.set exchange_iterations, 100000
.set spin_limit, 100000000

/* An implicit-lock XCHG must exclude both compatibility and 64-bit CPUs. */
.macro exercise_exchange base
    mov $exchange_iterations, %ecx
1:
    mov $spin_limit, %edx
2:
    mov $1, %eax
    xchgl %eax, exchange_guard(\base)
    test %eax, %eax
    jz 3f
    pause
    dec %edx
    jnz 2b
    ud2
3:
    incl exchange_count(\base)
    movl $0, exchange_guard(\base)
    dec %ecx
    jnz 1b
.endm
.text
.code64
_start:
    mov $9, %eax /* mmap */
    xor %edi, %edi
    mov $child_stack_top, %esi
    mov $7, %edx
    mov $0x62, %r10d /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT */
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js setup_failed
    mov %rax, %r12
    mov %rax, %rdi
    lea compat(%rip), %rsi
    mov $(compat_end - compat), %ecx
    rep movsb
    lea long_stub(%r12), %eax
    mov %eax, to_long(%r12)
    movw $0x33, to_long+4(%r12)
    mov %r12d, to_compat(%r12)
    movw $0x23, to_compat+4(%r12)
    lea long_mode(%rip), %rax
    movw $0xb849, long_stub(%r12) /* movabs long_mode, %r8; jmp *%r8 */
    mov %rax, long_stub+2(%r12)
    movl $0xe0ff41, long_stub+10(%r12)
    mov $9, %eax /* A separate data mapping, first touched by an atomic instruction. */
    xor %edi, %edi
    mov $4096, %esi
    mov $3, %edx
    mov $0x62, %r10d
    mov $-1, %r8
    xor %r9d, %r9d
    syscall
    test %rax, %rax
    js setup_failed
    mov %eax, cold_page(%r12)
    xor %r13d, %r13d
run_phase:
    movl $0, counter(%r12)
    movl $0, child_ready(%r12)
    movl $0, parent_ready(%r12)
    movl $0, child_done(%r12)
    movl $0, exchange_count(%r12)
    mov $0x50f00, %edi /* clone a thread sharing the address space */
    lea child_stack_top(%r12), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    mov $56, %eax
    syscall
    test %rax, %rax
    js setup_failed
    jz child
    xor %edi, %edi
    test %r13d, %r13d
    jz enter_compat

    movl $1, parent_ready(%r12)
    mov $spin_limit, %ecx
1:
    cmpl $1, child_ready(%r12)
    je 2f
    pause
    loop 1b
    jmp setup_failed
2:
    mov $iterations, %ecx
2:
    lock incl counter(%r12)
    dec %ecx
    jnz 2b
    exercise_exchange %r12
    jmp parent_wait
child:
    mov $1, %edi
enter_compat:
    mov %rsp, %r14
    mov %r12d, %ebx
    test %edi, %edi
    jnz 3f
    lea 8192(%r12), %rsp
3:
    ljmp *to_compat(%r12)

.code32
compat:
    test %edi, %edi
    jz 5f
    movl $1, child_ready(%ebx)
    mov $spin_limit, %ecx
4:
    cmpl $1, parent_ready(%ebx)
    je 7f
    pause
    loop 4b
    ud2
5:
    mov cold_page(%ebx), %eax
    lock incl (%eax)
    cmpl $1, (%eax)
    jne unaligned_failed
    movl $1, parent_ready(%ebx)
    mov $spin_limit, %ecx
6:
    cmpl $1, child_ready(%ebx)
    je 7f
    pause
    loop 6b
    ud2
7:
    mov $iterations, %ecx
8:
    lock incl counter(%ebx)
    dec %ecx
    jnz 8b
    exercise_exchange %ebx
    test %edi, %edi
    jnz 9f

    /* An operand may be unaligned and straddle two guest pages. */
    mov $42, %eax
    xchgl %eax, unaligned(%ebx)
    test %eax, %eax
    jnz unaligned_failed
    lock incl unaligned(%ebx)
    mov %ebx, %esi
    mov $43, %eax
    xor %edx, %edx
    mov $17, %ebx
    mov $25, %ecx
    lock cmpxchg8b unaligned(%esi)
    mov %esi, %ebx
    jnz unaligned_failed
    cmpl $17, unaligned(%ebx)
    jne unaligned_failed
    cmpl $25, unaligned+4(%ebx)
    jne unaligned_failed
9:
    ljmp *to_long(%ebx)
unaligned_failed:
    mov $2, %edi
    ljmp *to_long(%ebx)
compat_end:

.code64
long_mode:
    mov %r14, %rsp
    cmp $2, %edi
    je unaligned_exit
    test %edi, %edi
    jz parent_wait
    movl $1, child_done(%r12)
    mov $202, %eax /* futex(FUTEX_WAKE_PRIVATE) */
    lea child_done(%r12), %rdi
    mov $129, %esi
    mov $1, %edx
    syscall
    xor %edi, %edi
    mov $60, %eax
    syscall
parent_wait:
    cmpl $1, child_done(%r12)
    je check_counter
    mov $202, %eax /* futex(FUTEX_WAIT_PRIVATE) */
    lea child_done(%r12), %rdi
    mov $128, %esi
    xor %edx, %edx
    lea timeout(%rip), %r10
    syscall
    cmp $-110, %rax /* ETIMEDOUT */
    je setup_failed
    jmp parent_wait
check_counter:
    cmpl $(2 * iterations), counter(%r12)
    jne lost_update
    cmpl $(2 * exchange_iterations), exchange_count(%r12)
    jne exchange_failed
    inc %r13d
    cmp $2, %r13d
    jne run_phase
    xor %edi, %edi
    jmp exit_group
lost_update:
    lea 11(%r13), %edi
    jmp exit_group
exchange_failed:
    lea 13(%r13), %edi
    jmp exit_group
unaligned_exit:
    mov $15, %edi
    jmp exit_group
setup_failed:
    mov $10, %edi
exit_group:
    mov $231, %eax
    syscall
.section .rodata
.p2align 3
timeout:
    .quad 10, 0
.section .note.GNU-stack,"",@progbits
