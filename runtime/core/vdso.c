#include "vdso.h"
#include "elf_format.h"

#include <string.h>

enum { ARM_SIGRETURN = 3, MAX_EXPORTS = 4, STUB_BYTES = 16, DYNAMIC_ENTRIES = 10 };
enum { SH_TEXT = 1, SH_STRINGS, SH_SYMBOLS, SH_HASH, SH_VERSIONS, SH_DEFINITIONS, SH_DYNAMIC, SH_NAMES, SH_COUNT };
enum { SHT_PROGBITS = 1, SHT_STRTAB = 3, SHT_HASH = 5, SHT_DYNAMIC = 6, SHT_DYNSYM = 11,
       SHT_VERDEF = 0x6ffffffd, SHT_VERSYM = 0x6fffffff, SHF_ALLOC = 2, SHF_EXEC = 4 };
enum { DT_NULL, DT_HASH = 4, DT_STRTAB, DT_SYMTAB, DT_STRSZ = 10, DT_SYMENT, DT_SONAME = 14,
       DT_VERSYM = 0x6ffffff0, DT_VERDEF = 0x6ffffffc, DT_VERDEFNUM };

typedef struct {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t align, entsize;
} Section;

typedef struct {
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, size;
} Symbol;

typedef struct {
    uint16_t version, flags, index, count;
    uint32_t hash, aux, next;
    uint32_t name, aux_next;
} VersionDefinition;

typedef struct { uint64_t tag, value; } Dynamic;

typedef struct {
    ElfHeader header;
    ElfProgramHeader program[2];
    unsigned char code[MAX_EXPORTS][STUB_BYTES];
    char strings[160];
    Symbol symbols[MAX_EXPORTS + 1];
    uint32_t hash[3 + MAX_EXPORTS + 1];
    uint16_t versions[MAX_EXPORTS + 1];
    VersionDefinition definitions[2];
    Dynamic dynamic[DYNAMIC_ENTRIES];
    char section_names[96];
    Section sections[SH_COUNT];
} Vdso;

_Static_assert(sizeof(Section) == 64 && sizeof(Symbol) == 24 && sizeof(VersionDefinition) == 28,
               "vDSO ELF table layout");
_Static_assert(sizeof(Vdso) <= 4096, "vDSO fits in one guest page");

static uint32_t elf_hash(const char *name) {
    uint32_t hash = 0;
    for (; *name; ++name) {
        hash = (hash << 4) + (unsigned char)*name;
        hash ^= (hash & UINT32_C(0xf0000000)) >> 24;
        hash &= UINT32_C(0x0fffffff);
    }
    return hash;
}

static uint32_t add_string(char *table, size_t *used, const char *text) {
    uint32_t offset = (uint32_t)*used;
    size_t size = strlen(text) + 1;
    memcpy(table + offset, text, size);
    *used += size;
    return offset;
}

#define OFFSET(member) offsetof(Vdso, member)

