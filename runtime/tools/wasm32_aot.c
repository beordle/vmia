// Standalone Wasm32 -> Native AArch64 / x86-64 PIC AOT compiler (single module & rootfs/pack bundle).
//
// Usage:
//   wasm32_aot [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] <in.wasm> <out.S> <symbol_prefix>
//   wasm32_aot [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] --pack <rootfs.pack> <out.S> <symbol_prefix>
//   wasm32_aot [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] --rootfs <dir> <out.S> <symbol_prefix>
//
// Compiles one Wasm32 binary—or every Wasm32 executable/shared library inside a VMIA ELFROOT pack
// or rootfs directory—into a 100% position-independent, zero-relocation assembly file (.S) that
// assembles into a static Mach-O (macOS/iOS), ELF (Linux), or COFF (Windows) object file.
//
// Single-module mode exports `<symbol_prefix>_aot_module` (const Wasm32AotModule).
// Bundle mode (--pack / --rootfs) exports `<symbol_prefix>_aot_bundle` (const Wasm32AotBundle)
// ready for `wasm32_vm_register_aot_bundle(vm, &<symbol_prefix>_aot_bundle)`.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "engine/wasm_jit/instrument.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif

typedef enum {
    AOT_ARCH_AARCH64 = 0,
    AOT_ARCH_X86_64 = 1,
} AotArch;

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} Rd;

static int rd_u8(Rd *r, uint8_t *out) {
    if (r->p >= r->end) return -1;
    *out = *r->p++;
    return 0;
}

static int rd_bytes(Rd *r, size_t n, const uint8_t **out) {
    if ((size_t)(r->end - r->p) < n) return -1;
    if (out) *out = r->p;
    r->p += n;
    return 0;
}

static int rd_u32(Rd *r, uint32_t *out) {
    uint32_t res = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        uint8_t b;
        if (rd_u8(r, &b) != 0) return -1;
        res |= (uint32_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = res;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int rd_skip_str(Rd *r) {
    uint32_t n;
    if (rd_u32(r, &n) != 0) return -1;
    return rd_bytes(r, n, NULL);
}

static int rd_skip_limits(Rd *r) {
    uint8_t flags;
    uint32_t v;
    if (rd_u8(r, &flags) != 0 || rd_u32(r, &v) != 0) return -1;
    if ((flags & 1u) != 0 && rd_u32(r, &v) != 0) return -1;
    return 0;
}

static int is_wasm_magic(const uint8_t *b, size_t len) {
    return b && len >= 8 && b[0] == 0x00 && b[1] == 0x61 && b[2] == 0x73 && b[3] == 0x6d;
}

static int parse_for_aot(WasmJitModule *mod, const uint8_t *bytes, size_t len) {
    memset(mod, 0, sizeof(*mod));
    mod->start_func = -1;
    mod->use_global_ptrs = 1;
    mod->aot_pic = 1;

    if (!is_wasm_magic(bytes, len)) return -1;
    uint32_t def_globals = 0;
    Rd r = {bytes + 8, bytes + len};
    while (r.p < r.end) {
        uint8_t sec_id;
        uint32_t sec_len;
        const uint8_t *sec_bytes;
        if (rd_u8(&r, &sec_id) != 0 || rd_u32(&r, &sec_len) != 0 || rd_bytes(&r, sec_len, &sec_bytes) != 0) {
            goto fail;
        }
        Rd s = {sec_bytes, sec_bytes + sec_len};
        if (sec_id == 1) { // Type
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->types = (WasmFuncType *)calloc(count ? count : 1, sizeof(*mod->types));
            if (!mod->types) goto fail;
            mod->type_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t form;
                uint32_t np, nr;
                const uint8_t *pb, *rb;
                if (rd_u8(&s, &form) != 0 || form != 0x60) goto fail;
                if (rd_u32(&s, &np) != 0 || np > 1024 || rd_bytes(&s, np, &pb) != 0) goto fail;
                if (rd_u32(&s, &nr) != 0 || nr > 1024 || rd_bytes(&s, nr, &rb) != 0) goto fail;
                mod->types[i].param_count = np;
                mod->types[i].result_count = nr;
                if (np) {
                    mod->types[i].params = (uint8_t *)malloc(np);
                    if (!mod->types[i].params) goto fail;
                    memcpy(mod->types[i].params, pb, np);
                }
                if (nr) {
                    mod->types[i].results = (uint8_t *)malloc(nr);
                    if (!mod->types[i].results) goto fail;
                    memcpy(mod->types[i].results, rb, nr);
                }
            }
        } else if (sec_id == 2) { // Import
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->imports = (WasmImport *)calloc(count ? count : 1, sizeof(*mod->imports));
            if (!mod->imports) goto fail;
            mod->import_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t kind;
                if (rd_skip_str(&s) != 0 || rd_skip_str(&s) != 0 || rd_u8(&s, &kind) != 0) goto fail;
                mod->imports[i].kind = kind;
                if (kind == 0) {
                    if (rd_u32(&s, &mod->imports[i].type_idx) != 0) goto fail;
                    mod->import_func_count++;
                } else if (kind == 1) {
                    uint8_t et;
                    if (rd_u8(&s, &et) != 0 || rd_skip_limits(&s) != 0) goto fail;
                } else if (kind == 2) {
                    if (rd_skip_limits(&s) != 0) goto fail;
                } else if (kind == 3) {
                    uint8_t vt, mut;
                    if (rd_u8(&s, &vt) != 0 || rd_u8(&s, &mut) != 0) goto fail;
                    mod->import_global_count++;
                } else if (kind == 4) {
                    uint8_t attr;
                    uint32_t tidx;
                    if (rd_u8(&s, &attr) != 0 || rd_u32(&s, &tidx) != 0) goto fail;
                } else {
                    goto fail;
                }
            }
        } else if (sec_id == 3) { // Function
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 131072) goto fail;
            mod->func_type_indices = (uint32_t *)calloc(count ? count : 1, sizeof(uint32_t));
            if (!mod->func_type_indices) goto fail;
            mod->func_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                if (rd_u32(&s, &mod->func_type_indices[i]) != 0) goto fail;
                if (mod->func_type_indices[i] >= mod->type_count) goto fail;
            }
        } else if (sec_id == 6) { // Global
            if (rd_u32(&s, &def_globals) != 0) goto fail;
        } else if (sec_id == 10) { // Code
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count != mod->func_count) goto fail;
            mod->funcs = (WasmFuncDef *)calloc(count ? count : 1, sizeof(*mod->funcs));
            if (!mod->funcs) goto fail;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t blen;
                const uint8_t *bbytes;
                if (rd_u32(&s, &blen) != 0 || rd_bytes(&s, blen, &bbytes) != 0) goto fail;
                mod->funcs[i].body = bbytes;
                mod->funcs[i].body_len = blen;
                mod->funcs[i].type_idx = mod->func_type_indices[i];
            }
        }
    }
    mod->global_count = mod->import_global_count + def_globals;
    return 0;

