// vmia-aot-build: builds translations made ahead of time (refactor/39-aot.md; engine/shadow/share_aot.h)
// from a profile of the units that ran and the files they are of, with the translator of the guest's
// instruction set and the target's (engine/aot/aot.h).
//
//   vmia-aot-build -o OUT [--target ARCH] [--guest ARCH] [-p PROFILE]... [--cpu BASELINE] [--window MODE]
//                  (--root DIR | FILE...)
//
//   -o OUT           the image to write; an image of modules (WebAssembly) writes its modules into the
//                    directory OUT.d, each as HEX.wasm, HEX its SHA-256
//   --target ARCH    what the code runs on: aarch64 (default)
//   --guest ARCH     the guest's instruction set: x86_64 for wasm32, else the target's (default)
//   -p PROFILE       a profile (shadow_aot_profile_format: what an engine or the WebAssembly worker
//                    ran); several are joined. Default: the standard input
//   --cpu BASELINE   the CPU baseline the guest is held to (aarch64: armv8, armv8-crypto, ..., on a
//                    device that has all of it, default none held)
//   --window MODE    aarch64: the guest window the code runs in: none, linear, linear4g (default: a
//                    guest process's window on a device), chunked:SHIFT
//   --root DIR       the files are those under DIR (a base image's root, as packaged); or the FILEs
//
// Translators (guest on target): aarch64 on aarch64, the shadow translator (aarch64_shadow_aot).
//
// A file is matched to the profile's regions by its content (size and SHA-256), wherever it is:
// a file that changed since the profile was made matches nothing, and its units are left out.
// Prints what it built. Runs on any host: the translators are a library of the build machine.
//
// Exit status: 0, 1 when nothing could be built (a profile that is not one, no file, no memory),
// 2 for a command line it does not understand.

#define _POSIX_C_SOURCE 200809L

#include "core/util/sha256.h"
#include "engine/aot/aot.h"
#include "engine/aot/ir_wasm.h"
#include "engine/shadow/aarch64_aot.h"
#include "engine/shadow/share_aot.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// shadow_entry.S is the device's: only aarch64_build_bank_header refers to it, which a build never
// calls (the engine writes a bank's header where it runs).
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

static const AotTranslator *const translators[] = {&aarch64_shadow_aot, &x86_64_wasm_aot};

static const struct {
    const char *name;
    unsigned arch;
} arches[] = {{"x86_64", SHADOW_ARCH_X86_64}, {"aarch64", SHADOW_ARCH_AARCH64}, {"wasm32", SHADOW_ARCH_WASM32}};

static unsigned arch_named(const char *name) {
    for (size_t i = 0; i < sizeof(arches) / sizeof(arches[0]); ++i)
        if (!strcmp(arches[i].name, name)) return arches[i].arch;
    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: vmia-aot-build -o OUT [--target ARCH] [--guest ARCH] [-p PROFILE]... "
                    "[--elf FILE[@HEXBASE]]... [--keep-all] [--shard-blocks N] [--jobs N] [--cpu BASELINE] [--window MODE] "
                    "[--opt default|aggressive|max] [--wasm-opt PATH] [--root DIR | FILE...]\n");
    exit(2);
}

static char *read_all(FILE *in, size_t *size) {
    size_t capacity = 1 << 16, used = 0;
    char *text = malloc(capacity);
    while (text) {
        size_t n = fread(text + used, 1, capacity - used, in);
        used += n;
        if (used < capacity) break;
        char *grown = realloc(text, capacity *= 2);
        if (!grown) free(text);
        text = grown;
    }
    *size = used;
    return text;
}

// The profile's units, and the regions they are of (each once).
static ShadowAotProfileUnit *units;
static size_t unit_count;
static AotRegion *regions;
static size_t region_count;
static unsigned char **region_bytes; // NULL until a file of its content is found

static int read_profile(FILE *in, const char *name) {
    size_t size, line = 0;
    char *text = read_all(in, &size);
    ShadowAotProfileUnit *more;
    size_t count;
    if (!text || shadow_aot_profile_parse(text, size, &more, &count, &line)) {
        fprintf(stderr, "vmia-aot-build: %s: not a profile (line %zu)\n", name, line);
        free(text);
        return -1;
    }
    free(text);
    ShadowAotProfileUnit *all = realloc(units, (unit_count + count + 1) * sizeof(*all));
    if (!all) return -1;
    memcpy(all + unit_count, more, count * sizeof(*more));
    free(more);
    units = all;
    unit_count += count;
    return 0;
}

static int same_region(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin &&
           a->start == b->start && a->end == b->end;
}

static int collect_regions(void) {
    for (size_t i = 0; i < unit_count; ++i) {
        size_t r = 0;
        while (r < region_count && !same_region(&regions[r].key, &units[i].key)) ++r;
        if (r < region_count) continue;
        AotRegion *grown = realloc(regions, (region_count + 1) * sizeof(*grown));
        unsigned char **bytes = realloc(region_bytes, (region_count + 1) * sizeof(*bytes));
        if (grown) regions = grown;
        if (bytes) region_bytes = bytes;
        if (!grown || !bytes) return -1;
        regions[region_count] = (AotRegion){.key = units[i].key};
        region_bytes[region_count++] = NULL;
    }
    return 0;
}

