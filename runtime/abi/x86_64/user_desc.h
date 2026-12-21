#ifndef VMIA_ABI_X86_64_USER_DESC_H
#define VMIA_ABI_X86_64_USER_DESC_H

// struct user_desc's bit fields (set_thread_area, get_thread_area, modify_ldt, an IA-32 process's
// CLONE_SETTLS), packed in one word as Linux lays them out. The bits above them are padding, which
// Linux never reads: a C library may leave anything there (bionic's __init_user_desc does).
#include <stdint.h>

enum {
    X86_DESC_SEG_32BIT = 1,
    X86_DESC_CONTENTS = 6, // two bits: 0 data, 1 data expanding down, 2 code, 3 non-conforming code
    X86_DESC_READ_EXEC_ONLY = 8,
    X86_DESC_LIMIT_IN_PAGES = 16,
    X86_DESC_SEG_NOT_PRESENT = 32,
    X86_DESC_USEABLE = 64,
    X86_DESC_LM = 128, // x86-64's
    X86_DESC_FIELDS = 0xff,
};

// Linux's LDT_empty or LDT_zero: a descriptor that clears its entry.
static inline int x86_user_desc_empty(uint32_t base, uint32_t limit, uint32_t flags) {
    if (base || limit) return 0;
    return (flags & (X86_DESC_FIELDS & ~X86_DESC_LM)) == 0 ||
           (flags & X86_DESC_FIELDS) == (X86_DESC_READ_EXEC_ONLY | X86_DESC_SEG_NOT_PRESENT);
}

// Linux's tls_desc_okay: what a TLS entry of the GDT may hold, a 32-bit data segment that is
// present, or nothing.
static inline int x86_user_desc_tls_okay(uint32_t base, uint32_t limit, uint32_t flags) {
    if (x86_user_desc_empty(base, limit, flags)) return 1;
    return (flags & X86_DESC_SEG_32BIT) && ((flags & X86_DESC_CONTENTS) >> 1) <= 1 &&
           !(flags & X86_DESC_SEG_NOT_PRESENT);
}

#endif
