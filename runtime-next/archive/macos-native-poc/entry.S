.text
.globl _enter_elf
.p2align 2
_enter_elf:
    mov sp, x0
    mov x0, xzr
    br x1

.globl _host_open_probe, _host_open_probe_end
.p2align 2
_host_open_probe:
    mov x16, #5
    mov x1, #0
    mov x2, #0
    svc #0x80
    b.cc 1f
    neg x0, x0
1:
    ret
_host_open_probe_end:
