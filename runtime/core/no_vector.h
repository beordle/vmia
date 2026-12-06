#ifndef ELF_RUNTIME_CORE_NO_VECTOR_H
#define ELF_RUNTIME_CORE_NO_VECTOR_H

// The no-vector zone: code that runs while the guest's vector registers are still the guest's.
//
// An engine that leaves translated code for its own C code must keep the guest's vector state
// (x87, SSE, AVX, AVX-512 on x86-64) from what that code does to the registers. Saving and
// loading all of it (XSAVE, XRSTOR) is most of what a cheap system call costs
// (refactor/perf-syscall.md). As Linux does for its own code, which uses no
// FPU, the zone's code uses no vector register: an engine runs it with the guest's still live,
// and saves them only where its way leaves the zone (engine/shadow/x86_64_syscall.c).
//
// A translation unit is in the zone when it includes this header before anything else, and ends
// with NO_VECTOR_END. The compiler then keeps every function in it, the inline functions of the
// headers it includes after this one too, to the general registers (GCC's and clang's
// target("general-regs-only")). What it may call is the zone's own functions and the symbols
// runtime/tools/no_vector_symbols.txt lists: functions that leave the zone (the engine's save
// of the vector state), functions the zone calls only once it has left, and data. The Linux
// build checks each object of the zone (runtime/tools/check_no_vector.sh): no vector or x87
// register in its code, no indirect call or jump, and no other symbol it needs. So the zone
// cannot call the C library (whose string functions use AVX) or the host, or call through a
// pointer, which no check could follow.
//
// Only x86-64 has a zone so far: the AArch64 engine's save of its 32 vector registers costs a
// few stores (refactor/perf-syscall.md). Elsewhere this header changes nothing.

#if defined(__x86_64__) || defined(_M_X64)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("general-regs-only"))), apply_to = function)
#define NO_VECTOR_END _Pragma("clang attribute pop")
#elif defined(__GNUC__)
#pragma GCC target("general-regs-only")
#define NO_VECTOR_END
#else
#error "the no-vector zone needs GCC or clang"
#endif
#else
#define NO_VECTOR_END
#endif

#endif
