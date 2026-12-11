// The threaded tier (arch/aarch64/threaded.h; refactor/32-no-jit.md, M1) against the translator,
// through the whole engine, on an aarch64 CPU (run.sh runs it under qemu-aarch64 as cortex-a57,
// neoverse-n1 and max): in each window configuration (none, linear, linear 4 GiB, and chunked at
// shifts 24 and 40) the same guest memory is set up twice, once for an engine that translates
// and once for one whose host cannot generate code (AArch64ShadowHost.allocate_code NULL).
// The same guests run in both from the same registers. Every run must end alike: the same general, SIMD&FP and system registers
// (NZCV, FPSR), SP the guest's, the same guest memory (data and stack), and the same fault (signal,
// guest address, the registers at the faulting instruction).
//
// The guests: engine_window.c's programs (loops of loads and stores, recursion, indirect calls,
// SP as a value, exclusives and atomics, code the guest rewrites, told and untold, and faults of
// every kind of access), and random single instructions, each its own case, of every class the
// tier treats apart: integer data processing (shifted, extended, immediates, bitfields, multiply,
// divide, conditional select and compare, flags), floating point and AdvSIMD (arithmetic,
// conversions, compare, select, by element, shifts, modified immediates, permutes, table lookups,
// copies to and from general registers, AES), and loads and stores of every addressing form, pairs,
// SIMD structures, exclusives, acquire and release, LSE atomics, DC ZVA, also of a hole (faults).
// Last, the switch: with `--debug engine=threaded` set, an engine whose host can generate code runs
// the tier as well. DIFF_TRACE=1 names each random case as it starts (a case that kills the test).

#include "arch/aarch64/threaded.h"

#define main engine_window_main
#include "engine_window.c"
#undef main

enum { SLOT_WORDS = 8, RANDOM_BASE = 0x2000, RANDOM_SLOTS = (WCODE_BYTES - RANDOM_BASE) / 4 / SLOT_WORDS };

typedef struct {
    uint64_t x[31], nzcv;
    unsigned char v[32][16];
} Start;

typedef struct {
    Outcome base;
    unsigned char v[32][16];
    uint64_t fpsr, stack_sum;
} Result;

static uint32_t programs[RANDOM_SLOTS][SLOT_WORDS];
static Start starts[RANDOM_SLOTS];
static Result results[2][MODES][32 + RANDOM_SLOTS];
static const char *what[RANDOM_SLOTS];

// ---- Random instructions --------------------------------------------------------------------------

static uint64_t seed = 0x2545f4914f6cdd1du;
static uint64_t random64(void) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return seed;
}
static unsigned rn_(unsigned n) { return (unsigned)(random64() % n); }

// A destination register: never x0..x3, the cases' pointers and index, nor x18 or x26..x28 often.
static unsigned dst(void) { return 4 + rn_(22); }
static unsigned src(void) { return rn_(31); }
static unsigned vreg(void) { return rn_(32); }
static uint32_t sf_bit(void) { return rn_(2) << 31; }
static unsigned base_reg(void) { return rn_(5) == 0 ? 31 : rn_(3) == 0 ? 1 : 0; } // x0, x1 or SP

// Whether N:immr:imms is a logical immediate of `width` bits.
static int logical_ok(unsigned n, unsigned imms, unsigned width) {
    unsigned combined = n << 6 | (~imms & 63u);
    if (!combined) return 0;
    unsigned len = 31u - (unsigned)__builtin_clz(combined), levels = (1u << len) - 1;
    return len >= 1 && (1u << len) <= width && (imms & levels) != levels;
}

// The size, kind and opc of a load or store of one register: STR, LDR, the sign-extending loads, or
// of a SIMD&FP register B, H, S, D, Q.
static void random_access(unsigned *size, unsigned *vec, unsigned *opc) {
    *vec = rn_(3) == 0;
    *size = rn_(4);
    *opc = rn_(2);
    if (*vec && rn_(5) == 0) *size = 0, *opc = 2 + rn_(2);
    else if (!*vec && *size < 3 && rn_(4) == 0) *opc = *size == 2 ? 2 : 2 + rn_(2);
}