static size_t files_matched;

// ---- Static ELF64 function discovery (--elf FILE[@HEXBASE]) -------------------------------------
// Discovers function entry points from e_entry, .symtab/.dynsym (STT_FUNC), and .eh_frame FDEs
// (which remain intact even in stripped x86-64/AArch64 C/C++/Rust binaries), seeding the AOT
// translator's BFS CFG builder without needing a runtime profile.

static uint16_t elf_u16(const unsigned char *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t elf_u32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t elf_u64(const unsigned char *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static uint64_t read_uleb128(const unsigned char *p, size_t end, size_t *pos) {
    uint64_t v = 0;
    unsigned shift = 0;
    while (*pos < end) {
        unsigned char b = p[(*pos)++];
        if (shift < 64) v |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) break;
        shift += 7;
    }
    return v;
}

static int64_t read_sleb128(const unsigned char *p, size_t end, size_t *pos) {
    uint64_t v = 0;
    unsigned shift = 0;
    unsigned char b = 0;
    while (*pos < end) {
        b = p[(*pos)++];
        if (shift < 64) v |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u)) break;
    }
    if (shift < 64 && (b & 0x40u)) v |= ~(uint64_t)0 << shift;
    return (int64_t)v;
}

static int read_eh_ptr(const unsigned char *p, size_t end, size_t *pos, uint8_t enc,
                       uint64_t sec_vaddr, uint64_t *out) {
    if (enc == 0xffu) return -1; // DW_EH_PE_omit
    size_t field_off = *pos;
    uint64_t val = 0;
    int is_signed = 0;
    switch (enc & 0x0fu) {
    case 0x00u: // absptr (8 bytes on ELF64)
    case 0x04u: // udata8
        if (end - *pos < 8) return -1;
        val = elf_u64(p + *pos);
        *pos += 8;
        break;
    case 0x01u: // uleb128
        val = read_uleb128(p, end, pos);
        break;
    case 0x02u: // udata2
        if (end - *pos < 2) return -1;
        val = elf_u16(p + *pos);
        *pos += 2;
        break;
    case 0x03u: // udata4
        if (end - *pos < 4) return -1;
        val = elf_u32(p + *pos);
        *pos += 4;
        break;
    case 0x09u: // sleb128
        val = (uint64_t)read_sleb128(p, end, pos);
        is_signed = 1;
        break;
    case 0x0au: // sdata2
        if (end - *pos < 2) return -1;
        val = (uint64_t)(int64_t)(int16_t)elf_u16(p + *pos);
        *pos += 2;
        is_signed = 1;
        break;
    case 0x0bu: // sdata4
        if (end - *pos < 4) return -1;
        val = (uint64_t)(int64_t)(int32_t)elf_u32(p + *pos);
        *pos += 4;
        is_signed = 1;
        break;
    case 0x0cu: // sdata8
        if (end - *pos < 8) return -1;
        val = elf_u64(p + *pos);
        *pos += 8;
        is_signed = 1;
        break;
    default:
        return -1;
    }
    (void)is_signed;
    switch (enc & 0x70u) {
    case 0x00u: break; // absptr
    case 0x10u: val = sec_vaddr + (uint64_t)field_off + val; break; // pcrel
    case 0x30u: val = sec_vaddr + val; break; // datarel
    default: return -1;
    }
    *out = val;
    return 0;
}

typedef struct {
    size_t offset;
    uint8_t fde_enc;
} EhCie;

typedef struct {
    uint64_t *items;
    size_t count, cap;
} U64Vec;