fail:
    wasm_jit_module_destroy(mod);
    return -1;
}

static uint8_t *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static uint64_t rd_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i]) << (i * 8);
    return v;
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void emit_asm_header(FILE *out, const char *src_desc, AotArch arch) {
    fprintf(out, "/* Auto-generated by vmia wasm32_aot (%s) from %s */\n\n",
            arch == AOT_ARCH_X86_64 ? "x86_64" : "aarch64", src_desc);
    fprintf(out, "#ifdef __APPLE__\n");
    fprintf(out, "#define SYM(x) _##x\n");
    fprintf(out, "#define TEXT_SEC .section __TEXT,__text,regular,pure_instructions\n");
    fprintf(out, "#define RODATA_SEC .section __TEXT,__const\n");
    fprintf(out, "#define RELRO_SEC .section __DATA,__const\n");
    fprintf(out, "#elif defined(_WIN32)\n");
    fprintf(out, "#define SYM(x) x\n");
    fprintf(out, "#define TEXT_SEC .section .text\n");
    fprintf(out, "#define RODATA_SEC .section .rdata,\"dr\"\n");
    fprintf(out, "#define RELRO_SEC .section .rdata,\"dr\"\n");
    fprintf(out, "#else\n");
    fprintf(out, "#define SYM(x) x\n");
    fprintf(out, "#define TEXT_SEC .section .text\n");
    fprintf(out, "#define RODATA_SEC .section .rodata\n");
    fprintf(out, "#define RELRO_SEC .section .data.rel.ro\n");
    fprintf(out, "#endif\n\n");
}

static void emit_asm_footer(FILE *out) {
    fprintf(out, "\n#if !defined(__APPLE__) && !defined(_WIN32)\n");
    fprintf(out, ".section .note.GNU-stack,\"\",@progbits\n");
    fprintf(out, "#endif\n");
}

