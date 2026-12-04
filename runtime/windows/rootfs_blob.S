.section .vmia,"dr"
.p2align 3
.globl vmia_rootfs_begin
.globl vmia_rootfs_end
vmia_rootfs_begin:
    .incbin "alpine-rootfs.bin"
vmia_rootfs_end:
