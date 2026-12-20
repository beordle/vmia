// What of a tree of AArch64 programs the IR's AArch64 front end (arch/aarch64/lift.c) cannot lift:
// every distinct 32-bit word of the executable sections (SHF_EXECINSTR; without section headers,
// the executable PT_LOAD segments) of every AArch64 ELF file under the roots, lifted alone as a
// one-instruction block. A word is unsupported when its block ends in IR_TRAP_UNIMPLEMENTED (the
// lifter has no lowering, or the FP/AdvSIMD helper refuses it at lift time) or IR_TRAP_ILLEGAL.
// The files are only read, never run.
//
//   lift_coverage [--cpu BASELINE] ROOT...
//
// For each unsupported word, one line on stdout, tab-separated:
//   WORD STATUS FEATURE ADVERTISED EL0 OCCURRENCES FILES EXAMPLE
// STATUS is "unimplemented" or "illegal"; FEATURE what the word needs of the CPU
// (arch/aarch64/insn_isa.c: "-" for nothing beyond ARMv8.0, "unrecorded" for an encoding no
// feature defines) and ADVERTISED whether the guest's model (BASELINE, default armv8-crypto: what
// the Linux x86-64 worker shows an AArch64 guest, as no host CPU of that machine can be asked) has
// it: "no" is what Linux would refuse too (SIGILL), "nop" a hint the model lacks, which runs as a
// NOP. EL0 is "undef" for what no CPU executes at EL0 (HVC, SMC, HLT, DCPS, ERET, SYSL, the system
// registers and SYS operations of EL1 and up but the ID registers Linux emulates, and the
// unallocated system encodings): SIGILL too.
// A summary goes to stderr; the script adds what llvm-mc decodes with the model's features only.
// tests/arch/aarch64/lift_coverage.sh builds this, names the words with llvm-mc and groups them
// (refactor/56-host-emit.md, section 7, "AArch64 前端的浮点和 AdvSIMD").

#include "abi/cpu_model.h"
#include "abi/isa_policy.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/lift.h"

#include <elf.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uint32_t word, used;
    uint32_t count, files, last_file, example;
} Entry;

static Entry *table;
static size_t table_cap, table_len;
static char **paths;
static size_t npaths, paths_cap;
static uint32_t file_id;
static unsigned long long total_words;

static uint32_t hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static void grow(void) {
    Entry *old = table;
    size_t old_cap = table_cap;
    table_cap = table_cap ? table_cap * 2 : (size_t)1 << 20;
    table = calloc(table_cap, sizeof *table);
    if (!table) {
        perror("calloc");
        exit(1);
    }
    size_t mask = table_cap - 1;
    for (size_t j = 0; j < old_cap; ++j) {
        if (!old[j].used) continue;
        size_t i = hash32(old[j].word) & mask;
        while (table[i].used) i = (i + 1) & mask;
        table[i] = old[j];
    }
    free(old);
}

static void add_word(uint32_t word) {
    if (table_len * 2 >= table_cap) grow();
    size_t mask = table_cap - 1;
    for (size_t i = hash32(word) & mask;; i = (i + 1) & mask) {
        Entry *e = &table[i];
        if (!e->used) {
            *e = (Entry){.word = word, .used = 1, .count = 1, .files = 1, .last_file = file_id, .example = file_id};
            ++table_len;
            return;
        }
        if (e->word == word) {
            ++e->count;
            if (e->last_file != file_id) {
                e->last_file = file_id;
                ++e->files;
            }
            return;
        }
    }
}

static void add_range(const unsigned char *base, size_t size, uint64_t off, uint64_t len) {
    if (off > size || len > size - off) return;
    for (uint64_t p = (off + 3u) & ~UINT64_C(3); p + 4u <= off + len; p += 4u) {
        uint32_t w;
        memcpy(&w, base + p, 4);
        add_word(w);
        ++total_words;
    }
}