static void emit_c_string_bytes(FILE *out, const char *s) {
    size_t n = strlen(s) + 1u;
    for (size_t i = 0; i < n; i += 16) {
        fprintf(out, "    .byte ");
        for (size_t j = 0; j < 16 && i + j < n; ++j) {
            fprintf(out, "%s0x%02x", j ? "," : "", (unsigned char)s[i + j]);
        }
        fprintf(out, "\n");
    }
}

static int compile_and_emit_module(FILE *out, const char *sym_prefix, const char *label,
                                   const uint8_t *raw, size_t raw_len, AotArch arch,
                                   int enable_asyncify, int guard_pages, int export_global) {
    WasmJitInstrumentResult ares = {0};
    const uint8_t *use_bytes = raw;
    size_t use_len = raw_len;
    int dynamic_async_base = 0;
    int instrumented = 0;
    if (enable_asyncify) {
        if (wasm_jit_instrument_ex(raw, raw_len, WASM_JIT_INST_DYLINK, &ares) != 0) {
            fprintf(stderr, "wasm32_aot: asyncify instrumentation failed for %s\n", label);
            return -1;
        }
        use_bytes = ares.bytes;
        use_len = ares.len;
        dynamic_async_base = ares.dynamic_async_base;
        instrumented = ares.instrumented;
    }

    WasmJitModule mod;
    if (parse_for_aot(&mod, use_bytes, use_len) != 0) {
        fprintf(stderr, "wasm32_aot: failed to parse wasm module %s\n", label);
        wasm_jit_instrument_destroy(&ares);
        return -1;
    }
    mod.use_guard_pages = guard_pages;

    size_t code_cap_bytes = 16u * 1024u * 1024u;
    if (use_len * 32u > code_cap_bytes) code_cap_bytes = use_len * 32u;
    uint8_t *code_buf = (uint8_t *)malloc(code_cap_bytes);
    if (!code_buf) {
        fprintf(stderr, "wasm32_aot: out of memory allocating %zu bytes for %s\n", code_cap_bytes, label);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ares);
        return -1;
    }

    WasmJitCompiled comp = {0};
    uint32_t compiled = 0;
    int rc;
    if (arch == AOT_ARCH_X86_64) {
        rc = wasm_jit_compile_x64_partial(&mod, code_buf, code_cap_bytes, &comp, &compiled);
    } else {
        rc = wasm_jit_compile_a64_partial(&mod, (uint32_t *)code_buf, code_cap_bytes / 4u, &comp, &compiled);
    }
    if (rc != 0 || compiled == 0) {
        fprintf(stderr, "wasm32_aot: compilation failed for %s (compiled=%u)\n", label, compiled);
        free(code_buf);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ares);
        return -1;
    }

    fprintf(out, "/* Module %s: %u/%u functions (%zu bytes %s PIC code, asyncify=%d, guard=%d) */\n",
            label, compiled, mod.func_count, comp.code_bytes,
            arch == AOT_ARCH_X86_64 ? "x86_64" : "AArch64", instrumented, guard_pages);

    // 1. Pure PIC, zero-relocation machine code in __TEXT,__text / .text
    fprintf(out, "TEXT_SEC\n");
    fprintf(out, ".p2align 4\n");
    if (export_global) fprintf(out, ".globl SYM(%s_code)\n", sym_prefix);
    fprintf(out, "SYM(%s_code):\n", sym_prefix);
    if (arch == AOT_ARCH_AARCH64) {
        const uint32_t *words = (const uint32_t *)code_buf;
        size_t nwords = comp.code_bytes / 4u;
        for (size_t i = 0; i < nwords; i += 8) {
            fprintf(out, "    .long ");
            for (size_t j = 0; j < 8 && i + j < nwords; ++j) {
                fprintf(out, "%s0x%08x", j ? ", " : "", words[i + j]);
            }
            fprintf(out, "\n");
        }
    } else {
        for (size_t i = 0; i < comp.code_bytes; i += 16) {
            fprintf(out, "    .byte ");
            for (size_t j = 0; j < 16 && i + j < comp.code_bytes; ++j) {
                fprintf(out, "%s0x%02x", j ? "," : "", code_buf[i + j]);
            }
            fprintf(out, "\n");
        }
    }

    // 2. Function byte offset table in read-only data
    fprintf(out, "\nRODATA_SEC\n");
    fprintf(out, ".p2align 3\n");
    fprintf(out, "SYM(%s_offsets):\n", sym_prefix);
    for (uint32_t i = 0; i < comp.func_count; ++i) {
        fprintf(out, "    .quad 0x%016llx\n", (unsigned long long)comp.func_offsets[i]);
    }

    // 3. Pre-instrumented .wasm bytes (for module metadata/tables/data segments & restore)
    fprintf(out, "\n.p2align 3\n");
    fprintf(out, "SYM(%s_inst_wasm):\n", sym_prefix);
    for (size_t i = 0; i < use_len; i += 16) {
        fprintf(out, "    .byte ");
        for (size_t j = 0; j < 16 && i + j < use_len; ++j) {
            fprintf(out, "%s0x%02x", j ? "," : "", use_bytes[i + j]);
        }
        fprintf(out, "\n");
    }

    // 4. Wasm32AotModule descriptor
    fprintf(out, "\nRELRO_SEC\n");
    fprintf(out, ".p2align 3\n");
    if (export_global) fprintf(out, ".globl SYM(%s_aot_module)\n", sym_prefix);
    fprintf(out, "SYM(%s_aot_module):\n", sym_prefix);
    fprintf(out, "    .quad SYM(%s_code)\n", sym_prefix);
    fprintf(out, "    .quad %zu\n", comp.code_bytes);
    fprintf(out, "    .quad SYM(%s_offsets)\n", sym_prefix);
    fprintf(out, "    .long %u\n", comp.func_count);
    fprintf(out, "    .long %u\n", mod.import_func_count);
    fprintf(out, "    .quad SYM(%s_inst_wasm)\n", sym_prefix);
    fprintf(out, "    .quad %zu\n", use_len);
    fprintf(out, "    .long %d\n", dynamic_async_base);
    fprintf(out, "    .long %d\n\n", instrumented);

    fprintf(stderr, "wasm32_aot: [%s] compiled %u/%u functions (%zu bytes %s PIC code, %zu bytes wasm)\n",
            label, compiled, mod.func_count, comp.code_bytes,
            arch == AOT_ARCH_X86_64 ? "x86_64" : "AArch64", use_len);

    wasm_jit_compiled_destroy(&comp);
    free(code_buf);
    wasm_jit_module_destroy(&mod);
    wasm_jit_instrument_destroy(&ares);
    return 0;
}

