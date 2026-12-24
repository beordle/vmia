// What the AArch64 guest's floating-point and Advanced SIMD instructions compute, word by word,
// for a differential run (tests/linux/run.sh, check L): vmia's cross path (an AArch64 guest on an
// x86-64 host; runtime/refactor/56-host-emit.md, section 7, "AArch64 前端的浮点和 AdvSIMD") against
// qemu-aarch64 -cpu cortex-a53, whose CPU has what vmia's default AArch64 model advertises (fp,
// asimd, aes, pmull, sha1, sha2, crc32).
//
// It runs every word of the data-processing SIMD and FP space (bits 28:25 = x111) with Rd = 0 and
// Rn = 1, and every load/store single and multiple structure word with Rt = 0, Rn = x1 and Rm in
// {x2, x3, post-index immediate}: each word is placed in an executable slot of its own and run on
// ten sets of inputs (random lanes and the special values of half, single and double precision,
// under each FPCR rounding mode, FZ and DN), all 32 vector registers, x0, x1, FPSR and NZCV
// hashed after it; a word that raises SIGILL hashes as such. It prints one hash per 64 words and
// one of them all ("all words"), so the two runs are compared by their output, and without qemu
// the last against the value qemu printed (run.sh keeps it); "cross_aarch64_simd FIRST LAST"
// prints each word of a
// range with its registers instead, to find which word differs. Before that, a few known answers
// are checked against values worked out by hand (UADDLV and SHLL, the words Android's
// ipconfigstore and surfaceflinger died on; saturation's QC; FPSR's flags; AES's S-box; SHA-256
// of "abc" and of 4 KiB, with the SHA256 instructions in a loop); the program exits 1 when one is
// wrong. After them the scalar words a back end may run as the host's own instructions are run
// over every combination of edge values (scalar_sweep below), one line a word and control setting
// and one hash of them all ("scalar words").
#define _GNU_SOURCE
#include <arm_neon.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
    unsigned char v[32][16];
    uint64_t x[4]; // x0..x3
    uint64_t fpcr, fpsr, nzcv;
} State;

// run_slot(State *st, void *slot): loads the registers from *st, calls the slot (the word, then
// RET), stores them back. Callee-saved registers are kept on the stack.
__asm__(".text\n"
        ".global run_slot\n"
        ".type run_slot, %function\n"
        "run_slot:\n"
        "  stp x29, x30, [sp, #-176]!\n"
        "  mov x29, sp\n"
        "  stp x19, x20, [sp, #16]\n"
        "  stp x21, x22, [sp, #32]\n"
        "  stp x23, x24, [sp, #48]\n"
        "  stp x25, x26, [sp, #64]\n"
        "  stp x27, x28, [sp, #80]\n"
        "  stp d8, d9, [sp, #96]\n"
        "  stp d10, d11, [sp, #112]\n"
        "  stp d12, d13, [sp, #128]\n"
        "  stp d14, d15, [sp, #144]\n"
        "  str x0, [sp, #160]\n"
        "  mov x16, x1\n"
        "  ldr x9, [x0, #544]\n"
        "  msr fpcr, x9\n"
        "  ldr x9, [x0, #552]\n"
        "  msr fpsr, x9\n"
        "  msr nzcv, xzr\n"
        "  ldp q0, q1, [x0, #0]\n"
        "  ldp q2, q3, [x0, #32]\n"
        "  ldp q4, q5, [x0, #64]\n"
        "  ldp q6, q7, [x0, #96]\n"
        "  ldp q8, q9, [x0, #128]\n"
        "  ldp q10, q11, [x0, #160]\n"
        "  ldp q12, q13, [x0, #192]\n"
        "  ldp q14, q15, [x0, #224]\n"
        "  ldp q16, q17, [x0, #256]\n"
        "  ldp q18, q19, [x0, #288]\n"
        "  ldp q20, q21, [x0, #320]\n"
        "  ldp q22, q23, [x0, #352]\n"
        "  ldp q24, q25, [x0, #384]\n"
        "  ldp q26, q27, [x0, #416]\n"
        "  ldp q28, q29, [x0, #448]\n"
        "  ldp q30, q31, [x0, #480]\n"
        "  ldr x2, [x0, #528]\n"
        "  ldr x3, [x0, #536]\n"
        "  ldr x1, [x0, #520]\n"
        "  ldr x0, [x0, #512]\n"
        "  blr x16\n"
        "  ldr x16, [sp, #160]\n"
        "  stp q0, q1, [x16, #0]\n"
        "  stp q2, q3, [x16, #32]\n"
        "  stp q4, q5, [x16, #64]\n"
        "  stp q6, q7, [x16, #96]\n"
        "  stp q8, q9, [x16, #128]\n"
        "  stp q10, q11, [x16, #160]\n"
        "  stp q12, q13, [x16, #192]\n"
        "  stp q14, q15, [x16, #224]\n"
        "  stp q16, q17, [x16, #256]\n"
        "  stp q18, q19, [x16, #288]\n"
        "  stp q20, q21, [x16, #320]\n"
        "  stp q22, q23, [x16, #352]\n"
        "  stp q24, q25, [x16, #384]\n"
        "  stp q26, q27, [x16, #416]\n"
        "  stp q28, q29, [x16, #448]\n"
        "  stp q30, q31, [x16, #480]\n"
        "  str x0, [x16, #512]\n"
        "  str x1, [x16, #520]\n"
        "  str x2, [x16, #528]\n"
        "  str x3, [x16, #536]\n"
        "  mrs x9, fpsr\n"
        "  str x9, [x16, #552]\n"
        "  mrs x9, nzcv\n"
        "  str x9, [x16, #560]\n"
        "  msr fpcr, xzr\n"
        "  ldp x19, x20, [sp, #16]\n"
        "  ldp x21, x22, [sp, #32]\n"
        "  ldp x23, x24, [sp, #48]\n"
        "  ldp x25, x26, [sp, #64]\n"
        "  ldp x27, x28, [sp, #80]\n"
        "  ldp d8, d9, [sp, #96]\n"
        "  ldp d10, d11, [sp, #112]\n"
        "  ldp d12, d13, [sp, #128]\n"
        "  ldp d14, d15, [sp, #144]\n"
        "  ldp x29, x30, [sp], #176\n"
        "  ret\n"
        ".size run_slot, .-run_slot\n");
