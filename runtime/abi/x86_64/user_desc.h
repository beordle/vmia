#ifndef VMIA_ABI_X86_64_USER_DESC_H
#define VMIA_ABI_X86_64_USER_DESC_H

// struct user_desc's bit fields (set_thread_area, get_thread_area, modify_ldt, an IA-32 process's
// CLONE_SETTLS), packed in one word as Linux lays them out. The bits above them are padding, which
// Linux never reads: a C library may leave anything there (bionic's __init_user_desc does).
#include "../../core/linux_errno.h"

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

// A Linux IA-32 TLS descriptor: struct user_desc, its flag bits as above.
typedef struct {
    int32_t entry;
    uint32_t base, limit, flags;
} X86TlsDescriptor;

// Linux's user segments, at RPL 3, and the first of the three TLS entries of a thread's GDT.
enum { X86_USER32_CS = 0x23, X86_USER_DS = 0x2b, X86_USER_CS = 0x33, X86_CPUNODE = 0x7b, X86_TLS_FIRST = 12 };

// What a thread's segment registers name: its three TLS entries (base, limit, flags; flags 0 for
// an empty one), and the selectors in FS and GS with the bases they gave.
typedef struct {
    uint32_t (*entries)[3];
    uint16_t fs, gs;
    uint64_t *fs_base, *gs_base;
} X86ThreadSegments;

// set_thread_area (`set`) and get_thread_area, without guest memory: the caller copied the
// descriptor in and copies it out. Entry -1 allocates a free entry, whose number set_thread_area
// writes back to desc->entry. 0, -EINVAL or -ESRCH.
static inline int64_t x86_user_desc_tls_area(const X86ThreadSegments *thread, int set, X86TlsDescriptor *desc) {
    int64_t slot = desc->entry - (int64_t)X86_TLS_FIRST;
    if (!set) {
        if (slot < 0 || slot >= 3) return -LINUX_EINVAL;
        const uint32_t *entry = thread->entries[slot];
        *desc = (X86TlsDescriptor){.entry = desc->entry, .base = entry[0], .limit = entry[1],
                                   .flags = entry[2] ? entry[2] : X86_DESC_READ_EXEC_ONLY | X86_DESC_SEG_NOT_PRESENT};
        return 0;
    }
    if (desc->entry == -1) {
        for (slot = 0; slot < 3 && thread->entries[slot][2]; ++slot) {}
        if (slot == 3) return -LINUX_ESRCH;
    }
    int empty = x86_user_desc_empty(desc->base, desc->limit, desc->flags);
    if (slot < 0 || slot >= 3 || !x86_user_desc_tls_okay(desc->base, desc->limit, desc->flags)) return -LINUX_EINVAL;
    desc->entry = X86_TLS_FIRST + (int32_t)slot;
    uint32_t *entry = thread->entries[slot];
    entry[0] = desc->base, entry[1] = desc->limit;
    // The fields alone (get_thread_area gives back no padding), and 0 for an empty entry.
    entry[2] = empty ? 0 : desc->flags & X86_DESC_FIELDS;
    // As Linux's set_tls_desc and its reload of the segments: an FS or GS that names the entry
    // takes its new base now (a clone child's GS, which CLONE_SETTLS gives its own descriptor).
    uint64_t base = empty ? 0 : desc->base;
    if (!(thread->fs & 4u) && thread->fs >> 3 == desc->entry) *thread->fs_base = base;
    if (!(thread->gs & 4u) && thread->gs >> 3 == desc->entry) *thread->gs_base = base;
    return 0;
}

// The base of the segment `selector` names, a null one's 0; one of the local table (bit 2) is the
// caller's to look up. -1 when there is no such segment.
static inline int x86_user_desc_base(const uint32_t (*entries)[3], uint16_t selector, uint64_t *base) {
    *base = 0;
    if (!(selector & 0xfffcu)) return 0;
    switch (selector | 3u) { // any RPL: the segments' DPL is 3
    case X86_USER32_CS: case X86_USER_DS: case X86_USER_CS: case X86_CPUNODE: return 0;
    default: break;
    }
    unsigned slot = (unsigned)(selector >> 3) - X86_TLS_FIRST;
    if ((selector & 4u) || slot >= 3 || !entries[slot][2]) return -1;
    *base = entries[slot][0];
    return 0;
}

#endif