typedef struct {
    char *guest_path;
    uint8_t *bytes;
    size_t len;
    int owns_bytes;
} BundleItem;

typedef struct {
    BundleItem *items;
    size_t count;
    size_t cap;
} BundleList;

static int bundle_push(BundleList *bl, const char *guest_path, uint8_t *bytes, size_t len, int owns_bytes) {
    if (bl->count == bl->cap) {
        size_t nc = bl->cap ? bl->cap * 2u : 16u;
        BundleItem *nv = (BundleItem *)realloc(bl->items, nc * sizeof(*nv));
        if (!nv) return -1;
        bl->items = nv;
        bl->cap = nc;
    }
    size_t pl = strlen(guest_path) + 1u;
    char *pdup = (char *)malloc(pl);
    if (!pdup) return -1;
    memcpy(pdup, guest_path, pl);
    bl->items[bl->count++] = (BundleItem){pdup, bytes, len, owns_bytes};
    return 0;
}

static void bundle_destroy(BundleList *bl) {
    for (size_t i = 0; i < bl->count; ++i) {
        free(bl->items[i].guest_path);
        if (bl->items[i].owns_bytes) free(bl->items[i].bytes);
    }
    free(bl->items);
}

static int cmp_bundle_item(const void *a, const void *b) {
    const BundleItem *ia = (const BundleItem *)a;
    const BundleItem *ib = (const BundleItem *)b;
    return strcmp(ia->guest_path, ib->guest_path);
}