static void u64vec_push(U64Vec *v, uint64_t x) {
    if (!x) return;
    if (v->count == v->cap) {
        size_t next = v->cap ? v->cap * 2 : 1024;
        uint64_t *g = realloc(v->items, next * sizeof(*g));
        if (!g) return;
        v->items = g;
        v->cap = next;
    }
    v->items[v->count++] = x;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static void scan_eh_frame(const unsigned char *sec, size_t sec_size, uint64_t sec_vaddr, U64Vec *entries) {
    EhCie *cies = NULL;
    size_t cie_count = 0, cie_cap = 0;
    size_t pos = 0;
    while (pos + 4 <= sec_size) {
        size_t rec_start = pos;
        uint32_t len32 = elf_u32(sec + pos);
        pos += 4;
        if (len32 == 0) break; // terminator
        uint64_t rec_len = len32;
        if (len32 == 0xffffffffu) {
            if (pos + 8 > sec_size) break;
            rec_len = elf_u64(sec + pos);
            pos += 8;
        }
        if (rec_len < 4 || rec_len > sec_size - pos) break;
        size_t rec_end = pos + (size_t)rec_len;
        size_t id_pos = pos;
        uint32_t cie_id = elf_u32(sec + pos);
        pos += 4;
        if (cie_id == 0) {
            // CIE record
            uint8_t fde_enc = 0x00u; // default absptr
            if (pos < rec_end) {
                uint8_t version = sec[pos++];
                (void)version;
                const char *aug = (const char *)(sec + pos);
                size_t aug_start = pos;
                while (pos < rec_end && sec[pos] != 0) ++pos;
                if (pos < rec_end) ++pos; // NUL
                size_t aug_len = (pos > aug_start) ? (pos - aug_start - 1) : 0;
                if (aug_len > 0 && aug[0] == 'z') {
                    if (version >= 4 && pos + 2 <= rec_end) pos += 2; // address_size, segment_size
                    (void)read_uleb128(sec, rec_end, &pos); // code_alignment_factor
                    (void)read_sleb128(sec, rec_end, &pos); // data_alignment_factor
                    if (version == 1) { if (pos < rec_end) ++pos; }
                    else (void)read_uleb128(sec, rec_end, &pos); // return_address_register
                    uint64_t adata_len = read_uleb128(sec, rec_end, &pos);
                    size_t adata_end = (adata_len <= rec_end - pos) ? (pos + (size_t)adata_len) : rec_end;
                    for (size_t ai = 1; ai < aug_len && pos < adata_end; ++ai) {
                        if (aug[ai] == 'L') {
                            ++pos; // LSDA encoding byte
                        } else if (aug[ai] == 'P') {
                            uint8_t penc = sec[pos++];
                            uint64_t dummy = 0;
                            if (read_eh_ptr(sec, adata_end, &pos, penc, sec_vaddr, &dummy)) break;
                        } else if (aug[ai] == 'R') {
                            fde_enc = sec[pos++];
                        } else if (aug[ai] == 'S') {
                            // signal frame flag: no payload
                        } else {
                            break;
                        }
                    }
                }
            }
            if (cie_count == cie_cap) {
                size_t next = cie_cap ? cie_cap * 2 : 32;
                EhCie *g = realloc(cies, next * sizeof(*g));
                if (g) { cies = g; cie_cap = next; }
            }
            if (cie_count < cie_cap) cies[cie_count++] = (EhCie){.offset = rec_start, .fde_enc = fde_enc};
        } else {
            // FDE record: cie_id is distance backward from id_pos to its CIE.
            uint8_t fde_enc = 0x00u;
            if (cie_id <= id_pos) {
                size_t cie_off = id_pos - cie_id;
                for (size_t ci = cie_count; ci > 0; --ci) {
                    if (cies[ci - 1].offset == cie_off) {
                        fde_enc = cies[ci - 1].fde_enc;
                        break;
                    }
                }
            }
            uint64_t pc_begin = 0;
            if (!read_eh_ptr(sec, rec_end, &pos, fde_enc, sec_vaddr, &pc_begin) && pc_begin)
                u64vec_push(entries, pc_begin);
        }
        pos = rec_end;
    }
    free(cies);
}

static int add_elf_units(const char *spec, int window_key) {
    char *path = strdup(spec);
    if (!path) return -1;
    int has_base = 0;
    uint64_t custom_base = 0;
    char *at = strrchr(path, '@');
    if (at && at[1]) {
        char *endp = NULL;
        unsigned long long parsed = strtoull(at + 1, &endp, 0);
        if (endp && *endp == '\0') {
            has_base = 1;
            custom_base = (uint64_t)parsed;
            *at = '\0';
        }
    }
    FILE *in = fopen(path, "rb");
    if (!in) {
        fprintf(stderr, "vmia-aot-build: --elf %s: %s\n", path, strerror(errno));
        free(path);
        return -1;
    }
    size_t fsize = 0;
    unsigned char *file = (unsigned char *)read_all(in, &fsize);
    fclose(in);
    if (!file || fsize < 64 || memcmp(file, "\177ELF\2\1\1", 7) != 0) {
        fprintf(stderr, "vmia-aot-build: --elf %s: not a little-endian ELF64 binary\n", path);
        free(file);
        free(path);
        return -1;
    }
    uint16_t e_type = elf_u16(file + 16);
    uint64_t e_entry = elf_u64(file + 24);
    uint64_t e_phoff = elf_u64(file + 32);
    uint64_t e_shoff = elf_u64(file + 40);
    uint16_t e_phentsize = elf_u16(file + 54);
    uint16_t e_phnum = elf_u16(file + 56);
    uint16_t e_shentsize = elf_u16(file + 58);
    uint16_t e_shnum = elf_u16(file + 60);
    uint16_t e_shstrndx = elf_u16(file + 62);

    if (e_phentsize < 56 || !e_phnum || e_phoff > fsize ||
        (uint64_t)e_phnum > (fsize - e_phoff) / e_phentsize) {
        fprintf(stderr, "vmia-aot-build: --elf %s: invalid program headers\n", path);
        free(file);
        free(path);
        return -1;
    }

    // Compute lowest PT_LOAD vaddr (page-aligned) to match VMIA's kernel_image_load() bias.
    uint64_t min_vaddr = UINT64_MAX;
    for (uint16_t i = 0; i < e_phnum; ++i) {
        const unsigned char *ph = file + e_phoff + (size_t)i * e_phentsize;
        if (elf_u32(ph) != 1u) continue; // PT_LOAD
        uint64_t v = elf_u64(ph + 16) & ~UINT64_C(4095);
        if (v < min_vaddr) min_vaddr = v;
    }
    if (min_vaddr == UINT64_MAX) min_vaddr = 0;
    // Match MM_ARENA_PROGRAMS (0x400000000000) for ET_DYN PIE executables; 0 for ET_EXEC.
    uint64_t default_base = (e_type == 2u) ? min_vaddr : UINT64_C(0x400000000000);
    uint64_t load_bias = (has_base ? custom_base : default_base) - min_vaddr;

    ShadowContentIdentity content = {.size = fsize};
    sha256(file, fsize, content.sha256);

    // Collect executable PT_LOAD segments.
    typedef struct {
        uint64_t vaddr, len, file_off;
        ShadowShareRegionKey key;
    } ExecSeg;
    ExecSeg segs[64];
    size_t seg_count = 0;
    for (uint16_t i = 0; i < e_phnum && seg_count < 64; ++i) {
        const unsigned char *ph = file + e_phoff + (size_t)i * e_phentsize;
        uint32_t p_type = elf_u32(ph);
        uint32_t p_flags = elf_u32(ph + 4);
        if (p_type != 1u || !(p_flags & 1u)) continue; // PT_LOAD && PF_X
        uint64_t p_offset = elf_u64(ph + 8);
        uint64_t p_vaddr = elf_u64(ph + 16);
        uint64_t p_filesz = elf_u64(ph + 32);
        if (!p_filesz) continue;
        uint64_t sv = p_vaddr & ~UINT64_C(4095);
        uint64_t so = p_offset & ~UINT64_C(4095);
        uint64_t sl = ((p_vaddr + p_filesz - sv) + UINT64_C(4095)) & ~UINT64_C(4095);
        uint64_t start = sv + load_bias;
        ShadowShareRegionKey key;
        if (window_key) {
            unsigned char *wbuf = calloc(1, (size_t)sl);
            if (!wbuf) { free(file); return -1; }
            if (so < fsize) {
                uint64_t avail = fsize - so;
                memcpy(wbuf, file + so, (size_t)(avail < sl ? avail : sl));
            }
            ShadowContentIdentity wcontent = {.size = sl};
            sha256(wbuf, (size_t)sl, wcontent.sha256);
            free(wbuf);
            key = shadow_share_content_key(&wcontent, start, sl, 0);
        } else {
            key = shadow_share_content_key(&content, start, sl, so);
        }
        segs[seg_count++] = (ExecSeg){.vaddr = sv, .len = sl, .file_off = so, .key = key};
    }

    // Collect candidate function entries from e_entry, .symtab/.dynsym (STT_FUNC), and .eh_frame.
    U64Vec entries = {0};
    if (e_entry) u64vec_push(&entries, e_entry);

    if (e_shoff && e_shentsize >= 64 && e_shnum &&
        e_shoff <= fsize && (uint64_t)e_shnum <= (fsize - e_shoff) / e_shentsize) {
        const unsigned char *shstr = NULL;
        size_t shstr_sz = 0;
        if (e_shstrndx < e_shnum) {
            const unsigned char *s = file + e_shoff + (size_t)e_shstrndx * e_shentsize;
            uint64_t off = elf_u64(s + 24), sz = elf_u64(s + 32);
            if (off <= fsize && sz <= fsize - off) {
                shstr = file + off;
                shstr_sz = (size_t)sz;
            }
        }
        for (uint16_t i = 0; i < e_shnum; ++i) {
            const unsigned char *sh = file + e_shoff + (size_t)i * e_shentsize;
            uint32_t sh_name = elf_u32(sh);
            uint32_t sh_type = elf_u32(sh + 4);
            uint64_t sh_addr = elf_u64(sh + 16);
            uint64_t sh_offset = elf_u64(sh + 24);
            uint64_t sh_size = elf_u64(sh + 32);
            uint64_t sh_entsize = elf_u64(sh + 56);
            if (sh_offset > fsize || sh_size > fsize - sh_offset) continue;
            if ((sh_type == 2u || sh_type == 11u) && sh_entsize >= 24) {
                // SHT_SYMTAB / SHT_DYNSYM
                size_t nsyms = (size_t)(sh_size / sh_entsize);
                for (size_t k = 0; k < nsyms; ++k) {
                    const unsigned char *sym = file + sh_offset + k * (size_t)sh_entsize;
                    uint8_t st_info = sym[4];
                    uint16_t st_shndx = elf_u16(sym + 6);
                    uint64_t st_value = elf_u64(sym + 8);
                    if ((st_info & 0xfu) == 2u /* STT_FUNC */ && st_shndx != 0 && st_value != 0)
                        u64vec_push(&entries, st_value);
                }
            } else if (shstr && sh_name < shstr_sz && strcmp((const char *)(shstr + sh_name), ".eh_frame") == 0) {
                scan_eh_frame(file + sh_offset, (size_t)sh_size, sh_addr, &entries);
            }
        }
    }

    size_t added = 0;
    if (entries.count > 0 && seg_count > 0) {
        qsort(entries.items, entries.count, sizeof(uint64_t), cmp_u64);
        size_t uniq = 0;
        for (size_t i = 0; i < entries.count; ++i)
            if (i == 0 || entries.items[i] != entries.items[i - 1]) entries.items[uniq++] = entries.items[i];

        ShadowAotProfileUnit *grown = realloc(units, (unit_count + uniq + 1) * sizeof(*grown));
        if (!grown) {
            free(entries.items);
            free(file);
            free(path);
            return -1;
        }
        units = grown;
        for (size_t i = 0; i < uniq; ++i) {
            uint64_t va = entries.items[i];
            for (size_t s = 0; s < seg_count; ++s) {
                if (va >= segs[s].vaddr && va < segs[s].vaddr + segs[s].len) {
                    units[unit_count++] = (ShadowAotProfileUnit){
                        .key = segs[s].key,
                        .offset = va - segs[s].vaddr,
                    };
                    ++added;
                    break;
                }
            }
        }
    }
    printf("vmia-aot-build: --elf %s (bias 0x%llx): %zu exec segments, %zu function entries seeded\n",
           path, (unsigned long long)load_bias, seg_count, added);
    free(entries.items);
    free(file);
    free(path);
    return 0;
}

// The file `path`: the regions of its content get their bytes.
static void consider(const char *path) {
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return;
    int wanted = 0;
    for (size_t r = 0; r < region_count; ++r) {
        if (region_bytes[r]) continue;
        const ShadowShareRegionKey *k = &regions[r].key;
        if (k->identity[0] == (uint64_t)st.st_size || (k->origin == k->start && k->identity[0] == k->end - k->start))
            wanted = 1;
    }
    if (!wanted) return;
    FILE *in = fopen(path, "rb");
    if (!in) return;
    size_t size;
    char *file = read_all(in, &size);
    fclose(in);
    if (!file) return;
    ShadowContentIdentity content = {.size = size};
    sha256(file, size, content.sha256);
    int matched = 0;
    for (size_t r = 0; r < region_count; ++r) {
        const ShadowShareRegionKey *key = &regions[r].key;
        if (region_bytes[r]) continue;
        ShadowShareRegionKey mine = shadow_share_content_key(&content, key->start, key->end - key->start,
                                                             key->start - key->origin);
        mine.identity[5] = key->identity[5]; // the mode its code runs in, which the file does not say
        if (same_region(&mine, key)) {
            // The region as the guest maps it: the file from start - origin, zeros past its end.
            uint64_t length = key->end - key->start, from = key->start - key->origin;
            unsigned char *bytes = calloc(1, (size_t)length);
            if (!bytes) continue;
            if (from < size) memcpy(bytes, file + from, (size_t)(size - from < length ? size - from : length));
            region_bytes[r] = bytes;
            regions[r].bytes = bytes;
            matched = 1;
            continue;
        }
        // Match window-keyed ELF PT_LOAD PF_X segments (origin == start, identity[0] == length).
        if (key->origin == key->start && key->identity[0] == key->end - key->start &&
            size >= 64 && !memcmp(file, "\x7f" "ELF", 4) && file[4] == 2) {
            const unsigned char *u = (const unsigned char *)file;
            uint64_t e_phoff = elf_u64(u + 32);
            uint16_t e_phentsize = elf_u16(u + 54), e_phnum = elf_u16(u + 56);
            if (e_phoff && e_phentsize >= 56 && e_phoff <= size && (uint64_t)e_phnum <= (size - e_phoff) / e_phentsize) {
                uint64_t length = key->end - key->start;
                for (uint16_t i = 0; i < e_phnum; ++i) {
                    const unsigned char *ph = u + e_phoff + (size_t)i * e_phentsize;
                    if (elf_u32(ph) != 1u || !(elf_u32(ph + 4) & 1u)) continue;
                    uint64_t p_offset = elf_u64(ph + 8), p_vaddr = elf_u64(ph + 16), p_filesz = elf_u64(ph + 32);
                    uint64_t sv = p_vaddr & ~UINT64_C(4095), so = p_offset & ~UINT64_C(4095);
                    uint64_t sl = ((p_vaddr + p_filesz - sv) + UINT64_C(4095)) & ~UINT64_C(4095);
                    if (sl != length) continue;
                    unsigned char *bytes = calloc(1, (size_t)sl);
                    if (!bytes) break;
                    if (so < size) memcpy(bytes, u + so, (size_t)(size - so < sl ? size - so : sl));
                    ShadowContentIdentity wcontent = {.size = sl};
                    sha256(bytes, (size_t)sl, wcontent.sha256);
                    ShadowShareRegionKey wmine = shadow_share_content_key(&wcontent, key->start, sl, 0);
                    wmine.identity[5] = key->identity[5];
                    if (same_region(&wmine, key)) {
                        region_bytes[r] = bytes;
                        regions[r].bytes = bytes;
                        matched = 1;
                        break;
                    }
                    free(bytes);
                }
            }
        }
    }
    files_matched += (size_t)matched;
    if (matched) printf("vmia-aot-build: %s\n", path);
    free(file);
}

static void walk(const char *dir, int depth) {
    if (depth > 64) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        size_t length = strlen(dir) + strlen(entry->d_name) + 2;
        char *path = malloc(length);
        if (!path) continue;
        snprintf(path, length, "%s/%s", dir, entry->d_name);
        struct stat st;
        // Links are followed only to files: a root's links point anywhere on the build machine.
        if (!lstat(path, &st)) {
            if (S_ISDIR(st.st_mode)) walk(path, depth + 1);
            else if (S_ISREG(st.st_mode)) consider(path);
        }
        free(path);
    }
    closedir(d);
}

