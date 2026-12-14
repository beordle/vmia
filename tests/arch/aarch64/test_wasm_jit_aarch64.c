// Tests for runtime/engine/wasm_jit/ (pure-C single-pass WASM -> AArch64 baseline JIT):
//   - On every host: parser error handling (malformed/truncated inputs) + AArch64 compilation.
//   - On AArch64 hosts (macOS MAP_JIT / Linux mmap): live execution of recursion (fib), loops,
//     memory load/store/grow/copy/fill/OOB traps, div/rem traps, br_table, call_indirect (valid,
//     OOB, null, type mismatch), globals, host imports, and scalar f64 arithmetic.

#include "check.h"
#include "engine/wasm_jit/wasm_jit.h"
#include "shadow_entry_stubs.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__)
#include <sys/mman.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

// ---- Tiny WASM binary builder for self-contained unit tests ---------------------------------

typedef struct {
    uint8_t data[4096];
    size_t len;
} WBuf;

static void wb_u8(WBuf *w, uint8_t b) {
    CHECK(w->len < sizeof(w->data));
    w->data[w->len++] = b;
}

static void wb_bytes(WBuf *w, const void *p, size_t n) {
    CHECK(w->len + n <= sizeof(w->data));
    memcpy(w->data + w->len, p, n);
    w->len += n;
}

static void wb_u32(WBuf *w, uint32_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) b |= 0x80u;
        wb_u8(w, b);
    } while (v);
}

static void wb_i32(WBuf *w, int32_t v) {
    int more = 1;
    while (more) {
        uint8_t b = (uint8_t)(v & 0x7f);
        v >>= 7;
        if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) more = 0;
        else b |= 0x80u;
        wb_u8(w, b);
    }
}

static void wb_str(WBuf *w, const char *s) {
    size_t n = strlen(s);
    wb_u32(w, (uint32_t)n);
    wb_bytes(w, s, n);
}

static void wb_sec(WBuf *dst, uint8_t id, const WBuf *sec) {
    wb_u8(dst, id);
    wb_u32(dst, (uint32_t)sec->len);
    wb_bytes(dst, sec->data, sec->len);
}

static void wb_hdr(WBuf *w) {
    static const uint8_t hdr[8] = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    w->len = 0;
    wb_bytes(w, hdr, 8);
}

