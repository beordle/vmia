// A fixed-address Linux ELF exercises the separately backed image pages.
.text
.globl _start
_start:
    mov x0, #1
    adr x1, message
    mov x2, #message_size
    mov x8, #64  // write
    svc #0
    cmp x0, x2
    cset x0, ne
    mov x8, #94  // exit_group
    svc #0

.section .rodata
message:
    .ascii "fixed ELF via HV\n"
.equ message_size, . - message
