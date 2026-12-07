// pinned.c's loop as threaded code in AArch64 assembly: each gadget is one guest instruction with
// the guest's own registers (x0, x8..x11 stay in the host's x0, x8..x11), the flags stay in the
// host's NZCV (a CMP gadget sets them, a B.NE gadget reads them: dispatch does not touch them), and
// each gadget ends in `ldr x26, [x25], #8; br x26`: x25 walks the array of gadget addresses, as x28
// would hold the thread state and x27 the window base in an engine (shadow_abi.h's registers).
// A B.NE takes its target, the array index of the loop's first gadget, from the word after it.

    .text
    .p2align 4
g_eor:
    eor x11, x9, x10, lsr #2
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_add10:
    add x10, x10, #1
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_add9:
    add x9, x9, #3
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_cmp:
    cmp x0, x10
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_add8:
    add x8, x11, x8
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_bne:
    b.ne 1f
    add x25, x25, #8           // the target word
    ldr x26, [x25], #8
    br x26
1:  ldr x25, [x25]             // a pointer into the array: linked like a translator's B
    ldr x26, [x25], #8
    br x26
    .p2align 4
g_exit:
    mov x0, x8
    ldp x25, x26, [sp], #16
    ret

    .data
    .p2align 3
ops:
    .quad g_eor, g_add10, g_add9, g_cmp, g_add8, g_bne, ops, g_exit

    .text
    .globl pinned_asm
    .p2align 4
pinned_asm:
    cbz x0, 2f
    stp x25, x26, [sp, #-16]!
    mov x8, xzr
    mov x9, xzr
    mov x10, xzr
    adrp x25, ops
    add x25, x25, :lo12:ops
    ldr x26, [x25], #8
    br x26
2:  ret
