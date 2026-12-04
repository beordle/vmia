.text
.globl _start
.type _start,%function

.macro sync_code address
    dc cvau, \address
    dsb ish
    ic ivau, \address
    dsb ish
    isb
.endm

_start:
    ldr x9, [sp, #16]
    cbz x9, failed
    ldrb w22, [x9]
    mov w27, #0
    cmp w22, #'l'
    b.ne 6f
    mov w27, #1
    mov w22, #'p'
6:
    mov x0, #0
    mov x1, #32768
    cmp w22, #'c'
    b.ne 6f
    mov x1, #16384
    movk x1, #0x100, lsl #16   // Two pages whose direct lookup keys collide.
6:
    mov x2, #3
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222              // mmap
    svc #0
    tbnz x0, #63, failed
    mov x19, x0
    cmp w22, #'f'
    b.eq fast_dispatch
    cmp w22, #'w'
    b.eq fast_dispatch
    cmp w22, #'c'
    b.eq fast_dispatch
    adr x9, call_blob
    adr x10, call_blob_end
    mov x11, x19
1:  ldr w12, [x9], #4
    str w12, [x11], #4
    cmp x9, x10
    b.lo 1b
    add x24, x19, #512
    adr x9, gated
    adr x10, gated_end
    mov x11, x24
2:  ldr w12, [x9], #4
    str w12, [x11], #4
    cmp x9, x10
    b.lo 2b
    add x20, x19, #16384
    movz w9, #1
    movk w9, #0x1400, lsl #16 // b from the last word of the first page to the second page
    stur w9, [x20, #-4]
    movz w9, #(37 << 5)
    movk w9, #0x5280, lsl #16
    movz w10, #0x03c0
    movk w10, #0xd65f, lsl #16 // ret
    stp w9, w10, [x20]
    mov x0, x19
    mov x1, #32768
    mov x2, #7                // mprotect(PROT_READ | PROT_WRITE | PROT_EXEC)
    cmp w22, #'p'
    b.eq 7f
    cmp w22, #'q'
    b.eq 7f
    cmp w22, #'r'
    b.eq 7f
    cmp w22, #'d'
    b.eq 7f
    cmp w22, #'u'
    b.ne 6f
7:
    mov x2, #5
6:
    mov x8, #226
    svc #0
    cbnz x0, failed
    sync_code x19
    sync_code x24
    sub x9, x20, #4
    sync_code x9
    sync_code x20
    bl call_first
    cmp w0, #42
    b.ne failed
    sub x9, x20, #4
    blr x9
    cmp w0, #37
    b.ne failed
    cmp w22, #'r'
    b.eq revoke
    cmp w22, #'m'
    b.eq replace_guard
    cmp w22, #'q'
    b.eq warm_second
    cmp w22, #'d'
    b.eq warm_second
    cmp w22, #'u'
    b.ne 6f
warm_second:
    bl call_second
    cmp w0, #37
    b.ne failed
    cmp w22, #'d'
    b.eq discard_code
    cmp w22, #'u'
    b.eq unmap_code
    b replace_guard
6:
    cmp w22, #'p'
    b.ne 6f
    adr x0, parent_entered
    adr x1, parent_gate
    bl call_gate               // Warm the same call site that the child will use.
    cmp w0, #41
    b.ne failed
6:

    mov x0, #0
    mov x1, #65536
    mov x2, #3
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, failed
    add x1, x0, #65536
    mov x0, #0xf00
    movk x0, #5, lsl #16
    mov x8, #220              // shared-thread clone
    svc #0
    tbnz x0, #63, failed
    cbz x0, child
    adr x10, entered
3:  ldar w9, [x10]
    cbz w9, 3b

    // Change the instruction that the child has yet to reach. A new logical
    // entry sees the new bytes while the active shadow stays immutable.
    cmp w22, #'p'
    b.ne 6f
    mov x0, x19
    mov x1, #16384
    mov x2, #3
    cbz w27, 7f
    mov x2, #7                // Native Linux can keep the old code executable during the write.
7:
    mov x8, #226
    svc #0
    cbnz x0, failed
6:
    movz w9, #(42 << 5)
    movk w9, #0x5280, lsl #16
    add x10, x24, #(gated_value - gated)
    str w9, [x10]
    sync_code x10
    cmp w22, #'p'
    b.ne 6f
    mov x0, x19
    mov x1, #16384
    mov x2, #5
    mov x8, #226
    svc #0
    cbnz x0, failed
6:
    adr x0, parent_entered
    adr x1, parent_gate
    bl call_gate
    cmp w0, #42
    b.ne failed
    adr x10, gate
    mov w9, #1
    stlr w9, [x10]
    adr x10, outcome
4:  ldar w9, [x10]
    cbz w9, 4b
    cmp w9, #41
    b.eq passed
    // The Linux reference modifies live instruction memory in place.
    cbnz w27, 6f
    cmp w22, #'n'
    b.ne failed
6:
    cmp w9, #42
    b.ne failed
passed:
    mov x0, #1
    adr x1, pass
    mov x2, #(pass_end - pass)
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne failed
    mov x0, #0
    b exit_group

child:
    adr x0, entered
    adr x1, gate
    bl call_gate
    adr x10, outcome
    stlr w0, [x10]
    mov x0, #0
    mov x8, #93
    svc #0
    brk #0

call_gate:
    stp x29, x30, [sp, #-16]!
    blr x24
    ldp x29, x30, [sp], #16
    ret

call_first:
    stp x29, x30, [sp, #-16]!
    blr x19
    ldp x29, x30, [sp], #16
    ret

call_second:
    stp x29, x30, [sp, #-16]!
    blr x20
    ldp x29, x30, [sp], #16
    ret

fast_dispatch:
    add x20, x19, #16384
    cmp w22, #'c'
    b.ne 6f
    mov x9, #0x1000000
    add x20, x19, x9
6:
    mov w25, #0               // Current generation of the second page.
    mov w21, #0x513
    movk w21, #0x9e37, lsl #16
    mov x9, x19
    mov w10, #42
    bl fill_leaves
    add x9, x19, #1, lsl #12
    mov w10, #0xd61f0000      // A generated caller tail-branches to another generated entry.
    str w10, [x9]
    sync_code x9
    mov x0, x19
    mov x1, #16384
    mov x2, #5
    cmp w22, #'w'
    b.ne 6f
    mov x2, #7
6:
    mov x8, #226
    svc #0
    cbnz x0, failed
fast_generation:
    mov x9, x20
    add w10, w25, #777
    bl fill_leaves
    mov x0, x20
    mov x1, #16384
    mov x2, #5
    cmp w22, #'w'
    b.ne 6f
    mov x2, #7
6:
    mov x8, #226
    svc #0
    cbnz x0, failed
    mov w26, #16384
    cmp w22, #'c'
    b.ne 6f
    mov w26, #256
6:
fast_repeat:
    eor w21, w21, w21, lsl #13
    eor w21, w21, w21, lsr #17
    eor w21, w21, w21, lsl #5
    and w23, w21, #255
    tbz w21, #8, fast_first
    add x16, x20, x23, lsl #3
    add w23, w23, #777
    add w23, w23, w25
    b fast_choose_caller
fast_first:
    add x16, x19, x23, lsl #3
    add w23, w23, #42
fast_choose_caller:
    tbz w21, #9, fast_invoke
    mov x0, x16
    add x16, x19, #1, lsl #12
fast_invoke:
    mov x14, #203
    mov x15, #719
    mov x17, x16
    cmp x14, x14
    blr x16
    b.ne failed                // The entry gate preserves condition flags.
    cmp x16, x17
    b.ne failed
    cmp x14, #203
    b.ne failed
    cmp x15, #719
    b.ne failed
    cmp w0, w23
    b.ne failed
    cmp w22, #'z'
    b.eq fast_second_spill
    cmp w22, #'y'
    b.eq fast_stack_done
    subs w26, w26, #1
    b.ne fast_repeat

    add w25, w25, #1
    cmp w25, #8
    b.eq fast_stack
    tbz w25, #0, fast_replace
    mov x0, x20               // Reopen a published page for ordinary stores.
    mov x1, #16384
    mov x2, #3
    mov x8, #226
    svc #0
    cbnz x0, failed
    b fast_generation
fast_replace:
    mov x0, x20               // Replace a published VA without keeping its bytes.
    mov x1, #16384
    mov x2, #3
    mov x3, #0x32
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    cmp x0, x20
    b.ne failed
    ldr x9, [x20]
    cbnz x9, failed
    b fast_generation
fast_stack:
    mov x0, #0
    mov x1, #32768
    mov x2, #0
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, failed
    mov x27, x0
    mov x1, #16384
    mov x2, #3
    mov x8, #226
    svc #0
    cbnz x0, failed
    add x27, x27, #16384
    mov x24, sp
    add x9, x27, #32
    mov sp, x9                // BLR/RET itself never needs to touch this stack.
    mov x16, x19
    mov w23, #42
    mov w22, #'z'
    b fast_invoke
fast_second_spill:
    add x9, x27, #16          // Only the second spill would touch the guard page.
    mov sp, x9
    mov x16, x19
    mov w22, #'y'
    b fast_invoke
fast_stack_done:
    mov sp, x24
    b passed

discard_code:
    mov x0, x20
    mov x1, #16384
    mov x2, #4                // MADV_DONTNEED zeroes this private anonymous page.
    mov x8, #233
    svc #0
    cbnz x0, failed
    bl call_second            // The zero instruction raises SIGILL.
    b failed

unmap_code:
    mov x0, x20
    mov x1, #16384
    mov x8, #215
    svc #0
    cbnz x0, failed
    bl call_second
    b failed

fill_leaves:
    mov w11, #0x52800000      // MOVZ W0, #immediate
    mov w12, #0xd65f0000
    movk w12, #0x03c0          // RET
    mov w13, #256
7:
    orr w14, w11, w10, lsl #5
    stp w14, w12, [x9], #8
    add w10, w10, #1
    subs w13, w13, #1
    b.ne 7b
    sub x9, x9, #2048
    mov w13, #256
7:
    sync_code x9
    add x9, x9, #8
    subs w13, w13, #1
    b.ne 7b
    ret

revoke:
    mov x0, x19
    mov x1, #32768
    mov x2, #3
    mov x8, #226
    svc #0
    cbnz x0, failed
    bl call_first             // Run the call site whose fast entry was populated.
    b failed

replace_guard:
    mov x0, x20
    mov x1, #16384
    mov x2, #0
    mov x3, #0x32             // MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    cmp x0, x20
    b.ne failed
    cmp w22, #'q'
    b.eq enter_guard
    mov x0, x20
    mov x1, #16384
    mov x2, #3
    mov x8, #226
    svc #0
    cbnz x0, failed
    ldr x9, [x20]
    cbnz x9, failed          // replacement is anonymous zero-filled memory
    movz w9, #(73 << 5)
    movk w9, #0x5280, lsl #16
    movz w10, #0x03c0
    movk w10, #0xd65f, lsl #16
    stp w9, w10, [x20]
    mov x0, x20
    mov x1, #16384
    mov x2, #7
    mov x8, #226
    svc #0
    cbnz x0, failed
    sync_code x20
    sub x9, x20, #4
    blr x9
    cmp w0, #73
    b.eq passed
    b failed
enter_guard:
    bl call_second           // The linked call must reject a replaced guard.
failed:
    mov x0, #71
exit_group:
    mov x8, #94
    svc #0
    brk #0
.size _start, . - _start

.section .rodata
.p2align 2
call_blob:
    stp x29, x30, [sp, #-16]!
    adr x9, after_call
    bl literal_callee
after_call:
    ldp x29, x30, [sp], #16
    ret
literal_callee:
    cmp x9, x30               // closed over logical PC, including BL's link value
    b.ne bad_link
    ldr w0, literal_data
    ret
bad_link:
    mov w0, #0
    ret
literal_data:
    .word 42
call_blob_end:

gated:
    mov w9, #1
    stlr w9, [x0]
5:  ldar w9, [x1]
    cbz w9, 5b
gated_value:
    mov w0, #41
    ret
gated_end:

pass: .ascii "jit shadow: logical PC, cross-page branch and generations OK\n"
pass_end:
.data
.p2align 2
parent_gate: .word 1
.bss
.p2align 2
entered: .zero 4
parent_entered: .zero 4
gate: .zero 4
outcome: .zero 4
.section .note.GNU-stack,"",%progbits
