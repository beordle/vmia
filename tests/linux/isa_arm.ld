/* isa_arm.c as one position-independent blob: its table first (isa_arm.h). */
SECTIONS {
    . = 0;
    .blob : { KEEP(*(.head)) *(.text .text.*) *(.rodata .rodata.*) *(.data .data.*) *(.bss .bss.* COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) *(.dynamic) *(.dynsym) *(.dynstr) *(.hash) *(.gnu*) *(.rela*) *(.interp) }
}
