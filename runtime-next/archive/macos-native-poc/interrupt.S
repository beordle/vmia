.text
.globl keep_x18
.p2align 2
keep_x18:
    mov x18, #12345
1:
    subs x0, x0, #1
    b.ne 1b
    mov x0, x18
    ret

.globl dense_x18, dense_reference
dense_x18:
    mov x18, #0
2:
    add x18, x18, #1
    subs x0, x0, #1
    b.ne 2b
    mov x0, x18
    ret

dense_reference:
    mov x9, #0
3:
    add x9, x9, #1
    subs x0, x0, #1
    b.ne 3b
    mov x0, x9
    ret
