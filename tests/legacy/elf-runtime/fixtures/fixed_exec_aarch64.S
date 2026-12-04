.section .rodata
message:
    .ascii "fixed ELF kept its guest addresses\n"
.set bytes, . - message

.data
.balign 16384
absolute_pointer:
    .quad message
scratch:
    .zero 16384 - (. - absolute_pointer)

.text
.global _start
_start:
    // Keep an ELF-defined absolute address in guest data.
    adrp x19, absolute_pointer
    add x19, x19, :lo12:absolute_pointer
    ldr x20, [x19]
    mov x18, #0x42

    ldr x0, [sp]
    cmp x0, #2
    b.ne check_stack
    ldr x1, [sp, #16]
    ldrb w0, [x1]
    cmp w0, #'r'
    b.eq raw_svc
    cmp w0, #'p'
    b.eq protection
    cmp w0, #'b'
    cset w23, eq
    b.eq data_stores
    cmp w0, #'n'
    cset w25, eq
    b.eq data_stores
    cmp w0, #'s'
    b.eq data_stores
    cmp w0, #'t'
    b.eq thread_budget
    cmp w0, #'h'
    b.eq trace_adaptive
    cmp w0, #'a'
    b.eq trace_balanced
    cmp w0, #'x'
    cset w25, eq
    b.eq cross_page_dispatch
    cmp w0, #'l'
    b.eq cross_page_dispatch
    cmp w0, #'g'
    b.eq pair_access
    cmp w0, #'j'
    b.eq pair_access
    cmp w0, #'k'
    b.eq pair_access
    cmp w0, #'v'
    b.eq pair_access

check_stack:
    // Skip argv and envp to find AT_ENTRY. ET_EXEC exposes the original entry.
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

    // A host read writes into a low guest data address. The guest then reads it.
    mov x0, #0
    add x1, x19, #8
    mov x2, #1
    mov x8, #63
    svc #0
    cmp x0, #1
    b.ne fail
    ldrb w0, [x19, #8]
    cmp w0, #'Z'
    b.ne fail
    cmp x18, #0x42
    b.ne fail
    mov x0, #1
    mov x1, x20
    mov x2, #bytes
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne fail
    mov x0, #0
    b done

protection:
    // Report the PC that the worker must restore for the failing store.
    adr x9, protected_store_body
    str x9, [sp, #-16]!
    mov x0, #1
    mov x1, sp
    mov x2, #8
    mov x8, #64
    svc #0
    add sp, sp, #16
    cmp x0, #8
    b.ne fail

    // Warm a forward link whose target later faults at its first instruction.
    mov x0, x19
    mov x1, x20
    bl protected_store
    mov x0, x19
    mov x1, x20
    bl protected_store
    mov x0, x19
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
    mov x0, x19
    mov x1, xzr
    bl protected_store
    b fail

data_stores:
    mov x0, #0
    mov x1, #32768
    mov x2, #3
    mov x3, #0x22       // MAP_PRIVATE | MAP_ANONYMOUS
    mov x4, #-1
    mov x5, #0
    mov x8, #222        // mmap
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    add x21, x19, #4, lsl #12

    // A single 64-bit write crossing the boundary must use both pages.
    sub x0, x21, #4
    movz x1, #0x3344
    movk x1, #0x1122, lsl #16
    movk x1, #0x7788, lsl #32
    movk x1, #0x5566, lsl #48
    bl store_and_read
    cmp x0, x1
    b.ne fail
    sub x0, x21, #4
    mvn x1, x1
    bl store_and_read
    ldur w9, [x21, #-4]
    cmp w9, w1
    b.ne fail
    ldr w9, [x21]
    lsr x10, x1, #32
    cmp w9, w10
    b.ne fail
    cbnz w23, boundary_protection

    // Warm the store on RW data, then publish the page as RWX.
    movz x22, #0x0520   // mov w0, #41
    movk x22, #0x5280, lsl #16
    movk x22, #0x03c0, lsl #32
    movk x22, #0xd65f, lsl #48   // ret
    movz x26, #2        // b .+8
    movk x26, #0x1400, lsl #16
    movk x26, #0x201f, lsl #32
    movk x26, #0xd503, lsl #48   // nop
    mov x0, x19
    mov x1, x26
    bl store_and_read
    add x0, x19, #8
    mov x1, x22
    bl store_and_read
    mov x0, x21
    add x1, x22, #96   // mov w0, #44
    bl store_and_read
    mov x0, x19
    mov x1, #32768
    mov x2, #7
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail
    bl sync_code
    mov x0, x21
    bl sync_code_at

    // Exercise both targets from one guest branch after fetching each page.
    mov w24, #128
1:
    mov x16, x19
    bl call_code
    cmp w0, #41
    b.ne fail
    mov x16, x21
    bl call_code
    cmp w0, #44
    b.ne fail
    subs w24, w24, #1
    b.ne 1b

    // Reuse the hot store with RWX permissions and execute the new code.
    add x0, x19, #8
    add x1, x22, #32    // mov w0, #42
    bl store_and_read
    bl sync_code
    mov x16, x19
    bl call_code
    cmp w0, #42
    b.ne fail

    // Replace the code with anonymous data and write through the same store.
    mov x0, x19
    mov x1, #16384
    mov x2, #3
    mov x3, #0x32       // MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    cmp x0, x19
    b.ne fail
    cbnz w25, call_noexec
    ldr x9, [x19]
    cbnz x9, fail
    mov x1, #0xbeef
    bl store_and_read
    cmp x0, x1
    b.ne fail

    // Republish at the same VA, then reuse the original indirect branch.
    mov x0, x19
    mov x1, x26
    bl store_and_read
    add x0, x19, #8
    add x1, x22, #64   // mov w0, #43
    bl store_and_read
    mov x0, x19
    mov x1, #16384
    mov x2, #7
    mov x8, #226
    svc #0
    cbnz x0, fail
    bl sync_code
    mov x16, x19
    bl call_code
    cmp w0, #43
    b.ne fail
    mov x0, #0
    b done

call_noexec:
    mov x16, x19
    bl call_code
    b fail

call_code:
    br x16

boundary_protection:
    // The same cross-page store must fault if its second page becomes read-only.
    mov x0, x21
    mov x1, #16384
    mov x2, #1
    mov x8, #226
    svc #0
    cbnz x0, fail
    sub x0, x21, #4
    mov x1, xzr
    bl store_and_read
    b fail

store_and_read:
    str x1, [x0]
    ldr x0, [x0]
    ret

    .p2align 8
protected_store:
    b protected_store_body
protected_store_body:
    str x1, [x0]
    ldr x0, [x0]
    ret

sync_code:
    mov x0, x19
    // Publish both the forward branch and its target.
    dc cvau, x0
    add x0, x0, #8
    dc cvau, x0
    dsb ish
    ic ivau, x0
    sub x0, x0, #8
    ic ivau, x0
    dsb ish
    isb
    ret
sync_code_at:
    dc cvau, x0
    dsb ish
    ic ivau, x0
    dsb ish
    isb
    ret

thread_budget:
    // Neither thread can finish until the other runs. Apart from clone and
    // exit, the handshake stays in guest code and requires block slicing.
    add x21, x19, #16
    add x1, x19, #4, lsl #12
    movz w0, #0x0f00
    movk w0, #1, lsl #16   // CLONE_THREAD | VM | FS | FILES | SIGHAND
    mov x8, #220           // clone
    svc #0
    tbnz x0, #63, budget_fail
    cbz x0, thread_child

    mov w11, #1
    bl wait_for_phase
    // The child stays live while this loop crosses several slice boundaries.
    mov w12, #0
    mov w13, #8193
    b budget_count_loop
    .p2align 8
budget_count_loop:
    add w12, w12, #1
    b budget_count_next
budget_count_next:
    subs w13, w13, #1
    b.ne budget_count_loop
    mov w13, #8193
    cmp w12, w13
    b.ne budget_fail
    mov w9, #2
    stlr w9, [x21]
    mov w11, #3
    bl wait_for_phase
    cmp x18, #0x42
    b.ne budget_fail
    mov x0, #0
    b done

thread_child:
    mov x18, #0x79
    mov w9, #1
    stlr w9, [x21]
    mov w11, #2
    bl wait_for_phase
    cmp x18, #0x79
    b.ne budget_fail
    mov w9, #3
    stlr w9, [x21]
    mov x0, #0
    b done

wait_for_phase:
    mov w10, #0x2000000
1:
    ldar w9, [x21]
    cmp w9, w11
    b.eq 2f
    subs w10, w10, #1
    b.ne 1b
    b budget_fail
2:
    ret

budget_fail:
    mov x0, #125
    mov x8, #94
    svc #0

trace_adaptive:
    // A single branch must promote, retire, then learn the opposite edge.
    adr x20, trace_branch
    mov w22, #0
    mov w23, #29
    bl trace_calls
    mov w22, #1
    mov w23, #11
    bl trace_calls

    // Repeat on an RWX copy. Keep the branch bytes unchanged while editing
    // the taken path so a predictor hint survives but its code does not.
    mov x0, #0
    mov x1, #16384
    mov x2, #7
    mov x3, #0x22
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    tbnz x0, #63, fail
    mov x20, x0
    adr x9, trace_branch
    ldp x10, x11, [x9]
    stp x10, x11, [x20]
    ldr x10, [x9, #16]
    str x10, [x20, #16]
    mov x0, x20
    bl sync_code_at
    add x0, x20, #16
    bl sync_code_at
    mov w22, #0
    mov w23, #29
    bl trace_calls
    movz w9, #0x03e0    // mov w0, #31
    movk w9, #0x5280, lsl #16
    str w9, [x20, #16]
    add x0, x20, #16
    bl sync_code_at
    mov w23, #31
    bl trace_calls
    // Flip B.EQ to B.NE. The site now has a different branch key.
    ldr w9, [x20, #4]
    eor w9, w9, #1
    str w9, [x20, #4]
    add x0, x20, #4
    bl sync_code_at
    mov w23, #11
    bl trace_calls
    mov x0, #0
    b done

trace_calls:
    mov x24, x30
    mov w21, #64
1:
    mov w0, w22
    blr x20
    cmp w0, w23
    b.ne fail
    subs w21, w21, #1
    b.ne 1b
    ret x24

trace_balanced:
    // Warm both exits evenly. The predictor should stop training.
    adr x20, trace_branch
    mov w21, #128
    mov w22, #11
    mov w23, #29
1:
    and w0, w21, #1
    cmp w0, #0
    csel w24, w23, w22, eq
    blr x20
    cmp w0, w24
    b.ne fail
    subs w21, w21, #1
    b.ne 1b
    mov x0, #0
    b done

    .p2align 8
trace_branch:
    cmp w0, #0
    b.eq 1f
    mov w0, #11
    ret
1:
    mov w0, #29
    ret

raw_svc:
    // Darwin's raw syscall immediate has no host entry in this backend.
    mov x16, #20
    svc #0x80

cross_page_dispatch:
    // Give the destination a separate region before warming the branch.
    adr x19, cross_page_target
    mov x0, x19
    mov x1, #16384
    mov x2, #5
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail

    mov w24, #128
1:
    bl cross_page_branch
    cmp w0, #41
    b.ne fail
    subs w24, w24, #1
    b.ne 1b

    // Make the destination writable and revoke execute permission.
    mov x0, x19
    mov x1, #16384
    mov x2, #3
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail

    movz x9, #0x0540   // mov w0, #42
    movk x9, #0x5280, lsl #16
    movk x9, #0x03c0, lsl #32
    movk x9, #0xd65f, lsl #48   // ret
    str x9, [x19]
    cbnz w25, try_cross_page_rw
    mov x0, x19
    mov x1, #16384
    mov x2, #5
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail
    mov x0, x19
    bl sync_code_at
    bl cross_page_branch
    cmp w0, #42
    b.ne fail
    mov x0, #0
    b done

try_cross_page_rw:
    bl cross_page_branch
    b fail

cross_page_branch:
    b cross_page_target

pair_access:
    mov w27, w0
    mov x0, #0
    mov x1, #32768
    mov x2, #3
    mov x3, #0x22       // MAP_PRIVATE | MAP_ANONYMOUS
    mov x4, #-1
    mov x5, #0
    mov x8, #222        // mmap
    svc #0
    tbnz x0, #63, fail
    mov x19, x0
    cmp w27, #'v'
    b.eq pair_rwx

    mov x23, #0x1234
    mov x24, #0xabcd
    add x9, x19, #24
    add x10, x19, #8
    stp x23, x24, [x9, #-16]!
    cmp x9, x10
    b.ne fail
    ldp x11, x12, [x9], #16
    sub x13, x9, #16
    cmp x13, x10
    b.ne fail
    cmp x11, x23
    b.ne fail
    cmp x12, x24
    b.ne fail

    ldp x10, x12, [x10]  // The address may alias a destination without writeback.
    cmp x10, x23
    b.ne fail
    cmp x12, x24
    b.ne fail
    stp xzr, xzr, [x19]
    ldp x10, x12, [x19]
    orr x10, x10, x12
    cbnz x10, fail

    // After a cold miss, the same pair sites should use their cached page.
    add x0, x19, #8
    mov x1, x23
    mov x2, x24
    mov w28, #64
1:
    bl pair_store
    bl pair_load
    cmp x1, x23
    b.ne fail
    cmp x2, x24
    b.ne fail
    subs w28, w28, #1
    b.ne 1b

    // An unaligned pair stays legal on normal RAM.
    add x0, x19, #3
    mov x1, x23
    mov x2, x24
    bl pair_store
    bl pair_load
    cmp x1, x23
    b.ne fail
    cmp x2, x24
    b.ne fail

    // Warm the exact cross-page pair sites before changing page permissions.
    add x21, x19, #4, lsl #12
    sub x22, x21, #8
    mov x0, x22
    mov x1, x23
    mov x2, x24
    bl pair_store
    bl pair_load
    cmp x1, x23
    b.ne fail
    cmp x2, x24
    b.ne fail

    cmp w27, #'g'
    b.eq pair_success
    adr x9, pair_load
    adr x10, pair_store
    cmp w27, #'k'
    csel x9, x10, x9, eq
    cset x2, eq         // PROT_READ for a store fault, PROT_NONE for a load fault.
    mov x0, x21
    mov x1, #16384
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail

    // The runtime diagnostic must identify the pair instruction and its second address.
    stp x9, x21, [sp, #-16]!
    mov x0, #1
    mov x1, sp
    mov x2, #16
    mov x8, #64         // write
    svc #0
    add sp, sp, #16
    cmp x0, #16
    b.ne fail
    mov x0, x22
    cmp w27, #'k'
    b.eq pair_store_fault
    bl pair_load
    b fail

pair_store_fault:
    mov x1, x24
    mov x2, x23
    bl pair_store
    b fail

pair_store:
    stp x1, x2, [x0]
    ret

pair_load:
    ldp x1, x2, [x0]
    ret

pair_rwx:
    movz x23, #0x0520   // mov w0, #41
    movk x23, #0x5280, lsl #16
    movk x23, #0x03c0, lsl #32
    movk x23, #0xd65f, lsl #48   // ret
    add x24, x23, #32   // mov w0, #42
    mov x0, x19
    mov x1, x23
    mov x2, x24
    bl pair_store
    mov x1, #16384
    mov x2, #7
    mov x8, #226        // mprotect
    svc #0
    cbnz x0, fail
    bl sync_code
    blr x19
    cmp w0, #41
    b.ne fail
    add x25, x19, #8
    blr x25
    cmp w0, #42
    b.ne fail

    // Use the same STP site on executable RAM and update both cached entries.
    mov x0, x19
    add x1, x23, #64    // mov w0, #43
    add x2, x24, #64    // mov w0, #44
    bl pair_store
    bl sync_code
    blr x19
    cmp w0, #43
    b.ne fail
    blr x25
    cmp w0, #44
    b.ne fail

pair_success:
    mov x0, #0
    b done

fail:
    mov x0, #1
done:
    mov x8, #93
    svc #0

    .balign 16384
cross_page_target:
    mov w0, #41
    ret
    .space 16384 - (. - cross_page_target) // Back all four 4 KiB pages on Linux.
