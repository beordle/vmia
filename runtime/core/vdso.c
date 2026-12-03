#include "vdso.h"
#include "clock.h"
#include "elf_format.h"

#include <stdatomic.h>
#include <string.h>

enum { ARM_SIGRETURN = 3, MAX_EXPORTS = 4, STUB_BYTES = 16, FAST_CLOCK_WORDS = 48, DYNAMIC_ENTRIES = 10 };
enum { SH_TEXT = 1, SH_STRINGS, SH_SYMBOLS, SH_HASH, SH_VERSIONS, SH_DEFINITIONS, SH_DYNAMIC, SH_NAMES, SH_COUNT };
enum { SHT_PROGBITS = 1, SHT_STRTAB = 3, SHT_HASH = 5, SHT_DYNAMIC = 6,
       SHT_VERDEF = 0x6ffffffd, SHT_VERSYM = 0x6fffffff };
enum { DT_NULL, DT_HASH = 4, DT_STRTAB, DT_SYMTAB, DT_STRSZ = 10, DT_SYMENT, DT_SONAME = 14,
       DT_VERSYM = 0x6ffffff0, DT_VERDEF = 0x6ffffffc, DT_VERDEFNUM };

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
    uint32_t fast_clock[FAST_CLOCK_WORDS];
    char strings[160];
    ElfSymbol symbols[MAX_EXPORTS + 1];
    uint32_t hash[3 + MAX_EXPORTS + 1];
    uint16_t versions[MAX_EXPORTS + 1];
    VersionDefinition definitions[2];
    Dynamic dynamic[DYNAMIC_ENTRIES];
    char section_names[96];
    ElfSectionHeader sections[SH_COUNT];
} Vdso;

_Static_assert(sizeof(VersionDefinition) == 28,
               "vDSO ELF table layout");
_Static_assert(sizeof(Vdso) <= VDSO_VVAR_OFFSET, "vDSO metadata fits before VDSO_VVAR_OFFSET");
_Static_assert(VDSO_VVAR_OFFSET + sizeof(VdsoClockData) <= 4096, "vDSO + vvar fits in one 4 KiB page");
// Frozen (refactor/11-snapshot.md, "兼容"): a snapshot keeps the page as the build that wrote it
// built it, and the restoring build finds its stubs (guest_vdso_trap, guest_vdso_arm64_sigreturn)
// and writes its data page (guest_vdso_set_clock) at these offsets.
_Static_assert(offsetof(Vdso, code) == 176 && offsetof(Vdso, fast_clock) == 240, "the vDSO's code stays put");
_Static_assert(offsetof(VdsoClockData, mult) == 8 && offsetof(VdsoClockData, mono_base_cnt) == 24 &&
                   offsetof(VdsoClockData, rt_offset_ns) == 40 && offsetof(VdsoClockData, freq_hz) == 48,
               "the vDSO data page's layout stays put");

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

static uint32_t arm_cbz(unsigned is64, unsigned rt, int32_t word_off) {
    return (is64 ? 0xb4000000u : 0x34000000u) | (((uint32_t)word_off & 0x7ffffu) << 5) | rt;
}

static uint32_t arm_bcond(unsigned cond, int32_t word_off) {
    return 0x54000000u | (((uint32_t)word_off & 0x7ffffu) << 5) | cond;
}

static uint32_t arm_b(int32_t word_off) {
    return 0x14000000u | ((uint32_t)word_off & 0x3ffffffu);
}

static uint32_t arm_tbnz(unsigned rt, unsigned bit, int32_t word_off) {
    return 0x37000000u | ((bit & 31u) << 19) | (((uint32_t)word_off & 0x3fffu) << 5) | rt;
}

static uint32_t arm_adr(unsigned rd, int32_t byte_off) {
    uint32_t u = (uint32_t)byte_off;
    return 0x10000000u | ((u & 3u) << 29) | (((u >> 2) & 0x7ffffu) << 5) | rd;
}

#define OFFSET(member) offsetof(Vdso, member)

