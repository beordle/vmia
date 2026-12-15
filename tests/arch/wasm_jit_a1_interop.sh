#!/bin/sh
# End-to-end verification for A1 (refactor/56-host-emit.md + refactor/54-native-wasm-guest.md):
#   1. Malformed VMIAWASM snapshot & instrumentor unit/boundary tests (strict ASan+UBSan)
#   2. Byte-for-byte parity between JS wasm_stream_instrument.mjs and C wasm_jit_instrument()
#   3. Live 3-engine VMIAWASM v1 relay migration:
#        Node V8 (ticks 0..4) -> AArch64 JIT (ticks 5..9) -> x86-64 JIT (ticks 10..14) -> Node V8 (ticks 15..19)
#      verifying bit-exact final checksum against an uninterrupted run.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

os=$(uname -s)
arch=$(uname -m)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
node=${NODE:-$(command -v node 2>/dev/null || true)}

run_a64=0
run_x64=0
x64_cc_flags=""
x64_runner=""
if [ "$arch" = "arm64" ] || [ "$arch" = "aarch64" ]; then
    run_a64=1
    if [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; then
        run_x64=1
        x64_cc_flags="-arch x86_64"
        x64_runner="arch -x86_64"
    fi
elif [ "$arch" = "x86_64" ]; then
    run_x64=1
fi

# ---- Build native relay + codec test driver ----
cat >"$out/relay.c" <<'EOF'
#include "engine/wasm_jit/instrument.h"
#include "engine/wasm_jit/snapshot.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

static uint8_t *read_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *b = (uint8_t *)malloc((size_t)sz);
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return b;
}

static int write_all(const char *path, const uint8_t *buf, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = (fwrite(buf, 1, len, f) == len);
    fclose(f);
    return ok ? 0 : -1;
}

static int test_snapshot_malformed(void) {
    uint8_t raw[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    uint8_t *mem = (uint8_t *)calloc(2, VMIAWASM_PAGE_BYTES);
    mem[0] = 0x42;
    mem[VMIAWASM_PAGE_BYTES + 123] = 0x7f;

    uint8_t *enc = NULL;
    size_t enc_len = 0;
    if (wasm_jit_snapshot_encode(raw, sizeof(raw), mem, 2 * VMIAWASM_PAGE_BYTES, 65536, &enc, &enc_len) != 0)
        return 1;

    WasmJitSnapshot snap;
    if (wasm_jit_snapshot_decode(enc, enc_len, &snap) != 0) return 2;
    if (snap.version != 1 || snap.async_base != 65536 || snap.mem_bytes != 2 * VMIAWASM_PAGE_BYTES ||
        snap.raw_wasm_len != 8 || snap.page_count != 2)
        return 3;
    wasm_jit_snapshot_destroy(&snap);

    // Truncated
    if (wasm_jit_snapshot_decode(enc, enc_len - 1, &snap) == 0) return 4;
    if (wasm_jit_snapshot_decode(enc, 12, &snap) == 0) return 5;
    // Bad magic
    enc[0] = 'X';
    if (wasm_jit_snapshot_decode(enc, enc_len, &snap) == 0) return 6;
    enc[0] = 'V';
    // Bad version
    enc[8] = 2;
    if (wasm_jit_snapshot_decode(enc, enc_len, &snap) == 0) return 7;
    enc[8] = 1;
    // Unaligned mem_bytes
    enc[16] = 1;
    if (wasm_jit_snapshot_decode(enc, enc_len, &snap) == 0) return 8;
    enc[16] = 0;
    // OOB page_idx
    enc[28 + 8] = 9;
    if (wasm_jit_snapshot_decode(enc, enc_len, &snap) == 0) return 9;

    free(enc);
    free(mem);

    // Duplicate-section & out-of-order section rejection (prevents memory leaks on malformed WASM)
    {
        uint8_t dup_wasm[] = {
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
            1, 4, 1, 0x60, 0, 0,
            1, 4, 1, 0x60, 0, 0,
            6, 6, 1, 0x7f, 1, 0x41, 0x00, 0x0b,
            6, 6, 1, 0x7f, 1, 0x41, 0x01, 0x0b,
        };
        WasmJitInstrumentResult r;
        if (wasm_jit_instrument(dup_wasm, sizeof(dup_wasm), &r) == 0) {
            wasm_jit_instrument_destroy(&r);
            return 10;
        }
        WasmJitModule m;
        if (wasm_jit_module_parse(&m, dup_wasm, sizeof(dup_wasm)) == 0) {
            wasm_jit_module_destroy(&m);
            return 11;
        }
    }

    // 1000-iteration deterministic mutation fuzz of instrument(), module_parse(), snapshot_decode()
    {
        uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
        uint8_t base[64] = {
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
            1, 11, 1, 0x60, 7, 0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e, 1, 0x7e,
            2, 16, 1, 4, 'v','m','i','a', 7, 's','y','s','c','a','l','l', 0, 0,
            3, 2, 1, 0,
            10, 4, 1, 2, 0, 0x0b,
        };
        uint8_t mut[64];
        for (int iter = 0; iter < 1000; ++iter) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            size_t mlen = 8 + (size_t)(rng % 40);
            memcpy(mut, base, sizeof(base));
            for (int k = 0; k < 4; ++k) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                mut[rng % mlen] ^= (uint8_t)(rng >> 8);
            }
            WasmJitInstrumentResult ir;
            if (wasm_jit_instrument(mut, mlen, &ir) == 0) {
                WasmJitModule m;
                if (wasm_jit_module_parse(&m, ir.bytes, ir.len) == 0) wasm_jit_module_destroy(&m);
                wasm_jit_instrument_destroy(&ir);
            }
            WasmJitModule m2;
            if (wasm_jit_module_parse(&m2, mut, mlen) == 0) wasm_jit_module_destroy(&m2);
            WasmJitSnapshot sd;
            if (wasm_jit_snapshot_decode(mut, mlen, &sd) == 0) wasm_jit_snapshot_destroy(&sd);
        }
    }
    return 0;
}