static int collect_from_pack(const uint8_t *img, size_t img_len, BundleList *bl) {
    if (!img || img_len < 24) return -1;
    size_t rec_sz = 0;
    if (memcmp(img, "ELFROOT3", 8) == 0) rec_sz = 40;
    else if (memcmp(img, "ELFROOT2", 8) == 0) rec_sz = 32;
    else if (memcmp(img, "ELFROOT1", 8) == 0) rec_sz = 24;
    else return -1;

    uint64_t count = rd_le64(img + 8);
    uint64_t pool_end = rd_le64(img + 16);
    if (count > 1000000u || pool_end > img_len) return -1;
    uint64_t rec_end = 24u + count * rec_sz;
    if (rec_end > pool_end) return -1;

    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t *rec = img + 24u + i * rec_sz;
        uint64_t path_off = rd_le64(rec + 0);
        uint64_t data_off = rd_le64(rec + 8);
        uint64_t data_len = rd_le64(rec + 16);
        uint32_t mode = (rec_sz >= 32) ? rd_le32(rec + 24) : 0100644u;
        if ((mode & 0170000u) != 0 && (mode & 0170000u) != 0100000u) continue; // regular files only
        if (path_off < rec_end || path_off >= pool_end) continue;
        if (data_off > img_len || data_len > img_len - data_off) continue;
        const uint8_t *fdata = img + data_off;
        if (!is_wasm_magic(fdata, (size_t)data_len)) continue;
        const char *gpath = (const char *)(img + path_off);
        // Ensure NUL-terminated within string pool
        if (!memchr(gpath, '\0', (size_t)(pool_end - path_off))) continue;
        if (bundle_push(bl, gpath, (uint8_t *)(uintptr_t)fdata, (size_t)data_len, 0) != 0) return -1;
    }
    return 0;
}

#ifndef _WIN32
static int collect_from_dir(const char *host_dir, const char *guest_prefix, BundleList *bl) {
    DIR *d = opendir(host_dir);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char hpath[4096];
        char gpath[4096];
        int nh = snprintf(hpath, sizeof(hpath), "%s/%s", host_dir, de->d_name);
        int ng = snprintf(gpath, sizeof(gpath), "%s/%s",
                          strcmp(guest_prefix, "/") == 0 ? "" : guest_prefix, de->d_name);
        if (nh <= 0 || (size_t)nh >= sizeof(hpath) || ng <= 0 || (size_t)ng >= sizeof(gpath)) continue;
        struct stat st;
        if (lstat(hpath, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (collect_from_dir(hpath, gpath, bl) != 0) {
                closedir(d);
                return -1;
            }
        } else if (S_ISREG(st.st_mode) && st.st_size >= 8) {
            uint8_t hdr[8];
            FILE *fp = fopen(hpath, "rb");
            if (!fp) continue;
            size_t got = fread(hdr, 1, 8, fp);
            fclose(fp);
            if (got == 8 && is_wasm_magic(hdr, 8)) {
                size_t flen = 0;
                uint8_t *fbytes = read_entire_file(hpath, &flen);
                if (!fbytes) {
                    closedir(d);
                    return -1;
                }
                if (bundle_push(bl, gpath, fbytes, flen, 1) != 0) {
                    free(fbytes);
                    closedir(d);
                    return -1;
                }
            }
        }
    }
    closedir(d);
    return 0;
}
#endif

