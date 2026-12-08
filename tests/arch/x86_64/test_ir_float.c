// The IR's floating point (runtime/arch/ir/ir_ops.h, FADD .. FCVT) against SoftFloat 3e
// (third_party/softfloat3), the reference that arch/x86_64/sse.c computes the guest's SSE with:
// every result bit for bit, rounded to nearest, on random and special operands; a NaN result is
// the IR's one canonical NaN. Runs on the host's C floating point, which is what the interpreter
// uses (the WebAssembly back end's is tests/wasm/ir_diff.sh's).

#include "arch/ir/ir_ops.h"
#include "check.h"

#include "third_party/softfloat3/platform.h"
#include "third_party/softfloat3/softfloat.h"

#include <stdint.h>
#include <stdio.h>

enum { ROUNDS = 1000000 };

static uint64_t rng = 0x2545f4914f6cdd1du;
static uint64_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

// A binary64 (n 8) or binary32 (n 4): special values, values near each other's exponent, any bits.
static uint64_t operand(unsigned n) {
    static const uint64_t d[] = {0, UINT64_C(0x8000000000000000), UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000),
                                 UINT64_C(0x7ff8000000000000), UINT64_C(0x7ff0000000000001), UINT64_C(0x0000000000000001),
                                 UINT64_C(0x000fffffffffffff), UINT64_C(0x0010000000000000), UINT64_C(0x7fefffffffffffff),
                                 UINT64_C(0x43e0000000000000), UINT64_C(0xc3e0000000000000), UINT64_C(0x41e0000000000000),
                                 UINT64_C(0xc1e0000000000000)};
    static const uint64_t f[] = {0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 1, 0x007fffff,
                                 0x00800000, 0x7f7fffff, 0x5f000000, 0xdf000000, 0x4f000000, 0xcf000000};
    uint64_t r = rnd();
    switch (r % 8) {
    case 0: return n == 8 ? d[(r >> 8) % 14] : f[(r >> 8) % 14];
    case 1: return rnd() & (n == 8 ? UINT64_MAX : 0xffffffffu);
    case 2: // tiny: subnormal results
        return n == 8 ? ((r >> 63) << 63) | (((r >> 8) % 60) << 52) | (rnd() >> 12)
                      : ((r >> 31 & 1) << 31) | (((r >> 8) % 30) << 23) | (rnd() >> 41);
    default: // around 1, so sums and products round
        return n == 8 ? ((r >> 63) << 63) | ((UINT64_C(1023) - 30 + (r >> 8) % 60) << 52) | (rnd() >> 12)
                      : ((r >> 31 & 1) << 31) | ((UINT64_C(127) - 20 + (r >> 8) % 40) << 23) | (rnd() >> 41);
    }
}

static int is_nan(uint64_t x, unsigned n) {
    return n == 8 ? (x & INT64_MAX) > UINT64_C(0x7ff0000000000000) : (x & 0x7fffffff) > 0x7f800000;
}
// SoftFloat's result as the IR has it: its NaN is the canonical one.
static uint64_t want(uint64_t x, unsigned n) { return is_nan(x, n) ? (n == 8 ? IR_F64_NAN : IR_F32_NAN) : x; }

static unsigned failures;
static void same(const char *what, uint64_t a, uint64_t b, uint64_t got, uint64_t expected) {
    if (got == expected) return;
    if (++failures <= 20)
        printf("%s %#llx %#llx: %#llx, SoftFloat %#llx\n", what, (unsigned long long)a, (unsigned long long)b,
               (unsigned long long)got, (unsigned long long)expected);
}

static uint64_t saturated(uint64_t x, unsigned n, unsigned bits) {
    if (is_nan(x, n)) return 0;
    int negative = (int)(x >> (8 * n - 1));
    softfloat_exceptionFlags = 0;
    int64_t v;
    if (n == 8) v = bits == 64 ? f64_to_i64_r_minMag((float64_t){x}, 0) : f64_to_i32_r_minMag((float64_t){x}, 0);
    else v = bits == 64 ? f32_to_i64_r_minMag((float32_t){(uint32_t)x}, 0) : f32_to_i32_r_minMag((float32_t){(uint32_t)x}, 0);
    if (softfloat_exceptionFlags & softfloat_flag_invalid) // out of range: SoftFloat's x86 indefinite
        v = negative ? (bits == 64 ? INT64_MIN : INT32_MIN) : (bits == 64 ? INT64_MAX : INT32_MAX);
    return bits == 64 ? (uint64_t)v : (uint32_t)v;
}