void run_slot(State *st, void *slot);

_Static_assert(__builtin_offsetof(State, x) == 512 && __builtin_offsetof(State, fpcr) == 544, "run_slot's offsets");

static sigjmp_buf ill_jump;
static void on_ill(int sig) {
    (void)sig;
    siglongjmp(ill_jump, 1);
}

// Runs WORD on *st; returns 0, or 1 when it raised SIGILL (*st is then as it was).
static uint32_t *slots;
static size_t slot_count;
static int run_word(size_t index, State *st) {
    State copy = *st;
    if (sigsetjmp(ill_jump, 1)) {
        __asm__ volatile("msr fpcr, xzr");
        *st = copy;
        return 1;
    }
    run_slot(st, &slots[index * 2]);
    return 0;
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static const uint16_t special16[] = {0x0000, 0x8000, 0x7c00, 0xfc00, 0x7e00, 0x7c01, 0xfd23, 0x0001, 0x83ff,
                                     0x0400, 0x3c00, 0xbc00, 0x7bff, 0x3800, 0x4248, 0x5640};
static const uint32_t special32[] = {0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001,
                                     0xffc12345, 0x00000001, 0x807fffff, 0x00800000, 0x3f800000, 0xbf800000,
                                     0x7f7fffff, 0x3f000000, 0x4f000000, 0xcf000000, 0x5f000000, 0x3effffff,
                                     0x4b7fffff, 0x40490fdb, 0x477fe000, 0x33800000, 0x2edbe6ff, 0x4effffff};
static const uint64_t special64[] = {0x0000000000000000ull, 0x8000000000000000ull, 0x7ff0000000000000ull,
                                     0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff0000000000001ull,
                                     0xfff8123456789abcull, 0x0000000000000001ull, 0x800fffffffffffffull,
                                     0x0010000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
                                     0x7fefffffffffffffull, 0x3fe0000000000000ull, 0x41e0000000000000ull,
                                     0xc1e0000000000000ull, 0x43e0000000000000ull, 0x3fefffffffffffffull,
                                     0x433fffffffffffffull, 0x400921fb54442d18ull, 0x36a0000000000000ull,
                                     0x47efffffe0000000ull, 0x3810000000000000ull, 0x380fffffffffffffull};

// A lane of a flavour: 0 single, 1 double, 2 half precision, 3 integers; 4 single, 5 double precision
// mostly of moderate magnitude (2^-7 to 2^8) and small integers, with a special value now and then.
static void fill(unsigned char *dst, unsigned flavour) {
    for (unsigned at = 0; at < 16;) {
        uint64_t r = next();
        unsigned pick = (unsigned)(r >> 60) & 3u;
        switch (flavour) {
        case 0: {
            uint32_t v = pick == 0   ? special32[(r >> 8) % (sizeof special32 / sizeof *special32)]
                         : pick == 1 ? (uint32_t)r
                                     : ((uint32_t)(r & 0x80000000u) | ((uint32_t)(112 + (r >> 40) % 32) << 23) |
                                        ((uint32_t)r & 0x7fffffu));
            memcpy(dst + at, &v, 4);
            at += 4;
            break;
        }
        case 1: {
            uint64_t v = pick == 0   ? special64[(r >> 8) % (sizeof special64 / sizeof *special64)]
                         : pick == 1 ? next()
                                     : ((r & 0x8000000000000000ull) | ((uint64_t)(1008 + (r >> 40) % 32) << 52) |
                                        (next() & 0xfffffffffffffull));
            memcpy(dst + at, &v, 8);
            at += 8;
            break;
        }
        case 2: {
            uint16_t v = pick == 0   ? special16[(r >> 8) % (sizeof special16 / sizeof *special16)]
                         : pick == 1 ? (uint16_t)r
                                     : (uint16_t)((r & 0x8000u) | ((12 + (r >> 40) % 8) << 10) | (r & 0x3ffu));
            memcpy(dst + at, &v, 2);
            at += 2;
            break;
        }
        case 4: { // single precision that a back end may run itself: mostly moderate, some exact
            uint32_t v;
            unsigned kind = (unsigned)(r >> 57) & 7u;
            if (kind == 0) {
                v = special32[(r >> 8) % (sizeof special32 / sizeof *special32)];
            } else if (kind == 1) { // +-0, +-1, 1.5, 2, 3
                v = (uint32_t)((r >> 8) & 1u) << 31;
                if ((r >> 9) & 1u) v |= 0x3f800000u + ((uint32_t)((r >> 10) & 3u) << 22);
            } else {
                v = (uint32_t)((r >> 12) % 4u == 0) << 31 | (uint32_t)(120 + (r >> 40) % 16) << 23 |
                    ((uint32_t)r & 0x7fffffu);
            }
            memcpy(dst + at, &v, 4);
            at += 4;
            break;
        }
        case 5: { // the same of double precision
            uint64_t v;
            unsigned kind = (unsigned)(r >> 57) & 7u;
            if (kind == 0) {
                v = special64[(r >> 8) % (sizeof special64 / sizeof *special64)];
            } else if (kind == 1) {
                v = ((r >> 8) & 1u) << 63;
                if ((r >> 9) & 1u) v |= 0x3ff0000000000000ull + (((r >> 10) & 3u) << 51);
            } else {
                v = (uint64_t)((r >> 12) % 4u == 0) << 63 | (uint64_t)(1016 + (r >> 40) % 16) << 52 |
                    (next() & 0xfffffffffffffull);
            }
            memcpy(dst + at, &v, 8);
            at += 8;
            break;
        }
        default: {
            static const unsigned char edge[] = {0x00, 0x7f, 0x80, 0xff, 0x01, 0xfe};
            dst[at] = pick == 0 ? edge[(r >> 8) % sizeof edge] : (unsigned char)r;
            at += 1;
            break;
        }
        }
    }
}

// The ten input sets: flavour rotation (or one flavour for every register), FPCR (RMode 23:22, FZ 24,
// DN 25) and FPSR. The last four start with FPSR.IXC set and FPCR at its defaults, where a back end
// may run the floating point itself (IrSimdCall, ir.h): the rotation of the first two puts doubles,
// then singles, in v1; the last two have moderate singles, then doubles, in every register, so that
// whole vectors of them (fused products, conversions, minima) take that path.
#define ROUNDS 10
static const uint64_t round_fpcr[ROUNDS] = {0, 1u << 22, (2u << 22) | (1u << 24), (3u << 22) | (1u << 25),
                                            (1u << 24) | (1u << 25), 0, 0, 0, 0, 0};
static const uint64_t round_fpsr[ROUNDS] = {0, 0, 0, 0, 0, 0, 0x10, 0x10, 0x10, 0x10};
static const unsigned round_rotation[ROUNDS] = {0, 1, 2, 3, 4, 5, 0, 3, 0, 0};
static const int round_flavour[ROUNDS] = {-1, -1, -1, -1, -1, -1, -1, -1, 4, 5};
static State inputs[ROUNDS];
static unsigned char memory[ROUNDS][1024] __attribute__((aligned(64)));
static unsigned char scratch[1024] __attribute__((aligned(64)));

static void make_inputs(void) {
    for (unsigned r = 0; r < ROUNDS; ++r) {
        State *st = &inputs[r];
        memset(st, 0, sizeof *st);
        for (unsigned i = 0; i < 32; ++i)
            fill(st->v[i], round_flavour[r] >= 0 ? (unsigned)round_flavour[r] : (i + round_rotation[r]) % 4u);
        uint64_t x = next();
        st->x[0] = r % 2 ? x : (uint64_t)(int64_t)(int32_t)(x >> 40);
        st->x[1] = r % 3 == 0 ? special64[next() % (sizeof special64 / sizeof *special64)] : next();
        st->x[2] = 16;
        st->x[3] = 40;
        st->fpcr = round_fpcr[r];
        st->fpsr = round_fpsr[r];
        for (unsigned i = 0; i < sizeof memory[r]; ++i) memory[r][i] = (unsigned char)next();
    }
}

static uint64_t hash(uint64_t h, const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// The words: the SIMD and FP data-processing space, then the structure loads and stores.
static uint32_t word_at(size_t i, int *memory_op) {
    const size_t simd = (size_t)1 << 19;
    *memory_op = i >= simd;
    if (i < simd) {
        uint32_t top = (uint32_t)(i >> 15) & 0xfu; // bits 31:28
        uint32_t low = (uint32_t)i & 0x7fffu;      // bits 24:10
        return (top << 28) | (7u << 25) | (low << 10) | (1u << 5);
    }
    i -= simd;
    static const uint32_t rm[3] = {2, 3, 31};
    uint32_t r = rm[i % 3];
    i /= 3;
    uint32_t q = (uint32_t)i & 1u, op = (uint32_t)(i >> 1) & 0x3fu, rl = (uint32_t)(i >> 7) & 3u,
             kind = (uint32_t)(i >> 9) & 3u; // bit 24 single, bit 23 post-index
    if (!(kind & 1u)) r = 0;                 // no-offset forms: Rm is 0
    return (q << 30) | (0x0cu << 24) | (kind << 23) | (rl << 21) | (r << 16) | (op << 10) | (1u << 5);
}
static size_t word_count(void) { return ((size_t)1 << 19) + 3 * 2048; }

// The scalar FP words the cross path lowers to the host's own floating point (arch/aarch64/lift.c,
// section 5): FADD, FSUB, FMUL, FDIV, FSQRT, FCVT between single and double, SCVTF, UCVTF from a W
// register, FCVTZS, FCMP, FCMPE, FCCMP, FCCMPE. They round to nearest, keep no FPSR flag but QC,
// and give the default NaN for any NaN (runtime/refactor/90-known-defects.md), so for them only the
// input sets under FPCR = 0 count, FPSR's floating-point flags are not compared and a NaN result is
// the default NaN. Every other word is compared bit for bit.
static int native_scalar_fp(uint32_t w) {
    unsigned ftype = (w >> 22) & 3u, sf = w >> 31, rmode = (w >> 19) & 3u, op = (w >> 16) & 7u;
    if (ftype > 1) return 0;
    if ((w & 0xff200c00u) == 0x1e200800u) return ((w >> 12) & 0xfu) <= 3u;
    if ((w & 0xff207c00u) == 0x1e204000u) {
        unsigned opcode = (w >> 15) & 0x3fu;
        return opcode == 3 || (opcode == 4 && ftype == 1) || (opcode == 5 && ftype == 0);
    }
    if ((w & 0xff20fc07u) == 0x1e202000u || (w & 0xff200c00u) == 0x1e200400u) return 1;
    if ((w & 0x7f20fc00u) == 0x1e200000u)
        return (op == 2 && rmode == 0) || (op == 3 && rmode == 0 && !sf) || (op == 0 && rmode == 3);
    return 0;
}
static void default_nan(State *st, uint32_t w) {
    unsigned single = ((w >> 22) & 3u) == 0;
    if ((w & 0xff207c00u) == 0x1e204000u && ((w >> 15) & 0x3fu) >= 4u) single = !single; // FCVT
    if (single) {
        uint32_t v;
        memcpy(&v, st->v[0], 4);
        if ((v & 0x7f800000u) == 0x7f800000u && (v & 0x7fffffu)) v = 0x7fc00000u;
        memcpy(st->v[0], &v, 4);
    } else {
        uint64_t v;
        memcpy(&v, st->v[0], 8);
        if ((v & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (v & 0xfffffffffffffull))
            v = 0x7ff8000000000000ull;
        memcpy(st->v[0], &v, 8);
    }
}

// Runs word I on input set R; the state after it (and the memory a store wrote) go to *out.
static int run_one(size_t i, unsigned r, State *out, unsigned char *mem) {
    int memory_op;
    (void)word_at(i, &memory_op);
    *out = inputs[r];
    memcpy(mem, memory[r], sizeof memory[r]);
    if (memory_op) out->x[1] = (uint64_t)(uintptr_t)(mem + 256);
    int ill = run_word(i, out);
    if (memory_op) out->x[1] -= (uint64_t)(uintptr_t)mem; // where it points, not the address
    return ill;
}

struct Known {
    const char *what;
    uint32_t word;
    uint64_t fpcr;
    uint64_t v1[2], v2[2], v0[2]; // inputs v1, v2 and v0
    uint64_t want[2], want_fpsr;  // v0 and FPSR after
    uint64_t fpsr;                // FPSR before
};
static const struct Known known[] = {
    {"uaddlv h0, v1.8b", 0x2e303820, 0, {~0ull, 0}, {0, 0}, {~0ull, ~0ull}, {0x7f8, 0}, 0},
    {"shll v0.2d, v1.2s, #32", 0x2ea13820, 0, {0x5566778811223344ull, 0}, {0, 0}, {0, 0},
     {0x1122334400000000ull, 0x5566778800000000ull}, 0},
    {"sqdmulh h0, h1, h2", 0x5e62b420, 0, {0x8000, 0}, {0x8000, 0}, {0, 0}, {0x7fff, 0}, 1u << 27},
    {"frecpe s0, s1", 0x5ea1d820, 0, {0x40000000, 0}, {0, 0}, {0, 0}, {0x3eff8000, 0}, 0},
    {"fadd v0.2s, v1.2s, v2.2s (round up)", 0x0e22d420, 1u << 22, {0x3f800000, 0}, {0x33000001, 0}, {0, 0},
     {0x3f800001, 0}, 0x10},
    {"fadd v0.2s, v1.2s, v2.2s (DN)", 0x0e22d420, 1u << 25, {0x7f800001, 0}, {0x3f800000, 0}, {0, 0}, {0x7fc00000, 0},
     0x1},
    {"fadd v0.2s, v1.2s, v2.2s (sNaN quietened)", 0x0e22d420, 0, {0x7f800001, 0}, {0x7fc00002, 0}, {0, 0},
     {0x7fc00001, 0}, 0x1},
    {"fadd v0.2s, v1.2s, v2.2s (FZ)", 0x0e22d420, 1u << 24, {0x00000001, 0}, {0x00000001, 0}, {0, 0}, {0, 0}, 0x80},
    {"fcvtxn s0, d1", 0x7e616820, 0, {0x3ff0000000000001ull, 0}, {0, 0}, {0, 0}, {0x3f800001, 0}, 0x10},
    {"aese v0.16b, v1.16b", 0x4e284820, 0, {0, 0}, {0, 0}, {0, 0}, {0x6363636363636363ull, 0x6363636363636363ull},
     0},
    {"pmull v0.1q, v1.1d, v2.1d", 0x0ee2e020, 0, {0x8000000000000001ull, 0}, {3, 0}, {0, 0},
     {0x8000000000000003ull, 1}, 0, 0},
    // The forms a back end may run itself (IrSimdCall), with FPSR.IXC already set: zeros of both signs
    // in FMAX and FMIN, a fused product that a separate one would round to 1, fixed-point FCVTZU of
    // what is in (-1, 0), UCVTF of what is above 2^31 and of 2^24 + 1.
    {"fmax v0.4s, v1.4s, v2.4s (zeros)", 0x4e22f420, 0, {0x8000000000000000ull, 0x8000000000000000ull},
     {0x0000000080000000ull, 0x8000000000000000ull}, {0, 0}, {0, 0x8000000000000000ull}, 0x10, 0x10},
    {"fmin v0.4s, v1.4s, v2.4s (zeros)", 0x4ea2f420, 0, {0x8000000000000000ull, 0x8000000000000000ull},
     {0x0000000080000000ull, 0x8000000000000000ull}, {0, 0}, {0x8000000080000000ull, 0x8000000000000000ull}, 0x10,
     0x10},
    {"fmla v0.4s, v1.4s, v2.4s (fused)", 0x4e22cc20, 0, {0x3f8000013f800001ull, 0x3f8000013f800001ull},
     {0x3f7ffffe3f7ffffeull, 0x3f7ffffe3f7ffffeull}, {0xbf800000bf800000ull, 0xbf800000bf800000ull},
     {0xa8800000a8800000ull, 0xa8800000a8800000ull}, 0x10, 0x10},
    {"fcvtzu v0.4s, v1.4s, #16", 0x6f30fc20, 0, {0xb58000003fc00000ull, 0x3e80000040400000ull}, {0, 0}, {0, 0},
     {0x0000000000018000ull, 0x0000400000030000ull}, 0x10, 0x10},
    {"ucvtf v0.4s, v1.4s", 0x6e21d820, 0, {0x80000001ffffffffull, 0x0000000301000001ull}, {0, 0}, {0, 0},
     {0x4f0000004f800000ull, 0x404000004b800000ull}, 0x10, 0x10},
    // The scalar forms a back end may run itself: a fused product whose separate one would round
    // to 1; ties away from zero keeping the sign of a zero; ties to even; zeros of both signs.
    {"fmadd d0, d1, d2, d0 (fused)", 0x1f420020, 0, {0x3ff0000000000001ull, ~0ull}, {0x3fefffffffffffffull, ~0ull},
     {0xbff0000000000000ull, ~0ull}, {0x3c9ffffffffffffeull, 0}, 0x10, 0x10},
    {"frinta d0, d1 (-0.3)", 0x1e664020, 0, {0xbfd3333333333333ull, ~0ull}, {0, 0}, {~0ull, ~0ull},
     {0x8000000000000000ull, 0}, 0, 0},
    {"frinta s0, s1 (0.5 - ulp)", 0x1e264020, 0, {0xffffffff3effffffull, ~0ull}, {0, 0}, {~0ull, ~0ull}, {0, 0}, 0, 0},
    {"frintn d0, d1 (2.5)", 0x1e644020, 0, {0x4004000000000000ull, ~0ull}, {0, 0}, {~0ull, ~0ull},
     {0x4000000000000000ull, 0}, 0, 0},
    {"fmin d0, d1, d2 (zeros)", 0x1e625820, 0, {0, ~0ull}, {0x8000000000000000ull, ~0ull}, {~0ull, ~0ull},
     {0x8000000000000000ull, 0}, 0, 0},
};

static int check_known(void) {
    int bad = 0;
    for (size_t k = 0; k < sizeof known / sizeof *known; ++k) {
        const struct Known *t = &known[k];
        uint32_t *slot = mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (slot == MAP_FAILED) return 1;
        slot[0] = t->word;
        slot[1] = 0xd65f03c0u;
        __builtin___clear_cache((char *)slot, (char *)(slot + 2));
        State st;
        memset(&st, 0, sizeof st);
        memcpy(st.v[0], t->v0, 16);
        memcpy(st.v[1], t->v1, 16);
        memcpy(st.v[2], t->v2, 16);
        st.fpcr = t->fpcr;
        st.fpsr = t->fpsr;
        uint32_t *saved = slots;
        slots = slot;
        int ill = run_word(0, &st);
        slots = saved;
        munmap(slot, 4096);
        uint64_t got[2];
        memcpy(got, st.v[0], 16);
        if (ill || got[0] != t->want[0] || got[1] != t->want[1] || st.fpsr != t->want_fpsr) {
            printf("known %s: got %s%016llx%016llx fpsr %llx, want %016llx%016llx fpsr %llx\n", t->what,
                   ill ? "SIGILL " : "", (unsigned long long)got[1], (unsigned long long)got[0],
                   (unsigned long long)st.fpsr, (unsigned long long)t->want[1], (unsigned long long)t->want[0],
                   (unsigned long long)t->want_fpsr);
            bad = 1;
        }
    }
    return bad;
}

// SHA-256 with SHA256H, SHA256H2, SHA256SU0 and SHA256SU1 (which a back end may run as the host's
// own instructions, IrSimdCall's IR_SIMD_SHA256) in a loop the compiler lays out, so that they meet
// other registers than the words above (Rd 0, Rn 1), against FIPS 180-4's "abc" and against the
// same rounds in C over 4 KiB of varied data, hashed from 13 starting states.
static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

__attribute__((target("sha2"))) static void sha256_blocks_insn(uint32_t st[8], const unsigned char *p, size_t n) {
    uint32x4_t abcd = vld1q_u32(st), efgh = vld1q_u32(st + 4);
    for (; n--; p += 64) {
        uint32x4_t w[4], abcd0 = abcd, efgh0 = efgh;
        for (int i = 0; i < 4; ++i) w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * i)));
        for (int r = 0; r < 16; ++r) {
            uint32x4_t wk = vaddq_u32(w[r & 3], vld1q_u32(sha256_k + 4 * r)), old = abcd;
            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, old, wk);
            if (r < 12)
                w[r & 3] = vsha256su1q_u32(vsha256su0q_u32(w[r & 3], w[(r + 1) & 3]), w[(r + 2) & 3], w[(r + 3) & 3]);
        }
        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }
    vst1q_u32(st, abcd);
    vst1q_u32(st + 4, efgh);
}

