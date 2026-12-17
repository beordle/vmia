// Standalone Wasm32 -> Native AArch64 AOT compiler.
//
// Usage:
//   wasm32_aot [--no-asyncify] [--guard-pages] <in.wasm> <out.S> <symbol_prefix>
//
// Compiles a Wasm32 binary (optionally pre-instrumented with VMIA streaming Asyncify
// for VMIAWASM v4 live migration) into a 100% position-independent, zero-relocation
// AArch64 assembly file (.S) that can be assembled with `clang -c` into a static
// Mach-O arm64 (macOS / iOS) or ELF AArch64 (Linux) object file.
//
// The resulting `<symbol_prefix>_aot_module` (const Wasm32AotModule) runs directly
// out of read-only __TEXT,__text with zero JIT permissions.

#include "engine/wasm_jit/instrument.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static int parse_for_aot(WasmJitModule *mod, const uint8_t *bytes, size_t len) {
    memset(mod, 0, sizeof(*mod));
    mod->start_func = -1;
    mod->use_global_ptrs = 1;
    mod->aot_pic = 1;

    if (!bytes || len < 8 || bytes[0] != 0x00 || bytes[1] != 0x61 || bytes[2] != 0x73 || bytes[3] != 0x6d) {
        return -1;
    }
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
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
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

