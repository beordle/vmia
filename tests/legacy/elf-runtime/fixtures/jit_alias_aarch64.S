.text
.globl _start
.type _start,%function

.macro mov_code reg, value
    movz \reg, #(\value << 5)
    movk \reg, #0x5280, lsl #16
.endm

.macro sync_code writer, reader
    dc cvau, \writer
    dsb ish
    ic ivau, \reader
    dsb ish
    isb
.endm

_start:
    ldr x21, [sp, #16]
    cbz x21, bad_setup
    ldrb w26, [x21]
    adr x0, backing_name
    mov x1, #1                 // MFD_CLOEXEC
    mov x8, #279               // memfd_create
    svc #0
    tbnz x0, #63, bad_setup
    mov x21, x0
    mov x1, #16384
    mov x8, #46                // ftruncate
    svc #0
    cbnz x0, bad_setup

    mov x2, #3                 // PROT_READ | PROT_WRITE
    bl map_alias
    mov x19, x0
    mov x0, x21
    mov x8, #23                // dup, both guest descriptors name this backing object
    svc #0
    tbnz x0, #63, bad_setup
    mov x22, x0
    mov x0, x21
    mov x8, #57
    svc #0
    cbnz x0, bad_setup
    mov x21, x22
    mov x2, #5                 // PROT_READ | PROT_EXEC
    bl map_alias
    mov x20, x0
    cmp x19, x20
    b.eq bad_setup
    mov x0, x21
    mov x8, #57                // close, the maps keep the backing alive
    svc #0
    cbnz x0, bad_setup

    // Ordinary indirect calls through a veneer must still preserve the
    // original target register, scratch registers and input flags.
    mov x14, #14
    mov x15, #15
    mov x16, #16
    adr x17, ordinary_return
    cmp x14, x14
    blr x17
    b.ne stale
    cmp x14, #14
    b.ne stale
    cmp x15, #15
    b.ne stale
    cmp x16, #16
    b.ne stale
    adr x9, ordinary_return
    cmp x17, x9
    b.ne stale

    cmp w26, #'h'
    b.eq hot_loop
    cmp w26, #'s'
    b.eq hot_loop
    cmp w26, #'t'
    b.eq threaded
    cmp w26, #'r'
    b.eq readonly_store
    cmp w26, #'u'
    b.eq unsupported_store

    // Cache two entries whose source is in the same 16 KiB host page.
    mov_code w9, 51
    str w9, [x19]
    movz w10, #0x03c0
    movk w10, #0xd65f, lsl #16  // ret
    str w10, [x19, #4]
    sync_code x19, x20
    add x24, x19, #4096
    add x25, x20, #4096
    mov_code w9, 41
    str w9, [x24]
    str w10, [x24, #4]
    sync_code x24, x25
    blr x20
    cmp w0, #51
    b.ne stale
    blr x25
    cmp w0, #41
    b.ne stale
    cmp w26, #'i'
    b.eq invalid_rewrite

    // Byte and signed-unscaled halfword stores exercise the width decoder.
    // The byte at offset 64 must remain zero.
    mov w9, #0x7a
    strb w9, [x24, #65]
    mov w9, #0xba98
    add x23, x24, #68
    sturh w9, [x23, #-2]
    ldr w9, [x25, #64]
    movz w10, #0x7a00
    movk w10, #0xba98, lsl #16
    cmp w9, w10
    b.ne stale
    blr x25                   // recache the second subpage before the split store
    cmp w0, #41
    b.ne stale
    blr x20                   // still cached despite both writes to the second page
    cmp w0, #51
    b.ne stale

    // One unaligned STR X covers the tail of page 0 and first instruction on
    // page 1. The data-abort address alone cannot describe both subpages.
    sub x22, x24, #4
    movz x9, #0x3344
    movk x9, #0x1122, lsl #16
    movk x9, #(42 << 5), lsl #32
    movk x9, #0x5280, lsl #48
    str x9, [x22]
    sync_code x24, x25
    ldur w9, [x25, #-4]
    movz w10, #0x3344
    movk w10, #0x1122, lsl #16
    cmp w9, w10
    b.ne stale
    blr x25
    cmp w0, #42
    b.ne stale
    blr x20
    cmp w0, #51
    b.ne stale
    adr x21, alias_pass
    mov x22, #(alias_pass_end - alias_pass)
    b finish

ordinary_return:
    ret

hot_loop:
    mov w23, #41
    mov x25, #0               // total ticks, excluding setup and republishing
    movz w10, #0x03c0
    movk w10, #0xd65f, lsl #16
    str w10, [x19, #4]
hot_generation:
    lsl w9, w23, #5
    movk w9, #0x5280, lsl #16
    str w9, [x19]
    sync_code x19, x20
    blr x20                   // warm this generation before timing
    cmp w0, w23
    b.ne stale
    mov w24, #32768
    isb
    mrs x22, cntvct_el0
    cmp w26, #'s'
    b.eq slow_call
fast_call:
    blr x20
    cmp w0, w23
    b.ne stale
    subs w24, w24, #1
    b.ne fast_call
    b measure_end
slow_call:
    adr x30, slow_return
    br x20                    // BR remains native and reaches the NX alias
slow_return:
    cmp w0, w23
    b.ne stale
    subs w24, w24, #1
    b.ne slow_call
measure_end:
    isb
    mrs x9, cntvct_el0
    sub x9, x9, x22
    add x25, x25, x9
    add w23, w23, #1
    cmp w23, #43
    b.ne hot_generation
    mrs x9, cntfrq_el0
    adr x21, clock_result
    stp x9, x25, [x21]
    mov x22, #16
    b finish

map_alias:
    mov x0, #0
    mov x1, #16384
    mov x3, #1                // MAP_SHARED
    mov x4, x21
    mov x5, #0
    mov x8, #222              // mmap
    svc #0
    tbnz x0, #63, bad_setup
    ret

readonly_store:
    str wzr, [x20]
    b stale

unsupported_store:
    stp wzr, wzr, [x19]
    b stale

invalid_rewrite:
    str wzr, [x19]
    sync_code x19, x20
    blr x20
    b stale

threaded:
    adr x9, gate_leaf
    ldp x10, x11, [x9]
    ldr x12, [x9, #16]
    str x10, [x19]
    str x11, [x19, #8]
    str x12, [x19, #16]
    sync_code x19, x20
    // Prime the old entry. The child must enter via the fast veneer, pin it,
    // and remain there while its parent publishes the new version.
    adr x0, parent_entered
    adr x1, open_gate
    blr x20
    cmp w0, #41
    b.ne stale

    movz x0, #0x0f00
    movk x0, #5, lsl #16      // CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM
    adr x1, child_stack_end
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220              // clone
    svc #0
    tbnz x0, #63, bad_setup
    cbz x0, child

    adr x22, entered
1:  ldar w9, [x22]
    cbz w9, 1b
    mov_code w9, 42
    str w9, [x19, #16]
    sync_code x19, x20
    adr x0, parent_entered
    adr x1, open_gate
    blr x20                   // Must run version 42 before letting version 41 return.
    cmp w0, #42
    b.ne stale
    adr x9, child_gate
    mov w10, #1
    stlr w10, [x9]
    adr x22, old_result
2:  ldar w9, [x22]
    cbz w9, 2b
    cmp w9, #41
    b.ne stale

    adr x22, publication
    adr x23, acknowledged
    mov w24, #1
3:  add w25, w24, #100
    lsl w9, w25, #5
    movk w9, #0x5280, lsl #16
    str w9, [x19, #16]
    sync_code x19, x20
    tbnz w24, #0, 4f
    adr x0, parent_entered
    adr x1, open_gate
    blr x20
    cmp w0, w25
    b.ne stale
4:  stlr w24, [x22]
5:  ldar w9, [x23]
    cmp w9, w24
    b.lo 5b
    add w24, w24, #1
    cmp w24, #601
    b.ne 3b
    adr x21, thread_pass
    mov x22, #(thread_pass_end - thread_pass)
    b finish

child:
    adr x0, entered
    adr x1, child_gate
    blr x20
    adr x9, old_result
    stlr w0, [x9]
    adr x22, publication
    adr x23, acknowledged
    mov w24, #1
6:  ldar w9, [x22]
    cmp w9, w24
    b.lo 6b
    adr x0, parent_entered
    adr x1, open_gate
    blr x20
    add w25, w24, #100
    cmp w0, w25
    b.ne stale
    stlr w24, [x23]
    add w24, w24, #1
    cmp w24, #601
    b.ne 6b
    mov x0, #0
    mov x8, #93               // exit this thread
    svc #0
    brk #0

// These exact leaf operations are recognized by the worker's bounded emitter.
// The original guest function stays active at the loop while its successor is
// published at the same guest PC.
gate_leaf:
    mov w2, #1
    stlr w2, [x0]
7:  ldar w2, [x1]
    cbz w2, 7b
    mov w0, #41
    ret

finish:
    mov x0, x19
    mov x1, #16384
    mov x8, #215              // munmap
    svc #0
    cbnz x0, bad_setup
    mov x0, x20
    mov x1, #16384
    mov x8, #215
    svc #0
    cbnz x0, bad_setup
    mov x0, #1
    mov x1, x21
    mov x2, x22
    mov x8, #64              // write
    svc #0
    cmp x0, x22
    b.ne bad_setup
    mov x0, #0
    b exit_group
bad_setup:
    mov x0, #75
    b exit_group
stale:
    mov x0, #77
exit_group:
    mov x8, #94
    svc #0
    brk #0
.size _start, . - _start

.section .rodata
backing_name: .asciz "guest-jit"
alias_pass: .ascii "ELF JIT aliases: 41 -> 42, split store OK\n"
alias_pass_end:
thread_pass: .ascii "ELF JIT threads: in-flight 41, new 42, 600 updates OK\n"
thread_pass_end:

.data
.p2align 2
open_gate: .word 1
.bss
.p2align 4
entered: .zero 4
parent_entered: .zero 4
child_gate: .zero 4
old_result: .zero 4
publication: .zero 4
acknowledged: .zero 4
.p2align 3
clock_result: .zero 16
.p2align 4
child_stack: .zero 16384
child_stack_end:
.section .note.GNU-stack,"",%progbits
