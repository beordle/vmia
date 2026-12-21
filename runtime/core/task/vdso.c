#include "core/task/vdso.h"
#include "core/task/clock.h"
#include "core/task/elf_format.h"
#include "core/host_sync.h"
#include "core/mm/mm.h"

#include <stdatomic.h>
#include <string.h>

enum { ARM_SIGRETURN = 3, MAX_EXPORTS = 4, STUB_BYTES = 16, FAST_CLOCK_WORDS = 48, DYNAMIC_ENTRIES = 10,
       X86_CLOCK_BYTES = 320 };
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
    unsigned char x86_clock[X86_CLOCK_BYTES]; // version 1: the x86-64 fast clocks
} Vdso;

_Static_assert(sizeof(VersionDefinition) == 28,
               "vDSO ELF table layout");
_Static_assert(sizeof(Vdso) <= VDSO_VVAR_OFFSET, "vDSO metadata fits before VDSO_VVAR_OFFSET");
_Static_assert(VDSO_VVAR_OFFSET + sizeof(VdsoClockData) <= 4096, "vDSO + vvar fits in one 4 KiB page");
// Frozen (refactor/11-snapshot.md, "兼容"): a snapshot keeps the page as the build that wrote it
// built it, and the restoring build finds its stubs (guest_vdso_trap, guest_vdso_arm64_sigreturn)
// and writes its data page (guest_vdso_set_clock) at these offsets.
_Static_assert(offsetof(Vdso, code) == 176 && offsetof(Vdso, fast_clock) == 240, "the vDSO's code stays put");
_Static_assert(offsetof(VdsoClockData, mult) == 8 && offsetof(VdsoClockData, shift) == 16 &&
                   offsetof(VdsoClockData, mono_base_cnt) == 24 && offsetof(VdsoClockData, mono_base_ns) == 32 &&
                   offsetof(VdsoClockData, rt_offset_ns) == 40 && offsetof(VdsoClockData, freq_hz) == 48 &&
                   offsetof(VdsoClockData, version) == 56,
               "the vDSO data page's layout stays put");
// Version 1 (VDSO_VERSION): the x86-64 fast clocks, whose code below is laid out for this offset.
_Static_assert(offsetof(Vdso, x86_clock) == 0x670, "the x86-64 fast clocks stay put");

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

