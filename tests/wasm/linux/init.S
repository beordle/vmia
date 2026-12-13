// Static Linux AArch64 PID 1. Every assertion failure traps in the test host.
.global _start
_start:
    ldr x9, [sp]
    cbz x9, fail
    mov x8, #172             // getpid
    svc #0
    cmp x0, #1
    b.ne fail

    // Two private pages with equal low 32 bits, one in a sparse high band.
    mov x19, #0x20000000
    mov x20, #0x400000000000
    add x20, x20, x19
    mov x0, x19
    bl map_page
    cmp x0, x19
    b.ne fail
    mov x0, x20
    bl map_page
    cmp x0, x20
    b.ne fail
    mov x0, #0x800000000000
    bl map_page
    cmp x0, #0
    b.ge fail
    mov w9, #41
    str w9, [x19]
    mov w9, #42
    str w9, [x20]

    // Force a kernel round trip before checking guest writes.
    mov x8, #172
    svc #0
    ldr w9, [x19]
    cmp w9, #41
    b.ne fail
    ldr w9, [x20]
    cmp w9, #42
    b.ne fail
    sub sp, sp, #32
    mov x0, sp
    mov x1, #0
    mov x8, #59              // pipe2
    svc #0
    cbnz x0, fail
    mov x0, #17              // clone(SIGCHLD, NULL, ...)
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x8, #220
    svc #0
    cbz x0, child
    cmp x0, #0
    b.lt fail
    mov x21, x0
    ldr w0, [sp]
    add x1, sp, #8
    mov x2, #4
    mov x8, #63              // read child's value
    svc #0
    cmp x0, #4
    b.ne fail
    ldr w9, [sp, #8]
    cmp w9, #99
    b.ne fail
    mov x0, x21
    add x1, sp, #16
    mov x2, #0
    mov x3, #0
    mov x8, #260             // wait4
    svc #0
    cmp x0, x21
    b.ne fail
    ldr w9, [sp, #16]
    cbnz w9, fail
    ldr w9, [x20]            // parent still owns the original contents
    cmp w9, #42
    b.ne fail

    mov x0, #1
    adr x1, msg
    mov x2, #len
    mov x8, #64
    svc #0
    cmp x0, x2
    b.ne fail
    ldr w0, =0xfee1dead
    ldr w1, =0x28121969
    ldr w2, =0x4321fedc
    mov x3, #0
    mov x8, #142             // reboot(POWER_OFF)
    svc #0
fail:
    brk #1
child:
    mov w9, #99
    str w9, [x20]            // first store must fault for COW
    ldr w0, [sp, #4]
    mov x1, x20
    mov x2, #4
    mov x8, #64
    svc #0
    cmp x0, #4
    b.ne fail
    mov x0, #0
    mov x8, #93              // exit
    svc #0
    b fail
map_page:
    mov x1, #4096
    mov x2, #3
    mov x3, #0x32            // MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE
    mov x4, #-1
    mov x5, #0
    mov x8, #222
    svc #0
    ret
msg:
    .ascii "VMIA EL0 PID 1 OK: 47-bit mmap, fork COW, pipe, wait4\n"
.set len, . - msg
