#ifndef ELF_RUNTIME_ARCH_CODE_SPACE_H
#define ELF_RUNTIME_ARCH_CODE_SPACE_H

// The part of a bank of translated code one thread translates into, so that threads translate at
// once without waiting for each other's room: what a translator's thread state holds, and the
// engine hands out and takes back (engine/shadow/code_space.h, which says how). Code upward from
// `code` to `code_end`, cells downward from `cells` to `cells_end` (none: equal), in the bank with
// index `bank` for as long as the bank's serial is `serial` (0: no space).

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uintptr_t code, code_end;
    uintptr_t cells, cells_end;
    uint64_t serial;
    size_t bank;
} ShadowCodeSpace;

#endif
