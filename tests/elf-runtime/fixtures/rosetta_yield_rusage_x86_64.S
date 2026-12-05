/* Linux scheduling yield and resource accounting on x86-64. */
.global _start
.text
_start:
    mov $24, %eax /* sched_yield */
    syscall
    test %eax, %eax
    jnz fail_yield

    sub $144, %rsp /* 18 64-bit fields in struct rusage */
    mov %rsp, %rsi
    xor %edi, %edi /* RUSAGE_SELF */
    call read_usage
    mov $-1, %edi /* RUSAGE_CHILDREN */
    call read_usage
    mov $1, %edi /* RUSAGE_THREAD */
    call read_usage

    mov $98, %eax /* getrusage */
    mov $2, %edi
    syscall
    cmp $-22, %rax /* EINVAL */
    jne fail_usage
    mov $98, %eax
    mov $1, %edi
    xor %esi, %esi
    syscall
    cmp $-14, %rax /* EFAULT */
    jne fail_usage
    xor %edi, %edi
    jmp exit

read_usage:
    movq $-1, 0(%rsi)
    movq $-1, 8(%rsi)
    movq $-1, 16(%rsi)
    movq $-1, 24(%rsi)
    mov $98, %eax
    syscall
    test %eax, %eax
    jnz fail_usage
    cmpq $0, 0(%rsi)
    jl fail_usage
    cmpq $1000000, 8(%rsi)
    jae fail_usage
    cmpq $0, 16(%rsi)
    jl fail_usage
    cmpq $1000000, 24(%rsi)
    jae fail_usage
    ret

fail_yield:
    mov $1, %edi
    jmp exit
fail_usage:
    mov $2, %edi
exit:
    mov $231, %eax /* exit_group */
    syscall
.section .note.GNU-stack,"",@progbits