static uint32_t ror(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static void sha256_blocks_c(uint32_t st[8], const unsigned char *p, size_t n) {
    for (; n--; p += 64) {
        uint32_t w[64], s[8];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; ++i)
            w[i] = w[i - 16] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
                   (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10));
        memcpy(s, st, sizeof s);
        for (int i = 0; i < 64; ++i) {
            uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) +
                          sha256_k[i] + w[i];
            uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            memmove(s + 1, s, 7 * sizeof *s);
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (int i = 0; i < 8; ++i) st[i] += s[i];
    }
}

static int check_sha256(void) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    static const uint32_t abc[8] = {0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223,
                                    0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad};
    unsigned char block[64] = {'a', 'b', 'c', 0x80};
    block[63] = 24;
    uint32_t st[8];
    memcpy(st, iv, sizeof st);
    sha256_blocks_insn(st, block, 1);
    int bad = memcmp(st, abc, sizeof st) != 0;
    if (bad) printf("known sha256(\"abc\"): got %08x%08x..., want ba7816bf8f01cfea...\n", st[0], st[1]);
    static unsigned char data[4096];
    uint64_t x = 0x243f6a8885a308d3ull;
    for (size_t i = 0; i < sizeof data; ++i) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        data[i] = (unsigned char)(x >> 56);
    }
    for (unsigned start = 0; start < 13; ++start) {
        uint32_t a[8], c[8];
        for (int i = 0; i < 8; ++i) a[i] = c[i] = iv[i] * (2u * start + 1u) + (start ? 0x9e3779b9u * (uint32_t)i : 0);
        sha256_blocks_insn(a, data, sizeof data / 64);
        sha256_blocks_c(c, data, sizeof data / 64);
        if (memcmp(a, c, sizeof a)) {
            printf("known sha256 of 4 KiB from state %u: got %08x%08x..., want %08x%08x...\n", start, a[0], a[1], c[0],
                   c[1]);
            bad = 1;
        }
    }
    return bad;
}