static void scan_elf(const unsigned char *m, size_t size) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)m;
    int found = 0;
    if (eh->e_shoff && eh->e_shentsize == sizeof(Elf64_Shdr) && eh->e_shoff < size &&
        (size - eh->e_shoff) / sizeof(Elf64_Shdr) >= eh->e_shnum) {
        const Elf64_Shdr *sh = (const Elf64_Shdr *)(m + eh->e_shoff);
        for (unsigned i = 0; i < eh->e_shnum; ++i) {
            if (sh[i].sh_type != SHT_PROGBITS || !(sh[i].sh_flags & SHF_EXECINSTR)) continue;
            add_range(m, size, sh[i].sh_offset, sh[i].sh_size);
            found = 1;
        }
    }
    if (!found && eh->e_phoff && eh->e_phentsize == sizeof(Elf64_Phdr) && eh->e_phoff < size &&
        (size - eh->e_phoff) / sizeof(Elf64_Phdr) >= eh->e_phnum) {
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(m + eh->e_phoff);
        for (unsigned i = 0; i < eh->e_phnum; ++i)
            if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X)) add_range(m, size, ph[i].p_offset, ph[i].p_filesz);
    }
}

static int visit(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)ftw;
    if (type != FTW_F || !S_ISREG(st->st_mode) || st->st_size < (off_t)sizeof(Elf64_Ehdr)) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char head[sizeof(Elf64_Ehdr)];
    Elf64_Ehdr eh;
    if (pread(fd, head, sizeof head, 0) != (ssize_t)sizeof head || memcmp(head, ELFMAG, SELFMAG) != 0 ||
        head[EI_CLASS] != ELFCLASS64 || head[EI_DATA] != ELFDATA2LSB ||
        (memcpy(&eh, head, sizeof eh), eh.e_machine != EM_AARCH64)) {
        close(fd);
        return 0;
    }
    void *m = mmap(NULL, (size_t)st->st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return 0;
    if (npaths == paths_cap) {
        paths_cap = paths_cap ? paths_cap * 2 : 1024;
        paths = realloc(paths, paths_cap * sizeof *paths);
        if (!paths) {
            perror("realloc");
            exit(1);
        }
    }
    paths[npaths] = strdup(path);
    file_id = (uint32_t)npaths++;
    scan_elf(m, (size_t)st->st_size);
    munmap(m, (size_t)st->st_size);
    return 0;
}

// Whether `insn` is undefined at EL0 whatever the CPU's features (see above).
static int el0_undefined(uint32_t insn) {
    if ((insn & 0xff000000u) == 0xd4000000u) { // exception generation: SVC and BRK only
        unsigned opc = (insn >> 21) & 7u, ll = insn & 3u;
        return !((opc == 0 && ll == 1) || (opc == 1 && ll == 0));
    }
    if ((insn & 0xfe9ffc1fu) == 0xd69f0000u) return 1;  // ERET, ERETAA, ERETAB, DRPS
    if ((insn & 0xffc00000u) == 0xd5400000u) return 1;  // MSRR, MRRS, SYSP (128-bit system registers)
    if ((insn & 0xffc00000u) != 0xd5000000u) return 0;
    unsigned l = (insn >> 21) & 1u, op0 = (insn >> 19) & 3u, op1 = (insn >> 16) & 7u, crn = (insn >> 12) & 15u;
    unsigned op2 = (insn >> 5) & 7u;
    unsigned crm = (insn >> 8) & 15u;
    if (op0 == 0) { // hints, barriers (op1 3), MSR (immediate) but SPSel, DAIF*, PAN...; nothing with L
        if (l || crn < 2 || crn > 4) return 1;
        return crn == 4 ? (op1 != 3 || op2 == 6 || op2 == 7) : op1 != 3;
    }
    if (op0 == 1) // SYSL; SYS of EL1 and up; at EL0 only the DC and IC operations (CRn 7)
        return l || op1 != 3 || crn != 7 || !(crm == 3 || crm == 4 || crm == 5 || (crm >= 10 && crm <= 14));
    // MRS, MSR (register): the ID registers Linux emulates, and the EL0 ones: CTR and DCZID, NZCV,
    // FPCR, FPSR and the PSTATE fields, the PMU's, TPIDR*, the generic timer's.
    if (op0 == 3 && op1 == 0 && crn == 0) return 0;
    return op0 != 3 || op1 != 3 || !(crn == 0 || crn == 4 || crn == 9 || crn == 13 || crn == 14);
}