// The x86-64 fast clocks of version 1 (VDSO_VERSION), at OFFSET(x86_clock) = 0x670. `now` reads
// the data page under its seqlock (`lfence; rdtsc`, scaled by mult >> shift from mono_base_cnt,
// plus rt_offset_ns for realtime when r11d is 1) and splits the nanoseconds into seconds (rax) and
// nanoseconds (rcx), with CF set when the page is off. Each function falls back to its
// system-call stub (code[i]) for what the page does not serve: other clocks, a NULL timespec, a
// timezone, the page off. Assembled from this listing; the addresses are the page's offsets.
static const unsigned char x86_clock[] = {
    // now (0x670):
    0x4c, 0x8d, 0x05, 0x89, 0x01, 0x00, 0x00,                // 670: lea 0x189(%rip),%r8
    0x45, 0x8b, 0x08,                                        // 677: mov (%r8),%r9d
    0x41, 0xf6, 0xc1, 0x01,                                  // 67a: test $0x1,%r9b
    0x75, 0x60,                                              // 67e: jne 6e0 <now+0x70>
    0x41, 0x83, 0x78, 0x04, 0x00,                            // 680: cmpl $0x0,0x4(%r8)
    0x74, 0x5d,                                              // 685: je 6e4 <now+0x74>
    0x0f, 0xae, 0xe8,                                        // 687: lfence
    0x0f, 0x31,                                              // 68a: rdtsc
    0x48, 0xc1, 0xe2, 0x20,                                  // 68c: shl $0x20,%rdx
    0x48, 0x09, 0xd0,                                        // 690: or %rdx,%rax
    0x49, 0x2b, 0x40, 0x18,                                  // 693: sub 0x18(%r8),%rax
    0x73, 0x02,                                              // 697: jae 69b <now+0x2b>
    0x31, 0xc0,                                              // 699: xor %eax,%eax
    0x49, 0xf7, 0x60, 0x08,                                  // 69b: mulq 0x8(%r8)
    0x41, 0x8b, 0x48, 0x10,                                  // 69f: mov 0x10(%r8),%ecx
    0x48, 0x0f, 0xad, 0xd0,                                  // 6a3: shrd %cl,%rdx,%rax
    0x49, 0x03, 0x40, 0x20,                                  // 6a7: add 0x20(%r8),%rax
    0x45, 0x85, 0xdb,                                        // 6ab: test %r11d,%r11d
    0x74, 0x04,                                              // 6ae: je 6b4 <now+0x44>
    0x49, 0x03, 0x40, 0x28,                                  // 6b0: add 0x28(%r8),%rax
    0x45, 0x3b, 0x08,                                        // 6b4: cmp (%r8),%r9d
    0x75, 0xbe,                                              // 6b7: jne 677 <now+0x7>
    0x48, 0x89, 0xc1,                                        // 6b9: mov %rax,%rcx
    0x48, 0xc1, 0xe8, 0x09,                                  // 6bc: shr $0x9,%rax
    0x48, 0xba, 0x53, 0x5a, 0x9b, 0xa0, 0x2f, 0xb8, 0x44, 0x00, // 6c0: movabs $0x44b82fa09b5a53,%rdx
    0x48, 0xf7, 0xe2,                                        // 6ca: mul %rdx
    0x48, 0x89, 0xd0,                                        // 6cd: mov %rdx,%rax
    0x48, 0xc1, 0xe8, 0x0b,                                  // 6d0: shr $0xb,%rax
    0x48, 0x69, 0xd0, 0x00, 0xca, 0x9a, 0x3b,                // 6d4: imul $0x3b9aca00,%rax,%rdx
    0x48, 0x29, 0xd1,                                        // 6db: sub %rdx,%rcx
    0xf8,                                                    // 6de: clc
    0xc3,                                                    // 6df: ret
    0xf3, 0x90,                                              // 6e0: pause
    0xeb, 0x93,                                              // 6e2: jmp 677 <now+0x7>
    0xf9,                                                    // 6e4: stc
    0xc3,                                                    // 6e5: ret
    // clock_gettime (0x6e6):
    0x83, 0xff, 0x07,                                        // 6e6: cmp $0x7,%edi
    0x77, 0x2e,                                              // 6e9: ja 719 <clock_gettime+0x33>
    0xb8, 0xe3, 0x00, 0x00, 0x00,                            // 6eb: mov $0xe3,%eax
    0x0f, 0xa3, 0xf8,                                        // 6f0: bt %edi,%eax
    0x73, 0x24,                                              // 6f3: jae 719 <clock_gettime+0x33>
    0x48, 0x85, 0xf6,                                        // 6f5: test %rsi,%rsi
    0x74, 0x1f,                                              // 6f8: je 719 <clock_gettime+0x33>
    0x41, 0xbb, 0x21, 0x00, 0x00, 0x00,                      // 6fa: mov $0x21,%r11d
    0x41, 0x0f, 0xa3, 0xfb,                                  // 700: bt %edi,%r11d
    0x41, 0x0f, 0x92, 0xc3,                                  // 704: setb %r11b
    0xe8, 0x63, 0xff, 0xff, 0xff,                            // 708: call 670 <now>
    0x72, 0x0a,                                              // 70d: jb 719 <clock_gettime+0x33>
    0x48, 0x89, 0x06,                                        // 70f: mov %rax,(%rsi)
    0x48, 0x89, 0x4e, 0x08,                                  // 712: mov %rcx,0x8(%rsi)
    0x31, 0xc0,                                              // 716: xor %eax,%eax
    0xc3,                                                    // 718: ret
    0xe9, 0x92, 0xf9, 0xff, 0xff,                            // 719: jmp b0 <stub_gettime>
    // gettimeofday (0x71e):
    0x48, 0x85, 0xf6,                                        // 71e: test %rsi,%rsi
    0x75, 0x29,                                              // 721: jne 74c <gettimeofday+0x2e>
    0x48, 0x85, 0xff,                                        // 723: test %rdi,%rdi
    0x74, 0x24,                                              // 726: je 74c <gettimeofday+0x2e>
    0x41, 0xbb, 0x01, 0x00, 0x00, 0x00,                      // 728: mov $0x1,%r11d
    0xe8, 0x3d, 0xff, 0xff, 0xff,                            // 72e: call 670 <now>
    0x72, 0x17,                                              // 733: jb 74c <gettimeofday+0x2e>
    0x48, 0x89, 0x07,                                        // 735: mov %rax,(%rdi)
    0x48, 0x89, 0xc8,                                        // 738: mov %rcx,%rax
    0x31, 0xd2,                                              // 73b: xor %edx,%edx
    0xb9, 0xe8, 0x03, 0x00, 0x00,                            // 73d: mov $0x3e8,%ecx
    0x48, 0xf7, 0xf1,                                        // 742: div %rcx
    0x48, 0x89, 0x47, 0x08,                                  // 745: mov %rax,0x8(%rdi)
    0x31, 0xc0,                                              // 749: xor %eax,%eax
    0xc3,                                                    // 74b: ret
    0xe9, 0x7f, 0xf9, 0xff, 0xff,                            // 74c: jmp d0 <stub_gettimeofday>
    // time (0x751):
    0x41, 0xbb, 0x01, 0x00, 0x00, 0x00,                      // 751: mov $0x1,%r11d
    0xe8, 0x14, 0xff, 0xff, 0xff,                            // 757: call 670 <now>
    0x72, 0x09,                                              // 75c: jb 767 <time+0x16>
    0x48, 0x85, 0xff,                                        // 75e: test %rdi,%rdi
    0x74, 0x03,                                              // 761: je 766 <time+0x15>
    0x48, 0x89, 0x07,                                        // 763: mov %rax,(%rdi)
    0xc3,                                                    // 766: ret
    0xe9, 0x74, 0xf9, 0xff, 0xff,                            // 767: jmp e0 <stub_time>
    // clock_getres (0x76c):
    0x83, 0xff, 0x07,                                        // 76c: cmp $0x7,%edi
    0x77, 0x2f,                                              // 76f: ja 7a0 <clock_getres+0x34>
    0xb8, 0x83, 0x00, 0x00, 0x00,                            // 771: mov $0x83,%eax
    0x0f, 0xa3, 0xf8,                                        // 776: bt %edi,%eax
    0x73, 0x25,                                              // 779: jae 7a0 <clock_getres+0x34>
    0x4c, 0x8d, 0x05, 0x7e, 0x00, 0x00, 0x00,                // 77b: lea 0x7e(%rip),%r8
    0x41, 0x83, 0x78, 0x04, 0x00,                            // 782: cmpl $0x0,0x4(%r8)
    0x74, 0x17,                                              // 787: je 7a0 <clock_getres+0x34>
    0x48, 0x85, 0xf6,                                        // 789: test %rsi,%rsi
    0x74, 0x0f,                                              // 78c: je 79d <clock_getres+0x31>
    0x48, 0xc7, 0x06, 0x00, 0x00, 0x00, 0x00,                // 78e: movq $0x0,(%rsi)
    0x48, 0xc7, 0x46, 0x08, 0x01, 0x00, 0x00, 0x00, // 795: movq $0x1,0x8(%rsi)
    0x31, 0xc0,                                              // 79d: xor %eax,%eax
    0xc3,                                                    // 79f: ret
    0xe9, 0x1b, 0xf9, 0xff, 0xff,                            // 7a0: jmp c0 <stub_getres>
};
enum { X86_NOW = 0x670, X86_CLOCK_GETTIME = 0x6e6, X86_GETTIMEOFDAY = 0x71e, X86_TIME = 0x751, X86_CLOCK_GETRES = 0x76c,
       X86_CLOCK_END = 0x7a5 };