// The scalar words a back end may run as the host's own instructions (IrSimdCall with scalar and
// zero_rest: arch/aarch64/cpu_state.c's scalar_fp_call), with Rd 0, Rn 1, Rm 2, Ra 3, over every
// combination of edge values (zeros, subnormals, the least normal number and its neighbours, ties,
// the bounds of the integer types, the largest numbers, infinities, quiet and signalling NaNs,
// operands whose product or square underflows, overflows or cancels) under FPCR's rounding modes,
// FZ and DN and with FPSR's flags clear, set, and all set but IXC: v0, x0 and FPSR after each are
// hashed, one line a word and control setting, so that a wrong result or flag shows as a line that
// differs from qemu's. With FPSR.IXC set and FPCR 0 the ordinary operands take the host's path
// and the rest the helper's; the other settings keep the helper honest about the guard.
// "cross_aarch64_simd scalar" prints every case instead.
static const uint64_t edge64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull, 0x000fffffffffffffull,
    0x0010000000000000ull, 0x0010000000000001ull, 0x3fe0000000000000ull, 0x3ff0000000000000ull,
    0xbff0000000000000ull, 0x3ff8000000000000ull, 0x3ff0000000000001ull, 0x3fefffffffffffffull,
    0x400921fb54442d18ull, 0xbfd3333333333333ull, 0x7fefffffffffffffull, 0x7ff0000000000000ull,
    0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff0000000000001ull, 0x1e60000000000000ull,
    0x5ff0000000000000ull, // the first 21: the operands of the three-source words
    0x8010000000000000ull, 0x3fd0000000000000ull, 0xbfe0000000000000ull, 0x3fdfffffffffffffull,
    0x3fe8000000000000ull, 0xbff8000000000000ull, 0x4004000000000000ull, 0xc004000000000000ull,
    0x400c000000000000ull, 0x41dfffffffc00000ull, 0x41e0000000000000ull, 0x41e0000000100000ull,
    0xc1e0000000000000ull, 0xc1e0000000200000ull, 0xc1e0000000100000ull, 0x41efffffffe00000ull,
    0x41effffffff00000ull, 0x41f0000000000000ull, 0x4330000000000001ull, 0x4340000000000000ull,
    0x43e0000000000000ull, 0x43dfffffffffffffull, 0xc3e0000000000000ull, 0xc3e0000000000001ull,
    0x43f0000000000000ull, 0x43efffffffffffffull, 0xffefffffffffffffull, 0xfff8123456789abcull,
    0x3fd3333333333333ull, 0x0018000000000000ull, 0x7fe0000000000000ull, 0x80000000000007e8ull,
    0xbfefffffffffffffull, 0xbfe0000000000001ull, 0x3fe0000000000001ull, 0x4059000000000000ull};