static size_t emit_arm64_fast_clock(uint32_t *out) {
    // PC-relative byte offset from word index 11 (`adr x2, VVAR`) to VDSO_VVAR_OFFSET,
    // and word offset from word index 45 (`b L_syscall`) back to `code[0]` (offsetof(Vdso, code)).
    enum {
        I_RT = 8,
        I_MONO = 10,
        I_READ_VVAR = 11,
        I_RETRY = 14,
        I_POS = 30,
        I_DIV = 38,
        I_FALLBACK = 45,
    };
    int32_t vvar_byte_off = (int32_t)VDSO_VVAR_OFFSET - (int32_t)(OFFSET(fast_clock) + I_READ_VVAR * 4);
    int32_t stub0_word_off = ((int32_t)OFFSET(code) - (int32_t)(OFFSET(fast_clock) + I_FALLBACK * 4)) / 4;

    size_t i = 0;
    out[i++] = arm_cbz(1, 1, I_FALLBACK - 0);              //  0: cbz  x1, L_fallback
    out[i++] = 0x7100041fu;                                //  1: cmp  w0, #1 (CLOCK_MONOTONIC)
    out[i++] = arm_bcond(0, I_MONO - 2);                   //  2: b.eq L_mono
    out[i++] = 0x7100181fu;                                //  3: cmp  w0, #6 (CLOCK_MONOTONIC_COARSE)
    out[i++] = arm_bcond(0, I_MONO - 4);                   //  4: b.eq L_mono
    out[i++] = arm_cbz(0, 0, I_RT - 5);                    //  5: cbz  w0, L_rt (CLOCK_REALTIME)
    out[i++] = 0x7100141fu;                                //  6: cmp  w0, #5 (CLOCK_REALTIME_COARSE)
    out[i++] = arm_bcond(1, I_FALLBACK - 7);               //  7: b.ne L_fallback
    // I_RT = 8:
    out[i++] = 0xd2800029u;                                //  8: movz x9, #1 (realtime)
    out[i++] = arm_b(I_READ_VVAR - 9);                     //  9: b    L_read_vvar
    // I_MONO = 10:
    out[i++] = 0xd2800009u;                                // 10: movz x9, #0 (monotonic)
    // I_READ_VVAR = 11:
    out[i++] = arm_adr(2, vvar_byte_off);                  // 11: adr  x2, vvar
    out[i++] = 0xb9400443u;                                // 12: ldr  w3, [x2, #4] (enabled)
    out[i++] = arm_cbz(0, 3, I_FALLBACK - 13);             // 13: cbz  w3, L_fallback
    // I_RETRY = 14:
    out[i++] = 0xb9400043u;                                // 14: ldr  w3, [x2, #0] (seq1)
    out[i++] = 0xd50339bfu;                                // 15: dmb  ishld
    out[i++] = arm_tbnz(3, 0, I_RETRY - 16);               // 16: tbnz w3, #0, L_retry
    out[i++] = 0xf9400444u;                                // 17: ldr  x4, [x2, #8]  (mult)
    out[i++] = 0xf9400c45u;                                // 18: ldr  x5, [x2, #24] (mono_base_cnt)
    out[i++] = 0xf9401046u;                                // 19: ldr  x6, [x2, #32] (mono_base_ns)
    out[i++] = 0xf9401447u;                                // 20: ldr  x7, [x2, #40] (rt_offset_ns)
    out[i++] = 0xd5033fdfu;                                // 21: isb
    out[i++] = 0xd53be04au;                                // 22: mrs  x10, cntvct_el0
    out[i++] = 0xd50339bfu;                                // 23: dmb  ishld
    out[i++] = 0xb940004bu;                                // 24: ldr  w11, [x2, #0] (seq2)
    out[i++] = 0x6b0b007fu;                                // 25: cmp  w3, w11
    out[i++] = arm_bcond(1, I_RETRY - 26);                 // 26: b.ne L_retry
    out[i++] = 0xeb05014au;                                // 27: subs x10, x10, x5
    out[i++] = arm_bcond(2, I_POS - 28);                   // 28: b.hs L_pos
    out[i++] = 0xd280000au;                                // 29: movz x10, #0
    // I_POS = 30:
    out[i++] = 0x9b047d4bu;                                // 30: mul   x11, x10, x4
    out[i++] = 0x9bc47d4au;                                // 31: umulh x10, x10, x4
    out[i++] = 0xd358fd6bu;                                // 32: lsr   x11, x11, #24
    out[i++] = 0xd3585d4au;                                // 33: lsl   x10, x10, #40
    out[i++] = 0xaa0b014au;                                // 34: orr   x10, x10, x11
    out[i++] = 0x8b06014au;                                // 35: add   x10, x10, x6
    out[i++] = arm_cbz(1, 9, I_DIV - 36);                  // 36: cbz   x9, L_div
    out[i++] = 0x8b07014au;                                // 37: add   x10, x10, x7
    // I_DIV = 38:
    out[i++] = 0xd2994004u;                                // 38: movz  x4, #0xca00
    out[i++] = 0xf2a77344u;                                // 39: movk  x4, #0x3b9a, lsl #16 (1000000000)
    out[i++] = 0x9ac40945u;                                // 40: udiv  x5, x10, x4
    out[i++] = 0x9b04a8a6u;                                // 41: msub  x6, x5, x4, x10
    out[i++] = 0xa9001825u;                                // 42: stp   x5, x6, [x1]
    out[i++] = 0xd2800000u;                                // 43: movz  x0, #0
    out[i++] = 0xd65f03c0u;                                // 44: ret
    // I_FALLBACK = 45:
    out[i++] = arm_b(stub0_word_off);                      // 45: b code[0] (syscall fallback)
    return i * sizeof(uint32_t);
}

