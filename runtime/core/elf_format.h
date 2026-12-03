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

typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
} ElfSectionHeader;

typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t shndx;
    uint64_t value, size;
} ElfSymbol;

_Static_assert(sizeof(ElfHeader) == 64, "ELF header layout");
_Static_assert(sizeof(ElfSectionHeader) == 64, "ELF section header layout");
_Static_assert(sizeof(ElfSymbol) == 24, "ELF symbol layout");
_Static_assert(sizeof(ElfProgramHeader) == 56, "ELF program header layout");

enum {
    ELF_EXEC = 2, ELF_DYN = 3, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_GNU_EH_FRAME = 0x6474e550,
    PT_GNU_STACK = 0x6474e551,
};
enum { SHT_SYMTAB = 2, SHT_NOBITS = 8, SHT_DYNSYM = 11, SHF_ALLOC = 2, SHF_EXEC = 4, SHN_ABS = 0xfff1 };
enum { STT_FUNC = 2, STT_GNU_IFUNC = 10 };

#endif
