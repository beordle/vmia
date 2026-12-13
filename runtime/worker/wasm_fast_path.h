#ifndef ELF_RUNTIME_WORKER_WASM_FAST_PATH_H
#define ELF_RUNTIME_WORKER_WASM_FAST_PATH_H

// Architecture-agnostic host fast paths shared by all Wasm workers (x86-64, AArch64, ...):
//   - Host native libc/msvcrt intrinsics (memcpy, memmove, memset, memcmp, strlen, wcslen, memchr, strcmp)
//   - Fallback-safe: returns 1 on completion (*ret_out populated), or 0 without side effects so the
//     guest falls through to exact original instructions on COW / lazy / fault / edge cases.

#include "../arch/ir/ir.h"
#include "../host/wasm/memory.h"

#include <stddef.h>
#include <stdint.h>

// Use a translation only until the next operation that can change mappings.
// guest_window_paged_access checks both end pages, so never pass it a span
// longer than a page. It returns zero on lazy or noncontiguous memory and
// for writes that need COW. Swapped memory needs its regular ready hook.
static inline uintptr_t wasm_direct_span(const GuestMemory *mm, uint64_t addr, unsigned n, unsigned need) {
    const GuestWindow *w = mm->window;
    if (!w || !guest_window_paged(w) || mm->swap || !n || n > (1u << GUEST_WINDOW_PAGE_SHIFT)) return 0;
    return guest_window_paged_access(w, addr, n, need);
}

int wasm_native_intrinsic_eval(const GuestMemory *mm, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                               size_t wchar_bytes, const int *lazy_pending, uint64_t *ret_out);

typedef struct {
    uint64_t bits;
    size_t used;
    int inexact;
} WasmNumber;

// Requires a delimiter or NUL inside the readable prefix. Zero requests guest fallback.
int wasm_decimal(const unsigned char *s, size_t n, int single, WasmNumber *out);

// Both live JIT and AOT use these helpers. The generated block carries one IR_NATIVE_MUSL tag;
// only the verified ELF entry determines which operation can run.
typedef enum {
    MUSL_NONE, MUSL_STRTOF, MUSL_STRTOD, MUSL_STRTOL, MUSL_STRTOUL,
    MUSL_STRCMP, MUSL_STRNCMP, MUSL_STRCHR, MUSL_SIN, MUSL_COS, MUSL_SQRT,
    MUSL_SNPRINTF, MUSL_MEMCPY, MUSL_MEMMOVE, MUSL_MEMSET, MUSL_MEMCMP,
    MUSL_MEMCHR, MUSL_STRLEN, MUSL_WCSLEN, MUSL_SSCANF, MUSL_COUNT
} WasmMuslFn;

typedef struct {
    const GuestMemory *mm;
    const int *pending;
    size_t *hints; // two mapping indices, rechecked before use
} WasmMuslMemory;

int wasm_memory_eval(WasmMuslMemory mem, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                     size_t wchar_bytes, uint64_t *ret_out);
int wasm_musl_number(WasmMuslMemory mem, WasmMuslFn fn, uint64_t src, unsigned base, WasmNumber *out);
int wasm_musl_string(WasmMuslMemory mem, WasmMuslFn fn, uint64_t a, uint64_t b, uint64_t n, uint64_t *out);
int wasm_musl_math(WasmMuslFn fn, uint64_t bits, uint64_t *out, int *inexact);

enum { WASM_FORMAT_LIMIT = 256 };
unsigned wasm_musl_scan(WasmMuslMemory mem, uint64_t src, uint64_t fmt, const uint64_t args[4], uint64_t sp);
int wasm_musl_format(WasmMuslMemory mem, uint64_t fmt, const uint64_t args[3],
                     unsigned char out[WASM_FORMAT_LIMIT], size_t *length);

#endif