static const uint32_t edge32[] = {
    0x00000000, 0x80000000, 0x00000001, 0x007fffff, 0x00800000, 0x00800001, 0x3f000000, 0x3f800000,
    0xbf800000, 0x3fc00000, 0x3f800001, 0x3f7fffff, 0x40490fdb, 0xbe99999a, 0x7f7fffff, 0x7f800000,
    0xff800000, 0x7fc00000, 0x7f800001, 0x1a000000, 0x62800000, // the first 21, as above
    0x80800000, 0x3e800000, 0xbf000000, 0x3effffff, 0x3f400000, 0xbfc00000, 0x40200000, 0xc0200000,
    0x40600000, 0x4effffff, 0x4f000000, 0xcf000000, 0xcf000001, 0x4f7fffff, 0x4f800000, 0x4b000001,
    0x4b800000, 0x5f000000, 0x5effffff, 0xdf000000, 0xdf000001, 0x5f800000, 0x5f7fffff, 0xff7fffff,
    0xffc12345, 0x3e99999a, 0x00c00000, 0x7f000000, 0x80000123, 0xbf7fffff, 0xbf000001, 0x3f000001,
    0x42c80000};
static const uint64_t edge_int[] = {0, 1, 0x1000001, 0xffffffffull, 0x100000000ull, 0x20000000000001ull,
                                    0x7fffffffffffffffull, 0x8000000000000000ull, 0x8000000000000401ull,
                                    0xffffffffffffffffull, 0xdeadbeefcafef00dull, 0x0123456789abcdefull,
                                    0x7ffffffffffffdffull, 0x4000000000000001ull};