// Builds a rich multi-function test module covering:
//   import 0: env.host_add(i32, i32) -> i32
//   func 1 (export "fib"): recursive fib(n) -> i32
//   func 2 (export "mem_loop"): fills & sums memory, tests grow/copy/fill, returns sum
//   func 3 (export "div_s"): (a, b) -> i32.div_s(a, b)
//   func 4 (export "rem_s"): (a, b) -> i32.rem_s(a, b)
//   func 5 (export "switch_fn"): br_table(x) -> 10/20/30/99
//   func 6 (export "indirect_fn"): call_indirect(idx, a, b) -> i32
//   func 7 (export "fp_and_host"): globals + host_add + f64 sqrt(a*a + b*b)
//   func 8 (export "oob_load"): i32.load(addr) -> i32
static void build_test_module(WBuf *m) {
    wb_hdr(m);

    // Section 1: Types
    //   type 0: (i32, i32) -> i32
    //   type 1: (i32) -> i32
    //   type 2: (i32, i32, i32) -> i32
    //   type 3: (f64, f64) -> f64
    WBuf s = {0};
    wb_u32(&s, 4);
    wb_u8(&s, 0x60); wb_u32(&s, 2); wb_u8(&s, 0x7f); wb_u8(&s, 0x7f); wb_u32(&s, 1); wb_u8(&s, 0x7f);
    wb_u8(&s, 0x60); wb_u32(&s, 1); wb_u8(&s, 0x7f); wb_u32(&s, 1); wb_u8(&s, 0x7f);
    wb_u8(&s, 0x60); wb_u32(&s, 3); wb_u8(&s, 0x7f); wb_u8(&s, 0x7f); wb_u8(&s, 0x7f); wb_u32(&s, 1); wb_u8(&s, 0x7f);
    wb_u8(&s, 0x60); wb_u32(&s, 2); wb_u8(&s, 0x7c); wb_u8(&s, 0x7c); wb_u32(&s, 1); wb_u8(&s, 0x7c);
    wb_sec(m, 1, &s);

    // Section 2: Import (func 0: env.host_add : type 0)
    s.len = 0;
    wb_u32(&s, 1);
    wb_str(&s, "env"); wb_str(&s, "host_add"); wb_u8(&s, 0); wb_u32(&s, 0);
    wb_sec(m, 2, &s);

    // Section 3: Functions (funcs 1..8)
    s.len = 0;
    wb_u32(&s, 8);
    wb_u32(&s, 1); // 1: fib (i32)->i32
    wb_u32(&s, 1); // 2: mem_loop (i32)->i32
    wb_u32(&s, 0); // 3: div_s (i32,i32)->i32
    wb_u32(&s, 0); // 4: rem_s (i32,i32)->i32
    wb_u32(&s, 1); // 5: switch_fn (i32)->i32
    wb_u32(&s, 2); // 6: indirect_fn (i32,i32,i32)->i32
    wb_u32(&s, 3); // 7: fp_and_host (f64,f64)->f64
    wb_u32(&s, 1); // 8: oob_load (i32)->i32
    wb_sec(m, 3, &s);

    // Section 4: Table (funcref, min 4)
    s.len = 0;
    wb_u32(&s, 1);
    wb_u8(&s, 0x70); wb_u8(&s, 0x00); wb_u32(&s, 4);
    wb_sec(m, 4, &s);

    // Section 5: Memory (min 1 page, max 4 pages)
    s.len = 0;
    wb_u32(&s, 1);
    wb_u8(&s, 0x01); wb_u32(&s, 1); wb_u32(&s, 4);
    wb_sec(m, 5, &s);

    // Section 6: Global 0 (mut i32 = 100)
    s.len = 0;
    wb_u32(&s, 1);
    wb_u8(&s, 0x7f); wb_u8(&s, 1); wb_u8(&s, 0x41); wb_i32(&s, 100); wb_u8(&s, 0x0b);
    wb_sec(m, 6, &s);

    // Section 7: Exports
    s.len = 0;
    wb_u32(&s, 8);
    wb_str(&s, "fib");         wb_u8(&s, 0); wb_u32(&s, 1);
    wb_str(&s, "mem_loop");    wb_u8(&s, 0); wb_u32(&s, 2);
    wb_str(&s, "div_s");       wb_u8(&s, 0); wb_u32(&s, 3);
    wb_str(&s, "rem_s");       wb_u8(&s, 0); wb_u32(&s, 4);
    wb_str(&s, "switch_fn");   wb_u8(&s, 0); wb_u32(&s, 5);
    wb_str(&s, "indirect_fn"); wb_u8(&s, 0); wb_u32(&s, 6);
    wb_str(&s, "fp_and_host"); wb_u8(&s, 0); wb_u32(&s, 7);
    wb_str(&s, "oob_load");    wb_u8(&s, 0); wb_u32(&s, 8);
    wb_sec(m, 7, &s);

    // Section 9: Elements (table[0] = func 3 (div_s, type 0), table[1] = func 1 (fib, type 1), table[2] = null)
    s.len = 0;
    wb_u32(&s, 1);
    wb_u32(&s, 0); wb_u8(&s, 0x41); wb_i32(&s, 0); wb_u8(&s, 0x0b);
    wb_u32(&s, 2); wb_u32(&s, 3); wb_u32(&s, 1);
    wb_sec(m, 9, &s);

    // Section 10: Code
    s.len = 0;
    wb_u32(&s, 8);

    // func 1: fib(n): if (n < 2) return n; return fib(n-1) + fib(n-2)
    {
        WBuf f = {0};
        wb_u32(&f, 0); // 0 extra locals
        wb_u8(&f, 0x20); wb_u32(&f, 0); // local.get 0
        wb_u8(&f, 0x41); wb_i32(&f, 2); // i32.const 2
        wb_u8(&f, 0x48);                // i32.lt_s
        wb_u8(&f, 0x04); wb_u8(&f, 0x40); // if void
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x0f);                // return
        wb_u8(&f, 0x0b);                // end if
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x41); wb_i32(&f, 1);
        wb_u8(&f, 0x6b);                // i32.sub
        wb_u8(&f, 0x10); wb_u32(&f, 1); // call fib
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x41); wb_i32(&f, 2);
        wb_u8(&f, 0x6b);
        wb_u8(&f, 0x10); wb_u32(&f, 1); // call fib
        wb_u8(&f, 0x6a);                // i32.add
        wb_u8(&f, 0x0b);                // end func
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 2: mem_loop(n): grow(1), fill(65536, 3, n), copy(65536+n, 65536, n), sum bytes [65536..65536+2*n)
    {
        WBuf f = {0};
        wb_u32(&f, 1); wb_u32(&f, 2); wb_u8(&f, 0x7f); // locals 1 (i), 2 (sum)
        // memory.grow(1), drop
        wb_u8(&f, 0x41); wb_i32(&f, 1);
        wb_u8(&f, 0x40); wb_u8(&f, 0);
        wb_u8(&f, 0x1a);
        // memory.fill(65536, 3, n)
        wb_u8(&f, 0x41); wb_i32(&f, 65536);
        wb_u8(&f, 0x41); wb_i32(&f, 3);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0xfc); wb_u32(&f, 11); wb_u8(&f, 0);
        // memory.copy(65536+n, 65536, n)
        wb_u8(&f, 0x41); wb_i32(&f, 65536);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x6a);
        wb_u8(&f, 0x41); wb_i32(&f, 65536);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0xfc); wb_u32(&f, 10); wb_u8(&f, 0); wb_u8(&f, 0);
        // loop: while (i < 2*n) { sum += load8_u(65536 + i); i++; }
        wb_u8(&f, 0x03); wb_u8(&f, 0x40); // loop
        wb_u8(&f, 0x20); wb_u32(&f, 2);   // sum
        wb_u8(&f, 0x20); wb_u32(&f, 1);   // i
        wb_u8(&f, 0x2d); wb_u32(&f, 0); wb_u32(&f, 65536); // i32.load8_u offset=65536
        wb_u8(&f, 0x6a);
        wb_u8(&f, 0x21); wb_u32(&f, 2);   // sum = ...
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0x41); wb_i32(&f, 1);
        wb_u8(&f, 0x6a);
        wb_u8(&f, 0x22); wb_u32(&f, 1);   // i = i + 1 (tee)
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x41); wb_i32(&f, 1);
        wb_u8(&f, 0x74);                  // n << 1
        wb_u8(&f, 0x48);                  // i < 2*n
        wb_u8(&f, 0x0d); wb_u32(&f, 0);   // br_if 0
        wb_u8(&f, 0x0b);                  // end loop
        wb_u8(&f, 0x20); wb_u32(&f, 2);
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 3: div_s(a, b)
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0x6d); // i32.div_s
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 4: rem_s(a, b)
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0x6f); // i32.rem_s
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 5: switch_fn(x) via br_table: 0->10, 1->20, 2->30, default->99
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x02); wb_u8(&f, 0x40); // block 3 (default)
        wb_u8(&f, 0x02); wb_u8(&f, 0x40); // block 2
        wb_u8(&f, 0x02); wb_u8(&f, 0x40); // block 1
        wb_u8(&f, 0x02); wb_u8(&f, 0x40); // block 0
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x0e); wb_u32(&f, 3); wb_u32(&f, 0); wb_u32(&f, 1); wb_u32(&f, 2); wb_u32(&f, 3);
        wb_u8(&f, 0x0b); // end 0
        wb_u8(&f, 0x41); wb_i32(&f, 10); wb_u8(&f, 0x0f);
        wb_u8(&f, 0x0b); // end 1
        wb_u8(&f, 0x41); wb_i32(&f, 20); wb_u8(&f, 0x0f);
        wb_u8(&f, 0x0b); // end 2
        wb_u8(&f, 0x41); wb_i32(&f, 30); wb_u8(&f, 0x0f);
        wb_u8(&f, 0x0b); // end 3
        wb_u8(&f, 0x41); wb_i32(&f, 99);
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 6: indirect_fn(idx, a, b) -> call_indirect type 0 (a, b, idx)
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0x20); wb_u32(&f, 2);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x11); wb_u32(&f, 0); wb_u32(&f, 0);
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 7: fp_and_host(a, b): global0 = host_add(global0, 23); return sqrt(a*a + b*b) + f64(global0)
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x23); wb_u32(&f, 0); // global.get 0
        wb_u8(&f, 0x41); wb_i32(&f, 23);
        wb_u8(&f, 0x10); wb_u32(&f, 0); // call host_add
        wb_u8(&f, 0x24); wb_u32(&f, 0); // global.set 0
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0xa2);                // f64.mul
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0x20); wb_u32(&f, 1);
        wb_u8(&f, 0xa2);                // f64.mul
        wb_u8(&f, 0xa0);                // f64.add
        wb_u8(&f, 0x9f);                // f64.sqrt
        wb_u8(&f, 0x23); wb_u32(&f, 0); // global.get 0
        wb_u8(&f, 0xb7);                // f64.convert_i32_s
        wb_u8(&f, 0xa0);                // f64.add
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    // func 8: oob_load(addr) -> i32.load(addr)
    {
        WBuf f = {0};
        wb_u32(&f, 0);
        wb_u8(&f, 0x20); wb_u32(&f, 0);
        wb_u8(&f, 0x28); wb_u32(&f, 2); wb_u32(&f, 0);
        wb_u8(&f, 0x0b);
        wb_u32(&s, (uint32_t)f.len); wb_bytes(&s, f.data, f.len);
    }

    wb_sec(m, 10, &s);
}