static size_t random_instruction(uint32_t *out, const char **name) {
    unsigned d = dst(), n = src(), m = src(), a = src();
    uint32_t sf = sf_bit();
    unsigned width = sf ? 64 : 32;
    switch (rn_(40)) {
    case 0: *name = "add, sub (shifted)";
        out[0] = 0x0b000000u | sf | rn_(4) << 29 | rn_(3) << 22 | m << 16 | rn_(width) << 10 | n << 5 | d;
        return 1;
    case 1: *name = "logical (shifted)";
        out[0] = 0x0a000000u | sf | rn_(4) << 29 | rn_(4) << 22 | rn_(2) << 21 | m << 16 | rn_(width) << 10 | n << 5 | d;
        return 1;
    case 2: *name = "add, sub (extended)";
        out[0] = 0x0b200000u | sf | rn_(4) << 29 | m << 16 | rn_(8) << 13 | rn_(5) << 10 | (rn_(4) ? n : 31) << 5 | d;
        return 1;
    case 3: *name = "add, sub (immediate)";
        out[0] = 0x11000000u | sf | rn_(4) << 29 | rn_(2) << 22 | rn_(4096) << 10 | (rn_(4) ? n : 31) << 5 | d;
        return 1;
    case 4: {
        *name = "logical (immediate)";
        unsigned nb, imms;
        do nb = sf ? rn_(2) : 0, imms = rn_(64);
        while (!logical_ok(nb, imms, width));
        out[0] = 0x12000000u | sf | rn_(4) << 29 | nb << 22 | rn_(64) % width << 16 | imms << 10 | n << 5 | d;
        return 1;
    }
    case 5: *name = "move wide";
        out[0] = 0x12800000u | sf | (rn_(3) ? 2u + rn_(2) : 0u) << 29 | rn_(sf ? 4 : 2) << 21 | rn_(65536) << 5 | d;
        return 1;
    case 6: *name = "bitfield";
        out[0] = 0x13000000u | sf | rn_(3) << 29 | (sf ? 1u : 0u) << 22 | rn_(width) << 16 | rn_(width) << 10 | n << 5 | d;
        return 1;
    case 7: *name = "extract";
        out[0] = 0x13800000u | sf | (sf ? 1u : 0u) << 22 | m << 16 | rn_(width) << 10 | n << 5 | d;
        return 1;
    case 8: {
        *name = "multiply";
        static const uint32_t ops[] = {0x1b000000u, 0x1b008000u, 0x9b200000u, 0x9ba00000u, 0x9b407c00u, 0x9bc07c00u};
        uint32_t op = ops[rn_(6)];
        out[0] = (op & 0x80000000u ? op : op | sf) | m << 16 | (op & 0x7c00u ? 0 : a << 10) | n << 5 | d;
        return 1;
    }
    case 9: {
        *name = "divide, shift (register)";
        static const uint32_t ops[] = {0x1ac00800u, 0x1ac00c00u, 0x1ac02000u, 0x1ac02400u, 0x1ac02800u, 0x1ac02c00u};
        out[0] = ops[rn_(6)] | sf | m << 16 | n << 5 | d;
        return 1;
    }
    case 10: {
        *name = "bit counts and reversals";
        static const uint32_t ops[] = {0x5ac00000u, 0x5ac00400u, 0x5ac01000u, 0x5ac01400u};
        out[0] = ops[rn_(4)] | sf | n << 5 | d;
        return 1;
    }
    case 11: *name = "conditional select";
        out[0] = 0x1a800000u | sf | rn_(2) << 30 | m << 16 | rn_(16) << 12 | rn_(2) << 10 | n << 5 | d;
        return 1;
    case 12: *name = "conditional compare";
        out[0] = 0x3a400000u | sf | rn_(2) << 30 | m << 16 | rn_(16) << 12 | rn_(2) << 11 | n << 5 | rn_(16);
        return 1;
    case 13: *name = "add, sub with carry";
        out[0] = 0x1a000000u | sf | rn_(4) << 29 | m << 16 | n << 5 | d;
        return 1;
    case 14: *name = "adr, adrp";
        out[0] = 0x10000000u | rn_(2) << 31 | rn_(4) << 29 | rn_(1u << 19) << 5 | d;
        return 1;
    case 15: *name = "fp (2 sources)";
        out[0] = 0x1e200800u | rn_(2) << 22 | vreg() << 16 | rn_(9) << 12 | vreg() << 5 | vreg();
        return 1;
    case 16: {
        *name = "fp (1 source)";
        static const unsigned ops[] = {0, 1, 2, 3, 8, 9, 10, 11, 12, 14, 15};
        unsigned ptype = rn_(2), opcode = rn_(5) ? ops[rn_(11)] : (ptype ? 4 : 5);
        out[0] = 0x1e204000u | ptype << 22 | opcode << 15 | vreg() << 5 | vreg();
        return 1;
    }
    case 17: *name = "fp compare";
        out[0] = rn_(3) ? 0x1e202000u | rn_(2) << 22 | vreg() << 16 | vreg() << 5 | rn_(2) << 4
                        : 0x1e202008u | rn_(2) << 22 | vreg() << 5 | rn_(2) << 4;
        return 1;
    case 18: *name = "fp select, conditional compare";
        out[0] = rn_(2) ? 0x1e200c00u | rn_(2) << 22 | vreg() << 16 | rn_(16) << 12 | vreg() << 5 | vreg()
                        : 0x1e200400u | rn_(2) << 22 | vreg() << 16 | rn_(16) << 12 | vreg() << 5 | rn_(2) << 4 | rn_(16);
        return 1;
    case 19: *name = "fp (3 sources)";
        out[0] = 0x1f000000u | rn_(2) << 22 | rn_(2) << 21 | vreg() << 16 | rn_(2) << 15 | vreg() << 10 | vreg() << 5 | vreg();
        return 1;
    case 20: {
        *name = "fp and integer conversions";
        unsigned ptype = rn_(2), fbits = 1 + rn_(width);
        switch (rn_(5)) {
        case 0: out[0] = 0x1e220000u | sf | ptype << 22 | rn_(2) << 16 | n << 5 | vreg(); break;    // SCVTF, UCVTF
        case 1: out[0] = 0x1e380000u | sf | ptype << 22 | rn_(2) << 16 | vreg() << 5 | d; break;    // FCVTZS, FCVTZU
        case 2: out[0] = (sf ? 0x9e660000u : 0x1e260000u) | vreg() << 5 | d; break;                // FMOV to general
        case 3: out[0] = (sf ? 0x9e670000u : 0x1e270000u) | n << 5 | vreg(); break;                // FMOV from general
        default: out[0] = 0x1e020000u | sf | ptype << 22 | rn_(2) << 16 | (64 - fbits) << 10 | n << 5 | vreg(); break; // fixed
        }
        return 1;
    }
    case 21: *name = "fp immediate";
        out[0] = 0x1e201000u | rn_(2) << 22 | rn_(256) << 13 | vreg();
        return 1;
    case 22: {
        *name = "simd three same";
        static const uint32_t ops[] = {0x0e208400u, 0x2e208400u, 0x2e208c00u, 0x0e203400u, 0x2e206400u, 0x0e209c00u,
                                       0x0e20bc00u, 0x0e201c00u, 0x0ea01c00u, 0x2e201c00u, 0x2e601c00u};
        unsigned i = rn_(11), size = i < 7 ? rn_(i >= 4 && i <= 5 ? 3 : 4) : 0, q = rn_(2);
        if (size == 3) q = 1;
        out[0] = ops[i] | q << 30 | size << 22 | vreg() << 16 | vreg() << 5 | vreg();
        if (rn_(4) == 0) out[0] = 0x0e20d400u | 0x40000000u | rn_(2) << 22 | rn_(2) << 29 | vreg() << 16 | vreg() << 5 | vreg(); // FADD, FADDP
        return 1;
    }
    case 23: {
        *name = "simd two-register, across lanes";
        static const uint32_t ops[] = {0x0e205800u, 0x2e205800u, 0x0e20b800u, 0x0e200800u, 0x2e204800u, 0x0e212800u,
                                       0x0e31b800u, 0x2e30a800u};
        unsigned i = rn_(8), size = i < 2 ? 0 : rn_(3), q = i >= 6 ? 1 : rn_(2);
        out[0] = ops[i] | q << 30 | size << 22 | vreg() << 5 | vreg();
        return 1;
    }
    case 24: {
        *name = "simd copies";
        unsigned size = rn_(4), imm5 = (rn_(32) << (size + 1) | 1u << size) & 31u, q = rn_(2);
        switch (rn_(5)) {
        case 0: out[0] = 0x0e000400u | (size == 3 ? 1u : q) << 30 | imm5 << 16 | vreg() << 5 | vreg(); break; // DUP element
        case 1: out[0] = 0x0e000c00u | (size == 3 ? 1u : q) << 30 | imm5 << 16 | n << 5 | vreg(); break;    // DUP general
        case 2: out[0] = 0x4e001c00u | imm5 << 16 | n << 5 | vreg(); break;                                     // INS general
        case 3: out[0] = 0x0e003c00u | (size == 3) << 30 | imm5 << 16 | vreg() << 5 | d; break;               // UMOV
        default: out[0] = 0x6e000400u | imm5 << 16 | (rn_(16) << size & 15u) << 11 | vreg() << 5 | vreg(); break; // INS element
        }
        return 1;
    }
    case 25: {
        *name = "simd shift by immediate";
        // SHL; USHR, SSHR, USRA (right shifts); SHRN (narrowing).
        static const uint32_t ops[] = {0x0f005400u, 0x2f000400u, 0x0f000400u, 0x2f001400u, 0x0f008400u};
        unsigned i = rn_(5), size = rn_(i == 4 ? 3 : 4), esize = 8u << size, shift = rn_(esize);
        unsigned immhb = i == 0 ? esize + shift : 2 * esize - 1 - shift;
        out[0] = ops[i] | (size == 3 ? 1u : rn_(2)) << 30 | immhb << 16 | vreg() << 5 | vreg();
        return 1;
    }
    case 26: *name = "simd modified immediate";
        out[0] = 0x0f000400u | rn_(2) << 30 | rn_(2) << 29 | rn_(8) << 16 | rn_(15) << 12 | rn_(32) << 5 | vreg();
        if ((out[0] >> 12 & 15u) == 15 && (out[0] >> 29 & 1u)) out[0] |= 1u << 30;
        return 1;
    case 27:
        *name = "simd permutes, tables";
        switch (rn_(3)) {
        case 0: { // UZP, TRN, ZIP
            static const unsigned opcodes[] = {1, 2, 3, 5, 6, 7};
            unsigned size = rn_(4);
            out[0] = 0x0e000800u | (size == 3 ? 1u : rn_(2)) << 30 | size << 22 | vreg() << 16 | opcodes[rn_(6)] << 12 |
                     vreg() << 5 | vreg();
            break;
        }
        case 1: out[0] = 0x2e000000u | 1u << 30 | vreg() << 16 | rn_(16) << 11 | vreg() << 5 | vreg(); break; // EXT
        default: out[0] = 0x0e000000u | rn_(2) << 30 | vreg() << 16 | rn_(4) << 13 | rn_(2) << 12 | vreg() << 5 | vreg(); break;
        }
        return 1;
    case 28: {
        *name = "simd by element";
        static const uint32_t ops[] = {0x0f008000u, 0x2f000000u, 0x0f80c000u, 0x0f801000u, 0x0f809000u};
        unsigned i = rn_(5), size = i < 3 ? 1 + rn_(2) : 2 + rn_(2), q = size == 3 ? 1 : rn_(2);
        unsigned m4 = size == 1 ? rn_(16) : vreg();
        out[0] = (ops[i] & ~(3u << 22)) | q << 30 | size << 22 | (size == 3 ? 0 : rn_(2) << 21) |
                 (size == 1 ? rn_(2) << 20 : 0) | m4 << 16 | rn_(2) << 11 | vreg() << 5 | vreg();
        return 1;
    }
    case 29: {
        *name = "aes";
        static const uint32_t ops[] = {0x4e284800u, 0x4e285800u, 0x4e286800u, 0x4e287800u};
        out[0] = ops[rn_(4)] | vreg() << 5 | vreg();
        return 1;
    }
    default: break;
    }
    // Loads and stores.
    unsigned b = base_reg(), t = dst();
    switch (rn_(10)) {
    case 0: {
        *name = "load, store (unsigned offset)";
        unsigned size, vec, opc;
        random_access(&size, &vec, &opc);
        out[0] = 0x39000000u | size << 30 | vec << 26 | opc << 22 | rn_(256) << 10 | b << 5 | (vec ? vreg() : t);
        return 1;
    }
    case 1: {
        *name = "load, store (imm9: unscaled, pre, post)";
        unsigned size, vec, opc, mode = (unsigned[]){0, 1, 3}[rn_(3)];
        random_access(&size, &vec, &opc);
        out[0] = 0x38000000u | size << 30 | vec << 26 | opc << 22 | rn_(512) << 12 | mode << 10 | b << 5 | (vec ? vreg() : t);
        return 1;
    }
    case 2: {
        *name = "load, store (register offset)";
        unsigned size, vec, opc, option = (unsigned[]){2, 3, 6, 7}[rn_(4)];
        random_access(&size, &vec, &opc);
        out[0] = 0x38200800u | size << 30 | vec << 26 | opc << 22 | 2u << 16 | option << 13 | rn_(2) << 12 | b << 5 |
                 (vec ? vreg() : t);
        return 1;
    }
    case 3: {
        *name = "pairs";
        unsigned vec = rn_(3) == 0, opc = vec ? rn_(3) : (unsigned[]){0, 2, 1}[rn_(3)], l = rn_(2), mode = rn_(4);
        if (!vec && opc == 1) l = 1, mode = mode ? mode : 2; // LDPSW, which has no non-temporal form
        unsigned t2 = dst();
        if (t2 == t) t2 = t == 25 ? 4 : t + 1;
        out[0] = 0x28000000u | opc << 30 | vec << 26 | mode << 23 | l << 22 | (rn_(32) - 16u) % 128u << 15 | (vec ? vreg() : t2) << 10 |
                 b << 5 | (vec ? vreg() : t);
        return 1;
    }
    case 4: {
        *name = "exclusives";
        unsigned size = rn_(4), s = dst();
        if (s == t) s = t == 25 ? 4 : t + 1;
        if (rn_(3)) {
            out[0] = 0x085f7c00u | size << 30 | rn_(2) << 15 | b << 5 | t;                 // LDXR, LDAXR
            out[1] = 0x91000400u | t << 5 | t;                                                // add t, t, #1
            out[2] = 0x08007c00u | size << 30 | s << 16 | rn_(2) << 15 | b << 5 | t;         // STXR, STLXR
            return 3;
        }
        unsigned t2 = dst();
        if (t2 == t || t2 == s) t2 = 4 + (t + s) % 22;
        if (t2 == t || t2 == s) t2 = 25;
        size = 2 + rn_(2);
        out[0] = 0x887f0000u | (size & 1u) << 30 | t2 << 10 | b << 5 | t;                     // LDXP
        out[1] = 0x88200000u | (size & 1u) << 30 | s << 16 | t2 << 10 | b << 5 | t;          // STXP
        return 2;
    }
    case 5: *name = "acquire, release";
        out[0] = 0x089f7c00u | rn_(4) << 30 | rn_(2) << 22 | 1u << 15 | b << 5 | t;
        return 1;
    case 6: {
        *name = "lse atomics";
        unsigned size = rn_(4), s = src();
        switch (rn_(3)) {
        case 0: { // LDADD .. LDUMIN, or SWP (o3)
            unsigned o3 = rn_(4) == 0;
            out[0] = 0x38200000u | size << 30 | rn_(4) << 22 | s << 16 | o3 << 15 | (o3 ? 0 : rn_(8)) << 12 | b << 5 | t;
            break;
        }
        case 1: out[0] = 0x08a07c00u | size << 30 | rn_(2) << 22 | (4 + 2 * rn_(10)) << 16 | rn_(2) << 15 | b << 5 | s; break; // CAS
        default: out[0] = 0x08207c00u | rn_(2) << 30 | rn_(2) << 22 | (4 + 2 * rn_(10)) << 16 | rn_(2) << 15 | b << 5 | (4 + 2 * rn_(10)); break; // CASP
        }
        return 1;
    }
    case 7: {
        *name = "simd structures";
        static const unsigned opcodes[] = {0, 2, 4, 6, 7, 8, 10};
        if (rn_(2)) {
            unsigned post = rn_(2);
            out[0] = 0x0c000000u | rn_(2) << 30 | post << 23 | rn_(2) << 22 | (post ? (rn_(2) ? 31u : 2u) : 0) << 16 |
                     opcodes[rn_(7)] << 12 | rn_(4) << 10 | b << 5 | vreg();
            if ((out[0] >> 10 & 3u) == 3 && !(out[0] >> 30 & 1u) && (out[0] >> 12 & 15u) != 7) out[0] |= 1u << 30;
        } else {
            unsigned l = rn_(2), r = rn_(2), opcode = rn_(3) * 2, size = 0, s = rn_(2), q = rn_(2);
            if (l && rn_(4) == 0) opcode = 6, size = rn_(4), s = 0; // LDnR
            else if (opcode == 2) size = rn_(2) * 2; // halfwords: size 0 or 2
            else if (opcode == 4) size = rn_(2), s = size ? 0 : s; // words, or doublewords (size 1, S 0)
            out[0] = 0x0d000000u | q << 30 | l << 22 | r << 21 | opcode << 13 | s << 12 | size << 10 | b << 5 | vreg();
        }
        return 1;
    }
    case 8: *name = "dc zva";
        out[0] = 0xd50b7420u | (b == 31 ? 0 : b);
        return 1;
    default: *name = "loads and stores of a hole (faults)";
        out[0] = (rn_(2) ? 0xf9400000u : 0xf9000000u) | rn_(64) << 10 | 3u << 5 | t;
        return 1;
    }
}

