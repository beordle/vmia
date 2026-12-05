.section .rodata
message:
    .ascii "static entry ok\n"
.equ message_size, . - message

.text
.globl _start
_start:
    ldr x0, [sp]
    cmp x0, #2
    b.ne bad_arguments
    ldr x0, [sp, #16]
    ldrb w1, [x0]
    cmp w1, #'o'
    b.ne bad_arguments
    ldrb w1, [x0, #1]
    cmp w1, #'k'
    b.ne bad_arguments
    ldrb w1, [x0, #2]
    cbnz w1, bad_arguments

    // Walk past argv and envp; AT_ENTRY and AT_PAGESZ are required.
    add x3, sp, #32
1:
    ldr x4, [x3], #8
    cbnz x4, 1b
    mov x5, #0
2:
    ldp x7, x4, [x3], #16
    cbz x7, bad_auxv
    cmp x7, #6
    b.ne 3f
    cmp x4, #4096
    b.eq 4f
    cmp x4, #16384
    b.ne bad_auxv
4:
    orr x5, x5, #1
    b 5f
3:
    cmp x7, #9
    b.ne 5f
    adr x6, _start
    cmp x4, x6
    b.ne bad_auxv
    orr x5, x5, #2
5:
    cmp x5, #3
    b.eq 6f
    b 2b
6:
    adrp x1, zero_word
    ldr x1, [x1, :lo12:zero_word]
    cbnz x1, bad_bss

    mov x0, #1
    mov x1, #0
    mov x2, #1
    mov x8, #64
    svc #0
    cmn x0, #14
    b.ne bad_syscall

    mov x8, #65535
    svc #0
    cmn x0, #38
    b.ne bad_syscall

    // glibc reserves an ELF mapping with MAP_DENYWRITE, even for anonymous PROT_NONE.
    // Both legacy ELF mapping flags are ignored by Linux.
    mov x0, #0
    mov x1, #16384
    mov x2, #0
    mov x3, #0x1822  // MAP_EXECUTABLE | MAP_DENYWRITE | MAP_ANONYMOUS | MAP_PRIVATE
    mov x4, #-1
    mov x5, #0
    mov x8, #222  // mmap
    svc #0
    tbnz x0, #63, bad_syscall
    mov x1, #16384
    mov x8, #215  // munmap
    svc #0
    cbnz x0, bad_syscall

    // glibc implements fork with SIGCHLD and both child TID flags.
    sub sp, sp, #16
    str wzr, [sp]
    mov x0, #17
    movk x0, #0x120, lsl #16  // CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, sp
    mov x8, #220  // clone
    svc #0
    tbnz x0, #63, bad_syscall
    cbz x0, fork_child
    mov x19, x0
    add x1, sp, #4
    mov x2, #0
    mov x3, #0
    mov x8, #260  // wait4
    svc #0
    cmp x0, x19
    b.ne bad_syscall
    ldp w1, w2, [sp]
    orr w1, w1, w2  // The TID store is private to the child and its exit status must be zero.
    cbnz w1, bad_syscall
    add sp, sp, #16

    mov x0, #1
    adr x1, message
    mov x2, #message_size
    mov x8, #64  // Linux AArch64 write
    svc #0
    mov x2, #message_size
    cmp x0, x2
    b.ne bad_write
    mov x0, #23
    b exit

fork_child:
    mov x8, #178  // gettid
    svc #0
    ldr w1, [sp]
    cmp w1, w0
    b.ne bad_syscall
    mov x0, #0
    b exit

bad_arguments:
    mov x0, #71
    b exit
bad_bss:
    mov x0, #72
    b exit
bad_write:
    mov x0, #73
    b exit
bad_auxv:
    mov x0, #74
    b exit
bad_syscall:
    mov x0, #75
exit:
    mov x8, #93  // Linux AArch64 exit
    svc #0
    brk #0

.bss
.balign 8
zero_word:
    .skip 8