_Static_assert(sizeof(x86_clock) == X86_CLOCK_END - X86_NOW && sizeof(x86_clock) <= X86_CLOCK_BYTES,
               "the x86-64 fast clocks fit their place");

int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t trap) {
    int arm = machine == GUEST_AARCH64;
    if (page_size < VDSO_VVAR_OFFSET + sizeof(VdsoClockData) || (!arm && machine != GUEST_X86_64))
        return -1;
    if (!arm && trap != GUEST_VDSO_X86_SYSCALL) return -1;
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
    // x86-64: the four functions read the data page and fall back to their stubs.
    static const uint16_t x86_start[MAX_EXPORTS] = {X86_CLOCK_GETTIME, X86_CLOCK_GETRES, X86_GETTIMEOFDAY, X86_TIME},
                          x86_end[MAX_EXPORTS] = {X86_GETTIMEOFDAY, X86_CLOCK_END, X86_TIME, X86_CLOCK_GETRES};
    if (!arm) memcpy(elf->x86_clock, x86_clock, sizeof(x86_clock));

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
        if (!arm) {
            sym_val = x86_start[i];
            sym_sz = x86_end[i] - x86_start[i];
        }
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
    ((VdsoClockData *)((unsigned char *)page + VDSO_VVAR_OFFSET))->version = VDSO_VERSION;
    return 0;
}

// ---- IA-32 (refactor/57-ia32.md) -------------------------------------------------------------
//
// An ELF32 shared object with one PT_LOAD over the page, a SysV hash and no symbol versions (the
// loaders of bionic, glibc and musl look symbols up without them). Each function is a 32-byte slot:
// the cdecl clock functions load their two arguments into ebx and ecx and keep ebx, as Linux's
// vdso32 fallbacks do.
typedef struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version, entry, phoff, shoff, flags;
                 uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } Ia32Header;