static int compile_must_fail(const uint8_t *wasm, size_t len) {
    WasmJitModule m;
    if (wasm_jit_module_parse(&m, wasm, len) != 0) return 0; // rejected at parse is also fine
    WasmJitCompiled c;
    static uint8_t scratch[65536];
    int rc;
#if defined(__aarch64__) || defined(__arm64__)
    rc = wasm_jit_compile_a64(&m, (uint32_t *)scratch, sizeof(scratch) / 4, &c);
#else
    rc = wasm_jit_compile_x64(&m, scratch, sizeof(scratch), &c);
#endif
    if (rc == 0) {
        wasm_jit_compiled_destroy(&c);
        wasm_jit_module_destroy(&m);
        return -1; // BUG: malicious module compiled!
    }
    wasm_jit_module_destroy(&m);
    return 0;
}

static int test_jit_audit_regressions(void) {
    // 1. Stack underflow: (func drop)
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 10,5,1,3,0,0x1a,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 101;
    }
    // 2. call param underflow with np == nr == 2 at depth 0 (delta == 0 bypass)
    {
        const uint8_t w[] = {
            0,97,115,109,1,0,0,0,
            1,12,2, 0x60,2,0x7f,0x7f,2,0x7f,0x7f, 0x60,0,0,
            3,3,2,0,1,
            10,12,2, 5,0,0x20,0,0x20,1,0x0b, 4,0,0x10,0,0x0b
        };
        if (compile_must_fail(w, sizeof(w)) != 0) return 102;
    }
    // 3. br 0 arity underflow: (block (result i32) (br 0))
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 10,10,1,8,0,0x02,0x7f,0x0c,0,0x0b,0x1a,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 103;
    }
    // 4. Empty body for non-void function: (func (result i32) end)
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,5,1,0x60,0,1,0x7f, 3,2,1,0, 10,4,1,2,0,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 104;
    }
    // 5. Duplicate else inside if
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 10,11,1,9,0,0x41,1,0x04,0x40,0x05,0x05,0x0b,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 105;
    }
    // 6. if (result i32) without else
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,5,1,0x60,0,1,0x7f, 3,2,1,0, 10,11,1,9,0,0x41,1,0x04,0x7f,0x41,7,0x0b,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 106;
    }
    // 7. call_indirect with non-zero table index (tbl = 1)
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 4,4,1,0x70,0,1, 10,9,1,7,0,0x41,0,0x11,0,1,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 107;
    }
    // 8. Immutable global.set
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 6,6,1,0x7f,0,0x41,0,0x0b, 10,8,1,6,0,0x41,1,0x24,0,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 108;
    }
    // 9. memory.grow in module with NO memory section
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,5,1,0x60,0,1,0x7f, 3,2,1,0, 10,8,1,6,0,0x41,1,0x40,0,0x0b};
        if (compile_must_fail(w, sizeof(w)) != 0) return 109;
    }
    // 10. Trailing garbage byte after function end (0x0b 0x01)
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,4,1,0x60,0,0, 3,2,1,0, 10,5,1,3,0,0x0b,0x01};
        if (compile_must_fail(w, sizeof(w)) != 0) return 110;
    }
    // 11. start_func = 0xffffffff (signed int32_t cast bypass)
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 8,5,0xff,0xff,0xff,0xff,0x0f};
        WasmJitModule m;
        if (wasm_jit_module_parse(&m, w, sizeof(w)) == 0) { wasm_jit_module_destroy(&m); return 111; }
    }
    // 12. Section trailing garbage bytes
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,5,1,0x60,0,0,0x99};
        WasmJitModule m;
        if (wasm_jit_module_parse(&m, w, sizeof(w)) == 0) { wasm_jit_module_destroy(&m); return 112; }
    }
    // 13. Invalid limits (flags=2, min>max, multiple memories)
    {
        const uint8_t w1[] = {0,97,115,109,1,0,0,0, 5,3,1,2,1};
        const uint8_t w2[] = {0,97,115,109,1,0,0,0, 5,4,1,1,5,2};
        const uint8_t w3[] = {0,97,115,109,1,0,0,0, 5,5,2,0,1,0,1};
        WasmJitModule m;
        if (wasm_jit_module_parse(&m, w1, sizeof(w1)) == 0) { wasm_jit_module_destroy(&m); return 113; }
        if (wasm_jit_module_parse(&m, w2, sizeof(w2)) == 0) { wasm_jit_module_destroy(&m); return 114; }
        if (wasm_jit_module_parse(&m, w3, sizeof(w3)) == 0) { wasm_jit_module_destroy(&m); return 115; }
    }
    // 14. Overlong/garbage-high-bit 5th-byte u32 LEB128
    {
        const uint8_t w[] = {0,97,115,109,1,0,0,0, 1,5,0x80,0x80,0x80,0x80,0x7f};
        WasmJitModule m;
        if (wasm_jit_module_parse(&m, w, sizeof(w)) == 0) { wasm_jit_module_destroy(&m); return 116; }
    }
    // 15. instrument(): br 0xffffffff in tainted function (was infinite loop DoS!)
    {
        const uint8_t w[] = {
            0,97,115,109,1,0,0,0,
            1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0,
            2,16,1, 4,'v','m','i','a', 7,'s','y','s','c','a','l','l', 0,0,
            3,2,1,1,
            10,27,1, 25,0,
            0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0x1a,
            0x0c,0xff,0xff,0xff,0xff,0x0f, 0x0b
        };
        WasmJitInstrumentResult ir;
        if (wasm_jit_instrument(w, sizeof(w), &ir) == 0) { wasm_jit_instrument_destroy(&ir); return 117; }
    }
    // 16. instrument(): duplicate else in tainted function
    {
        const uint8_t w[] = {
            0,97,115,109,1,0,0,0,
            1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0,
            2,16,1, 4,'v','m','i','a', 7,'s','y','s','c','a','l','l', 0,0,
            3,2,1,1,
            10,28,1, 26,0,
            0x41,1,0x04,0x40,
            0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0x1a,
            0x05,0x05,0x0b, 0x0b
        };
        WasmJitInstrumentResult ir;
        if (wasm_jit_instrument(w, sizeof(w), &ir) == 0) { wasm_jit_instrument_destroy(&ir); return 118; }
    }
    // 17. instrument(): global.get 0xffffffff overflow in shift_global_refs_in_code
    {
        const uint8_t w[] = {
            0,97,115,109,1,0,0,0,
            1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0,
            2,16,1, 4,'v','m','i','a', 7,'s','y','s','c','a','l','l', 0,0,
            3,2,1,1,
            6,6,1, 0x7f,1, 0x41,0,0x0b,
            10,11,1, 9,0, 0x23,0xff,0xff,0xff,0xff,0x0f, 0x1a, 0x0b
        };
        WasmJitInstrumentResult ir;
        if (wasm_jit_instrument(w, sizeof(w), &ir) == 0) { wasm_jit_instrument_destroy(&ir); return 119; }
    }
    return 0;
}