static int write_file(const char *path, const unsigned char *bytes, size_t size) {
    FILE *file = fopen(path, "wb");
    if (!file || fwrite(bytes, 1, size, file) != size || fclose(file)) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

// The modules of `out` into the directory OUT.d, each named by its SHA-256.
static int write_modules(const char *out_path, const AotOutput *out) {
    size_t length = strlen(out_path) + 3 + 64 + 6;
    char *path = malloc(length);
    if (!path) return -1;
    snprintf(path, length, "%s.d", out_path);
    if (mkdir(path, 0777) && errno != EEXIST) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", path, strerror(errno));
        free(path);
        return -1;
    }
    for (size_t m = 0; m < out->module_count; ++m) {
        char *name = path + strlen(out_path) + 2;
        *name++ = '/';
        for (int b = 0; b < 32; ++b) snprintf(name + 2 * b, 3, "%02x", out->modules[m].sha256[b]);
        memcpy(name + 64, ".wasm", 6);
        if (write_file(path, out->modules[m].bytes, out->modules[m].size)) {
            free(path);
            return -1;
        }
        path[strlen(out_path) + 2] = 0;
    }
    free(path);
    return 0;
}

typedef struct {
    const char *tool;
    size_t modules;
    size_t bytes_before;
    size_t bytes_after;
} WasmOptCtx;

