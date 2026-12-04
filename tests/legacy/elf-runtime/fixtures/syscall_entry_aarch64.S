.text
.globl _start
.type _start,%function
_start:
    ldr x9, [sp, #16]
    cbz x9, failed
    ldrb w25, [x9]
    cmp w25, #'a'
    b.eq abi_check
    mov x23, #172
    mov x16, #0x1234
    mov x17, #0x5678
    movi v0.16b, #0x55
    cmp x16, x16
    bl getpid_fast
    b.ne failed
    mov x9, #0x1234
    cmp x16, x9
    b.ne failed
    mov x9, #0x5678
    cmp x17, x9
    b.ne failed
    umov w9, v0.b[15]
    cmp w9, #0x55
    b.ne failed
    cbz x0, failed
    mov x19, x0
    bl getpid_signal
    cmp x0, x19
    b.ne failed

    // Enter the same patched SVC without running its preceding MOVZ. X8 now
    // requests gettid, so the veneer must restore state and take the signal.
    mov x8, #178
    adr x30, after_dynamic
    b fast_svc
after_dynamic:
    cmp x0, x19
    b.ne failed
    mov x8, #174
    svc #0
    cmp x0, #1000
    b.ne failed
    cmp w25, #'f'
    b.eq fork_check

    mov x24, #50000
    isb
    mrs x22, cntvct_el0
    cmp w25, #'s'
    b.eq slow_loop
1:  bl getpid_fast
    cmp x0, x19
    b.ne failed
    subs x24, x24, #1
    b.ne 1b
    b measured
slow_loop:
    bl getpid_signal
    cmp x0, x19
    b.ne failed
    subs x24, x24, #1
    b.ne slow_loop
measured:
    isb
    mrs x9, cntvct_el0
    sub x9, x9, x22
    mrs x10, cntfrq_el0
    adr x1, timing
    stp x10, x9, [x1]
    mov x2, #16
    b print

abi_check:
    adr x19, timing
    mov x0, x19
    mov x1, #16
    mov x2, #0
    mov x8, #278              // getrandom
    svc #0
    cmp x0, #16
    b.ne failed
    ldp x9, x10, [x19]
    orr x9, x9, x10
    cbz x9, failed
    mov x0, #0
    mov x1, #16
    svc #0
    cmn x0, #14              // -EFAULT
    b.ne failed
    mov x0, #0               // CLOCK_REALTIME
    mov x1, x19
    mov x8, #113             // clock_gettime
    svc #0
    cbnz x0, failed
    ldp x9, x10, [x19]
    cbz x9, failed
    movz w11, #0x3b9a, lsl #16
    movk w11, #0xca00        // 1,000,000,000
    cmp x10, x11
    b.hs failed
    mov x0, #6               // CLOCK_MONOTONIC_COARSE
    mov x1, x19
    mov x8, #114             // clock_getres
    svc #0
    cbnz x0, failed
    ldp x9, x10, [x19]
    cbnz x9, failed
    cbz x10, failed
    cmp x10, x11
    b.hs failed
    adr x1, abi_pass
    mov x2, #(abi_pass_end - abi_pass)
    b print

fork_check:
    mov x0, #17               // clone(SIGCHLD)
    mov x1, #0
    mov x8, #220
    svc #0
    tbnz x0, #63, failed
    cbz x0, child
    mov x20, x0
wait_child:
    mov x0, x20
    adr x1, status
    mov x2, #0
    mov x3, #0
    mov x8, #260              // wait4
    svc #0
    cmn x0, #4                // -EINTR
    b.eq wait_child
    cmp x0, x20
    b.ne failed
    adr x9, status
    ldr w9, [x9]
    cbnz w9, failed
    bl getpid_fast
    cmp x0, x19
    b.ne failed
    adr x1, fork_pass
    mov x2, #(fork_pass_end - fork_pass)
    b print
child:
    bl getpid_fast
    cmp x0, x19
    b.eq failed
    mov x20, x0
    bl getpid_signal
    cmp x0, x20
    b.ne failed
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0

getpid_fast:
    mov x8, #172
fast_svc:
    svc #0
    ret
getpid_signal:
    mov x8, x23
    svc #0
    ret

print:
    mov x0, #1
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne failed
    mov x0, #0
    b exit_group
failed:
    mov x0, #75
exit_group:
    mov x8, #94
    svc #0
    brk #0
.size _start, . - _start

.section .rodata
fork_pass: .ascii "syscall veneers: registers, fallback and fork OK\n"
fork_pass_end:
abi_pass: .ascii "syscall ABI: entropy and clocks OK\n"
abi_pass_end:
.bss
.p2align 3
timing: .zero 16
status: .zero 4
.section .note.GNU-stack,"",%progbits