#define COUNT(a) (sizeof(a) / sizeof *(a))
enum { TRIPLE_EDGES = 21 };
static const struct {
    uint64_t fpcr, fpsr;
} sweep_control[] = {{0, 0x10},       {0, 0},          {0, 0x0800008f},  {0, 0x9f},
                     {1u << 22, 0x10}, {2u << 22, 0x10}, {3u << 22, 0x10}, {1u << 24, 0x10},
                     {1u << 25, 0x10}, {(3u << 22) | (1u << 24) | (1u << 25), 0}};

static void set_lane(State *st, unsigned reg, int dbl, size_t index) {
    memset(st->v[reg], 0x5a, 16);
    if (dbl) memcpy(st->v[reg], &edge64[index], 8);
    else memcpy(st->v[reg], &edge32[index], 4);
}

static uint64_t sweep_one(uint32_t *slot, uint32_t word, const State *in, uint64_t h, int detail) {
    State st = *in;
    uint32_t *saved = slots;
    slots = slot;
    int ill = run_word(0, &st);
    slots = saved;
    if (detail) {
        uint64_t out[2], v[3];
        memcpy(out, st.v[0], 16);
        for (unsigned i = 0; i < 3; ++i) memcpy(&v[i], in->v[i + 1], 8);
        printf("scalar %08x fpcr %08llx fpsr %08llx v1 %016llx v2 %016llx v3 %016llx x1 %016llx: %sv0 %016llx%016llx "
               "x0 %016llx fpsr %08llx\n",
               word, (unsigned long long)in->fpcr, (unsigned long long)in->fpsr, (unsigned long long)v[0],
               (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)in->x[1], ill ? "SIGILL " : "",
               (unsigned long long)out[1], (unsigned long long)out[0], (unsigned long long)st.x[0],
               (unsigned long long)st.fpsr);
    }
    h = hash(h, &ill, sizeof ill);
    return hash(h, &st, sizeof st);
}