int main(int argc, char **argv) {
    AotArch arch = AOT_ARCH_AARCH64;
    int enable_asyncify = 1;
    int guard_pages = 0;
    int mode = 0; // 0 = single wasm, 1 = --pack, 2 = --rootfs
    int pos = 1;

    while (pos < argc && argv[pos][0] == '-') {
        if (strcmp(argv[pos], "--no-asyncify") == 0) {
            enable_asyncify = 0;
        } else if (strcmp(argv[pos], "--guard-pages") == 0) {
            guard_pages = 1;
        } else if (strcmp(argv[pos], "--arch") == 0 && pos + 1 < argc) {
            pos++;
            if (strcmp(argv[pos], "aarch64") == 0 || strcmp(argv[pos], "arm64") == 0) {
                arch = AOT_ARCH_AARCH64;
            } else if (strcmp(argv[pos], "x86_64") == 0 || strcmp(argv[pos], "x64") == 0) {
                arch = AOT_ARCH_X86_64;
            } else {
                fprintf(stderr, "wasm32_aot: unsupported arch: %s (expected aarch64 or x86_64)\n", argv[pos]);
                return 2;
            }
        } else if (strcmp(argv[pos], "--pack") == 0) {
            mode = 1;
        } else if (strcmp(argv[pos], "--rootfs") == 0) {
            mode = 2;
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[pos]);
            return 2;
        }
        pos++;
    }
    if (argc - pos != 3) {
        fprintf(stderr,
                "usage:\n"
                "  %s [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] <in.wasm> <out.S> <prefix>\n"
                "  %s [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] --pack <rootfs.pack> <out.S> <prefix>\n"
                "  %s [--arch aarch64|x86_64] [--no-asyncify] [--guard-pages] --rootfs <dir> <out.S> <prefix>\n",
                argv[0], argv[0], argv[0]);
        return 2;
    }

    const char *in_path = argv[pos];
    const char *out_path = argv[pos + 1];
    const char *prefix = argv[pos + 2];

    if (mode == 0) {
        size_t raw_len = 0;
        uint8_t *raw = read_entire_file(in_path, &raw_len);
        if (!raw) {
            fprintf(stderr, "wasm32_aot: failed to read %s\n", in_path);
            return 1;
        }
        FILE *out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "wasm32_aot: failed to open %s for writing\n", out_path);
            free(raw);
            return 1;
        }
        emit_asm_header(out, in_path, arch);
        int rc = compile_and_emit_module(out, prefix, in_path, raw, raw_len, arch, enable_asyncify, guard_pages, 1);
        emit_asm_footer(out);
        fclose(out);
        free(raw);
        return rc == 0 ? 0 : 1;
    }

    // Bundle mode: --pack or --rootfs
    BundleList bl = {0};
    uint8_t *pack_img = NULL;
    size_t pack_len = 0;
    if (mode == 1) {
        pack_img = read_entire_file(in_path, &pack_len);
        if (!pack_img || collect_from_pack(pack_img, pack_len, &bl) != 0) {
            fprintf(stderr, "wasm32_aot: failed to read/parse ELFROOT pack %s\n", in_path);
            bundle_destroy(&bl);
            free(pack_img);
            return 1;
        }
    } else {
#ifdef _WIN32
        fprintf(stderr, "wasm32_aot: --rootfs directory scan is unsupported on Windows; use --pack instead\n");
        return 1;
#else
        if (collect_from_dir(in_path, "/", &bl) != 0) {
            fprintf(stderr, "wasm32_aot: failed to scan rootfs directory %s\n", in_path);
            bundle_destroy(&bl);
            return 1;
        }
#endif
    }

    if (bl.count == 0) {
        fprintf(stderr, "wasm32_aot: no wasm32 modules found in %s\n", in_path);
        bundle_destroy(&bl);
        free(pack_img);
        return 1;
    }
    qsort(bl.items, bl.count, sizeof(BundleItem), cmp_bundle_item);

    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "wasm32_aot: failed to open %s for writing\n", out_path);
        bundle_destroy(&bl);
        free(pack_img);
        return 1;
    }

    emit_asm_header(out, in_path, arch);
    int failed = 0;
    for (size_t i = 0; i < bl.count; ++i) {
        char mprefix[256];
        snprintf(mprefix, sizeof(mprefix), "%s_m%zu", prefix, i);
        if (compile_and_emit_module(out, mprefix, bl.items[i].guest_path,
                                    bl.items[i].bytes, bl.items[i].len, arch,
                                    enable_asyncify, guard_pages, 0) != 0) {
            failed = 1;
            break;
        }
    }

    if (!failed) {
        fprintf(out, "RODATA_SEC\n");
        for (size_t i = 0; i < bl.count; ++i) {
            fprintf(out, "SYM(%s_path_%zu):\n", prefix, i);
            emit_c_string_bytes(out, bl.items[i].guest_path);
        }
        fprintf(out, "\nRELRO_SEC\n");
        fprintf(out, ".p2align 3\n");
        fprintf(out, "SYM(%s_bundle_entries):\n", prefix);
        for (size_t i = 0; i < bl.count; ++i) {
            fprintf(out, "    .quad SYM(%s_path_%zu)\n", prefix, i);
            fprintf(out, "    .quad SYM(%s_m%zu_aot_module)\n", prefix, i);
        }
        fprintf(out, "\n.p2align 3\n");
        fprintf(out, ".globl SYM(%s_aot_bundle)\n", prefix);
        fprintf(out, "SYM(%s_aot_bundle):\n", prefix);
        fprintf(out, "    .quad SYM(%s_bundle_entries)\n", prefix);
        fprintf(out, "    .long %zu\n", bl.count);
        fprintf(out, "    .long 0\n");
    }

    emit_asm_footer(out);
    fclose(out);

    fprintf(stderr, "wasm32_aot: bundled %zu wasm32 modules from %s (%s) -> %s\n",
            bl.count, in_path, arch == AOT_ARCH_X86_64 ? "x86_64" : "AArch64", out_path);

    bundle_destroy(&bl);
    free(pack_img);
    return failed ? 1 : 0;
}
