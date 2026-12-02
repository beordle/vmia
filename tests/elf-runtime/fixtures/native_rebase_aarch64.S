.text
.global _start
_start:
    ldr x0, [sp]
    add x1, sp, #16
    add x1, x1, x0, lsl #3
1:
    ldr x0, [x1], #8
    cbnz x0, 1b
2:
    ldp x0, x2, [x1], #16
    cbz x0, fail
    cmp x0, #9
    b.ne 2b
    adr x3, _start
    cmp x2, x3
    b.ne fail

    adrp x19, constructor_slot
    ldr x15, [x19, #:lo12:constructor_slot]
    blr x15
    cmp x0, #17
    b.ne fail

    adrp x19, pointers
    add x19, x19, #:lo12:pointers
    ldp x20, x21, [x19]
    mov w16, #1
    ldr x22, [x20, w16, uxtw #3] // Replay leaves the original base and index intact.
    cmp x22, #23
    b.ne fail
    mov x9, x20
    ldrb w10, [x9], #8
    cbnz w10, fail
    sub x9, x9, x20
    cmp x9, #8
    b.ne fail
    mov x9, x20
    ldp x10, x11, [x9], #16
    cbnz x10, fail
    cmp x11, #23
    b.ne fail
    sub x9, x9, x20
    cmp x9, #16
    b.ne fail
    ldr x15, [x19, #16]
    blr x15
    cmp x0, #42
    b.ne fail

    ldr x0, [sp]
    cmp x0, #2
    b.ne write
    ldr x1, [sp, #16]
    ldrb w1, [x1]
    cmp w1, #'r'
    b.eq raw_svc
    cmp w1, #'b'
    b.eq boundary
    cmp w1, #'p'
    b.ne write
    adrp x0, payload
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
write:
    // A store through a linked pointer must still honor guest mprotect.
    add x12, x21, #16
    stp x22, x11, [x21, #16]!
    adrp x0, payload
    ldp x1, x2, [x0, #16]
    cmp x1, #23
    b.ne fail
    cmp x2, #23
    b.ne fail
    cmp x21, x12
    b.ne fail
    sub x9, x21, #16
    str x22, [x9, #8]!
    sub x9, x21, x9
    cmp x9, #8
    b.ne fail
    mov x0, #0
    b done
boundary:
    adrp x0, payload
    add x0, x0, #4, lsl #12
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
    add x21, x21, #4, lsl #12
    stp x22, x11, [x21, #-8]
    b fail
raw_svc:
    mov x16, #20
    svc #0x80
fail:
    mov x0, #1
done:
    mov x8, #93
    svc #0
ctor:
    mov x0, #17
    ret
leaf:
    mov x0, #42
    ret

.section .rodata
.balign 8
constants:
    .quad 0, 23

.data
.balign 16384
pointers:
    .quad constants, payload, leaf
.balign 16384
payload:
    .quad 0
.balign 16384
    .quad 0
.balign 16384

.section .init_array,"aw",@init_array
.balign 8
constructor_slot:
    .quad ctor
