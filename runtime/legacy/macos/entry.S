#include "code_dispatch.h"
#include "jit_dispatch.h"
#include "syscall_entry.h"

.text
.globl _enter_guest
.p2align 2
_enter_guest:
    mov sp, x0
    mov x0, xzr
    br x1

.p2align 3
.globl _guest_syscall_veneer, _guest_syscall_veneer_end
_guest_syscall_veneer:
    stp x16, x17, [sp, #-16]!
    adr x16, Sslow
    ldr x17, Sliteral
    br x17
Sslow:
    ldp x16, x17, [sp], #16
    brk #SYSCALL_TRAP_IMMEDIATE
    nop                         // patched branch to the original continuation
Sfast:
    ldp x16, x17, [sp], #16
    nop                         // patched branch to the original continuation
    nop
Sliteral:
    .quad 0
_guest_syscall_veneer_end:

.p2align 2
.globl _guest_syscall_fast
_guest_syscall_fast:
    sub x17, x8, #172           // getpid
    cbz x17, Spid
    sub x17, x8, #174           // getuid, geteuid, getgid, getegid
    lsr x17, x17, #2
    cbnz x17, Sfallback
    mov x0, #1000
    b Ssuccess
Spid:
    adrp x17, _guest_syscall_pid@PAGE
    ldr w0, [x17, _guest_syscall_pid@PAGEOFF]
Ssuccess:
    add x16, x16, #12          // distance from Sslow to Sfast
Sfallback:
    br x16

// A rewritten BLR becomes BL to its register's veneer. The original LR is
// already correct. A fallback restores the live registers and branches via
// the exact original register, including ordinary non-JIT calls.
.p2align 3
.globl _guest_jit_veneers
.globl _guest_jit_veneers_end
_guest_jit_veneers:
.macro jit_veneer reg
    stp x16, x17, [sp, #-32]!
    stp x14, x15, [sp, #16]
    mov x16, x\reg
    adr x17, 1f
    ldr x15, 2f
    br x15
1:  ldp x14, x15, [sp, #16]
    ldp x16, x17, [sp], #32
    .if \reg == 30
        ret
    .else
        br x\reg
    .endif
    nop
2:  .quad 0
.endm
.irp reg,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29
    jit_veneer \reg
.endr
_guest_jit_veneers_end:

.globl _guest_code_lr_veneer
_guest_code_lr_veneer:
    jit_veneer 30

.p2align 2
.globl _guest_jit_dispatch
_guest_jit_dispatch:
    adrp x15, _guest_jit_fast@PAGE
    add x15, x15, _guest_jit_fast@PAGEOFF
    ldar x14, [x15, #JIT_DISPATCH_RX]
    cbz x14, Lfallback
    sub x14, x16, x14
    lsr x14, x14, #JIT_GROUP_SHIFT
    cbnz x14, Lfallback

    stp x9, x10, [sp, #-64]!
    stp x11, x12, [sp, #16]
    stp x13, x30, [sp, #32]
    mrs x9, nzcv
    str x9, [sp, #48]
    add x12, x15, #JIT_DISPATCH_LOCK
    mov w13, #1
Llock:
    ldaxr w9, [x12]
    cbnz w9, Lcontended
    stxr w10, w13, [x12]
    cbnz w10, Llock

    // Recheck the mapping under the lock and pin the version before letting
    // an invalidator remove its published entry.
    ldr x14, [x15, #JIT_DISPATCH_RX]
    cbz x14, Lmiss
    sub x14, x16, x14
    lsr x9, x14, #JIT_GROUP_SHIFT
    cbnz x9, Lmiss
    tst x14, #(1 << JIT_SUBPAGE_SHIFT) - 1
    b.ne Lmiss
    lsr x9, x14, #JIT_SUBPAGE_SHIFT
    add x10, x15, #JIT_DISPATCH_ENTRIES
    ldr x11, [x10, x9, lsl #3]
    cbz x11, Lmiss
    ldr w9, [x11, #JIT_VERSION_GATED]
    cbz w9, Lpin_setup

    // The gated leaf can access two aligned words in the pinned static data
    // range. The slow path handles inputs outside this fast validation range.
    orr x9, x0, x1
    tst x9, #3
    b.ne Lmiss
    ldp x9, x10, [x15, #JIT_DISPATCH_GATE_START]
    cmp x0, x9
    b.lo Lmiss
    cmp x1, x9
    b.lo Lmiss
    cmp x0, x10
    b.hs Lmiss
    cmp x1, x10
    b.hs Lmiss
Lpin_setup:
    add x9, x11, #JIT_VERSION_USERS
Lpin:
    ldxr w10, [x9]
    add w10, w10, #1
    stxr w13, w10, [x9]
    cbnz w13, Lpin
    str x9, [sp, #56]
    ldr x16, [x11, #JIT_VERSION_ENTRY]
    stlr wzr, [x12]
    ldr x9, [sp, #48]
    msr nzcv, x9
    // Pair the publisher's cache maintenance with a context synchronization
    // event on the core that will run this version, including recycled slots.
    isb
    blr x16

    ldr x9, [sp, #56]
Lunpin:
    ldxr w10, [x9]
    sub w10, w10, #1
    stlxr w11, w10, [x9]
    cbnz w11, Lunpin
    ldp x13, x30, [sp, #32]
    ldp x11, x12, [sp, #16]
    ldp x9, x10, [sp], #64
    ldp x14, x15, [sp, #16]
    ldp x16, x17, [sp], #32
    ret

Lcontended:
    clrex
    yield
    b Llock
Lmiss:
    stlr wzr, [x12]
    ldr x9, [sp, #48]
    msr nzcv, x9
    ldp x13, x30, [sp, #32]
    ldp x11, x12, [sp, #16]
    ldp x9, x10, [sp], #64
Lfallback:
    br x17

// x16 is the logical target and x17 is the original-register fallback.
// The shared veneer has saved x14-x17 and already set the guest link register.
.p2align 2
.globl _guest_code_dispatch
_guest_code_dispatch:
    tbnz x16, #0, Cmiss
    tbnz x16, #1, Cmiss
    adrp x15, _guest_code_entries@PAGE
    add x15, x15, _guest_code_entries@PAGEOFF
    ubfx x14, x16, #CODE_PAGE_SHIFT, #CODE_TABLE_BITS
    add x15, x15, x14, lsl #3
    ldar x15, [x15]
    cbz x15, Cmiss
    ldr x14, [x15]
    eor x14, x14, x16
    lsr x14, x14, #CODE_PAGE_SHIFT
    cbnz x14, Cmiss
    ldr x15, [x15, #CODE_DESCRIPTOR_GATE]
    and x14, x16, #(1 << CODE_PAGE_SHIFT) - 1
    add x15, x15, x14, lsl #2
    isb
    br x15
Cmiss:
    br x17

.globl _guest_code_gate_restore
_guest_code_gate_restore:
    ldp x14, x15, [sp, #16]
    ldp x16, x17, [sp], #32
