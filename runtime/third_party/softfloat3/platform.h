/*============================================================================

The build configuration of Berkeley SoftFloat Release 3e for VMIA: SoftFloat's
"platform.h", which each of its source files includes first, written for every
target VMIA builds (refactor/37-ir.md, "x87"). Not part of SoftFloat's own
sources.

Every target is little-endian (x86-64, AArch64, wasm32) and has fast 64-bit
integers. No compiler intrinsics: no INLINE_LEVEL (each primitive is its own
function), no builtin count-leading-zeros, no 128-bit integer type, so the same
C compiles with GCC, Clang and Zig for every host and for wasm32.

SoftFloat's mode variables and exception flags are thread-local: each x87 helper
sets them before an operation and reads them right after it
(arch/x86_64/x87_internal.h), so they never carry anything from one guest
instruction to the next.

=============================================================================*/

#ifndef VMIA_SOFTFLOAT_PLATFORM_H
#define VMIA_SOFTFLOAT_PLATFORM_H 1

#define LITTLEENDIAN 1
#define SOFTFLOAT_FAST_INT64 1
#define THREAD_LOCAL _Thread_local
#define INLINE static inline
#define SOFTFLOAT_ROUND_ODD 1

#endif
