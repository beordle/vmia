.text
#ifdef __APPLE__
.globl _main
_main:
    cmp x0, #3
    b.eq probe_fd
    cmp x0, #2
    b.ne bad_args
    ldr x0, [x1, #8]
#else
.globl _start
_start:
    ldr x0, [sp]
    cmp x0, #3
    b.eq probe_fd
    cmp x0, #2
    b.ne bad_args
    ldr x0, [sp, #16]
#endif

    // Raw Darwin open of a marker created by the test.
    mov x16, #5
    mov x1, #0
    mov x2, #0
    svc #0x80
    b.cc allowed
    cmp x0, #1
    b.eq denied
    cmp x0, #13
    b.eq denied
    b unexpected

probe_fd:
    // Read the descriptor assigned by the test using each binary's own ABI.
    sub sp, sp, #16
    mov x0, #9
    mov x1, sp
    mov x2, #1
#ifdef __APPLE__
    mov x16, #3
    svc #0x80
    add sp, sp, #16
    b.cc native_read
    cmp x0, #9
    b.eq denied
    b unexpected
native_read:
    cmp x0, #1
    b.eq allowed
#else
    mov x8, #63
    svc #0
    add sp, sp, #16
    cmn x0, #9  // -EBADF
    b.eq denied
#endif
    b unexpected

allowed:
    mov x0, #0
    b finish
denied:
    mov x0, #77
    b finish
unexpected:
    mov x0, #78
    b finish
bad_args:
    mov x0, #79
finish:
#ifdef __APPLE__
    ret
#else
    mov x8, #93
    svc #0
    brk #0
#endif
