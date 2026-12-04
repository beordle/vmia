#ifndef ELF_RUNTIME_ELF_FORMAT_H
#define ELF_RUNTIME_ELF_FORMAT_H

#include <stdint.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "The ELF runtime requires a little-endian build."
#endif

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ElfHeader;

typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} ElfProgramHeader;

_Static_assert(sizeof(ElfHeader) == 64, "ELF header layout");
_Static_assert(sizeof(ElfProgramHeader) == 56, "ELF program header layout");

enum { ELF_EXEC = 2, ELF_DYN = 3, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_GNU_STACK = 0x6474e551 };

#endif