static void test_parser_and_compile_errors(void) {
    WasmJitModule mod;
    const uint8_t bad1[] = {0x00, 0x61, 0x73};
    CHECK_EQ(wasm_jit_module_parse(&mod, bad1, sizeof(bad1)), -1);
    const uint8_t bad2[] = {0x00, 0x61, 0x73, 0x6d, 0x02, 0x00, 0x00, 0x00};
    CHECK_EQ(wasm_jit_module_parse(&mod, bad2, sizeof(bad2)), -1);

    WBuf m = {0};
    build_test_module(&m);
    CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);
    CHECK_EQ(mod.func_count, 8);
    CHECK_EQ(mod.import_func_count, 1);

    // Compile into tiny buffer must fail cleanly
    uint32_t tiny[4];
    WasmJitCompiled comp;
    CHECK_EQ(wasm_jit_compile_a64(&mod, tiny, 4, &comp), -1);

    // Compile into normal buffer must succeed on every host
    uint32_t buf[16384];
    CHECK_EQ(wasm_jit_compile_a64(&mod, buf, 16384, &comp), 0);
    CHECK(comp.code_bytes > 0);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
}

#if defined(__aarch64__) || defined(__arm64__)
static int test_import_cb(WasmJitInstance *inst, uint32_t import_idx, uint64_t *args_res, void *user_ctx) {
    (void)inst;
    int *calls = (int *)user_ctx;
    CHECK_EQ(import_idx, 0);
    (*calls)++;
    uint32_t a = (uint32_t)args_res[0];
    uint32_t b = (uint32_t)args_res[1];
    args_res[0] = (uint32_t)(a + b);
    return 0;
}