int main(int argc, char **argv) {
    int enable_asyncify = 1;
    int guard_pages = 0;
    int pos = 1;
    while (pos < argc && argv[pos][0] == '-') {
        if (strcmp(argv[pos], "--no-asyncify") == 0) {
            enable_asyncify = 0;
        } else if (strcmp(argv[pos], "--guard-pages") == 0) {
            guard_pages = 1;
        } else {
            fprintf(stderr, "unknown option: %s\n", argv[pos]);
            return 2;
        }
        pos++;
    }
    if (argc - pos != 3) {
        fprintf(stderr, "usage: %s [--no-asyncify] [--guard-pages] <in.wasm> <out.S> <symbol_prefix>\n", argv[0]);
        return 2;
    }
    const char *in_path = argv[pos];
    const char *out_path = argv[pos + 1];
    const char *prefix = argv[pos + 2];

    size_t raw_len = 0;
    uint8_t *raw = read_entire_file(in_path, &raw_len);
    if (!raw) {
        fprintf(stderr, "wasm32_aot: failed to read %s\n", in_path);
        return 1;
    }

    WasmJitInstrumentResult ares = {0};
    const uint8_t *use_bytes = raw;
    size_t use_len = raw_len;
    int dynamic_async_base = 0;
    int instrumented = 0;
    if (enable_asyncify) {
        if (wasm_jit_instrument_ex(raw, raw_len, WASM_JIT_INST_DYLINK, &ares) != 0) {
            fprintf(stderr, "wasm32_aot: asyncify instrumentation failed\n");
            free(raw);
            return 1;
        }
        use_bytes = ares.bytes;
        use_len = ares.len;
        dynamic_async_base = ares.dynamic_async_base;
        instrumented = ares.instrumented;
    }

    WasmJitModule mod;
    if (parse_for_aot(&mod, use_bytes, use_len) != 0) {
        fprintf(stderr, "wasm32_aot: failed to parse wasm module\n");
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        return 1;
    }
    mod.use_guard_pages = guard_pages;

    size_t code_cap_bytes = 16u * 1024u * 1024u;
    if (use_len * 32u > code_cap_bytes) code_cap_bytes = use_len * 32u;
    size_t code_cap_words = code_cap_bytes / 4u;
    uint32_t *code_buf = (uint32_t *)malloc(code_cap_words * sizeof(uint32_t));
    if (!code_buf) {
        fprintf(stderr, "wasm32_aot: out of memory allocating %zu bytes\n", code_cap_bytes);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        return 1;
    }

    WasmJitCompiled comp = {0};
    uint32_t compiled = 0;
    if (wasm_jit_compile_a64_partial(&mod, code_buf, code_cap_words, &comp, &compiled) != 0 || compiled == 0) {
        fprintf(stderr, "wasm32_aot: compilation failed (compiled=%u)\n", compiled);
        free(code_buf);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        return 1;
    }

    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "wasm32_aot: failed to open %s for writing\n", out_path);
        wasm_jit_compiled_destroy(&comp);
        free(code_buf);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        return 1;
    }

    fprintf(out, "/* Auto-generated by vmia wasm32_aot from %s */\n", in_path);
    fprintf(out, "/* Compiled %u/%u functions (%zu bytes AArch64 PIC code, asyncify=%d, guard=%d) */\n\n",
            compiled, mod.func_count, comp.code_bytes, instrumented, guard_pages);
    fprintf(out, "#ifdef __APPLE__\n");
    fprintf(out, "#define SYM(x) _##x\n");
    fprintf(out, "#define TEXT_SEC .section __TEXT,__text,regular,pure_instructions\n");
    fprintf(out, "#define RODATA_SEC .section __TEXT,__const\n");
    fprintf(out, "#define RELRO_SEC .section __DATA,__const\n");
    fprintf(out, "#else\n");
    fprintf(out, "#define SYM(x) x\n");
    fprintf(out, "#define TEXT_SEC .section .text\n");
    fprintf(out, "#define RODATA_SEC .section .rodata\n");
    fprintf(out, "#define RELRO_SEC .section .data.rel.ro\n");
    fprintf(out, "#endif\n\n");

    // 1. Pure PIC, zero-relocation AArch64 machine code in __TEXT,__text / .text
    fprintf(out, "TEXT_SEC\n");
    fprintf(out, ".p2align 4\n");
    fprintf(out, ".globl SYM(%s_code)\n", prefix);
    fprintf(out, "SYM(%s_code):\n", prefix);
    size_t nwords = comp.code_bytes / 4u;
    for (size_t i = 0; i < nwords; i += 8) {
        fprintf(out, "    .long ");
        for (size_t j = 0; j < 8 && i + j < nwords; ++j) {
            fprintf(out, "%s0x%08x", j ? ", " : "", code_buf[i + j]);
        }
        fprintf(out, "\n");
    }

    // 2. Function byte offset table in read-only data
    fprintf(out, "\nRODATA_SEC\n");
    fprintf(out, ".p2align 3\n");
    fprintf(out, "SYM(%s_offsets):\n", prefix);
    for (uint32_t i = 0; i < comp.func_count; ++i) {
        fprintf(out, "    .quad 0x%016llx\n", (unsigned long long)comp.func_offsets[i]);
    }

    // 3. Pre-instrumented .wasm bytes (for module metadata/tables/data segments & restore)
    fprintf(out, "\n.p2align 3\n");
    fprintf(out, "SYM(%s_inst_wasm):\n", prefix);
    for (size_t i = 0; i < use_len; i += 16) {
        fprintf(out, "    .byte ");
        for (size_t j = 0; j < 16 && i + j < use_len; ++j) {
            fprintf(out, "%s0x%02x", j ? "," : "", use_bytes[i + j]);
        }
        fprintf(out, "\n");
    }

    // 4. Wasm32AotModule descriptor (relocated pointers live in __DATA,__const / .data.rel.ro)
    fprintf(out, "\nRELRO_SEC\n");
    fprintf(out, ".p2align 3\n");
    fprintf(out, ".globl SYM(%s_aot_module)\n", prefix);
    fprintf(out, "SYM(%s_aot_module):\n", prefix);
    fprintf(out, "    .quad SYM(%s_code)\n", prefix);
    fprintf(out, "    .quad %zu\n", comp.code_bytes);
    fprintf(out, "    .quad SYM(%s_offsets)\n", prefix);
    fprintf(out, "    .long %u\n", comp.func_count);
    fprintf(out, "    .long %u\n", mod.import_func_count);
    fprintf(out, "    .quad SYM(%s_inst_wasm)\n", prefix);
    fprintf(out, "    .quad %zu\n", use_len);
    fprintf(out, "    .long %d\n", dynamic_async_base);
    fprintf(out, "    .long %d\n", instrumented);

    fprintf(out, "\n#ifndef __APPLE__\n");
    fprintf(out, ".section .note.GNU-stack,\"\",@progbits\n");
    fprintf(out, "#endif\n");

    fclose(out);
    fprintf(stderr, "wasm32_aot: compiled %u/%u functions (%zu bytes AArch64 PIC code, %zu bytes wasm) -> %s\n",
            compiled, mod.func_count, comp.code_bytes, use_len, out_path);

    wasm_jit_compiled_destroy(&comp);
    free(code_buf);
    wasm_jit_module_destroy(&mod);
    wasm_jit_instrument_destroy(&ares);
    free(raw);
    return 0;
}