// ---- Running ------------------------------------------------------------------------------------

// Runs from `start` at `entry`, as engine_window.c's run() but with every register of `start`.
static void run_from(uint64_t entry, const Start *start, Result *out) {
    AArch64ThreadState *state = &thread.state;
    memset(out, 0, sizeof(*out));
    thread.out = &out->base;
    for (int n = 0; n < 31; ++n) state->saved_x[n] = start->x[n];
    state->virt_x[0] = start->x[18], state->virt_x[1] = start->x[26];
    state->virt_x[2] = start->x[27], state->virt_x[3] = start->x[28];
    state->saved_nzcv = start->nzcv;
    state->saved_fpcr = 0;
    state->saved_fpsr = 0;
    memcpy(state->saved_v, start->v, sizeof(state->saved_v));
    aarch64_set_guest_sp(state, STACK + STACK_BYTES - 256);
    int stopped = sigsetjmp(thread.back, 1);
    if (!stopped) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(engine, state, entry);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
    Outcome *o = &out->base;
    o->stopped = stopped;
    for (int n = 0; n < 31; ++n) o->x[n] = state->saved_x[n];
    o->x[18] = state->virt_x[0], o->x[26] = state->virt_x[1], o->x[27] = state->virt_x[2], o->x[28] = state->virt_x[3];
    o->sp = aarch64_guest_sp(state);
    o->nzcv = state->saved_nzcv;
    o->data_sum = sum_of(DATA, DATA_BYTES);
    out->stack_sum = sum_of(STACK, STACK_BYTES);
    out->fpsr = state->saved_fpsr;
    memcpy(out->v, state->saved_v, sizeof(out->v));
}

