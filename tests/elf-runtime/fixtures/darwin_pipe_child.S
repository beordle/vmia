.text
.p2align 2
.globl _start
_start:
    mov x0, #9
    adr x1, message
    mov x2, #24
    mov x16, #4
    svc #0x80
    b.cs fail
    cmp x0, #24
    b.ne fail
    mov x0, #0
    b exit
fail:
    mov x0, #1
exit:
    mov x16, #1
    svc #0x80
    brk #0
message:
    .ascii "Darwin child wrote this\n"
