.text
.global _start
_start:
    ldr x0, [sp]
    cmp x0, #2
    b.eq special

    sub sp, sp, #32
    mov x0, #1                // CLOCK_MONOTONIC
    mov x1, sp
    mov x8, #113
    svc #0
    cbnz x0, fail

    mov x18, #42
    mov x19, #256
    mov x0, #0
    mov x1, #17
    mov x2, #0xac
repeat:
    // The W-form counter must ignore and then clear the upper half of X3.
    mov x3, #0x100000000
    add x3, x3, #16, lsl #12
    b count_loop
count_loop:
    add x0, x0, #3
    eor x1, x1, x2
    subs w3, w3, #1
    b.ne count_loop
    b.ne fail                 // NZCV crosses the handoff back to Unicorn.
    cbnz x3, fail
    subs x19, x19, #1
    b.ne repeat

    mov x4, #0x3000000         // 256 * 65536 * 3
    cmp x0, x4
    b.ne fail
    cmp x1, #17
    b.ne fail
    cmp x18, #42
    b.ne fail

    mov x0, #1
    add x1, sp, #16
    mov x8, #113
    svc #0
    cbnz x0, fail
    ldp x20, x21, [sp]
    ldp x22, x23, [sp, #16]
    sub x22, x22, x20
    sub x23, x23, x21
    movz x24, #0xca00
    movk x24, #0x3b9a, lsl #16
    madd x22, x22, x24, x23   // Hot loop elapsed nanoseconds.
    str x22, [sp]

    mov x3, #10
    b requires_translation
requires_translation:
    add x18, x18, #1
    mrs x4, tpidr_el0         // TLS system-register access stays in Unicorn.
    subs x3, x3, #1
    b.ne requires_translation
    cmp x18, #52
    b.ne fail

    mov x0, #1
    adr x1, message
    mov x2, #message_size
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne fail
    mov x0, #1
    mov x1, sp
    mov x2, #8
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne fail
    mov x0, #0
    b exit

special:
    ldr x0, [sp, #16]
    ldrb w0, [x0]
    cmp w0, #'r'
    b.eq revoke
    cmp w0, #'m'
    b.eq multi_block
    cmp w0, #'d'
    b.eq data_loop_setup
    cmp w0, #'g'
    b.eq protect_data_loop
    cmp w0, #'f'
    b.eq schedule_sibling
    cmp w0, #'t'
    b.eq inherited_terminal
    cmp w0, #'e'
    b.eq compare_setup
    cmp w0, #'a'
    b.eq discard_code
    cmp w0, #'v'
    b.eq vector_setup
    cmp w0, #'p'
    b.eq pointer_setup
    cmp w0, #'k'
    b.eq protect_pointer_loop
    cmp w0, #'l'
    b.eq nested_in_page
    cmp w0, #'c'
    b.eq nested_across_page
    cmp w0, #'b'
    b.eq nested_readonly
    cmp w0, #'s'
    b.eq bitset_setup
    cmp w0, #'x'
    b.eq nested_guard_tail
    adr x19, zero_data
    mrs x1, dczid_el0
    cmp x1, #4
    b.ne different_cache_line
#ifdef AOT_ZERO_VARIANT
    cmp w0, #'n'
    b.eq different_base
#endif
    cmp w0, #'w'
    b.ne enter_zero
    mov x0, x19
    mov x1, #16384
    mov x2, #1                // Require the fallback to fault on a read-only page.
    mov x8, #226
    svc #0
    cbnz x0, fail
enter_zero:
#ifdef AOT_ZERO_VARIANT
    add x30, x19, #67
    mov x18, #320
    b zero_loop
zero_loop:
    subs x18, x18, #64
    nop
    dc zva, x30
    add x30, x30, #64
    b.ne zero_loop
    b.ne fail
    cbnz x18, fail
    add x4, x19, #387
    cmp x30, x4
#else
    add x3, x19, #3
    mov x2, #257
    b zero_loop
zero_loop:
    add x3, x3, #64
    dc zva, x3
    subs x2, x2, #64
    b.hi zero_loop
    b.pl fail
    cmn x2, #63
    b.ne fail
    add x4, x19, #323
    cmp x3, x4
#endif
    b.ne fail
    ldrb w0, [x19, #63]
    cmp w0, #0x55
    b.ne fail
    ldrb w0, [x19, #384]
    cmp w0, #0x55
    b.ne fail
    add x1, x19, #64
    add x2, x19, #384
check_zero:
    ldrb w0, [x1], #1
    cbnz w0, fail
    cmp x1, x2
    b.ne check_zero
    mov x0, #0
    b exit
#ifdef AOT_ZERO_VARIANT
different_base:
    add x30, x19, #67
    mov x17, x30
    mov x18, #320
    b fixed_line
fixed_line:
    subs x18, x18, #64
    dc zva, x17               // Only X30 advances, so bulk zero is incorrect.
    add x30, x30, #64
    b.ne fixed_line
    ldrb w0, [x19, #64]
    cbnz w0, fail
    ldrb w0, [x19, #128]
    cmp w0, #0x55
    b.ne fail
    mov x0, #0
    b exit
#endif
different_cache_line:
    mov x0, #77
    b exit

compare_setup:
    ldr x9, [sp, #16]
    ldrb w9, [x9, #1]
    adr x20, zero_data
    mov x27, x20
    cmp w9, #'q'
    b.eq compare_start
    add x27, x27, #1024       // The first byte in the second range differs.
compare_start:
    mov x30, #32
    b compare_loop
compare_loop:
    cbz x30, compare_equal   // Data-dependent region with a second exit.
    ldrb w18, [x20]
    sub x30, x30, #1
    ldrb w19, [x27]
    add x20, x20, #1
    add x27, x27, #1
    cmp w18, w19
    b.eq compare_loop
    b.le fail
    cmp x30, #31
    b.ne fail
    mov x0, #0
    b exit
compare_equal:
    cbnz x30, fail
    b.ne fail
    mov x0, #0
    b exit

discard_code:
    mov x0, #0
    mov x1, #16384
    mov x2, #7               // Anonymous RWX guest memory, never host-executable.
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    mov w20, #0x0540
    movk w20, #0xd280, lsl #16 // MOV X0, #42
    mov w21, #0x03c0
    movk w21, #0xd65f, lsl #16 // RET
    str w20, [x19]
    str w21, [x19, #4]
    bl synchronize_code
    blr x19
    cmp x0, #42
    b.ne fail
    mov x0, x19
    mov x1, #16384
    mov x2, #4
    mov x8, #233             // MADV_DONTNEED
    svc #0
    cbnz x0, fail
    ldr x0, [x19]
    cbnz x0, fail
    add w20, w20, #32        // MOV X0, #43
    str w20, [x19]
    str w21, [x19, #4]
    bl synchronize_code
    blr x19
    cmp x0, #43
    b.ne fail
    mov x0, #0
    b exit
synchronize_code:
    dc cvau, x19
    dsb ish
    ic ivau, x19
    dsb ish
    isb
    ret

multi_block:
    mov x0, #0
    mov x1, #64
    mov x2, #0
    b region_head
region_head:
    tbz x1, #0, region_even
    add x0, x0, #3
    b region_tail
region_even:
    add x0, x0, #2
    .rept 64
    eor x2, x2, x0
    .endr
    cbz x2, region_tail
    add x0, x0, #1000
region_tail:
    subs x1, x1, #1
    b.ne region_head
    cmp x0, #160
    b.ne fail
    mov x0, #0
    b exit

vector_setup:
    mov x1, #1
    dup v1.2d, x1
    dup v9.2d, x1
    dup v31.2d, x1
    mov x1, #2
    dup v25.2d, x1
    mov x1, #3
    dup v8.2d, x1
    movi v16.2d, #0
    ins v16.d[1], x1
    mov x1, #12
    b vector_loop
vector_loop:
    ushl v15.2d, v8.2d, v9.2d
    subs x1, x1, #2
    orr v17.16b, v1.16b, v31.16b
    bic v18.16b, v15.16b, v25.16b
    add v16.2d, v16.2d, v15.2d
    add v16.2d, v16.2d, v18.2d
    eor v17.8b, v17.8b, v31.8b
    b.ne vector_loop
    b.cc fail
    cbnz x1, fail
    umov x2, v16.d[0]
    cmp x2, #60
    b.ne fail
    umov x2, v16.d[1]
    cmp x2, #63
    b.ne fail
    umov x2, v17.d[0]
    cbnz x2, fail
    umov x2, v17.d[1]
    cbnz x2, fail
    umov x2, v31.d[1]
    cmp x2, #1
    b.ne fail
    mov x0, #0
    b exit

bitset_setup:
    adr x19, zero_data
    add x19, x19, #1024
    mov x12, #0x11
    movk x12, #0x8000, lsl #48
    mov x22, #0
    b bitset_loop
bitset_loop:
    rbit x13, x12
    clz x13, x13
    add x14, x19, w13, uxtw #2
    str w13, [x14]
    ldr w15, [x19]
    sxtw x15, w15
    cbnz x15, fail
    add x22, x22, x13
    sub x17, x12, #1
    ands x12, x17, x12
    b.ne bitset_loop
    b.cs fail                 // ANDS clears C even on the terminating iteration.
    cmp x22, #67
    b.ne fail
    ldr w0, [x19, #16]
    cmp w0, #4
    b.ne fail
    ldr w0, [x19, #252]
    cmp w0, #63
    b.ne fail
    mov x0, #0
    b exit

nested_readonly:
    adr x0, zero_data
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
nested_in_page:
    adr x19, zero_data
    mov x20, #80
    b nested_setup
nested_guard_tail:
    adr x0, zero_data
    add x0, x0, #4, lsl #12
    mov x1, #16384
    mov x2, #0
    mov x8, #226
    svc #0
    cbnz x0, fail
nested_across_page:
    adr x19, zero_data
    add x19, x19, #4
    mov x20, #2047           // First 8-byte access straddles the page boundary.
nested_setup:
    add x24, x19, x20, lsl #3
    mov x21, #3
    mov x22, #0
    mov x23, #1
    dup v1.2d, x23
    b nested_outer
nested_outer:
    mov x17, #4
    ldr d7, [x19, x20, lsl #3]
nested_inner:
    add v7.2d, v7.2d, v1.2d
    add x22, x22, #1
    subs x17, x17, #1
    b.ne nested_inner
    str d7, [x19, x20, lsl #3]
    add x20, x20, #1
    subs x21, x21, #1
    b.ne nested_outer
    b.cc fail
    cmp x22, #12
    b.ne fail
    ldr x0, [x24]
    cmp x0, #4
    b.ne fail
    ldr x0, [x24, #16]
    cmp x0, #4
    b.ne fail
    mov x0, #0
    b exit

protect_pointer_loop:
    adr x0, zero_data
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
pointer_setup:
    adr x20, zero_data
    add x21, x20, #77
    mov x22, #24
    mov w23, #123
    b pointer_loop
pointer_loop:
    str wzr, [x20]
    str w23, [x20, #8]
    add x20, x20, x22
    cmp x20, x21
    b.lo pointer_loop
    b.cc fail
    b.eq fail
    adr x2, zero_data
    add x3, x2, #96
    cmp x20, x3
    b.ne fail
    ldr w3, [x2, #72]
    cbnz w3, fail
    ldr w3, [x2, #80]
    cmp w3, #123
    b.ne fail
    ldrb w3, [x2, #96]
    cmp w3, #0x55
    b.ne fail
    mov x0, #0
    b exit

protect_data_loop:
    adr x0, zero_data
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
data_loop_setup:
    adr x20, zero_data
    mov x0, #0
    mov x23, #64
    b data_loop
data_loop:
    tbz x23, #0, data_even
    ldrb w18, [x20, #1]
    add x0, x0, x18
    b data_next
data_even:
    ldrb w18, [x20, #2]
    add x0, x0, x18
data_next:
    strb w0, [x20, #7]
    add x20, x20, #8
    subs x23, x23, #1
    b.ne data_loop
    mov x1, #5440
    cmp x0, x1
    b.ne fail
    adr x1, zero_data
    add x1, x1, #512
    cmp x20, x1
    b.ne fail
    ldurb w1, [x20, #-1]
    cmp w1, #64
    b.ne fail
    mov x0, #0
    b exit

schedule_sibling:
    adr x19, zero_data
    add x19, x19, #1024
    mov w9, #1
    str w9, [x19]
    bl wait_for_sibling        // Warm the same spin block before clone.
    str wzr, [x19]
    mov x0, #0xf00
    movk x0, #1, lsl #16       // Thread clone sharing the guest address space.
    adr x1, zero_data
    add x1, x1, #4, lsl #12
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220
    svc #0
    tbnz x0, #63, fail
    cbz x0, publish_sibling
    bl wait_for_sibling
    mov x0, #0
    mov x8, #94
    svc #0
publish_sibling:
    mov x10, #1024
    mov x11, #0
    b sibling_count
sibling_count:
    mov x12, #4
sibling_inner:
    add x11, x11, #1
    subs x12, x12, #1
    b.ne sibling_inner
    subs x10, x10, #1
    b.ne sibling_count
    cmp x11, #4096
    b.ne fail
    mov w9, #1
    stlr w9, [x19]
    mov x0, #0
    b exit
wait_for_sibling:
    ldar w9, [x19]
    cbz w9, wait_for_sibling
    ret

inherited_terminal:
    sub sp, sp, #96
    mov x0, #0
    mov x1, #0x5401
    mov x2, sp
    mov x8, #29
    svc #0
    cbnz x0, fail
    ldp x10, x11, [sp]
    ldp x12, x13, [sp, #16]
    ldr w14, [sp, #32]
    stp x10, x11, [sp, #48]
    stp x12, x13, [sp, #64]
    str w14, [sp, #80]
    ldr w9, [sp, #60]
    bic w9, w9, #8
    str w9, [sp, #60]
    mov x0, #0
    mov x1, #0x5403
    add x2, sp, #48
    mov x8, #29
    svc #0
    cbnz x0, fail
    mov x0, #0
    mov x1, #0x5401
    add x2, sp, #48
    mov x8, #29
    svc #0
    cbnz x0, fail
    ldr w9, [sp, #60]
    tbnz w9, #3, fail
    mov x0, #0
    mov x1, #0x5404
    mov x2, sp
    mov x8, #29
    svc #0
    cbnz x0, fail
    mov x0, #0
    mov x8, #20              // epoll_create1
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    mov w10, #0x40000000
    orr w10, w10, #4          // EPOLLONESHOT | EPOLLOUT on the inherited PTY.
    str w10, [sp]
    mov x10, #73
    str x10, [sp, #8]
    mov x1, #1               // ADD
    bl terminal_ctl
    bl terminal_wait
    cmp x0, #1
    b.ne fail
    ldr x9, [sp, #56]
    cmp x9, #73
    b.ne fail
    bl terminal_wait
    cbnz x0, fail
    mov x1, #3               // MOD rearms the one-shot.
    bl terminal_ctl
    bl terminal_wait
    cmp x0, #1
    b.ne fail
    mov x0, #0
    b exit

terminal_ctl:
    mov x0, x19
    mov x2, #1
    mov x3, sp
    mov x8, #21
    svc #0
    cbnz x0, fail
    ret

terminal_wait:
    mov x0, x19
    add x1, sp, #48
    mov x2, #1
    mov x3, #0
    mov x4, #0
    mov x5, #0
    mov x8, #22
    svc #0
    ret

revoke:
    mov x4, #10
    bl protected_loop
    cbnz x4, fail
    adr x0, protected_loop
    mov x1, #16384
    mov x2, #1                // mprotect(PROT_READ), remove execute permission.
    mov x8, #226
    svc #0
    cbnz x0, fail
    mov x4, #10
    bl protected_loop         // Must report a guest instruction fault.
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0

.balign 16384
protected_loop:
    subs x4, x4, #1
    b.ne protected_loop
    ret
.balign 16384                // Back the entire range on Linux's 4 KiB pages too.

.section .rodata
message:
    .ascii "fixed ELF AOT preserved registers and flags\n"
.set message_size, . - message

.data
.balign 16384
zero_data:
    .fill 512, 1, 0x55
.balign 16384
    .zero 16384