typedef struct { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; } Ia32Program;
typedef struct { uint32_t name, value, size; uint8_t info, other; uint16_t shndx; } Ia32Symbol;
typedef struct { int32_t tag; uint32_t value; } Ia32Dynamic;
enum { IA32_EXPORTS = 8, IA32_SLOT = 32 };
typedef struct {
    Ia32Header header;
    Ia32Program program[2];
    Ia32Dynamic dynamic[7];
    uint32_t hash[2 + 1 + 1 + IA32_EXPORTS]; // nbucket, nchain, the one bucket, the chain
    Ia32Symbol symbols[1 + IA32_EXPORTS];
    char strings[256];
    _Alignas(32) unsigned char code[IA32_EXPORTS][IA32_SLOT];
} VdsoIa32;
_Static_assert(sizeof(Ia32Header) == 52 && sizeof(Ia32Program) == 32 && sizeof(Ia32Symbol) == 16,
               "ELF32 layouts");
_Static_assert(sizeof(VdsoIa32) <= 4096, "the IA-32 vDSO fits a page");
enum { IA32_VSYSCALL, IA32_SIGRETURN, IA32_RT_SIGRETURN };

int guest_sigpage_build_arm32(void *page, size_t page_size) {
    if (page_size < 6 * sizeof(uint32_t)) return -1;
    memset(page, 0, page_size);
    // ARM: mov r7, #119 (sigreturn); svc #0. Thumb: movs r7, #119; svc #0. Then the same with 173
    // (rt_sigreturn). Little-endian words, a Thumb pair's first halfword in the low half.
    static const uint32_t code[6] = {0xe3a07077u, 0xef000000u, 0xdf002777u,
                                     0xe3a070adu, 0xef000000u, 0xdf0027adu};
    memcpy(page, code, sizeof(code));
    return 0;
}

int guest_kuser_page_build_arm32(void *page, size_t page_size) {
    enum { HELPERS = 0xf60, END = 0x1000 };
    if (page_size < END) return -1;
    memset(page, 0, page_size);
    // A32, each helper in its 32-byte slot (cmpxchg64 in two); the words of kuser32.S.
    static const uint32_t cmpxchg64[] = {
        0xe92d00f0u, // push {r4, r5, r6, r7}
        0xe1c040d0u, // ldrd r4, r5, [r0]
        0xe1c160d0u, // ldrd r6, r7, [r1]
        0xe1b20f9fu, // 1: ldrexd r0, r1, [r2]
        0xe0303004u, // eors r3, r0, r4
        0x00313005u, // eorseq r3, r1, r5
        0x01a23e96u, // stlexdeq r3, r6, r7, [r2]
        0x03330001u, // teqeq r3, #1
        0x0afffff9u, // beq 1b
        0xf57ff05bu, // dmb ish
        0xe2730000u, // rsbs r0, r3, #0
        0xe8bd00f0u, // pop {r4, r5, r6, r7}
        0xe12fff1eu, // bx lr
    };
    static const uint32_t barrier[] = {0xf57ff05bu, 0xe12fff1eu}; // dmb ish; bx lr
    static const uint32_t cmpxchg[] = {
        0xe1923f9fu, // 1: ldrex r3, [r2]
        0xe0533000u, // subs r3, r3, r0
        0x01823e91u, // stlexeq r3, r1, [r2]
        0x03330001u, // teqeq r3, #1
        0x0afffffau, // beq 1b
        0xf57ff05bu, // dmb ish
        0xe2730000u, // rsbs r0, r3, #0
        0xe12fff1eu, // bx lr
    };
    static const uint32_t get_tls[] = {0xee1d0f70u, 0xe12fff1eu}; // mrc p15, 0, r0, c13, c0, 3; bx lr
    unsigned char *at = page;
    memcpy(at + 0xf60, cmpxchg64, sizeof(cmpxchg64));
    memcpy(at + 0xfa0, barrier, sizeof(barrier));
    memcpy(at + 0xfc0, cmpxchg, sizeof(cmpxchg));
    memcpy(at + 0xfe0, get_tls, sizeof(get_tls));
    uint32_t version = (END - HELPERS) >> 5;
    memcpy(at + 0xffc, &version, sizeof(version));
    return 0;
}