static void test_live_wasm_jit_a64(void) {
    WBuf m = {0};
    build_test_module(&m);

    WasmJitModule mod;
    CHECK_EQ(wasm_jit_module_parse(&mod, m.data, m.len), 0);

    size_t jit_sz = 131072;
#if defined(__APPLE__)
    uint32_t *jit = (uint32_t *)mmap(NULL, jit_sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    CHECK(jit != MAP_FAILED);
    pthread_jit_write_protect_np(0);
#else
    uint32_t *jit = (uint32_t *)mmap(NULL, jit_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(jit != MAP_FAILED);
#endif

    WasmJitCompiled comp;
    CHECK_EQ(wasm_jit_compile_a64(&mod, jit, jit_sz / 4, &comp), 0);

#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(jit, comp.code_bytes);
#else
    CHECK_EQ(mprotect(jit, jit_sz, PROT_READ | PROT_EXEC), 0);
    __builtin___clear_cache((char *)jit, (char *)jit + comp.code_bytes);
#endif

    int host_calls = 0;
    WasmJitInstance inst;
    CHECK_EQ(wasm_jit_instance_init(&inst, &comp, test_import_cb, &host_calls), 0);

    // 1. Recursive fib(20) == 6765
    int32_t f_fib = wasm_jit_module_find_export_func(&mod, "fib");
    CHECK(f_fib >= 0);
    uint64_t args[4] = {20, 0, 0, 0};
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_fib, args), 0);
    CHECK_EQ((uint32_t)args[0], 6765u);

    // 2. Loop + memory.grow + memory.fill + memory.copy
    int32_t f_mem = wasm_jit_module_find_export_func(&mod, "mem_loop");
    args[0] = 50;
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_mem, args), 0);
    CHECK_EQ((uint32_t)args[0], 300u); // 2 * 50 * 3
    CHECK_EQ(inst.mem_size, 131072u);

    // 3. div_s / rem_s normal & exact WASM traps
    int32_t f_div = wasm_jit_module_find_export_func(&mod, "div_s");
    int32_t f_rem = wasm_jit_module_find_export_func(&mod, "rem_s");
    args[0] = (uint32_t)-100; args[1] = 7;
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_div, args), 0);
    CHECK_EQ((int32_t)args[0], -14);
    args[0] = 10; args[1] = 0;
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_div, args), WASM_TRAP_DIV_BY_ZERO);
    args[0] = 0x80000000u; args[1] = 0xffffffffu;
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_div, args), WASM_TRAP_INT_OVERFLOW);
    args[0] = 0x80000000u; args[1] = 0xffffffffu;
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_rem, args), 0);
    CHECK_EQ((int32_t)args[0], 0);

    // 4. br_table
    int32_t f_sw = wasm_jit_module_find_export_func(&mod, "switch_fn");
    uint32_t sw_in[5] = {0, 1, 2, 3, 999};
    uint32_t sw_ex[5] = {10, 20, 30, 99, 99};
    for (int i = 0; i < 5; ++i) {
        args[0] = sw_in[i];
        CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_sw, args), 0);
        CHECK_EQ((uint32_t)args[0], sw_ex[i]);
    }

    // 5. call_indirect (valid, type mismatch, null, OOB)
    int32_t f_ind = wasm_jit_module_find_export_func(&mod, "indirect_fn");
    args[0] = 0; args[1] = 84; args[2] = 2; // table[0] = div_s(84, 2) == 42
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_ind, args), 0);
    CHECK_EQ((uint32_t)args[0], 42u);
    args[0] = 1; args[1] = 10; args[2] = 2; // table[1] = fib (type 1 != type 0)
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_ind, args), WASM_TRAP_CALL_INDIRECT_TYPE);
    args[0] = 2; // null slot
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_ind, args), WASM_TRAP_CALL_INDIRECT_NULL);
    args[0] = 99; // OOB
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_ind, args), WASM_TRAP_CALL_INDIRECT_OOB);

    // 6. Globals + host import + f64 sqrt(3^2 + 4^2) + 123 == 128.0
    int32_t f_fp = wasm_jit_module_find_export_func(&mod, "fp_and_host");
    double a = 3.0, b = 4.0, res = 0.0;
    memcpy(&args[0], &a, 8);
    memcpy(&args[1], &b, 8);
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_fp, args), 0);
    memcpy(&res, &args[0], 8);
    CHECK(fabs(res - 128.0) < 1e-12);
    CHECK_EQ(host_calls, 1);
    CHECK_EQ((uint32_t)inst.globals[0], 123u);

    // 7. OOB memory load trap
    int32_t f_oob = wasm_jit_module_find_export_func(&mod, "oob_load");
    args[0] = 131070; // 4-byte load straddles past 131072
    CHECK_EQ(wasm_jit_call(&inst, (uint32_t)f_oob, args), WASM_TRAP_MEM_OOB);

    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    munmap(jit, jit_sz);
}
#endif

int main(void) {
    test_parser_and_compile_errors();
#if defined(__aarch64__) || defined(__arm64__)
    test_live_wasm_jit_a64();
#endif
    return check_result();
}
