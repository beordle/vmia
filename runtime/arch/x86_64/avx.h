#ifndef ELF_RUNTIME_ARCH_X86_64_AVX_H
#define ELF_RUNTIME_ARCH_X86_64_AVX_H

// What the instructions of x86-64-v3 beyond x86-64-v2 compute where the front end (lift_avx.c)
// does not do it with IR operations or one 128-bit lane at a time through x86_sse_helper
// (refactor/37-ir.md, "AVX"): the permutations that cross the two lanes of a YMM register, the
// XSAVE family, XGETBV and the window a masked store writes. Standard C, the same on every host.

#include "../ir/ir.h"

#include <stdint.h>

enum {
    // x86_avx_helper(state, op | dst << 8 | imm << 16, 0, 0): the operands staged at
    // X86_AVX_SLOT_A and X86_AVX_SLOT_B (32 bytes each), the result to YMM register dst.
    X86_AVX_PERMD = 1, // VPERMD, VPERMPS: B's dwords chosen by A's
    X86_AVX_PERMQ,     // VPERMQ, VPERMPD: B's qwords chosen by imm
    // x86_avx_helper(state, X86_AVX_XRSTOR | rex_w << 8, rfbm, 0): XRSTOR of the standard-form area
    // LOAD_STATE put at the scratch (the front end checked its header and MXCSR).
    X86_AVX_XRSTOR,
    // x86_avx_scratch_helper(state, X86_AVX_XSAVE | rex_w << 8 | opt << 9, rfbm, 0): XSAVE's (with opt
    // XSAVEOPT's) area, built in the scratch over the old one LOAD_STATE put there; returns 1.
    X86_AVX_XSAVE,
    // x86_avx_scratch_helper(state, X86_AVX_XGETBV, ecx, 0): XCR0 (ECX 0), or UINT64_MAX where the
    // guest's CPU has no XGETBV or no such register (#UD, #GP: the front end tells which).
    X86_AVX_XGETBV,
    // Masked stores (VMASKMOVPS, VPMASKMOVD and the rest), which write only their selected
    // elements and fault only on what those touch. desc: op | data register << 8 | mask register
    // << 12 | element bytes (4, 8) << 16 | L << 20.
    // x86_avx_scratch_helper(state, desc | X86_AVX_MASK_WINDOW, address, safe): the 32 bytes the
    // store reads and writes back, each byte in a page a selected element touches: the address of
    // that window, or `safe` (32 readable bytes) when no element is selected.
    X86_AVX_MASK_WINDOW,
    // x86_avx_scratch_helper(state, desc | X86_AVX_MASK_MERGE, address, window): the window's bytes,
    // LOAD_STATE'd at X86_AVX_SLOT_WINDOW, with the selected elements stored in them; returns
    // whether any is selected.
    X86_AVX_MASK_MERGE,
    // x86_avx_scratch_helper(state, X86_AVX_PDEP or X86_AVX_PEXT, value, mask): BMI2's.
    X86_AVX_PDEP,
    X86_AVX_PEXT,
    // x86_avx_scratch_helper(state, X86_AVX_CVTPS2PH | src << 8 | imm << 16 | L << 24, 0, 0): what
    // VCVTPS2PH stores, to X86_AVX_SLOT_WINDOW (MXCSR's flags are the SSE helper's, after the store).
    X86_AVX_CVTPS2PH,
};

#define X86_AVX_SLOT_A (X86_SLOT_SCRATCH + 64u)
#define X86_AVX_SLOT_B (X86_SLOT_SCRATCH + 96u)
#define X86_AVX_SLOT_WINDOW (X86_SLOT_SCRATCH + 128u)

// The XSAVE area of a guest of x86-64-v3 (XCR0 x87, SSE and AVX) in the standard form: the legacy
// region, the header, the upper halves of the YMM registers at 576.
enum { X86_XSAVE_AREA = 832, X86_XSAVE_AVX = 576, X86_XSAVE_COMPONENTS = 7 };

extern const IrHelper x86_avx_helper;
extern const IrHelper x86_avx_scratch_helper;

#endif