int guest_vdso_build_ia32(void *page, size_t page_size) {
    if (page_size < sizeof(VdsoIa32)) return -1;
    memset(page, 0, sizeof(VdsoIa32));
    VdsoIa32 *elf = page;
#define AT(member) (uint32_t)offsetof(VdsoIa32, member)
    elf->header = (Ia32Header){.ident = {0x7f, 'E', 'L', 'F', 1, 1, 1}, .type = ELF_DYN, .machine = 3,
        .version = 1, .phoff = AT(program), .ehsize = sizeof(Ia32Header), .phentsize = sizeof(Ia32Program),
        .phnum = 2, .shentsize = 40};
    elf->program[0] = (Ia32Program){.type = PT_LOAD, .filesz = sizeof(VdsoIa32), .memsz = sizeof(VdsoIa32),
        .flags = GUEST_READ | GUEST_EXEC, .align = (uint32_t)page_size};
    elf->program[1] = (Ia32Program){.type = PT_DYNAMIC, .offset = AT(dynamic), .vaddr = AT(dynamic),
        .paddr = AT(dynamic), .filesz = sizeof(elf->dynamic), .memsz = sizeof(elf->dynamic),
        .flags = GUEST_READ, .align = 4};
    static const char *const names[IA32_EXPORTS] = {"__kernel_vsyscall", "__kernel_sigreturn",
        "__kernel_rt_sigreturn", "__vdso_clock_gettime", "__vdso_gettimeofday", "__vdso_time",
        "__vdso_clock_getres", "__vdso_clock_gettime64"};
    // IA-32's numbers: clock_gettime, gettimeofday, time, clock_getres, clock_gettime64.
    static const uint32_t calls[IA32_EXPORTS] = {0, 0, 0, 265, 78, 13, 266, 403};
    static const unsigned char vsyscall[] = {0xcd, 0x80, 0xc3};                        // int $0x80; ret
    static const unsigned char sigreturn[] = {0x58, 0xb8, 119, 0, 0, 0, 0xcd, 0x80};   // pop eax; mov $119,eax; int $0x80
    static const unsigned char rt_sigreturn[] = {0xb8, 173, 0, 0, 0, 0xcd, 0x80};      // mov $173,eax; int $0x80
    size_t strings = 1;
    uint32_t soname = add_string(elf->strings, &strings, "linux-gate.so.1");
    elf->hash[0] = 1;
    elf->hash[1] = 1 + IA32_EXPORTS;
    elf->hash[2] = 1;
    for (size_t i = 0; i < IA32_EXPORTS; ++i) {
        unsigned char *slot = elf->code[i];
        size_t size;
        if (i == IA32_VSYSCALL) {
            memcpy(slot, vsyscall, size = sizeof(vsyscall));
        } else if (i == IA32_SIGRETURN) {
            memcpy(slot, sigreturn, size = sizeof(sigreturn));
        } else if (i == IA32_RT_SIGRETURN) {
            memcpy(slot, rt_sigreturn, size = sizeof(rt_sigreturn));
        } else {
            // push ebx; mov 8(esp),ebx; mov 12(esp),ecx; mov $nr,eax; int $0x80; pop ebx; ret
            unsigned char call[] = {0x53, 0x8b, 0x5c, 0x24, 0x08, 0x8b, 0x4c, 0x24, 0x0c,
                                    0xb8, 0, 0, 0, 0, 0xcd, 0x80, 0x5b, 0xc3};
            memcpy(call + 10, &calls[i], sizeof(calls[i]));
            memcpy(slot, call, size = sizeof(call));
        }
        elf->symbols[i + 1] = (Ia32Symbol){.name = add_string(elf->strings, &strings, names[i]),
            .value = AT(code) + (uint32_t)(i * IA32_SLOT), .size = (uint32_t)size, .info = 0x12, .shndx = 1};
        elf->hash[3 + 1 + i] = i + 1 == IA32_EXPORTS ? 0 : (uint32_t)i + 2;
    }
    const Ia32Dynamic dynamic[] = {{DT_HASH, AT(hash)}, {DT_STRTAB, AT(strings)}, {DT_STRSZ, (uint32_t)strings},
        {DT_SYMTAB, AT(symbols)}, {DT_SYMENT, sizeof(Ia32Symbol)}, {DT_SONAME, soname}, {DT_NULL, 0}};
    _Static_assert(sizeof(dynamic) == sizeof(elf->dynamic), "IA-32 vDSO dynamic entries");
    memcpy(elf->dynamic, dynamic, sizeof(dynamic));
    return 0;
}

GuestAddress guest_vdso_ia32_entry(GuestAddress base) {
    return (GuestAddress){base.value + AT(code) + IA32_VSYSCALL * IA32_SLOT};
}

GuestAddress guest_vdso_ia32_sigreturn(GuestAddress base) {
    return (GuestAddress){base.value + AT(code) + IA32_SIGRETURN * IA32_SLOT};
}