static void random_start(Start *start) {
    for (int n = 0; n < 31; ++n) start->x[n] = rn_(4) ? random64() : rn_(64);
    start->x[0] = DATA + 0x2000;
    start->x[1] = DATA + 0x4000 + 16 * rn_(64);
    start->x[2] = 16 * rn_(32);
    start->x[3] = HOLE + 0x100;
    start->nzcv = (uint64_t)rn_(16) << 28;
    for (int r = 0; r < 32; ++r)
        for (int i = 0; i < 16; ++i) start->v[r][i] = (unsigned char)random64();
}

// Both runs of mode `m`: [0] translated, [1] threaded.
static unsigned compared, faulted;

static int same(const Result *a, const Result *b) {
    const Outcome *x = &a->base, *y = &b->base;
    if (x->stopped != y->stopped || x->signal != y->signal || x->address != y->address) return 0;
    if (x->data_sum != y->data_sum || a->stack_sum != b->stack_sum || x->sp != y->sp || x->nzcv != y->nzcv) return 0;
    if (x->stopped == STOPPED_SVC && x->pc != y->pc) return 0;
    if (memcmp(x->x, y->x, sizeof(x->x)) || memcmp(a->v, b->v, sizeof(a->v)) || a->fpsr != b->fpsr) return 0;
    return 1;
}