static int native_scalar_fp(uint32_t w);

static void scalar_sweep(int detail) {
    uint32_t words[160];
    unsigned operands[160], count = 0; // 1..3 vector operands, 0: the integer in x1
    uint64_t total = 0xcbf29ce484222325ull;
    for (uint32_t dbl = 0; dbl < 2; ++dbl) {
        uint32_t ftype = dbl << 22;
        static const uint32_t rint[] = {8, 9, 10, 11, 12, 14, 15}; // FRINTN, P, M, Z, A, X, I
        for (unsigned i = 0; i < COUNT(rint); ++i) words[count] = 0x1e204020u | ftype | rint[i] << 15, operands[count++] = 1;
        for (uint32_t sf = 0; sf < 2; ++sf) {
            for (uint32_t rmode = 0; rmode < 4; ++rmode) // FCVTN, P, M, Z ...
                for (uint32_t u = 0; u < 2; ++u)         // ... S, U
                    words[count] = 0x1e200020u | sf << 31 | ftype | rmode << 19 | u << 16, operands[count++] = 1;
            words[count] = 0x1e240020u | sf << 31 | ftype, operands[count++] = 1; // FCVTAS
            words[count] = 0x1e250020u | sf << 31 | ftype, operands[count++] = 1; // FCVTAU
            words[count] = 0x1e220020u | sf << 31 | ftype, operands[count++] = 0; // SCVTF
            words[count] = 0x1e230020u | sf << 31 | ftype, operands[count++] = 0; // UCVTF
        }
        for (uint32_t opcode = 4; opcode <= 8; ++opcode) // FMAX, FMIN, FMAXNM, FMINNM, FNMUL
            words[count] = 0x1e220820u | ftype | opcode << 12, operands[count++] = 2;
        for (uint32_t o = 0; o < 4; ++o) // FMADD, FMSUB, FNMADD, FNMSUB
            words[count] = 0x1f020c20u | ftype | (o >> 1) << 21 | (o & 1u) << 15, operands[count++] = 3;
    }
    uint32_t *slot = mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slot == MAP_FAILED) return;
    for (unsigned w = 0; w < count; ++w) {
        slot[2 * w] = words[w];
        slot[2 * w + 1] = 0xd65f03c0u;
    }
    __builtin___clear_cache((char *)slot, (char *)slot + 4096);
    for (unsigned w = 0; w < count; ++w) {
        // The words lift.c lowers itself round to nearest and keep no flag (native_scalar_fp): not here.
        if (native_scalar_fp(words[w])) continue;
        int dbl = (words[w] >> 22) & 1u;
        size_t edges = dbl ? COUNT(edge64) : COUNT(edge32);
        for (unsigned c = 0; c < COUNT(sweep_control); ++c) {
            State st;
            memset(&st, 0, sizeof st);
            memset(st.v[0], 0xa5, 16);
            st.x[0] = 0xa5a5a5a5a5a5a5a5ull;
            st.fpcr = sweep_control[c].fpcr;
            st.fpsr = sweep_control[c].fpsr;
            uint64_t h = 0xcbf29ce484222325ull;
            if (operands[w] == 0) {
                for (size_t i = 0; i < COUNT(edge_int); ++i) {
                    st.x[1] = edge_int[i];
                    h = sweep_one(slot + 2 * w, words[w], &st, h, detail);
                }
            } else if (operands[w] == 1) {
                for (size_t i = 0; i < edges; ++i) {
                    set_lane(&st, 1, dbl, i);
                    h = sweep_one(slot + 2 * w, words[w], &st, h, detail);
                }
            } else {
                size_t n = operands[w] == 3 ? TRIPLE_EDGES : edges, third = operands[w] == 3 ? TRIPLE_EDGES : 1;
                for (size_t i = 0; i < n; ++i)
                    for (size_t j = 0; j < n; ++j)
                        for (size_t k = 0; k < third; ++k) {
                            set_lane(&st, 1, dbl, i);
                            set_lane(&st, 2, dbl, j);
                            set_lane(&st, 3, dbl, k);
                            h = sweep_one(slot + 2 * w, words[w], &st, h, detail);
                        }
            }
            total = hash(total, &h, sizeof h);
            if (!detail)
                printf("scalar %08x fpcr %08llx fpsr %08llx: %016llx\n", words[w],
                       (unsigned long long)sweep_control[c].fpcr, (unsigned long long)sweep_control[c].fpsr,
                       (unsigned long long)h);
        }
    }
    printf("scalar words %016llx\n", (unsigned long long)total);
    munmap(slot, 4096);
}

