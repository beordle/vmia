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

int wasm_native_intrinsic_eval(const GuestMemory *mm, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                               size_t wchar_bytes, const int *lazy_pending, uint64_t *ret_out);

#endif