static void report_difference(Mode m, const char *name, const uint32_t *words, size_t count, const Result *a,
                              const Result *b) {
    fprintf(stderr, "%s: %s:", mode_names[m], name);
    for (size_t i = 0; i < count; ++i) fprintf(stderr, " %08x", words[i]);
    fprintf(stderr, " differs (stopped %d/%d, signal %d/%d, address %#llx/%#llx, nzcv %#llx/%#llx, fpsr %#llx/%#llx)\n",
            a->base.stopped, b->base.stopped, a->base.signal, b->base.signal, (unsigned long long)a->base.address,
            (unsigned long long)b->base.address, (unsigned long long)a->base.nzcv, (unsigned long long)b->base.nzcv,
            (unsigned long long)a->fpsr, (unsigned long long)b->fpsr);
    for (int n = 0; n < 31; ++n)
        if (a->base.x[n] != b->base.x[n])
            fprintf(stderr, "    x%d %#llx / %#llx\n", n, (unsigned long long)a->base.x[n], (unsigned long long)b->base.x[n]);
    for (int r = 0; r < 32; ++r)
        if (memcmp(a->v[r], b->v[r], 16)) fprintf(stderr, "    v%d differs\n", r);
    if (a->base.data_sum != b->base.data_sum || a->stack_sum != b->stack_sum) fprintf(stderr, "    memory differs\n");
    ++check_failures;
}