int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_ill;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGILL, &sa, 0);

    int bad = check_known() | check_sha256();
    printf("known answers: %s\n", bad ? "WRONG" : "ok");
    if (argc == 2 && !strcmp(argv[1], "scalar")) {
        scalar_sweep(1);
        return bad;
    }
    scalar_sweep(0);

    slot_count = word_count();
    size_t bytes = slot_count * 8;
    slots = mmap(0, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slots == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    for (size_t i = 0; i < slot_count; ++i) {
        int memory_op;
        slots[i * 2] = word_at(i, &memory_op);
        slots[i * 2 + 1] = 0xd65f03c0u; // ret
    }
    __builtin___clear_cache((char *)slots, (char *)slots + bytes);
    make_inputs();

    size_t first = 0, last = slot_count - 1;
    int detail = argc == 3;
    if (detail) {
        first = strtoull(argv[1], 0, 0);
        last = strtoull(argv[2], 0, 0);
        if (last >= slot_count) last = slot_count - 1;
    }
    size_t ill_words = 0;
    uint64_t group = 0xcbf29ce484222325ull, total = 0xcbf29ce484222325ull;
    State out;
    for (size_t i = first; i <= last; ++i) {
        int memory_op;
        uint32_t word = word_at(i, &memory_op);
        int ill = 0;
        uint64_t h = 0xcbf29ce484222325ull;
        int loose = !memory_op && native_scalar_fp(word);
        for (unsigned r = 0; r < ROUNDS; ++r) {
            if (loose && inputs[r].fpcr) continue;
            ill = run_one(i, r, &out, scratch);
            if (ill) break;
            if (loose) {
                out.fpsr &= ~0x9full;
                default_nan(&out, word);
            }
            h = hash(h, &out, sizeof out);
            if (memory_op) h = hash(h, scratch, sizeof scratch);
            if (detail) {
                printf("%zu %08x r%u fpsr %08llx nzcv %08llx x0 %016llx x1 %016llx", i, word, r,
                       (unsigned long long)out.fpsr, (unsigned long long)out.nzcv, (unsigned long long)out.x[0],
                       (unsigned long long)out.x[1]);
                for (unsigned v = 0; v < 32; ++v)
                    if (memcmp(out.v[v], inputs[r].v[v], 16) || v == 0) {
                        printf(" v%u ", v);
                        for (unsigned b = 16; b-- > 0;) printf("%02x", out.v[v][b]);
                    }
                printf("\n");
            }
        }
        if (ill) {
            ++ill_words;
            h = 0x1111111111111111ull;
            if (detail) printf("%zu %08x SIGILL\n", i, word);
        }
        group = hash(group, &h, sizeof h);
        if (!detail && (i % 64 == 63 || i == last)) {
            printf("%zu %016llx\n", i - i % 64, (unsigned long long)group);
            total = hash(total, &group, sizeof group);
            group = 0xcbf29ce484222325ull;
        }
    }
    printf("words %zu, SIGILL %zu\n", last - first + 1, ill_words);
    if (!detail) printf("all words %016llx\n", (unsigned long long)total);
    printf("CROSS_AARCH64_SIMD_DONE\n");
    return bad;
}