typedef struct {
    uint32_t async_base;
    int pause_at_tick;
    int paused;
    uint64_t final_hash;
} HostCtx;

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}
static void wr_u64(uint8_t *p, uint64_t v) {
    wr_u32(p, (uint32_t)v); wr_u32(p + 4, (uint32_t)(v >> 32));
}

static int host_syscall(WasmJitInstance *inst, uint32_t import_idx, uint64_t *ar, void *user_ctx) {
    (void)import_idx;
    HostCtx *ctx = (HostCtx *)user_ctx;
    uint64_t nr = ar[0];
    uint64_t a0 = ar[1];
    uint64_t a1 = ar[2];
    if (nr == 1000) {
        // tick(i, acc): if i == pause_at_tick, initiate UNWIND!
        int tick = (int)a0;
        if (tick == ctx->pause_at_tick) {
            wr_u32(inst->mem + ctx->async_base + 0, 1u); // UNWINDING
            wr_u32(inst->mem + ctx->async_base + 4, ctx->async_base + 16u);
            wr_u64(inst->mem + ctx->async_base + 8, (uint64_t)(tick * 3 + 7));
            ctx->paused = 1;
            ar[0] = 0;
            return 0;
        }
        ar[0] = (uint64_t)(tick * 3 + 7);
        return 0;
    }
    if (nr == 1001) {
        ctx->final_hash = a0 ^ (a1 << 1);
        ar[0] = 0;
        return 0;
    }
    ar[0] = 0;
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        int rc = test_snapshot_malformed();
        if (rc != 0) { fprintf(stderr, "malformed snapshot test failed: %d\n", rc); return 1; }
        rc = test_jit_audit_regressions();
        if (rc != 0) { fprintf(stderr, "jit audit regression test failed: %d\n", rc); return 1; }
        printf("SELFTEST_OK\n");
        return 0;
    }
    if (argc >= 4 && strcmp(argv[1], "--instrument") == 0) {
        size_t len = 0;
        uint8_t *raw = read_all(argv[2], &len);
        if (!raw) return 2;
        WasmJitInstrumentResult res;
        if (wasm_jit_instrument(raw, len, &res) != 0) { free(raw); return 3; }
        int rc = write_all(argv[3], res.bytes, res.len);
        wasm_jit_instrument_destroy(&res);
        free(raw);
        return rc ? 4 : 0;
    }
    if (argc >= 5 && strcmp(argv[1], "--relay") == 0) {
        // --relay <in.snap> <pause_at_tick> <out.snap>
        size_t slen = 0;
        uint8_t *sbytes = read_all(argv[2], &slen);
        if (!sbytes) return 10;
        WasmJitSnapshot snap;
        if (wasm_jit_snapshot_decode(sbytes, slen, &snap) != 0) { free(sbytes); return 11; }
        free(sbytes);

        WasmJitInstrumentResult ires;
        if (wasm_jit_instrument(snap.raw_wasm, snap.raw_wasm_len, &ires) != 0) {
            wasm_jit_snapshot_destroy(&snap);
            return 12;
        }
        WasmJitModule mod;
        if (wasm_jit_module_parse(&mod, ires.bytes, ires.len) != 0) {
            wasm_jit_instrument_destroy(&ires);
            wasm_jit_snapshot_destroy(&snap);
            return 13;
        }

        size_t jsz = 262144;
        WasmJitCompiled comp;
#if defined(__aarch64__) || defined(__arm64__)
#if defined(__APPLE__)
        uint32_t *jit = (uint32_t *)mmap(NULL, jsz, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS|MAP_JIT, -1, 0);
        pthread_jit_write_protect_np(0);
#else
        uint32_t *jit = (uint32_t *)mmap(NULL, jsz, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
#endif
        if (wasm_jit_compile_a64(&mod, jit, jsz / 4, &comp) != 0) return 14;
#if defined(__APPLE__)
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(jit, comp.code_bytes);
#else
        mprotect(jit, jsz, PROT_READ|PROT_EXEC);
        __builtin___clear_cache((char *)jit, (char *)jit + comp.code_bytes);
#endif
#else
        uint8_t *jit = (uint8_t *)mmap(NULL, jsz, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
        if (wasm_jit_compile_x64(&mod, jit, jsz, &comp) != 0) return 14;
#endif

        HostCtx ctx = {snap.async_base, atoi(argv[3]), 0, 0};
        WasmJitInstance inst;
        if (wasm_jit_instance_init(&inst, &comp, host_syscall, &ctx) != 0) return 15;
        if (wasm_jit_snapshot_apply_mem(&snap, &inst) != 0) return 16;

        int32_t ag = wasm_jit_module_find_import_global(&mod, "vmia", "__async_base");
        if (ag < 0) return 17;
        inst.globals[ag] = snap.async_base;
        wr_u32(inst.mem + snap.async_base + 0, 2u); // REWINDING

        int32_t start_fn = wasm_jit_module_find_export_func(&mod, "_start");
        if (start_fn < 0) return 18;
        uint64_t args[2] = {0, 0};
        int trap = wasm_jit_call(&inst, (uint32_t)start_fn, args);
        if (trap != 0) { fprintf(stderr, "trap=%d\n", trap); return 19; }
        if (!ctx.paused) { fprintf(stderr, "expected pause at tick %d\n", ctx.pause_at_tick); return 20; }

        uint8_t *out_snap = NULL;
        size_t out_len = 0;
        if (wasm_jit_snapshot_encode(snap.raw_wasm, snap.raw_wasm_len, inst.mem, (size_t)inst.mem_size,
                                     snap.async_base, &out_snap, &out_len) != 0)
            return 21;
        if (write_all(argv[4], out_snap, out_len) != 0) return 22;

        free(out_snap);
        wasm_jit_instance_destroy(&inst);
        wasm_jit_compiled_destroy(&comp);
        wasm_jit_module_destroy(&mod);
        wasm_jit_instrument_destroy(&ires);
        wasm_jit_snapshot_destroy(&snap);
        munmap(jit, jsz);
        return 0;
    }
    return 1;
}
EOF

if [ "$run_a64" = 1 ]; then
    wj_a64=$(runtime_sources runtime wasm-jit-aarch64)
    # shellcheck disable=SC2086
    cc -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -I runtime "$out/relay.c" $wj_a64 -lm -o "$out/relay_a64"
    "$out/relay_a64" --selftest | grep -qx "SELFTEST_OK"
    printf '  A1 snapshot/instrument selftest (AArch64 ASan+UBSan): ok\n'
fi

if [ "$run_x64" = 1 ]; then
    wj_x64=$(runtime_sources runtime wasm-jit-x86_64)
    # shellcheck disable=SC2086
    cc $x64_cc_flags -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror \
        -fsanitize=undefined -fno-sanitize-recover=all \
        -I runtime "$out/relay.c" $wj_x64 -lm -o "$out/relay_x64"
    # shellcheck disable=SC2086
    $x64_runner "$out/relay_x64" --selftest | grep -qx "SELFTEST_OK"
    printf '  A1 snapshot/instrument selftest (x86-64 UBSan): ok\n'
fi

if [ -n "$zig" ] && command -v "$zig" >/dev/null 2>&1 && [ -n "$node" ]; then
    cat >"$out/guest.c" <<'EOF'
#include <stdint.h>

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

static uint64_t g_acc = 0x123456789abcdef0ULL;
static int32_t g_tick = 0;
static uint32_t g_page_a = 0;
static uint32_t g_page_b = 0;

__attribute__((noinline))
static int32_t next_tick(void) { return g_tick++; }

__attribute__((noinline))
static uint64_t pure_mix(uint64_t x, uint64_t y) {
    x ^= y * 0x9e3779b97f4a7c15ULL;
    x = (x << 13) | (x >> 51);
    return x ^ (x >> 7);
}

__attribute__((noinline))
static double rec_mix(int d, int32_t a, int64_t b, float f, double g) {
    if (d == 0) {
        int64_t r = vmia_syscall(1000, next_tick(), b, 0, 0, 0, 0);
        return (double)r + (double)a * 0.5 + (double)f + g;
    }
    double sub = rec_mix(d - 1, a + d, b ^ (int64_t)d, f + 0.25f, g * 1.0625);
    int64_t r2 = vmia_syscall(1000, next_tick(), d, 0, 0, 0, 0);
    return sub + (double)r2 * 0.125 - (double)f;
}

__attribute__((export_name("_start")))
void _start(void) {
    // Dynamic memory.grow #1 + 5-byte negative SLEB128 i32.const (0xcafebabe)
    uint32_t p1 = (uint32_t)__builtin_wasm_memory_grow(0, 3);
    g_page_a = p1 + 2;
    *(volatile uint32_t *)(uintptr_t)(g_page_a * 65536u + 128u) = 0xcafebabeu;

    uint64_t sum = 0;
    for (int i = 0; i < 6; ++i) {
        int64_t s1 = vmia_syscall(1000, next_tick(), i, 0, 0, 0, 0);
        int64_t s2 = 0;
        switch (i % 4) {
        case 0: s2 = vmia_syscall(1000, next_tick(), i + 100, 0, 0, 0, 0); break;
        case 1: s2 = 12345; break;
        case 2: s2 = vmia_syscall(1000, next_tick(), i + 200, 0, 0, 0, 0) * 3; break;
        default: s2 = -77; break;
        }
        sum = pure_mix(sum, (uint64_t)(s1 + s2));
        g_acc = pure_mix(g_acc, sum);
    }

    // Dynamic memory.grow #2 AFTER mid-run unwind points + 0xdeadbeef sentinel
    uint32_t p2 = (uint32_t)__builtin_wasm_memory_grow(0, 2);
    g_page_b = p2 + 1;
    *(volatile uint32_t *)(uintptr_t)(g_page_b * 65536u + 256u) = 0xdeadbeefu;

    // 8-deep recursion with mixed i32/i64/f32/f64 live spills across syscalls
    double d = rec_mix(8, 17, 0x123456789aULL, 2.5f, 1.25);
    uint64_t dbits = 0;
    __builtin_memcpy(&dbits, &d, 8);

    uint32_t va = *(volatile uint32_t *)(uintptr_t)(g_page_a * 65536u + 128u);
    uint32_t vb = *(volatile uint32_t *)(uintptr_t)(g_page_b * 65536u + 256u);
    vmia_syscall(1001, (int64_t)(sum ^ dbits ^ ((uint64_t)va << 32) ^ (uint64_t)vb), (int64_t)g_acc, 0, 0, 0, 0);
}
EOF
    "$zig" cc -target wasm32-freestanding -O2 -nostdlib -Wl,--no-entry -Wl,--export=_start \
        "$out/guest.c" -o "$out/guest.wasm"

    # 1. Byte-for-byte parity between JS wasm_stream_instrument.mjs and C wasm_jit_instrument()
    "$node" -e "
      import fs from 'node:fs';
      import {instrumentNativeWasm} from './runtime/embed/js/wasm_stream_instrument.mjs';
      const raw = fs.readFileSync(process.argv[1]);
      const res = instrumentNativeWasm(raw);
      fs.writeFileSync(process.argv[2], res.bytes);
    " "$out/guest.wasm" "$out/guest.js.wasm"

    if [ "$run_a64" = 1 ]; then
        "$out/relay_a64" --instrument "$out/guest.wasm" "$out/guest.c.wasm"
    else
        # shellcheck disable=SC2086
        $x64_runner "$out/relay_x64" --instrument "$out/guest.wasm" "$out/guest.c.wasm"
    fi
    cmp "$out/guest.js.wasm" "$out/guest.c.wasm"
    printf '  JS vs C streaming instrumentor byte-for-byte parity: EXACT MATCH (%s bytes)\n' \
        "$(wc -c < "$out/guest.c.wasm" | tr -d ' ')"

    # 2. Live 3-engine VMIAWASM v1 relay: Node V8 -> AArch64 JIT -> x86-64 JIT -> Node V8
    cat >"$out/node_relay.mjs" <<'EOF'
import fs from 'node:fs';
import {pathToFileURL} from 'node:url';
const repo = process.env.VMIA_REPO;
const {instrumentNativeWasm} = await import(pathToFileURL(`${repo}/runtime/embed/js/wasm_stream_instrument.mjs`).href);
const {Vmia} = await import(pathToFileURL(`${repo}/runtime/embed/js/vmia.mjs`).href);

const mode = process.argv[2];

function makeEncoder(rawBytes, memBytes, asyncBase) {
  const numPages = memBytes.byteLength >>> 16;
  const pages = [];
  for (let i = 0; i < numPages; ++i) {
    const sl = memBytes.subarray(i << 16, (i + 1) << 16);
    let nz = false;
    for (let k = 0; k < 65536; ++k) { if (sl[k] !== 0) { nz = true; break; } }
    if (nz) pages.push({idx: i, sl});
  }
  const out = new Uint8Array(28 + rawBytes.length + pages.length * (4 + 65536));
  const dv = new DataView(out.buffer);
  out.set([0x56, 0x4d, 0x49, 0x41, 0x57, 0x41, 0x53, 0x4d], 0);
  dv.setUint32(8, 1, true);
  dv.setUint32(12, asyncBase >>> 0, true);
  dv.setUint32(16, memBytes.byteLength >>> 0, true);
  dv.setUint32(20, rawBytes.length >>> 0, true);
  dv.setUint32(24, pages.length >>> 0, true);
  let at = 28;
  out.set(rawBytes, at); at += rawBytes.length;
  for (const {idx, sl} of pages) {
    dv.setUint32(at, idx >>> 0, true); at += 4;
    out.set(sl, at); at += 65536;
  }
  return out;
}

async function runGuest(rawBytes, snap, pauseAt) {
  const instRes = instrumentNativeWasm(rawBytes);
  const asyncGlobal = new WebAssembly.Global({value: 'i32', mutable: true}, 0);
  let memory = null;
  let asyncBase = 0;
  let paused = false;
  let finalHash = null;

  const {instance} = await WebAssembly.instantiate(instRes.bytes, {
    vmia: {
      __async_base: asyncGlobal,
      syscall(nr, a0, a1) {
        const n = Number(nr);
        if (n === 1000) {
          const tick = Number(a0);
          const ret = BigInt(tick * 3 + 7);
          if (tick === pauseAt) {
            const dv = new DataView(memory.buffer);
            dv.setInt32(asyncBase + 0, 1, true); // UNWINDING
            dv.setInt32(asyncBase + 4, asyncBase + 16, true);
            dv.setBigInt64(asyncBase + 8, ret, true);
            paused = true;
            return 0n;
          }
          return ret;
        }
        if (n === 1001) {
          finalHash = (BigInt.asUintN(64, a0) ^ BigInt.asUintN(64, a1 << 1n)).toString(16).padStart(16, '0');
          return 0n;
        }
        return 0n;
      },
    },
  });
  memory = instance.exports.memory;
  if (snap) {
    const need = (snap.memBytes - memory.buffer.byteLength) >>> 16;
    if (need > 0) memory.grow(need);
    const dst = new Uint8Array(memory.buffer);
    dst.fill(0);
    for (const {idx, data} of snap.pages) dst.set(data, idx << 16);
    asyncBase = snap.asyncBase;
    asyncGlobal.value = asyncBase;
    new DataView(memory.buffer).setInt32(asyncBase + 0, 2, true); // REWINDING
  } else {
    const prev = memory.grow(1);
    asyncBase = prev << 16;
    asyncGlobal.value = asyncBase;
  }
  instance.exports._start();
  return {paused, finalHash, memory, asyncBase};
}

if (mode === 'ref') {
  const raw = new Uint8Array(fs.readFileSync(process.argv[3]));
  const r = await runGuest(raw, null, -1);
  if (!r.finalHash) throw new Error('missing finalHash');
  console.log(r.finalHash);
} else if (mode === 'start') {
  const raw = new Uint8Array(fs.readFileSync(process.argv[3]));
  const pauseAt = Number(process.argv[4]);
  const r = await runGuest(raw, null, pauseAt);
  if (!r.paused) throw new Error('expected pause');
  fs.writeFileSync(process.argv[5], makeEncoder(raw, new Uint8Array(r.memory.buffer), r.asyncBase));
} else if (mode === 'finish') {
  const snap = Vmia.decodeNativeWasmSnapshot(fs.readFileSync(process.argv[3]));
  const r = await runGuest(snap.rawBytes, snap, -1);
  if (!r.finalHash) throw new Error('missing finalHash on resume');
  console.log(r.finalHash);
}
EOF

    ref_hash=$(VMIA_REPO="$repo" "$node" "$out/node_relay.mjs" ref "$out/guest.wasm")
    VMIA_REPO="$repo" "$node" "$out/node_relay.mjs" start "$out/guest.wasm" 5 "$out/s1.snap"
    cur_snap="$out/s1.snap"
    if [ "$run_a64" = 1 ]; then
        "$out/relay_a64" --relay "$cur_snap" 10 "$out/s2.snap"
        cur_snap="$out/s2.snap"
    fi
    if [ "$run_x64" = 1 ]; then
        # shellcheck disable=SC2086
        $x64_runner "$out/relay_x64" --relay "$cur_snap" 15 "$out/s3.snap"
        cur_snap="$out/s3.snap"
    fi
    relay_hash=$(VMIA_REPO="$repo" "$node" "$out/node_relay.mjs" finish "$cur_snap")
    printf '  VMIAWASM 3-engine relay (Node V8 -> AArch64 JIT -> x86-64 JIT -> Node V8): ref=%s relay=%s\n' \
        "$ref_hash" "$relay_hash"
    test "$ref_hash" = "$relay_hash"

    # 3. Non-void if (result i32) + nested spill (100 + if { 200 + syscall + 2 }) + consecutive block spill outside guard
    VMIA_REPO="$repo" "$node" -e '
      import fs from "node:fs";
      import {pathToFileURL} from "node:url";
      const {instrumentNativeWasm} = await import(pathToFileURL(`${process.env.VMIA_REPO}/runtime/embed/js/wasm_stream_instrument.mjs`).href);
      const uleb = n => { const a=[]; do { let b=n&127; n>>>=7; if(n)b|=128; a.push(b); } while(n); return a; };
      const sleb = v => { const a=[]; let m=true; while(m){let b=v&127;v>>=7;if((v===0&&(b&64)===0)||(v===-1&&(b&64)!==0))m=false;else b|=128;a.push(b);} return a; };
      const sec = (id, b) => [id, ...uleb(b.length), ...b];
      const hdr = [
        0,0x61,0x73,0x6d,1,0,0,0,
        ...sec(1, [2, 0x60, 7, 0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e, 1, 0x7e, 0x60, 0, 1, 0x7f]),
        ...sec(2, [1, 4,..."vmia".split("").map(c=>c.charCodeAt(0)), 7,..."syscall".split("").map(c=>c.charCodeAt(0)), 0, 0]),
        ...sec(3, [1, 1]), ...sec(5, [1, 0, 1]),
        ...sec(7, [2, 6,..."_start".split("").map(c=>c.charCodeAt(0)), 0, 1, 6,..."memory".split("").map(c=>c.charCodeAt(0)), 2, 0]),
      ];
      // Case A: 100 + (if (result i32) (1) (then (200 + syscall(1) + 2)) (else 99)) -> 342
      const bodyA = [0, 0x41,...sleb(100), 0x41,1, 0x04,0x7f, 0x41,...sleb(200), 0x42,1,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0xa7, 0x6a, 0x41,2, 0x6a, 0x05, 0x41,...sleb(99), 0x0b, 0x6a, 0x0b];
      const rawA = new Uint8Array([...hdr, ...sec(10, [1, ...uleb(bodyA.length), ...bodyA])]);
      fs.writeFileSync(process.argv[1], rawA);
      const instA = instrumentNativeWasm(rawA);
      fs.writeFileSync(process.argv[2], instA.bytes);
      {
        const mod = new WebAssembly.Module(instA.bytes);
        const ag = new WebAssembly.Global({value:"i32", mutable:true}, 0);
        let mem, paused = false;
        const {exports} = new WebAssembly.Instance(mod, {vmia:{__async_base:ag, syscall(){
          const dv = new DataView(mem.buffer);
          dv.setInt32(0, 1, true); dv.setInt32(4, 16, true); dv.setBigInt64(8, 40n, true);
          paused = true; return 0n;
        }}});
        mem = exports.memory;
        exports._start();
        if (!paused) throw new Error("A: expected pause");
        new DataView(mem.buffer).setInt32(0, 2, true);
        const r = exports._start();
        if (r !== 342) throw new Error(`A: expected 342, got ${r}`);
      }
      // Case B: (block (result i32) syscall(1)+100) + (block (result i32) syscall(2)+200) -> 330
      const bodyB = [0, 0x02,0x7f, 0x42,1,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0xa7, 0x41,...sleb(100), 0x6a, 0x0b, 0x02,0x7f, 0x42,2,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0xa7, 0x41,...sleb(200), 0x6a, 0x0b, 0x6a, 0x0b];
      const rawB = new Uint8Array([...hdr, ...sec(10, [1, ...uleb(bodyB.length), ...bodyB])]);
      fs.writeFileSync(process.argv[3], rawB);
      const instB = instrumentNativeWasm(rawB);
      fs.writeFileSync(process.argv[4], instB.bytes);
      {
        const mod = new WebAssembly.Module(instB.bytes);
        const ag = new WebAssembly.Global({value:"i32", mutable:true}, 0);
        let mem, paused = false;
        const {exports} = new WebAssembly.Instance(mod, {vmia:{__async_base:ag, syscall(nr){
          if (nr === 1n) return 10n;
          const dv = new DataView(mem.buffer);
          dv.setInt32(0, 1, true); dv.setInt32(4, 16, true); dv.setBigInt64(8, 20n, true);
          paused = true; return 0n;
        }}});
        mem = exports.memory;
        exports._start();
        if (!paused) throw new Error("B: expected pause");
        new DataView(mem.buffer).setInt32(0, 2, true);
        const r = exports._start();
        if (r !== 330) throw new Error(`B: expected 330, got ${r}`);
      }
      // Case C: (if (result i32) (1) (then (syscall(1)->10)) (else 50)) + syscall(2)->20 -> 30 (pause at site 1 & site 2!)
      const bodyC = [0, 0x41,1, 0x04,0x7f, 0x42,1,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0xa7, 0x05, 0x41,50, 0x0b, 0x42,2,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0xa7, 0x6a, 0x0b];
      const rawC = new Uint8Array([...hdr, ...sec(10, [1, ...uleb(bodyC.length), ...bodyC])]);
      fs.writeFileSync(process.argv[5], rawC);
      const instC = instrumentNativeWasm(rawC);
      fs.writeFileSync(process.argv[6], instC.bytes);
      for (const pauseSite of [1n, 2n]) {
        const mod = new WebAssembly.Module(instC.bytes);
        const ag = new WebAssembly.Global({value:"i32", mutable:true}, 0);
        let mem, paused = false;
        const {exports} = new WebAssembly.Instance(mod, {vmia:{__async_base:ag, syscall(nr){
          const val = nr === 1n ? 10n : 20n;
          if (nr === pauseSite) {
            const dv = new DataView(mem.buffer);
            dv.setInt32(0, 1, true); dv.setInt32(4, 16, true); dv.setBigInt64(8, val, true);
            paused = true; return 0n;
          }
          return val;
        }}});
        mem = exports.memory;
        exports._start();
        if (!paused) throw new Error(`C(${pauseSite}): expected pause`);
        new DataView(mem.buffer).setInt32(0, 2, true);
        const r = exports._start();
        if (r !== 30) throw new Error(`C(${pauseSite}): expected 30, got ${r}`);
      }
    ' "$out/nv_a.wasm" "$out/nv_a.js.wasm" "$out/nv_b.wasm" "$out/nv_b.js.wasm" "$out/nv_c.wasm" "$out/nv_c.js.wasm"
    for tag in nv_a nv_b nv_c; do
        if [ "$run_a64" = 1 ]; then
            "$out/relay_a64" --instrument "$out/$tag.wasm" "$out/$tag.c.wasm"
        else
            # shellcheck disable=SC2086
            $x64_runner "$out/relay_x64" --instrument "$out/$tag.wasm" "$out/$tag.c.wasm"
        fi
        cmp "$out/$tag.js.wasm" "$out/$tag.c.wasm"
    done
    printf '  Nested non-void if/block spill & post-if call spill parity: ok\n'

    # 4. vmia.meta (flags=0 fast bypass, flags=3 bitset) + imported/defined/exported global shift parity
    VMIA_REPO="$repo" "$node" -e '
      import fs from "node:fs";
      import {pathToFileURL} from "node:url";
      const {instrumentNativeWasm} = await import(pathToFileURL(`${process.env.VMIA_REPO}/runtime/embed/js/wasm_stream_instrument.mjs`).href);
      const uleb = n => { const a=[]; do { let b=n&127; n>>>=7; if(n)b|=128; a.push(b); } while(n); return a; };
      const sec = (id, b) => [id, ...uleb(b.length), ...b];
      const str = s => [...uleb(s.length), ...s.split("").map(c => c.charCodeAt(0))];
      const body = [0, 0x23, 0, 0x23, 1, 0x6a, 0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10, 0, 0xa7, 0x6a, 0x24, 1, 0x23, 1, 0x0b];
      const base = [
        0,0x61,0x73,0x6d,1,0,0,0,
        ...sec(1, [2, 0x60, 7, 0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e, 1, 0x7e, 0x60, 0, 1, 0x7f]),
        ...sec(2, [2, ...str("vmia"), ...str("syscall"), 0, 0, ...str("env"), ...str("ext_g"), 3, 0x7f, 0]),
        ...sec(3, [1, 1]), ...sec(5, [1, 0, 1]), ...sec(6, [1, 0x7f, 1, 0x41, 50, 0x0b]),
        ...sec(7, [3, ...str("_start"), 0, 1, ...str("g_def"), 3, 1, ...str("g_imp"), 3, 0]),
        ...sec(10, [1, ...uleb(body.length), ...body]),
      ];
      const m3 = new Uint8Array(base);
      fs.writeFileSync(process.argv[1], m3);
      const r3 = instrumentNativeWasm(m3);
      fs.writeFileSync(process.argv[2], r3.bytes);
      const ag = new WebAssembly.Global({value:"i32", mutable:true}, 0);
      const extG = new WebAssembly.Global({value:"i32", mutable:false}, 10);
      const {exports} = new WebAssembly.Instance(new WebAssembly.Module(r3.bytes), {vmia:{__async_base:ag, syscall:()=>5n}, env:{ext_g:extG}});
      if (exports._start() !== 65 || exports.g_def.value !== 65 || exports.g_imp.value !== 10) throw new Error("global shift mismatch");

      const m0 = new Uint8Array([...base, ...sec(0, [...str("vmia.meta"), 0x56,0x4d,0x49,0x41, 0,0,0,0, 0,0,0,0])]);
      fs.writeFileSync(process.argv[3], m0);
      const r0 = instrumentNativeWasm(m0);
      if (!r0.stats.fastBypass || r0.bytes.length !== m0.length) throw new Error("vmia.meta flags=0 bypass failed");
      fs.writeFileSync(process.argv[4], r0.bytes);

      const mBit = new Uint8Array([...base, ...sec(0, [...str("vmia.meta"), 0x56,0x4d,0x49,0x41, 3,0,0,0, 0,0,0,0, 0x01])]);
      fs.writeFileSync(process.argv[5], mBit);
      const rBit = instrumentNativeWasm(mBit);
      fs.writeFileSync(process.argv[6], rBit.bytes);
      new WebAssembly.Module(rBit.bytes);
    ' "$out/gshift.wasm" "$out/gshift.js.wasm" "$out/meta0.wasm" "$out/meta0.js.wasm" "$out/meta3.wasm" "$out/meta3.js.wasm"
    for tag in gshift meta0 meta3; do
        if [ "$run_a64" = 1 ]; then
            "$out/relay_a64" --instrument "$out/$tag.wasm" "$out/$tag.c.wasm"
        else
            # shellcheck disable=SC2086
            $x64_runner "$out/relay_x64" --instrument "$out/$tag.wasm" "$out/$tag.c.wasm"
        fi
        cmp "$out/$tag.js.wasm" "$out/$tag.c.wasm"
    done
    printf '  vmia.meta (flags=0/3) & imported/exported global shift parity: ok\n'

    # 5. JS instrumentor adversarial DoS/bounds regressions
    VMIA_REPO="$repo" "$node" -e '
      import {pathToFileURL} from "node:url";
      const {instrumentNativeWasm} = await import(pathToFileURL(`${process.env.VMIA_REPO}/runtime/embed/js/wasm_stream_instrument.mjs`).href);
      const cases = [
        ["br 0xffffffff DoS", new Uint8Array([0,97,115,109,1,0,0,0, 1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0, 2,16,1, 4,118,109,105,97, 7,115,121,115,99,97,108,108, 0,0, 3,2,1,1, 10,27,1, 25,0, 0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0x1a, 0x0c,0xff,0xff,0xff,0xff,0x0f, 0x0b])],
        ["duplicate else", new Uint8Array([0,97,115,109,1,0,0,0, 1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0, 2,16,1, 4,118,109,105,97, 7,115,121,115,99,97,108,108, 0,0, 3,2,1,1, 10,28,1, 26,0, 0x41,1,0x04,0x40, 0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0,0x42,0, 0x10,0, 0x1a, 0x05,0x05,0x0b, 0x0b])],
        ["global.get 0xffffffff", new Uint8Array([0,97,115,109,1,0,0,0, 1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0, 2,16,1, 4,118,109,105,97, 7,115,121,115,99,97,108,108, 0,0, 3,2,1,1, 6,6,1, 0x7f,1, 0x41,0,0x0b, 10,11,1, 9,0, 0x23,0xff,0xff,0xff,0xff,0x0f, 0x1a, 0x0b])],
        ["unterminated global init", new Uint8Array([0,97,115,109,1,0,0,0, 6,4,1, 0x7f,1, 0x41])],
        ["br_table 0xffffffff DoS", new Uint8Array([0,97,115,109,1,0,0,0, 1,15,2, 0x60,7,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,0x7e,1,0x7e, 0x60,0,0, 2,16,1, 4,118,109,105,97, 7,115,121,115,99,97,108,108, 0,0, 3,2,1,1, 10,10,1, 8,0, 0x0e,0xff,0xff,0xff,0xff,0x0f, 0x0b])],
      ];
      for (const [name, buf] of cases) {
        let threw = false;
        try { instrumentNativeWasm(buf); } catch (e) { threw = (e instanceof RangeError); }
        if (!threw) throw new Error(`JS instrumentor failed to reject: ${name}`);
      }
    '
    printf '  JS instrumentor DoS/bounds regressions (5 cases): ok\n'
else
    printf '  A1 Node/zig relay skipped (zig or node missing)\n'
fi

printf 'WASM_JIT_A1_INTEROP_OK\n'