int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t aarch64_trap) {
    int arm = machine == GUEST_AARCH64;
    if (page_size < sizeof(Vdso) || (!arm && machine != GUEST_X86_64)) return -1;
    Vdso *elf = page;
    memset(elf, 0, sizeof(*elf));
    elf->header = (ElfHeader){.ident = {0x7f, 'E', 'L', 'F', 2, 1, 1}, .type = ELF_DYN,
        .machine = machine, .version = 1, .phoff = OFFSET(program), .shoff = OFFSET(sections),
        .ehsize = sizeof(ElfHeader), .phentsize = sizeof(ElfProgramHeader), .phnum = 2,
        .shentsize = sizeof(Section), .shnum = SH_COUNT, .shstrndx = SH_NAMES};
    elf->program[0] = (ElfProgramHeader){.type = PT_LOAD, .flags = GUEST_READ | GUEST_EXEC,
        .filesz = sizeof(Vdso), .memsz = sizeof(Vdso), .align = page_size};
    elf->program[1] = (ElfProgramHeader){.type = PT_DYNAMIC, .flags = GUEST_READ,
        .offset = OFFSET(dynamic), .vaddr = OFFSET(dynamic), .paddr = OFFSET(dynamic),
        .filesz = sizeof(elf->dynamic), .memsz = sizeof(elf->dynamic), .align = 8};

    static const char *const arm_names[] = {
        "__kernel_clock_gettime", "__kernel_clock_getres", "__kernel_gettimeofday", "__kernel_rt_sigreturn",
    };
    static const char *const x86_names[] = {"__vdso_clock_gettime", "__vdso_clock_getres", "__vdso_gettimeofday", "__vdso_time"};
    static const uint32_t arm_numbers[] = {113, 114, 169, 139}, x86_numbers[] = {228, 229, 96, 201};
    const char *const *names = arm ? arm_names : x86_names;
    const uint32_t *numbers = arm ? arm_numbers : x86_numbers;
    size_t count = MAX_EXPORTS;
    const char *soname = "linux-vdso.so.1", *version = arm ? "LINUX_2.6.39" : "LINUX_2.6";
    size_t strings = 1;
    uint32_t soname_offset = add_string(elf->strings, &strings, soname);
    uint32_t version_offset = add_string(elf->strings, &strings, version);
    elf->hash[0] = 1; // A single SysV hash bucket chains all export symbols.
    elf->hash[1] = (uint32_t)count + 1;
    elf->hash[2] = 1;
    for (size_t i = 0; i < count; ++i) {
        size_t stub_size;
        if (arm) {
            const uint32_t code[] = {0xd2800008u | (numbers[i] << 5), aarch64_trap, 0xd65f03c0u};
            stub_size = sizeof(code);
            memcpy(elf->code[i], code, stub_size);
        } else {
            unsigned char code[] = {0xb8, 0, 0, 0, 0, 0x0f, 0x0b, 0xc3}; // mov eax, nr; ud2; ret
            memcpy(code + 1, &numbers[i], sizeof(numbers[i]));
            stub_size = sizeof(code);
            memcpy(elf->code[i], code, stub_size);
        }
        elf->symbols[i + 1] = (Symbol){.name = add_string(elf->strings, &strings, names[i]),
            .info = 0x12, .section = SH_TEXT, .value = OFFSET(code) + i * STUB_BYTES, .size = stub_size};
        elf->versions[i + 1] = 2;
        elf->hash[4 + i] = i + 1 == count ? 0 : (uint32_t)i + 2;
    }
    elf->definitions[0] = (VersionDefinition){1, 1, 1, 1, elf_hash(soname), 20, sizeof(VersionDefinition), soname_offset, 0};
    elf->definitions[1] = (VersionDefinition){1, 0, 2, 1, elf_hash(version), 20, 0, version_offset, 0};
    const Dynamic dynamic[] = {{DT_HASH, OFFSET(hash)}, {DT_STRTAB, OFFSET(strings)}, {DT_STRSZ, strings},
        {DT_SYMTAB, OFFSET(symbols)}, {DT_SYMENT, sizeof(Symbol)}, {DT_SONAME, soname_offset},
        {DT_VERSYM, OFFSET(versions)}, {DT_VERDEF, OFFSET(definitions)}, {DT_VERDEFNUM, 2}, {DT_NULL, 0}};
    _Static_assert(sizeof(dynamic) == sizeof(elf->dynamic), "vDSO dynamic entries");
    memcpy(elf->dynamic, dynamic, sizeof(dynamic));

#define SECTION(kind, member, bytes, attrs, linked, extra, alignment, entsize) \
    {0, kind, attrs, OFFSET(member), OFFSET(member), bytes, linked, extra, alignment, entsize}
    Section sections[] = {{0},
        SECTION(SHT_PROGBITS, code, count * STUB_BYTES, SHF_ALLOC | SHF_EXEC, 0, 0, 4, 0),
        SECTION(SHT_STRTAB, strings, strings, SHF_ALLOC, 0, 0, 1, 0),
        SECTION(SHT_DYNSYM, symbols, (count + 1) * sizeof(Symbol), SHF_ALLOC, SH_STRINGS, 1, 8, sizeof(Symbol)),
        SECTION(SHT_HASH, hash, (4 + count) * sizeof(uint32_t), SHF_ALLOC, SH_SYMBOLS, 0, 4, 4),
        SECTION(SHT_VERSYM, versions, (1 + count) * sizeof(uint16_t), SHF_ALLOC, SH_SYMBOLS, 0, 2, 2),
        SECTION(SHT_VERDEF, definitions, sizeof(elf->definitions), SHF_ALLOC, SH_STRINGS, 2, 4, 0),
        SECTION(SHT_DYNAMIC, dynamic, sizeof(dynamic), SHF_ALLOC, SH_STRINGS, 0, 8, sizeof(Dynamic)),
        SECTION(SHT_STRTAB, section_names, 0, 0, 0, 0, 1, 0)};
#undef SECTION
    static const char *const section_names[] = {"", ".text", ".dynstr", ".dynsym", ".hash", ".gnu.version",
                                               ".gnu.version_d", ".dynamic", ".shstrtab"};
    size_t used = 1;
    for (size_t i = 1; i < SH_COUNT; ++i)
        sections[i].name = add_string(elf->section_names, &used, section_names[i]);
    sections[SH_NAMES].size = used;
    sections[SH_NAMES].addr = 0;
    memcpy(elf->sections, sections, sizeof(sections));
    return 0;
}

int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc) {
    size_t trap = machine == GUEST_AARCH64 ? 4 : 5;
    uintptr_t offset = pc - base.value - OFFSET(code) - trap;
    return base.value && offset < MAX_EXPORTS * STUB_BYTES && offset % STUB_BYTES == 0;
}

GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base) {
    return (GuestAddress){base.value ? base.value + OFFSET(code) + ARM_SIGRETURN * STUB_BYTES : 0};
}