static uint32_t current_word;
static size_t fetch_word(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    (void)ctx;
    if (pc != 0x400000u || max < 4) return 0;
    memcpy(out, &current_word, 4);
    return 4;
}

int main(int argc, char **argv) {
    const char *cpu_name = "armv8-crypto";
    int argi = 1;
    if (argi + 1 < argc && !strcmp(argv[argi], "--cpu")) {
        cpu_name = argv[argi + 1];
        argi += 2;
    }
    if (argi >= argc) {
        fprintf(stderr, "usage: lift_coverage [--cpu BASELINE] ROOT...\n");
        return 2;
    }
    int baseline = guest_cpu_baseline_parse(GUEST_AARCH64, cpu_name);
    GuestCpuModel cpu;
    const char *err = baseline < 0 ? "no such baseline"
                                   : guest_cpu_model_init(&cpu, GUEST_AARCH64, (GuestCpuBaseline)baseline, NULL, NULL);
    if (err) {
        fprintf(stderr, "lift_coverage: --cpu %s: %s\n", cpu_name, err);
        return 2;
    }
    for (; argi < argc; ++argi) nftw(argv[argi], visit, 64, FTW_PHYS);

    IrBlock b;
    ir_block_init(&b, &aarch64_ir_guest);
    AArch64LiftSource src = {NULL, fetch_word};
    AArch64LiftOptions opt = {.max_insns = 1, .no_optimize = 1};
    unsigned long long n_ok = 0, n_bad = 0, occ_bad = 0, n_unadv = 0, occ_unadv = 0, n_adv = 0, occ_adv = 0;
    for (size_t i = 0; i < table_cap; ++i) {
        const Entry *e = &table[i];
        if (!e->used) continue;
        current_word = e->word;
        if (aarch64_lift_block(&b, 0x400000u, &src, &opt) != 0) {
            fprintf(stderr, "lift_coverage: %08x: the lifter ran out of memory\n", e->word);
            return 1;
        }
        const char *status = NULL;
        if (b.term.kind == IR_TERM_TRAP && b.term.trap == IR_TRAP_UNIMPLEMENTED) status = "unimplemented";
        else if (b.term.kind == IR_TERM_TRAP && b.term.trap == IR_TRAP_ILLEGAL) status = "illegal";
        if (!status) {
            ++n_ok;
            continue;
        }
        ++n_bad;
        occ_bad += e->count;
        GuestIsaRequirement req = aarch64_isa_requirement(e->word);
        const char *feature = req.feature == GUEST_CPU_FEATURE_NONE         ? "-"
                              : req.feature == GUEST_CPU_FEATURE_UNRECORDED ? "unrecorded"
                                                                            : guest_cpu_feature_name(GUEST_AARCH64, req.feature);
        int have = guest_cpu_words_have(cpu.words, req.feature);
        const char *adv = have ? "yes" : req.legacy ? "nop" : "no";
        int el0 = !el0_undefined(e->word);
        if ((!have && !req.legacy) || !el0) {
            ++n_unadv;
            occ_unadv += e->count;
        } else {
            ++n_adv;
            occ_adv += e->count;
        }
        printf("%08x\t%s\t%s\t%s\t%s\t%u\t%u\t%s\n", e->word, status, feature ? feature : "?", adv,
               el0 ? "ok" : "undef", e->count, e->files, paths[e->example]);
    }
    ir_block_destroy(&b);
    fprintf(stderr,
            "lift_coverage: %zu AArch64 ELF files, %llu instruction words, %zu distinct (model %s)\n"
            "  lifted: %llu distinct\n"
            "  not lifted: %llu distinct (%llu occurrences)\n"
            "    needing what the model does not advertise, or undefined at EL0: %llu distinct (%llu occurrences)\n"
            "    the rest (before llvm-mc's look at them): %llu distinct (%llu occurrences)\n",
            npaths, total_words, table_len, cpu_name, n_ok, n_bad, occ_bad, n_unadv, occ_unadv, n_adv, occ_adv);
    return 0;
}