GuestAddress guest_vdso_ia32_rt_sigreturn(GuestAddress base) {
    return (GuestAddress){base.value + AT(code) + IA32_RT_SIGRETURN * IA32_SLOT};
}
#undef AT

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
    // The guest's monotonic clock runs ahead of the host's by the offset (core/task/clock.h); the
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

// ---- The clock keeper of an x86-64 page (core/task/vdso.h) ---------------------------------------------

enum {
    CALIBRATION_NS = 2000000,  // the shortest span a rate is measured over
    MIN_INTERVAL_NS = 1000000, // between refreshes: a quarter of the span measured, within these
    MAX_INTERVAL_NS = 64000000,
    SLEW_HORIZON_NS = 100000000, // a clock ahead of the host's runs slower until it is not, by
    MAX_SLEW_NS = 100000,        // at most this much over the horizon (1000 parts per million)
};

static struct {
    GuestVdsoCounter counter;
    MmSpace space;
    KernelRwLock *lock;
    uint64_t base; // the page's guest address; 0 when none is kept
    _Atomic uint32_t busy;
    int suspended;
    // The first sample: the counter, and the host's monotonic clock then.
    int sampled;
    uint64_t first_count;
    int64_t first_ns;
    // The rate in nanoseconds per count << VDSO_X86_CLOCK_SHIFT (measured, exact or adopted;
    // 0: unknown), and what the page shows while on (`published`).
    uint64_t rate;
    int published;
    uint64_t base_count, mult;
    int64_t base_ns;
    // The time of the host's coarse clock from which the next refresh is due (0: at once). The
    // check at each system call costs a read of that clock, a few nanoseconds where the counter
    // (RDTSC) costs a dozen, and finds the refresh late by at most the clock's tick (1-4 ms on
    // Linux, 15.6 ms on Windows), against intervals of 1-64 ms.
    _Atomic int64_t due;
    // The instance's wall clock as of the page's realtime offset (KernelClockWall.generation): a
    // change the guest made is due at once.
    uint32_t wall_generation;
} keeper;

static uint64_t scale(uint64_t counts, uint64_t mult) {
#if defined(__SIZEOF_INT128__)
    return (uint64_t)(((unsigned __int128)counts * mult) >> VDSO_X86_CLOCK_SHIFT);
#else
    uint64_t a0 = (uint32_t)counts, a1 = counts >> 32;
    uint64_t b0 = (uint32_t)mult, b1 = mult >> 32;
    uint64_t lo = a0 * b0;
    uint64_t mid = a0 * b1 + a1 * b0 + (lo >> 32);
    uint64_t hi = a1 * b1 + (mid >> 32);
    uint64_t low64 = (mid << 32) | (uint32_t)lo;
    return (hi << (64 - VDSO_X86_CLOCK_SHIFT)) | (low64 >> VDSO_X86_CLOCK_SHIFT);
#endif
}

// Nanoseconds per count << VDSO_X86_CLOCK_SHIFT, for `counts` counts in `ns` nanoseconds.
static uint64_t rate_of(uint64_t ns, uint64_t counts) {
#if defined(__SIZEOF_INT128__)
    return (uint64_t)(((unsigned __int128)ns << VDSO_X86_CLOCK_SHIFT) / counts);
#else
    return (uint64_t)(((double)ns * (double)(UINT64_C(1) << VDSO_X86_CLOCK_SHIFT)) / (double)counts);
#endif
}

static void keeper_lock(void) {
    while (atomic_exchange_explicit(&keeper.busy, 1, memory_order_acquire)) {}
}

static void keeper_unlock(void) { atomic_store_explicit(&keeper.busy, 0, memory_order_release); }

void guest_vdso_clock_setup(const GuestVdsoCounter *counter) {
    keeper.counter = *counter;
}

// The counter and the host's monotonic clock at about the same moment: of three reads, the one
// whose two counter reads are closest.
static void sample(uint64_t *count, int64_t *ns) {
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < 3; ++i) {
        uint64_t before = keeper.counter.read();
        int64_t host = host_clock_monotonic_ns();
        uint64_t after = keeper.counter.read();
        if (after - before < best) {
            best = after - before;
            *count = before + best / 2;
            *ns = host;
        }
    }
}