// Runs Binaryen `wasm-opt -O3` in parallel across up to `jobs` workers on all emitted Wasm modules
// in `made`, updating each module's bytes/size/sha256 and patching ShadowAotModule in `made->image`.
static int optimize_modules_parallel(AotOutput *made, AotStats *stats, WasmOptCtx *ctx, int jobs) {
    if (!made->module_count) return 0;
    if (jobs < 1) {
#ifdef _SC_NPROCESSORS_ONLN
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        jobs = (n > 1 && n <= 32) ? (int)n : 8;
#else
        jobs = 8;
#endif
    }
    if ((size_t)jobs > made->module_count) jobs = (int)made->module_count;

    // Locate the ShadowAotModule table inside made->image so we can patch sha256 + bytes in place.
    const ShadowAotHeader *hdr = (const ShadowAotHeader *)made->image;
    size_t mod_off = sizeof(*hdr) + (size_t)hdr->fingerprint_count * sizeof(ShadowShareFingerprint) +
                     (size_t)hdr->region_count * sizeof(ShadowShareRegionKey) +
                     (size_t)hdr->entry_count * sizeof(ShadowShareEntry);
    if (mod_off + made->module_count * sizeof(ShadowAotModule) > made->image_size) return -1;
    ShadowAotModule *mod_table = (ShadowAotModule *)(made->image + mod_off);

    typedef struct {
        pid_t pid;
        size_t idx;
        char in_path[64];
        char out_path[64];
    } Slot;
    Slot *slots = calloc((size_t)jobs, sizeof(*slots));
    if (!slots) return -1;

    size_t next = 0, running = 0;
    int failed = 0;
    while (!failed && (next < made->module_count || running > 0)) {
        while (!failed && running < (size_t)jobs && next < made->module_count) {
            int s = 0;
            while (s < jobs && slots[s].pid != 0) ++s;
            size_t m = next++;
            strcpy(slots[s].in_path, "/tmp/vmia-aot-in-XXXXXX");
            strcpy(slots[s].out_path, "/tmp/vmia-aot-out-XXXXXX");
            int in_fd = mkstemp(slots[s].in_path);
            int out_fd = in_fd >= 0 ? mkstemp(slots[s].out_path) : -1;
            if (in_fd < 0 || out_fd < 0) {
                if (in_fd >= 0) { close(in_fd); unlink(slots[s].in_path); }
                if (out_fd >= 0) { close(out_fd); unlink(slots[s].out_path); }
                failed = 1;
                break;
            }
            close(out_fd);
            FILE *in_f = fdopen(in_fd, "wb");
            if (!in_f || fwrite(made->modules[m].bytes, 1, made->modules[m].size, in_f) != made->modules[m].size ||
                fclose(in_f)) {
                if (in_f) fclose(in_f); else close(in_fd);
                unlink(slots[s].in_path);
                unlink(slots[s].out_path);
                failed = 1;
                break;
            }
            pid_t pid = fork();
            if (pid < 0) {
                unlink(slots[s].in_path);
                unlink(slots[s].out_path);
                failed = 1;
                break;
            }
            if (pid == 0) {
                char *argv[] = {
                    (char *)ctx->tool, "-O3",
                    "--enable-simd", "--enable-tail-call", "--enable-threads", "--enable-reference-types",
                    "--enable-bulk-memory", "--enable-sign-ext", "--enable-mutable-globals",
                    "--enable-nontrapping-float-to-int", "--enable-multivalue",
                    slots[s].in_path, "-o", slots[s].out_path, NULL,
                };
                execvp(ctx->tool, argv);
                fprintf(stderr, "vmia-aot-build: cannot run %s: %s\n", ctx->tool, strerror(errno));
                _exit(127);
            }
            slots[s].pid = pid;
            slots[s].idx = m;
            ++running;
        }
        if (running > 0) {
            int status = 0;
            pid_t done = waitpid(-1, &status, 0);
            if (done < 0) {
                if (errno == EINTR) continue;
                failed = 1;
                break;
            }
            int s = 0;
            while (s < jobs && slots[s].pid != done) ++s;
            if (s < jobs) {
                size_t m = slots[s].idx;
                unlink(slots[s].in_path);
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                    unlink(slots[s].out_path);
                    fprintf(stderr, "vmia-aot-build: %s -O3 failed on module %zu (status %d)\n", ctx->tool, m,
                            WIFEXITED(status) ? WEXITSTATUS(status) : -1);
                    failed = 1;
                } else {
                    struct stat st;
                    FILE *out_f = fopen(slots[s].out_path, "rb");
                    if (!out_f || fstat(fileno(out_f), &st) || st.st_size <= 0) {
                        if (out_f) fclose(out_f);
                        unlink(slots[s].out_path);
                        failed = 1;
                    } else {
                        size_t nsz = (size_t)st.st_size;
                        unsigned char *nbuf = malloc(nsz);
                        if (!nbuf || fread(nbuf, 1, nsz, out_f) != nsz) {
                            free(nbuf);
                            fclose(out_f);
                            unlink(slots[s].out_path);
                            failed = 1;
                        } else {
                            fclose(out_f);
                            unlink(slots[s].out_path);
                            ctx->modules++;
                            ctx->bytes_before += made->modules[m].size;
                            ctx->bytes_after += nsz;
                            stats->code_bytes = stats->code_bytes - made->modules[m].size + nsz;
                            free(made->modules[m].bytes);
                            made->modules[m].bytes = nbuf;
                            made->modules[m].size = nsz;
                            sha256(nbuf, nsz, made->modules[m].sha256);
                            memcpy(mod_table[m].sha256, made->modules[m].sha256, 32);
                            mod_table[m].bytes = nsz;
                        }
                    }
                }
                slots[s].pid = 0;
                --running;
            }
        }
    }
    for (int s = 0; s < jobs; ++s) {
        if (slots[s].pid > 0) {
            int st = 0;
            while (waitpid(slots[s].pid, &st, 0) < 0 && errno == EINTR) {}
            unlink(slots[s].in_path);
            unlink(slots[s].out_path);
        }
    }
    free(slots);
    return failed ? -1 : 0;
}