int main(void) {
    softfloat_roundingMode = softfloat_round_near_even;
    softfloat_detectTininess = softfloat_tininess_afterRounding;
    static const IrOpcode ops[] = {IR_FADD, IR_FSUB, IR_FMUL, IR_FDIV};
    for (unsigned i = 0; i < ROUNDS; ++i) {
        for (unsigned n = 4; n <= 8; n += 4) {
            IrType t = n == 8 ? IR_I64 : IR_I32;
            uint64_t a = operand(n), b = operand(n);
            for (unsigned k = 0; k < 4; ++k) {
                uint64_t r;
                if (n == 8) {
                    float64_t x = {a}, y = {b};
                    r = (k == 0 ? f64_add(x, y) : k == 1 ? f64_sub(x, y) : k == 2 ? f64_mul(x, y) : f64_div(x, y)).v;
                } else {
                    float32_t x = {(uint32_t)a}, y = {(uint32_t)b};
                    r = (k == 0 ? f32_add(x, y) : k == 1 ? f32_sub(x, y) : k == 2 ? f32_mul(x, y) : f32_div(x, y)).v;
                }
                same(ir_opcode_name(ops[k]), a, b, ir_op_farith(ops[k], t, a, b), want(r, n));
            }
            uint64_t root = n == 8 ? f64_sqrt((float64_t){a}).v : f32_sqrt((float32_t){(uint32_t)a}).v;
            same("FSQRT", a, 0, ir_op_fsqrt(t, a), want(root, n));
            // a's root squared: exact squares, and their neighbours
            uint64_t sq = n == 8 ? f64_mul((float64_t){a & INT64_MAX}, (float64_t){a & INT64_MAX}).v
                                 : f32_mul((float32_t){(uint32_t)a & 0x7fffffff}, (float32_t){(uint32_t)a & 0x7fffffff}).v;
            sq += (rnd() % 3) - 1;
            root = n == 8 ? f64_sqrt((float64_t){sq}).v : f32_sqrt((float32_t){(uint32_t)sq}).v;
            same("FSQRT", sq, 0, ir_op_fsqrt(t, sq), want(root, n));
            same("FTOSI.64", a, 0, ir_op_ftosi(IR_I64, t, a), saturated(a, n, 64));
            same("FTOSI.32", a, 0, ir_op_ftosi(IR_I32, t, a), saturated(a, n, 32));
            uint64_t cvt = n == 8 ? f64_to_f32((float64_t){a}).v : f32_to_f64((float32_t){(uint32_t)a}).v;
            same("FCVT", a, 0, ir_op_fcvt(n == 8 ? IR_I32 : IR_I64, a), want(cvt, 12 - n));
            int64_t v = (int64_t)rnd() >> (rnd() % 64);
            same("SITOF.64", (uint64_t)v, 0, ir_op_sitof(t, IR_I64, (uint64_t)v),
                 n == 8 ? i64_to_f64(v).v : i64_to_f32(v).v);
            same("SITOF.32", (uint32_t)v, 0, ir_op_sitof(t, IR_I32, (uint32_t)v),
                 n == 8 ? i64_to_f64((int32_t)(uint32_t)v).v : i64_to_f32((int32_t)(uint32_t)v).v);
            double x = n == 8 ? ir_f64_of(a) : ir_f32_of(a), y = n == 8 ? ir_f64_of(b) : ir_f32_of(b);
            same("FEQ", a, b, ir_op_fcmp(IR_FEQ, t, a, b), x == y);
            same("FLT", a, b, ir_op_fcmp(IR_FLT, t, a, b), x < y);
            same("FLE", a, b, ir_op_fcmp(IR_FLE, t, a, b), x <= y);
        }
    }
    printf("%u rounds of each operation, binary32 and binary64: %u differ\n", ROUNDS, failures);
    CHECK(failures == 0);
    return failures != 0;
}
