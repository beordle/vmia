#include "checkpoint_abi.h"

.text
.global _start
_start:
    ldr x9, [sp]
    cmp x9, #2
    b.eq success
    // A private page with a pointer to an object in that same page.
    mov x0, #0
    mov x1, #65536
    mov x2, #3
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    add x20, x19, #16
    mov x22, #42
    str x20, [x19]
    str x22, [x20]
    msr tpidr_el0, x19
    add x23, x19, #4, lsl #12
    mov x9, #83
    str x9, [x23]
    add x24, x23, #4, lsl #12
    str x9, [x24]
    add x25, x24, #4, lsl #12
    str x9, [x25]
    mov x0, x23
    mov x1, #16384
    mov x2, #0
    mov x8, #226
    svc #0
    cbnz x0, fail

    sub sp, sp, #32
    mov x8, #172
    svc #0
    stp x0, x19, [sp]
    mov x0, #1
    mov x1, sp
    mov x2, #16
    mov x8, #64
    svc #0
    cmp x0, #16
    b.ne fail

    mov x18, #18
    mov x26, #26
    mov x27, #27
    mov x28, #28
    mov x21, #0
    fmov d3, x22
    movz x8, #(VMIA_CHECKPOINT_SYSCALL & 0xffff)
    movk x8, #(VMIA_CHECKPOINT_SYSCALL >> 16), lsl #16
    cmp x21, xzr
    svc #0
    mov x21, #1
    b.ne fail
    cbnz x0, fail
    cmp x21, #1
    b.ne fail
    cmp x18, #18
    b.ne fail
    cmp x26, #26
    b.ne fail
    cmp x27, #27
    b.ne fail
    cmp x28, #28
    b.ne fail
    fmov x9, d3
    cmp x9, #42
    b.ne fail
    mov x0, x23
    mov x1, #16384
    mov x2, #3
    mov x8, #226
    svc #0
    cbnz x0, fail
    ldr x9, [x23]
    cmp x9, #83
    b.ne fail
    mrs x9, tpidr_el0
    cmp x9, x19
    b.ne fail
    mov x10, x19
    ldr x9, [x10], #8
    sub x10, x10, x19
    cmp x10, #8
    b.ne fail
    cmp x9, x20
    b.ne fail
    ldr x9, [x9]
    cmp x9, #42
    b.ne fail
    str xzr, [x20]

    // Replace a private page before its first post-restore access.
    mov x0, x24
    mov x1, #16384
    mov x2, #3
    mov x3, #0x32
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    cmp x0, x24
    b.ne fail
    ldr x9, [x24]
    cbnz x9, fail

    // The new worker waits for a byte and replies with its own PID and the
    // original heap address. No output from the save path should be replayed.
    mov x0, #0
    mov x1, x25
    mov x2, #1
    mov x8, #63
    svc #0
    cmp x0, #1
    b.ne fail
    ldrb w9, [x25]
    cmp w9, #120
    b.ne fail
    mov x8, #172
    svc #0
    stp x0, x19, [sp]
    mov x0, #1
    mov x1, sp
    mov x2, #16
    mov x8, #64
    svc #0
    cmp x0, #16
    b.ne fail
success:
    mov x0, #0
    b exit
fail:
    mov x0, #3
exit:
    mov x8, #94
    svc #0