void guest_vdso_code_image(GuestAddress base, size_t page_size, GuestCodeImage *out) {
    size_t count = 0;
    const unsigned char *page = (const unsigned char *)(uintptr_t)base.value;
    uint64_t *entries = elf_function_addresses(page, page_size, base.value, &count);
    *out = (GuestCodeImage){.start = base.value, .end = base.value + page_size, .entries = entries,
                            .entry_count = count};
}

int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t trap) {
    int arm = machine == GUEST_AARCH64;
    if (page_size < VDSO_VVAR_OFFSET + sizeof(VdsoClockData) || (!arm && machine != GUEST_X86_64))
        return -1;
    if (!arm && trap != GUEST_VDSO_X86_SYSCALL && trap != GUEST_VDSO_X86_UD2) return -1;
    memset(page, 0, VDSO_VVAR_OFFSET + sizeof(VdsoClockData));
    Vdso *elf = page;
    elf->header = (ElfHeader){.ident = {0x7f, 'E', 'L', 'F', 2, 1, 1}, .type = ELF_DYN,
        .machine = machine, .version = 1, .phoff = OFFSET(program), .shoff = OFFSET(sections),
        .ehsize = sizeof(ElfHeader), .phentsize = sizeof(ElfProgramHeader), .phnum = 2,
        .shentsize = sizeof(ElfSectionHeader), .shnum = SH_COUNT, .shstrndx = SH_NAMES};
    elf->program[0] = (ElfProgramHeader){.type = PT_LOAD, .flags = GUEST_READ | GUEST_EXEC,
        .filesz = VDSO_VVAR_OFFSET + sizeof(VdsoClockData),
        .memsz = VDSO_VVAR_OFFSET + sizeof(VdsoClockData), .align = page_size};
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

    size_t fast_clock_size = arm ? emit_arm64_fast_clock(elf->fast_clock) : 0;

    for (size_t i = 0; i < count; ++i) {
        size_t stub_size;
        if (arm) {
            const uint32_t code[] = {0xd2800008u | (numbers[i] << 5), trap, 0xd65f03c0u};
            stub_size = sizeof(code);
            memcpy(elf->code[i], code, stub_size);
        } else {
            unsigned char code[] = {0xb8, 0, 0, 0, 0, (unsigned char)trap, (unsigned char)(trap >> 8), 0xc3};
            memcpy(code + 1, &numbers[i], sizeof(numbers[i])); // mov eax, nr; trap; ret
            stub_size = sizeof(code);
            memcpy(elf->code[i], code, stub_size);
        }
        uint64_t sym_val = (arm && i == 0) ? OFFSET(fast_clock) : (OFFSET(code) + i * STUB_BYTES);
        uint64_t sym_sz = (arm && i == 0) ? fast_clock_size : stub_size;
        elf->symbols[i + 1] = (ElfSymbol){.name = add_string(elf->strings, &strings, names[i]),
            .info = 0x12, .shndx = SH_TEXT, .value = sym_val, .size = sym_sz};
        elf->versions[i + 1] = 2;
        elf->hash[4 + i] = i + 1 == count ? 0 : (uint32_t)i + 2;
    }
    elf->definitions[0] = (VersionDefinition){1, 1, 1, 1, elf_hash(soname), 20, sizeof(VersionDefinition), soname_offset, 0};
    elf->definitions[1] = (VersionDefinition){1, 0, 2, 1, elf_hash(version), 20, 0, version_offset, 0};
    const Dynamic dynamic[] = {{DT_HASH, OFFSET(hash)}, {DT_STRTAB, OFFSET(strings)}, {DT_STRSZ, strings},
        {DT_SYMTAB, OFFSET(symbols)}, {DT_SYMENT, sizeof(ElfSymbol)}, {DT_SONAME, soname_offset},
        {DT_VERSYM, OFFSET(versions)}, {DT_VERDEF, OFFSET(definitions)}, {DT_VERDEFNUM, 2}, {DT_NULL, 0}};
    _Static_assert(sizeof(dynamic) == sizeof(elf->dynamic), "vDSO dynamic entries");
    memcpy(elf->dynamic, dynamic, sizeof(dynamic));

    size_t text_bytes = count * STUB_BYTES + (arm ? sizeof(elf->fast_clock) : 0);
#define SECTION(kind, member, bytes, attrs, linked, extra, alignment, entsize) \
    {0, kind, attrs, OFFSET(member), OFFSET(member), bytes, linked, extra, alignment, entsize}
    ElfSectionHeader sections[] = {{0},
        SECTION(SHT_PROGBITS, code, text_bytes, SHF_ALLOC | SHF_EXEC, 0, 0, 4, 0),
        SECTION(SHT_STRTAB, strings, strings, SHF_ALLOC, 0, 0, 1, 0),
        SECTION(SHT_DYNSYM, symbols, (count + 1) * sizeof(ElfSymbol), SHF_ALLOC, SH_STRINGS, 1, 8, sizeof(ElfSymbol)),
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

void guest_vdso_set_clock(void *page, uint64_t freq_hz, uint64_t base_cnt,
                          uint64_t mono_ns, uint64_t rt_ns) {
    if (!page || !freq_hz) return;
    VdsoClockData *vvar = (VdsoClockData *)((unsigned char *)page + VDSO_VVAR_OFFSET);
    uint64_t mult = ((UINT64_C(1000000000) << VDSO_CLOCK_SHIFT) + freq_hz / 2) / freq_hz;
    uint32_t s = vvar->seq;
    __atomic_store_n(&vvar->seq, s + 1, __ATOMIC_RELAXED);
    atomic_thread_fence(memory_order_release);
    vvar->mult = mult;
    vvar->shift = VDSO_CLOCK_SHIFT;
    vvar->mono_base_cnt = base_cnt;
    // The guest's monotonic clock runs ahead of the host's by the offset (core/clock.h); the
    // realtime clock is the host's.
    uint64_t guest_mono_ns = mono_ns + (uint64_t)kernel_clock_offset_ns();
    vvar->mono_base_ns = guest_mono_ns;
    vvar->rt_offset_ns = (int64_t)rt_ns - (int64_t)guest_mono_ns;
    vvar->freq_hz = freq_hz;
    vvar->enabled = 1;
    atomic_thread_fence(memory_order_release);
    __atomic_store_n(&vvar->seq, s + 2, __ATOMIC_RELEASE);
}

int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc) {
    size_t trap = machine == GUEST_AARCH64 ? 4 : 5;
    uintptr_t offset = pc - base.value - OFFSET(code) - trap;
    return base.value && offset < MAX_EXPORTS * STUB_BYTES && offset % STUB_BYTES == 0;
}

GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base) {
    return (GuestAddress){base.value ? base.value + OFFSET(code) + ARM_SIGRETURN * STUB_BYTES : 0};
}