int main(int argc, char **argv) {
    const char *out = NULL, *root = NULL;
    AotOptions options = {0};
    WasmOptCtx wasm_opt_ctx = {.tool = "wasm-opt"};
    int opt_max = 0, jobs = 0;
    unsigned target = SHADOW_ARCH_AARCH64, guest = 0;
    int profiles = 0, elfs = 0, first_file = argc;
    const char *elf_files[64];
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(arg, "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(arg, "--elf") && i + 1 < argc) {
            const char *spec = argv[++i];
            if (add_elf_units(spec, 0)) return 1;
            if (elfs < 64) elf_files[elfs] = spec;
            ++elfs;
        } else if (!strcmp(arg, "--elf-window") && i + 1 < argc) {
            const char *spec = argv[++i];
            if (add_elf_units(spec, 1)) return 1;
            if (elfs < 64) elf_files[elfs] = spec;
            ++elfs;
        } else if (!strcmp(arg, "--keep-all")) options.keep_all = 1;
        else if (!strcmp(arg, "--cpu") && i + 1 < argc) options.cpu = argv[++i];
        else if (!strcmp(arg, "--shard-blocks") && i + 1 < argc) options.shard_blocks = (size_t)strtoull(argv[++i], NULL, 0);
        else if (!strcmp(arg, "--jobs") && i + 1 < argc) jobs = atoi(argv[++i]);
        else if (!strcmp(arg, "--window") && i + 1 < argc) options.window = argv[++i];
        else if (!strcmp(arg, "--wasm-opt") && i + 1 < argc) wasm_opt_ctx.tool = argv[++i];
        else if (!strcmp(arg, "--opt") && i + 1 < argc) {
            const char *opt = argv[++i];
            if (!strcmp(opt, "default")) { options.aggressive = 0; opt_max = 0; }
            else if (!strcmp(opt, "aggressive")) { options.aggressive = 1; opt_max = 0; }
            else if (!strcmp(opt, "max")) { options.aggressive = 1; opt_max = 1; }
            else usage();
        } else if (!strncmp(arg, "--opt=", 6)) {
            const char *opt = arg + 6;
            if (!strcmp(opt, "default")) { options.aggressive = 0; opt_max = 0; }
            else if (!strcmp(opt, "aggressive")) { options.aggressive = 1; opt_max = 0; }
            else if (!strcmp(opt, "max")) { options.aggressive = 1; opt_max = 1; }
            else usage();
        } else if (!strcmp(arg, "--target") && i + 1 < argc) {
            if (!(target = arch_named(argv[++i]))) usage();
        } else if (!strcmp(arg, "--guest") && i + 1 < argc) {
            if (!(guest = arch_named(argv[++i]))) usage();
        } else if (!strcmp(arg, "-p") && i + 1 < argc) {
            const char *name = argv[++i];
            FILE *in = fopen(name, "r");
            if (!in) {
                fprintf(stderr, "vmia-aot-build: %s: %s\n", name, strerror(errno));
                return 1;
            }
            int bad = read_profile(in, name);
            fclose(in);
            if (bad) return 1;
            ++profiles;
        } else if (arg[0] == '-') usage();
        else {
            first_file = i;
            break;
        }
    }
    if (!out || (!root && !elfs && first_file == argc) || (root && first_file != argc)) usage();
    if (!guest) guest = target == SHADOW_ARCH_WASM32 ? SHADOW_ARCH_X86_64 : target;
    // The translator of (guest, target).
    const AotTranslator *translator = NULL;
    for (size_t t = 0; t < sizeof(translators) / sizeof(translators[0]); ++t)
        if (shadow_translator_guest(translators[t]->id) == guest && shadow_translator_target(translators[t]->id) == target)
            translator = translators[t];
    if (!translator) {
        fprintf(stderr, "vmia-aot-build: no translator of that guest for that target\n");
        return 2;
    }
    if (!profiles && !elfs && read_profile(stdin, "standard input")) return 1;

    if (collect_regions()) return 1;
    if (root) walk(root, 0);
    for (int i = 0; i < elfs && i < 64; ++i) {
        char *p = strdup(elf_files[i]);
        if (p) {
            char *at = strrchr(p, '@');
            if (at && at[1]) {
                char *endp = NULL;
                (void)strtoull(at + 1, &endp, 0);
                if (endp && *endp == '\0') *at = '\0';
            }
            consider(p);
            free(p);
        }
    }
    for (int i = first_file; i < argc; ++i) consider(argv[i]);
    size_t found = 0;
    for (size_t r = 0; r < region_count; ++r) found += region_bytes[r] != NULL;
    if (!found) {
        fprintf(stderr, "vmia-aot-build: no file has the content of a region of the profile\n");
        return 1;
    }
    // Only the regions whose file was found.
    size_t kept = 0;
    for (size_t r = 0; r < region_count; ++r)
        if (region_bytes[r]) regions[kept++] = regions[r];

    if (elfs) {
        options.keep_all = 1;
        options.discover_cfg = 1;
        if (!options.shard_blocks) options.shard_blocks = 512;
    }

    AotOutput made = {0};
    AotStats stats = {0};
    const char *why = NULL;
    int built = translator->build(&options, regions, kept, units, unit_count, &made, &stats, &why);
    if (built != AOT_BUILT) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", translator->name, why ? why : "failed");
        return built == AOT_BAD_OPTION ? 2 : 1;
    }
    if (opt_max && target == SHADOW_ARCH_WASM32 && made.module_count) {
        if (optimize_modules_parallel(&made, &stats, &wasm_opt_ctx, jobs)) {
            aot_output_destroy(&made);
            return 1;
        }
    }
    if (write_file(out, made.image, made.image_size) || (made.module_count && write_modules(out, &made))) return 1;
    printf("vmia-aot-build: %s: %s: %zu of %zu regions found in %zu files; %zu units, %zu translated, %zu refused, "
           "%zu of no file found; %zu of %zu direct branches out linked; %zu bytes of code, %zu bytes",
           out, translator->name, found, region_count, files_matched, stats.units, stats.translated, stats.refused,
           stats.missing, stats.linked, stats.exits, stats.code_bytes, made.image_size);
    if (made.module_count) printf(", %zu modules in %s.d", made.module_count, out);
    if (stats.left_out) printf("; %zu units left out past the budget (--keep-all takes them)", stats.left_out);
    if (wasm_opt_ctx.modules) {
        printf(" (wasm-opt -O3: %zu -> %zu bytes)", wasm_opt_ctx.bytes_before, wasm_opt_ctx.bytes_after);
    }
    printf("\n");
    aot_output_destroy(&made);
    for (size_t r = 0; r < region_count; ++r) free(region_bytes[r]);
    free(region_bytes);
    free(regions);
    free(units);
    return 0;
}