// The kept page, its access made writable (`locked`: under the address space's lock, which the
// caller then holds), or NULL when it is no longer there: the guest unmapped it, or put other
// memory there. *access is what to give it back. Under the keeper's lock, the address space's is
// only tried, never waited for: the keeper's lock is taken under it elsewhere (the attach of an
// execve, which holds it for writing), and a thread of another guest process of the host process
// (refactor/22-single-process.md, section 15) refreshing here would wait for the execve while the
// execve spins for the keeper. Busy: NULL and `*busy`, the refresh is left for the next tick.
static VdsoClockData *open_page(int locked, unsigned *access, int *busy) {
    GuestMemory *memory = keeper.space.memory;
    if (locked && !kernel_rwlock_try_read_lock(keeper.lock)) {
        *busy = 1;
        return NULL;
    }
    size_t index;
    uint64_t page = memory->page_size;
    if (mm_find_region(memory, keeper.base, &index)) {
        GuestRegion region = *guest_region_at(memory, index);
        unsigned char *bytes = guest_memory_data(memory, keeper.base);
        VdsoClockData *vvar = (VdsoClockData *)(bytes + VDSO_VVAR_OFFSET);
        *access = mm_host_access(region.permissions);
        if ((region.permissions & GUEST_READ) && keeper.base + page - region.start.value <= region.size &&
            !memcmp(bytes, "\177ELF", 4) && vvar->version == VDSO_VERSION &&
            ((*access & GUEST_WRITE) ||
             !keeper.space.host->protect(&keeper.space, keeper.base, page, *access | GUEST_WRITE)))
            return vvar;
    }
    if (locked) kernel_rwlock_read_unlock(keeper.lock);
    keeper.base = 0; // not to be looked for again
    return NULL;
}

static void close_page(int locked, unsigned access) {
    if (!(access & GUEST_WRITE))
        keeper.space.host->protect(&keeper.space, keeper.base, keeper.space.memory->page_size, access);
    if (locked) kernel_rwlock_read_unlock(keeper.lock);
}

static void seq_begin(VdsoClockData *vvar) {
    atomic_store_explicit((_Atomic uint32_t *)&vvar->seq, vvar->seq | 1, memory_order_seq_cst);
}

static void seq_end(VdsoClockData *vvar) {
    atomic_store_explicit((_Atomic uint32_t *)&vvar->seq, vvar->seq + 1, memory_order_release);
}

// Writes the page from the sample (`count`, the guest's monotonic `mono_ns` and the realtime
// `realtime_ns` then) at `rate`, under its seqlock. The base is the counter read again once the
// sequence is odd: a reader that saw the old parameters read its counter before that, and the new
// parameters start no lower than the old ones there, so no reader sees time go back.
static void publish(VdsoClockData *vvar, uint64_t count, int64_t mono_ns, int64_t realtime_ns, uint64_t rate) {
    seq_begin(vvar);
    uint64_t now = keeper.counter.read();
    int64_t base = mono_ns + (int64_t)scale(now - count, rate);
    uint64_t mult = rate;
    if (keeper.published) {
        int64_t shown = keeper.base_ns + (int64_t)(now > keeper.base_count ? scale(now - keeper.base_count, keeper.mult) : 0);
        if (shown > base) {
            // Ahead of the host: on from where it is, slower until the host catches up.
            int64_t ahead = shown - base < MAX_SLEW_NS ? shown - base : MAX_SLEW_NS;
            base = shown;
#if defined(__SIZEOF_INT128__)
            mult = (uint64_t)(((unsigned __int128)rate * (uint64_t)(SLEW_HORIZON_NS - ahead)) / SLEW_HORIZON_NS);
#else
            mult = (uint64_t)(((double)rate * (double)(SLEW_HORIZON_NS - ahead)) / (double)SLEW_HORIZON_NS);
#endif
        }
    }
    keeper.published = 1;
    keeper.base_count = now;
    keeper.base_ns = base;
    keeper.mult = mult;
    vvar->mult = mult;
    vvar->shift = VDSO_X86_CLOCK_SHIFT;
    vvar->mono_base_cnt = now;
    vvar->mono_base_ns = (uint64_t)base;
    vvar->rt_offset_ns = realtime_ns - mono_ns;
    vvar->freq_hz = rate_of(UINT64_C(1000000000), rate); // for the reader's information: counts per second
    vvar->enabled = 1;
    seq_end(vvar);
}