// Runs every case in mode `m` with the engine of the tier `threaded`, into results[threaded][m].
static void run_mode(Mode m, int threaded) {
    host.allocate_code = threaded ? NULL : allocate_code;
    set_up(m);
    // The random cases, each in a slot of its own of the code the guest can write, after
    // engine_window.c's own code there (which its cases rewrite).
    for (size_t i = 0; i < RANDOM_SLOTS; ++i)
        memcpy(host_of(WCODE + RANDOM_BASE + i * SLOT_WORDS * 4), programs[i], sizeof(programs[i]));
    for (size_t i = 0; i < case_count; ++i) {
        if (skipped(&cases[i], m)) continue;
        Result *out = &results[threaded][m][i];
        memset(out, 0, sizeof(*out));
        run(code_at(cases[i].entry), cases[i].x0, cases[i].x1, cases[i].x2, &out->base);
        if (cases[i].entry == ew_sp) check_sp_case(&out->base, threaded);
        out->stack_sum = sum_of(STACK, STACK_BYTES);
    }
    for (size_t i = 0; i < RANDOM_SLOTS; ++i) {
        if (getenv("DIFF_TRACE")) fprintf(stderr, "case %zu %s %08x\n", i, what[i], programs[i][0]);
        run_from(WCODE + RANDOM_BASE + i * SLOT_WORDS * 4, &starts[i], &results[threaded][m][32 + i]);
    }
    if (m == CHUNKED_40) test_chunk_edge();
    char line[1024];
    aarch64_shadow_format_stats(engine, line, sizeof(line));
    printf("%s, %s: %s\n", mode_names[m], threaded ? "threaded" : "translated", line);
    if (m == NORMAL) tear_down_normal();
}

int main(void) {
    if (guest_cpu_host(GUEST_AARCH64, &host_cpu)) unexpected("host CPU");
    if (guest_cpu_model_init(&lse_cpu, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO_LSE, &host_cpu,
                             aarch64_isa_translator.emulated))
        unexpected("CPU model");
    guest_isa_policy_init(&enforce_lse, &lse_cpu, &host_cpu, &aarch64_isa_translator);
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = on_host_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL))
        unexpected("signal setup");
    probe_sp_alignment();
    if (!host_checks_sp) puts("Host omits SP alignment faults: checking the SP case in each tier separately");
    make_cases();
    for (size_t i = 0; i < RANDOM_SLOTS; ++i) {
        size_t count = random_instruction(programs[i], &what[i]);
        for (size_t w = count; w < SLOT_WORDS; ++w) programs[i][w] = w == count ? 0xd4000001u : 0xd4200000u; // svc, brk
        random_start(&starts[i]);
    }

    unsigned differences = 0;
    for (Mode m = NORMAL; m < MODES; ++m) {
        unsigned before = check_failures;
        run_mode(m, 0);
        run_mode(m, 1);
        for (size_t i = 0; i < case_count + RANDOM_SLOTS; ++i) {
            int fixed = i < case_count;
            size_t at = fixed ? i : 32 + (i - case_count);
            if (fixed && (skipped(&cases[i], m) || (cases[i].entry == ew_sp && !host_checks_sp))) continue;
            const Result *a = &results[0][m][at], *b = &results[1][m][at];
            ++compared;
            if (a->base.stopped == STOPPED_FAULT) ++faulted;
            if (same(a, b)) continue;
            if (fixed) report_difference(m, cases[i].name, NULL, 0, a, b);
            else report_difference(m, what[i - case_count], programs[i - case_count], SLOT_WORDS, a, b);
        }
        differences += check_failures - before;
    }

    // The switch a worker sets for `--debug engine=threaded`: an engine whose host can generate code
    // runs the tier.
    static const char *const settings[] = {"engine=threaded"};
    static const DebugOptionInfo *const tables[] = {aarch64_shadow_debug_options, NULL};
    CHECK(!debug_options_set(settings, 1, tables));
    host.allocate_code = allocate_code;
    set_up(LINEAR);
    lock();
    uintptr_t entry = aarch64_shadow_enter_locked(engine, &thread.state, code_at(ew_sum));
    unlock();
    CHECK_EQ(entry, (uintptr_t)aarch64_threaded_entry);

    printf("engine_threaded_diff: %u runs compared in %u window configurations (%u faulted alike), %u differences; "
           "%u random instructions per configuration\n",
           compared, (unsigned)MODES, faulted, differences, (unsigned)RANDOM_SLOTS);
    return check_result();
}