static void refresh(void) {
    keeper_lock();
    if (!keeper.base || keeper.suspended) goto done;
    if (!keeper.counter.hz && !keeper.rate && keeper.sampled &&
        host_clock_monotonic_ns() - keeper.first_ns < CALIBRATION_NS)
        goto done; // not yet long enough to measure
    uint64_t count = 0;
    int64_t host_ns = 0;
    sample(&count, &host_ns);
    keeper.wall_generation = atomic_load(&kernel_clock_wall()->generation);
    int64_t realtime_ns = kernel_clock_realtime_ns();
    if (!keeper.sampled) {
        keeper.sampled = 1;
        keeper.first_count = count;
        keeper.first_ns = host_ns;
    }
    int64_t span = host_ns - keeper.first_ns;
    if (keeper.counter.hz) keeper.rate = rate_of(UINT64_C(1000000000), keeper.counter.hz);
    else if (span >= CALIBRATION_NS && count > keeper.first_count) keeper.rate = rate_of((uint64_t)span, count - keeper.first_count);
    unsigned access;
    int busy = 0;
    VdsoClockData *vvar = keeper.rate ? open_page(1, &access, &busy) : NULL;
    if (!vvar) goto done; // busy: `due` is as it was, and the next tick tries again
    publish(vvar, count, host_ns + kernel_clock_offset_ns(), realtime_ns, keeper.rate);
    close_page(1, access);
    int64_t interval = span / 4 < MIN_INTERVAL_NS ? MIN_INTERVAL_NS : span / 4 > MAX_INTERVAL_NS ? MAX_INTERVAL_NS : span / 4;
    atomic_store_explicit(&keeper.due, host_clock_coarse_ns() + interval, memory_order_relaxed);
done:
    keeper_unlock();
}

// A copy of the page made while it was written (a fork in the middle of a refresh) is left with
// its sequence odd, where every reader would wait for good: it is made whole again, off. The
// caller is alone in the process (attach, the child of a fork).
static void repair(void) {
    const VdsoClockData *copy = (const VdsoClockData *)((const unsigned char *)guest_memory_data(keeper.space.memory, keeper.base) +
                                                        VDSO_VVAR_OFFSET);
    unsigned access;
    int busy = 0;
    VdsoClockData *vvar = copy->seq & 1 ? open_page(0, &access, &busy) : NULL;
    if (!vvar) return;
    vvar->enabled = 0;
    seq_end(vvar);
    close_page(0, access);
}

void guest_vdso_clock_attach(const MmSpace *space, KernelRwLock *lock, GuestAddress base, uint32_t version) {
    keeper_lock();
    keeper.base = 0;
    if (version == VDSO_VERSION && keeper.counter.read && base.value) {
        keeper.space = *space;
        keeper.lock = lock;
        keeper.base = base.value;
        // A page that is on (a fork child's copy of its parent's) is where to continue from.
        const unsigned char *page = guest_memory_data(space->memory, base.value);
        const VdsoClockData *vvar = (const VdsoClockData *)(page + VDSO_VVAR_OFFSET);
        repair();
        if (!keeper.published && vvar->enabled && vvar->shift == VDSO_X86_CLOCK_SHIFT && vvar->mult) {
            keeper.published = 1;
            keeper.rate = keeper.mult = vvar->mult;
            keeper.base_count = vvar->mono_base_cnt;
            keeper.base_ns = (int64_t)vvar->mono_base_ns;
        }
        atomic_store_explicit(&keeper.due, 0, memory_order_relaxed);
    }
    keeper_unlock();
}

void guest_vdso_clock_tick(void) {
    if (!__atomic_load_n(&keeper.base, __ATOMIC_RELAXED)) return;
    if (host_clock_coarse_ns() < atomic_load_explicit(&keeper.due, memory_order_relaxed) &&
        atomic_load_explicit(&kernel_clock_wall()->generation, memory_order_relaxed) == keeper.wall_generation)
        return;
    refresh();
}

void guest_vdso_clock_changed(void) {
    atomic_store_explicit(&keeper.due, 0, memory_order_relaxed);
    guest_vdso_clock_tick();
}

void guest_vdso_clock_forked(void) {
    if (keeper.base) repair();
    atomic_store_explicit(&keeper.due, 0, memory_order_relaxed);
    keeper_unlock();
}

void guest_vdso_clock_suspend(void) {
    keeper_lock();
    unsigned access;
    int busy = 0;
    // The process is frozen: no thread changes its mappings, and the freezer may hold their lock.
    VdsoClockData *vvar = keeper.base && !keeper.suspended ? open_page(0, &access, &busy) : NULL;
    if (vvar) {
        seq_begin(vvar);
        vvar->enabled = 0;
        seq_end(vvar);
        close_page(0, access);
    }
    keeper.suspended = 1;
    keeper_unlock();
}

void guest_vdso_clock_resume(void) {
    keeper_lock();
    keeper.suspended = 0;
    atomic_store_explicit(&keeper.due, 0, memory_order_relaxed);
    keeper_unlock();
}

GuestAddress guest_vdso_clock_page(uint32_t *version) {
    *version = keeper.base ? VDSO_VERSION : 0;
    return (GuestAddress){keeper.base};
}

void guest_vdso_clock_detach(const GuestMemory *memory) {
    keeper_lock();
    if (keeper.space.memory == memory) {
        keeper.base = 0;
        keeper.space = (MmSpace){0};
    }
    keeper_unlock();
}
