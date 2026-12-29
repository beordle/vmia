// The x87 instructions (x87.h): decoded from FOP, run on X86CpuState.fx with SoftFloat's 80-bit
// arithmetic and the x87's rules around it (refactor/37-ir.md, "x87").

#include "x87.h"
#include "cpu_state.h"
#include "x87_internal.h"

#include <string.h>

enum {
    SW_IE = 0x1, SW_DE = 0x2, SW_ZE = 0x4, SW_OE = 0x8, SW_UE = 0x10, SW_PE = 0x20, SW_SF = 0x40,
    SW_ES = 0x80, SW_C0 = 0x100, SW_C1 = 0x200, SW_C2 = 0x400, SW_TOP = 0x3800, SW_C3 = 0x4000, SW_B = 0x8000,
    SW_CC = SW_C0 | SW_C1 | SW_C2 | SW_C3,
    SW_FLAGS = 0x3f, // the six exceptions, which the control word masks
    CW_RESERVED_ONE = 0x40, // reads as 1 whatever FLDCW loads
    CW_KEPT = 0x1f3f,       // what FLDCW keeps: masks, PC, RC, X
    FX_FSW = 2, FX_FTW = 4, FX_FOP = 6, FX_FIP = 8, FX_FDP = 16, FX_MXCSR_MASK = 28,
    MXCSR_MASK = 0xffff,
};

// RFLAGS bits that FCOMI and the like set.
enum { RF_CF = 1, RF_PF = 4, RF_AF = 0x10, RF_ZF = 0x40, RF_SF = 0x80, RF_OF = 0x800 };

#define INDEFINITE_EXP 0xffff
#define INDEFINITE_SIG UINT64_C(0xc000000000000000)

typedef struct {
    uint16_t fcw, fsw; // fsw without TOP; ES and B recomputed at the end
    uint8_t ftw;       // abridged: bit p is physical register p, 1 when it holds a value
    unsigned top;
    uint16_t fop;
    uint64_t fip, fdp;
    // The registers stay in the image, FXSAVE's: in stack order as `image_top` had it. An instruction
    // reads and writes those it names there (get, put); save turns them when TOP has changed.
    unsigned char *image;
    unsigned image_top;
    unsigned raised;    // the exceptions this instruction raised (SW_IE .. SW_SF)
    // Out of the instruction: its bytes for memory (out, store), its result for FCOMI.
    unsigned char *out; // the scratch
    int store;
    uint64_t ret;
    int fx_restore; // FXRSTOR: MXCSR and the XMM registers come from the image too
    const unsigned char *in; // the scratch: memory operands of more than 8 bytes
    uint64_t value;          // the memory operand of at most 8 bytes, or the helper's third argument
} X87;

// ---- The state -------------------------------------------------------------------------------

static uint16_t rd16(const unsigned char *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr16(unsigned char *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }

static extFloat80_t rd80(const unsigned char *p) { return x87_ext(rd16(p + 8), rd64(p)); }
static void wr80(unsigned char *p, extFloat80_t v) { wr64(p, v.signif), wr16(p + 8, v.signExp); }

static unsigned es_bits(uint16_t fsw, uint16_t fcw) { return fsw & ~fcw & SW_FLAGS ? SW_ES | SW_B : 0; }

static unsigned phys(const X87 *x, unsigned i) { return (x->top + i) & 7; }
static unsigned char *image_register(const X87 *x, unsigned physical) {
    return x->image + X86_FX_ST + 16 * ((physical - x->image_top) & 7);
}

// A register as the state holds it (x87.h, "Values"): its payload and its tag.
static extFloat80_t register_value(uint64_t payload, uint64_t tag) {
    if (tag != X86_X87_TAG_DOUBLE) return x87_ext((uint16_t)tag, payload);
    uint16_t sign = (uint16_t)(payload >> 63 << 15);
    if (!(payload << 1)) return x87_ext(sign, 0);
    return x87_ext((uint16_t)(sign | ((payload >> 52 & 0x7ff) + (0x3fff - 0x3ff))), UINT64_C(1) << 63 | payload << 11);
}
static extFloat80_t register_at(const unsigned char *p) { return register_value(rd64(p), rd64(p + 8)); }

static extFloat80_t get(const X87 *x, unsigned i) { return register_at(image_register(x, phys(x, i))); }
static void put(X87 *x, unsigned i, extFloat80_t v) {
    unsigned char *p = image_register(x, phys(x, i));
    wr64(p, v.signif), wr64(p + 8, v.signExp); // and the 6 bytes after them, zero
}

static void load(X87 *x, unsigned char *fx) {
    x->fcw = rd16(fx);
    uint16_t fsw = rd16(fx + FX_FSW);
    x->image = fx;
    x->top = x->image_top = (fsw >> 11) & 7;
    x->fsw = fsw & (uint16_t)~(SW_TOP | SW_ES | SW_B);
    x->ftw = fx[FX_FTW];
    x->fop = rd16(fx + FX_FOP);
    x->fip = rd64(fx + FX_FIP);
    x->fdp = rd64(fx + FX_FDP);
}

static void save_control(const X87 *x, unsigned char *fx) {
    wr16(fx, x->fcw);
    wr16(fx + FX_FSW, (uint16_t)(x->fsw | x->top << 11 | es_bits(x->fsw, x->fcw)));
    fx[FX_FTW] = x->ftw;
    fx[FX_FTW + 1] = 0;
    wr16(fx + FX_FOP, x->fop);
    wr64(fx + FX_FIP, x->fip);
    wr64(fx + FX_FDP, x->fdp);
}

// Into the image it was loaded from.
static void save(X87 *x) {
    save_control(x, x->image);
    unsigned turn = (x->top - x->image_top) & 7;
    if (!turn) return;
    typedef struct {
        uint64_t v[2];
    } Slot;
    Slot slots[8], *st = slots;
    unsigned char *p = x->image + X86_FX_ST;
    memcpy(slots, p, sizeof slots);
    for (unsigned i = 0; i < 8; ++i) memcpy(p + 16 * i, &st[(i + turn) & 7], 16);
    x->image_top = x->top;
}

void x86_x87_init(unsigned char fx[512]) {
    wr16(fx, 0x37f);
    memset(fx + FX_FSW, 0, 22); // FSW, FTW, FOP, FIP, FDP
    memset(fx + X86_FX_ST, 0, 128);
}

void x86_x87_export(unsigned char fx[512]) {
    for (unsigned i = 0; i < 8; ++i) {
        unsigned char *p = fx + X86_FX_ST + 16 * i;
        if (rd64(p + 8) != X86_X87_TAG_DOUBLE) continue;
        extFloat80_t v = register_at(p);
        wr64(p, v.signif), wr64(p + 8, v.signExp);
    }
}

void x86_x87_normalize(unsigned char fx[512]) {
    uint16_t fcw = (uint16_t)((rd16(fx) & CW_KEPT) | CW_RESERVED_ONE);
    uint16_t fsw = rd16(fx + FX_FSW);
    wr16(fx, fcw);
    wr16(fx + FX_FSW, (uint16_t)((fsw & ~(SW_ES | SW_B)) | es_bits(fsw, fcw)));
    fx[FX_FTW + 1] = 0;
    wr16(fx + FX_FOP, rd16(fx + FX_FOP) & 0x7ff);
    for (unsigned i = 0; i < 8; ++i) memset(fx + X86_FX_ST + 16 * i + 10, 0, 6);
}

static int empty(const X87 *x, unsigned i) { return !(x->ftw >> phys(x, i) & 1); }
static void set_valid(X87 *x, unsigned i) { x->ftw |= (uint8_t)(1u << phys(x, i)); }
static void set_empty(X87 *x, unsigned i) { x->ftw &= (uint8_t) ~(1u << phys(x, i)); }

static void push(X87 *x, extFloat80_t v) {
    x->top = (x->top - 1) & 7;
    put(x, 0, v);
    set_valid(x, 0);
}

static void pop(X87 *x) {
    set_empty(x, 0);
    x->top = (x->top + 1) & 7;
}

static void set_cc(X87 *x, unsigned cc) { x->fsw = (uint16_t)((x->fsw & ~SW_CC) | cc); }
static void set_c1(X87 *x, int on) { x->fsw = (uint16_t)(on ? x->fsw | SW_C1 : x->fsw & ~SW_C1); }

// Raises exceptions; 1 when one of them is unmasked.
static int raise(X87 *x, unsigned bits) {
    x->raised |= bits;
    return (bits & ~x->fcw & SW_FLAGS) != 0;
}

// A stack fault: underflow (an operand is empty) or overflow (a push onto a full register). 1 when
// the invalid-operation exception is unmasked: the instruction does nothing more.
static int stack_fault(X87 *x, int overflow) {
    set_c1(x, overflow);
    return raise(x, SW_IE | SW_SF);
}

static extFloat80_t indefinite(void) { return x87_ext(INDEFINITE_EXP, INDEFINITE_SIG); }

// ---- Values ------------------------------------------------------------------------------------

typedef enum { K_ZERO, K_DENORMAL, K_PSEUDO_DENORMAL, K_NORMAL, K_INF, K_QNAN, K_SNAN, K_UNSUPPORTED } Kind;

static Kind kind(extFloat80_t v) {
    unsigned exp = v.signExp & 0x7fff;
    int j = (int)(v.signif >> 63);
    if (exp == 0) return v.signif == 0 ? K_ZERO : j ? K_PSEUDO_DENORMAL : K_DENORMAL;
    if (!j) return K_UNSUPPORTED; // unnormal, pseudo-infinity, pseudo-NaN
    if (exp == 0x7fff) {
        if (!(v.signif << 1)) return K_INF;
        return v.signif >> 62 & 1 ? K_QNAN : K_SNAN;
    }
    return K_NORMAL;
}

static int is_nan(Kind k) { return k == K_QNAN || k == K_SNAN; }
static int is_denormal(Kind k) { return k == K_DENORMAL || k == K_PSEUDO_DENORMAL; }
static int sign_of(extFloat80_t v) { return v.signExp >> 15; }

// A pseudo-denormal is the denormal of exponent 1 that SoftFloat knows as a normal number.
static extFloat80_t canonical(extFloat80_t v) {
    if (kind(v) == K_PSEUDO_DENORMAL) v.signExp |= 1;
    return v;
}

static extFloat80_t quiet(extFloat80_t v) {
    v.signif |= UINT64_C(0x4000000000000000);
    return v;
}

// The rounding control's SoftFloat mode, the precision control's bits of significand.
static uint_fast8_t rounding(const X87 *x) {
    static const uint_fast8_t modes[4] = {softfloat_round_near_even, softfloat_round_min, softfloat_round_max,
                                          softfloat_round_minMag};
    return modes[(x->fcw >> 10) & 3];
}

static uint_fast8_t precision(const X87 *x) {
    static const uint_fast8_t bits[4] = {32, 80, 64, 80}; // PC 01 is reserved: extended, as this CPU does
    return bits[(x->fcw >> 8) & 3];
}

// SoftFloat's flags as the x87's exceptions.
static unsigned sf_exceptions(void) {
    unsigned f = softfloat_exceptionFlags, e = 0;
    if (f & softfloat_flag_invalid) e |= SW_IE;
    if (f & softfloat_flag_infinite) e |= SW_ZE;
    if (f & softfloat_flag_overflow) e |= SW_OE;
    if (f & softfloat_flag_underflow) e |= SW_UE;
    if (f & softfloat_flag_inexact) e |= SW_PE;
    return e;
}

static int same(extFloat80_t a, extFloat80_t b) { return a.signExp == b.signExp && a.signif == b.signif; }

// ---- Arithmetic ---------------------------------------------------------------------------------

typedef enum { OP_ADD, OP_MUL, OP_COM, OP_COMP, OP_SUB, OP_SUBR, OP_DIV, OP_DIVR } ArithOp;

static extFloat80_t sf_arith(ArithOp op, extFloat80_t a, extFloat80_t b) {
    switch (op) {
    case OP_ADD: return extF80_add(a, b);
    case OP_MUL: return extF80_mul(a, b);
    case OP_SUB: return extF80_sub(a, b);
    case OP_SUBR: return extF80_sub(b, a);
    case OP_DIV: return extF80_div(a, b);
    case OP_DIVR: return extF80_div(b, a);
    default: return a;
    }
}

// Finishes a result that SoftFloat rounded (under x87_sf_begin): its exceptions, and C1, set when
// it was rounded away from zero (recomputed toward zero to see). `again` computes it once more.
// Returns -1 when an unmasked invalid-operation or zero-divide exception keeps the result from
// being written, else 0.
typedef extFloat80_t (*Recompute)(const void *ctx);

static int finish(X87 *x, extFloat80_t r, unsigned e, Recompute again, const void *ctx, uint_fast8_t prec) {
    if (e & (SW_IE | SW_ZE)) {
        set_c1(x, 0);
        if (raise(x, e & (SW_IE | SW_ZE))) return -1;
        raise(x, e);
        return 0;
    }
    int up = 0;
    if ((e & SW_PE) && rounding(x) != softfloat_round_minMag) {
        x87_sf_begin(softfloat_round_minMag, prec);
        extFloat80_t z = again(ctx);
        up = !same(z, r);
    }
    if ((e & SW_OE) && kind(r) == K_INF) up = 1;
    set_c1(x, up);
    raise(x, e);
    return 0;
}

// The usual case of an instruction: normal operands, a normal result well inside the exponent's
// range. Done here in integers, in one step: the result, whether it is inexact and whether it was
// rounded up (C1). Everything else is SoftFloat's, which gives the same answers here at several
// times the cost (tests/arch/x86_64/test_x87_fast.c compares the two).
typedef struct {
    extFloat80_t v;
    int inexact, up;
} Rounded;

// The significand's bits by the precision control (`precision`).
static unsigned precision_bits(const X87 *x) {
    static const unsigned char bits[4] = {24, 64, 53, 64};
    return bits[(x->fcw >> 8) & 3];
}

// sig (its top bit set) and `rest`, the 64 bits after it (the last one sticky), to `bits` bits.
// 0: the exponent, as `exp`, is near an end of [min, max] and SoftFloat decides.
static int round_normal(const X87 *x, unsigned bits, int min, int max, int sign, int exp, uint64_t sig, uint64_t rest,
                        Rounded *r) {
    if (exp <= min || exp >= max) return 0;
    unsigned drop = 64 - bits;
    uint64_t last = UINT64_C(1) << drop, half = UINT64_C(1) << 63;
    if (drop) rest = sig << bits | (rest != 0), sig &= ~(last - 1);
    int up = 0;
    if (rest) switch (x->fcw >> 10 & 3) {
        case 0: up = rest > half || (rest == half && (sig & last)); break;
        case 1: up = sign; break;
        case 2: up = !sign; break;
        default: break;
        }
    if (up) {
        sig += last;
        if (!sig) sig = half, ++exp;
    }
    *r = (Rounded){x87_ext((uint16_t)(sign << 15 | exp), sig), rest != 0, up};
    return 1;
}

// Its C1 and its exception.
static void rounded(X87 *x, const Rounded *r) {
    set_c1(x, r->up);
    if (r->inexact) raise(x, SW_PE);
}

static void wide_mul(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo) {
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    uint64_t ll = al * bl, m = ah * bl + (ll >> 32), n = al * bh + (uint32_t)m;
    *hi = ah * bh + (m >> 32) + (n >> 32);
    *lo = n << 32 | (uint32_t)ll;
}

static int arith_normal(const X87 *x, ArithOp op, extFloat80_t a, extFloat80_t b, Rounded *r) {
    unsigned bits = precision_bits(x);
    if (op == OP_MUL) {
        uint64_t hi, lo;
        int exp = (a.signExp & 0x7fff) + (b.signExp & 0x7fff) - 0x3ffe;
        wide_mul(a.signif, b.signif, &hi, &lo);
        if (!(hi >> 63)) hi = hi << 1 | lo >> 63, lo <<= 1, --exp;
        return round_normal(x, bits, 1, 0x7ffd, sign_of(a) ^ sign_of(b), exp, hi, lo, r);
    }
    if (op == OP_SUB) b.signExp ^= 0x8000;
    else if (op == OP_SUBR) a.signExp ^= 0x8000;
    else if (op != OP_ADD) return 0;
    int ea = a.signExp & 0x7fff, eb = b.signExp & 0x7fff;
    if (ea < eb || (ea == eb && a.signif < b.signif)) { // |a| >= |b|
        extFloat80_t t = a;
        a = b, b = t;
        int e = ea;
        ea = eb, eb = e;
    }
    unsigned d = (unsigned)(ea - eb);
    uint64_t hi = d < 64 ? b.signif >> d : 0, lo; // b at a's exponent
    if (d == 0) lo = 0;
    else if (d < 64) lo = b.signif << (64 - d);
    else if (d == 64) lo = b.signif;
    else if (d < 128) lo = b.signif >> (d - 64) | (b.signif << (128 - d) != 0);
    else lo = 1;
    int sign = sign_of(a);
    if (sign == sign_of(b)) {
        hi += a.signif;
        if (hi < a.signif) lo = hi << 63 | lo >> 1 | (lo & 1), hi = hi >> 1 | UINT64_C(1) << 63, ++ea;
    } else {
        hi = a.signif - hi - (lo != 0), lo = 0 - lo;
        if (!(hi | lo)) { // exactly zero: +0, or -0 rounding down
            *r = (Rounded){x87_ext((x->fcw >> 10 & 3) == 1 ? 0x8000 : 0, 0), 0, 0};
            return 1;
        }
        if (!hi) hi = lo, lo = 0, ea -= 64;
        unsigned n = (unsigned)__builtin_clzll(hi);
        if (n) hi = hi << n | lo >> (64 - n), lo <<= n, ea -= (int)n;
    }
    return round_normal(x, bits, 1, 0x7ffd, sign, ea, hi, lo, r);
}

typedef struct {
    ArithOp op;
    extFloat80_t a, b;
} ArithCtx;

static extFloat80_t arith_again(const void *ctx) {
    const ArithCtx *c = ctx;
    return sf_arith(c->op, c->a, c->b);
}

// The operands' checks every arithmetic instruction makes before computing. Returns 1 when the
// result is decided (*r: indefinite for an unsupported operand), -1 when an unmasked exception
// stops the instruction, 0 to compute.
static int check_operands(X87 *x, extFloat80_t a, extFloat80_t b, extFloat80_t *r) {
    Kind ka = kind(a), kb = kind(b);
    if (ka == K_UNSUPPORTED || kb == K_UNSUPPORTED) {
        set_c1(x, 0);
        if (raise(x, SW_IE)) return -1;
        *r = indefinite();
        return 1;
    }
    if (!is_nan(ka) && !is_nan(kb) && (is_denormal(ka) || is_denormal(kb))) {
        set_c1(x, 0);
        if (raise(x, SW_DE)) return -1;
    }
    return 0;
}

// ST(to) = a op b, rounded by the control word. -1: nothing written.
// A division by zero: its exception, not the denormal operand's.
static int by_zero(ArithOp op, extFloat80_t a, extFloat80_t b) {
    return (op == OP_DIV && kind(b) == K_ZERO) || (op == OP_DIVR && kind(a) == K_ZERO);
}

static int arith(X87 *x, ArithOp op, extFloat80_t a, extFloat80_t b, unsigned to) {
    Rounded fast;
    if (kind(a) == K_NORMAL && kind(b) == K_NORMAL && arith_normal(x, op, a, b, &fast)) {
        rounded(x, &fast);
        put(x, to, fast.v);
        return 0;
    }
    extFloat80_t r;
    int c = by_zero(op, a, b) && kind(a) != K_UNSUPPORTED && kind(b) != K_UNSUPPORTED ? 0 : check_operands(x, a, b, &r);
    if (c < 0) return -1;
    if (c > 0) {
        put(x, to, r);
        return 0;
    }
    ArithCtx ctx = {op, canonical(a), canonical(b)};
    uint_fast8_t prec = precision(x);
    x87_sf_begin(rounding(x), prec);
    r = arith_again(&ctx);
    if (finish(x, r, sf_exceptions(), arith_again, &ctx, prec)) return -1;
    put(x, to, r);
    return 0;
}

// ---- Conversions -------------------------------------------------------------------------------

// A single or a double as an extended value, exactly; a NaN keeps its payload and stays signaling
// (the arithmetic's NaN rules see it as it was). *denormal: it was one.
static extFloat80_t from_f32(uint32_t v, int *denormal) {
    unsigned exp = v >> 23 & 0xff;
    *denormal = 0;
    if (exp && exp != 0xff) // a normal number
        return x87_ext((uint16_t)(v >> 31 << 15 | (exp + 0x3fff - 0x7f)), UINT64_C(1) << 63 | (uint64_t)(v & 0x7fffff) << 40);
    *denormal = exp == 0 && (v & 0x7fffff);
    if ((v & 0x7f800000) == 0x7f800000 && (v & 0x7fffff))
        return x87_ext((uint16_t)(v >> 31 << 15 | 0x7fff), UINT64_C(1) << 63 | (uint64_t)(v & 0x7fffff) << 40);
    float32_t f = {v};
    x87_sf_begin(softfloat_round_near_even, 80);
    return f32_to_extF80(f);
}

static extFloat80_t from_f64(uint64_t v, int *denormal) {
    uint64_t exp = v & UINT64_C(0x7ff0000000000000), frac = v & UINT64_C(0xfffffffffffff);
    *denormal = 0;
    if (exp && exp != UINT64_C(0x7ff0000000000000))
        return x87_ext((uint16_t)(v >> 63 << 15 | ((exp >> 52) + 0x3fff - 0x3ff)), UINT64_C(1) << 63 | frac << 11);
    *denormal = exp == 0 && frac;
    if (exp == UINT64_C(0x7ff0000000000000) && frac)
        return x87_ext((uint16_t)(v >> 63 << 15 | 0x7fff), UINT64_C(1) << 63 | frac << 11);
    float64_t f = {v};
    x87_sf_begin(softfloat_round_near_even, 80);
    return f64_to_extF80(f);
}

static extFloat80_t from_i64(int64_t v) {
    x87_sf_begin(softfloat_round_near_even, 80);
    return i64_to_extF80(v);
}

// The memory operand of D8, DA, DC and DE (the arithmetic), of `fop`.
static extFloat80_t arith_operand(const X87 *x, unsigned op, int *denormal) {
    *denormal = 0;
    switch (op) {
    case 0: return from_f32((uint32_t)x->value, denormal);
    case 2: return from_i64((int32_t)(uint32_t)x->value);
    case 4: return from_f64(x->value, denormal);
    default: return from_i64((int16_t)(uint16_t)x->value);
    }
}

// ---- Comparisons -------------------------------------------------------------------------------

// -1, 0, 1, or 2 for unordered, of canonical values.
static int compare(extFloat80_t a, extFloat80_t b) {
    Kind ka = kind(a), kb = kind(b);
    if (is_nan(ka) || is_nan(kb)) return 2;
    if (ka == K_ZERO && kb == K_ZERO) return 0;
    int sa = sign_of(a), sb = sign_of(b);
    if (sa != sb) return sa ? -1 : 1;
    unsigned ea = a.signExp & 0x7fff, eb = b.signExp & 0x7fff;
    int mag = ea != eb ? (ea < eb ? -1 : 1) : a.signif != b.signif ? (a.signif < b.signif ? -1 : 1) : 0;
    return sa ? -mag : mag;
}

// A comparison's exceptions: of an unsupported or signaling operand always, of any NaN unless
// `unordered_ok` (FUCOM), of a denormal (when none is a NaN). -1: an unmasked one stops it. *res
// is the comparison (2 when invalid).
static int compare_checked(X87 *x, extFloat80_t a, extFloat80_t b, int unordered_ok, int *res) {
    Kind ka = kind(a), kb = kind(b);
    if (ka == K_UNSUPPORTED || kb == K_UNSUPPORTED || ka == K_SNAN || kb == K_SNAN ||
        (!unordered_ok && (is_nan(ka) || is_nan(kb)))) {
        *res = 2; // the condition codes say unordered even when the exception is unmasked
        return raise(x, SW_IE) ? -1 : 0;
    }
    // An unmasked denormal operand stops the instruction, but the condition codes say what the
    // comparison would have.
    int stop = !is_nan(ka) && !is_nan(kb) && (is_denormal(ka) || is_denormal(kb)) && raise(x, SW_DE);
    *res = compare(canonical(a), canonical(b));
    return stop ? -1 : 0;
}

static unsigned compare_cc(int res) {
    switch (res) {
    case -1: return SW_C0;
    case 0: return SW_C3;
    case 1: return 0;
    default: return SW_C0 | SW_C2 | SW_C3;
    }
}

static uint64_t compare_flags(int res) {
    switch (res) {
    case -1: return RF_CF;
    case 0: return RF_ZF;
    case 1: return 0;
    default: return RF_ZF | RF_PF | RF_CF;
    }
}

// ---- Constants ----------------------------------------------------------------------------------

// FLD1 .. FLDZ (D9 E8 .. EE): the constants as the FPU holds them, rounded by the control word:
// where the 64-bit significand is below the true value (`below`), it rounds up toward +inf;
// where above, down toward -inf and zero.
static extFloat80_t constant(const X87 *x, unsigned which) {
    static const struct {
        uint16_t exp;
        uint64_t sig;
        int below; // 1: the significand is the true value truncated; -1: rounded up; 0: exact
    } k[7] = {
        {0x3fff, UINT64_C(0x8000000000000000), 0},  // 1
        {0x4000, UINT64_C(0xd49a784bcd1b8afe), 1},  // log2(10)
        {0x3fff, UINT64_C(0xb8aa3b295c17f0bc), -1}, // log2(e)
        {0x4000, UINT64_C(0xc90fdaa22168c235), -1}, // pi
        {0x3ffd, UINT64_C(0x9a209a84fbcff799), -1}, // log10(2)
        {0x3ffe, UINT64_C(0xb17217f7d1cf79ac), -1}, // ln(2)
        {0, 0, 0},                                  // 0
    };
    uint64_t sig = k[which].sig;
    uint_fast8_t rc = rounding(x);
    if (k[which].below > 0 && rc == softfloat_round_max) sig += 1;
    if (k[which].below < 0 && (rc == softfloat_round_min || rc == softfloat_round_minMag)) sig -= 1;
    return x87_ext(k[which].exp, sig);
}

// ---- The instructions ---------------------------------------------------------------------------

// The memory forms' result of an unmasked exception: the instruction's FOP and its operand's address.
static void note_operand(X87 *x, unsigned fop, int mem, uint64_t addr) {
    x->fop = (uint16_t)fop;
    if (mem) x->fdp = addr;
}

// Pushes v, or what a stack overflow leaves. -1 when an unmasked exception stops it.
static int push_checked(X87 *x, extFloat80_t v, int (*prepare)(X87 *, extFloat80_t *, const void *), const void *ctx) {
    if (!empty(x, 7)) {
        if (stack_fault(x, 1)) return -1;
        push(x, indefinite());
        return 0;
    }
    set_c1(x, 0);
    if (prepare && prepare(x, &v, ctx)) return -1;
    push(x, v);
    return 0;
}

// FLD of a single or a double: a signaling NaN is invalid and loads quiet, a denormal is a
// denormal operand, and loads even when that exception is unmasked (as on this CPU).
static int prepare_float_load(X87 *x, extFloat80_t *v, const void *ctx) {
    int denormal = *(const int *)ctx;
    if (kind(*v) == K_SNAN) {
        if (raise(x, SW_IE)) return -1;
        *v = quiet(*v);
    } else if (denormal) {
        raise(x, SW_DE);
    }
    return 0;
}

// Stores of ST(0): what goes to memory, and its exceptions.
static void out_bytes(X87 *x, uint64_t v, unsigned n) {
    if (n == 4) wr32(x->out, (uint32_t)v);
    else if (n == 8) wr64(x->out, v);
    else wr16(x->out, (uint16_t)v);
}

typedef struct {
    int kind; // 0 single, 1 double, 2 int16, 3 int32, 4 int64; +8: truncating (FISTTP)
    extFloat80_t a;
} StoreCtx;

static extFloat80_t ext_of_bits(uint64_t bits, int k) {
    // Only for the round-up check's comparison: the stored bits as a value to compare by identity.
    return x87_ext((uint16_t)k, bits);
}

static uint64_t convert_store(const StoreCtx *c) {
    switch (c->kind & 7) {
    case 0: return extF80_to_f32(c->a).v;
    case 1: return extF80_to_f64(c->a).v;
    case 2: case 3: {
        int32_t v = c->kind & 8 ? extF80_to_i32_r_minMag(c->a, true) : extF80_to_i32(c->a, softfloat_roundingMode, true);
        if ((c->kind & 7) == 2 && (v < -32768 || v > 32767)) {
            softfloat_exceptionFlags = (uint_fast8_t)((softfloat_exceptionFlags & ~softfloat_flag_inexact) | softfloat_flag_invalid);
            return 0x8000;
        }
        return (uint32_t)v & ((c->kind & 7) == 2 ? 0xffffu : 0xffffffffu);
    }
    default:
        return (uint64_t)(c->kind & 8 ? extF80_to_i64_r_minMag(c->a, true) : extF80_to_i64(c->a, softfloat_roundingMode, true));
    }
}

static extFloat80_t store_again(const void *ctx) {
    const StoreCtx *c = ctx;
    return ext_of_bits(convert_store(c), c->kind);
}

static const unsigned store_size[5] = {4, 8, 2, 4, 8};
static const uint64_t store_indefinite[5] = {0xffc00000u, UINT64_C(0xfff8000000000000), 0x8000, 0x80000000u,
                                             UINT64_C(0x8000000000000000)};

// FST of a normal number that is one as a single or a double too (round_normal).
static int store_normal(const X87 *x, int k, extFloat80_t a, uint64_t *bits, Rounded *r) {
    int bias = k == 0 ? 0x7f : 0x3ff;
    if (k > 1 || !round_normal(x, k == 0 ? 24 : 53, 0x3fff - bias + 1, 0x3fff + bias, sign_of(a), a.signExp & 0x7fff,
                               a.signif, 0, r)) return 0;
    uint64_t sign = (uint64_t)sign_of(r->v), exp = (uint64_t)((r->v.signExp & 0x7fff) - 0x3fff + bias);
    *bits = k == 0 ? sign << 31 | exp << 23 | (r->v.signif >> 40 & 0x7fffff)
                   : sign << 63 | exp << 52 | (r->v.signif >> 11 & UINT64_C(0xfffffffffffff));
    return 1;
}

// FST, FIST, FISTTP (to memory) of ST(0); pops after when `do_pop`.
static void store_value(X87 *x, int k, int do_pop) {
    unsigned size = store_size[k & 7];
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return;
        out_bytes(x, store_indefinite[k & 7], size);
        x->store = 1;
        if (do_pop) pop(x);
        return;
    }
    extFloat80_t a = get(x, 0);
    Kind ka = kind(a);
    set_c1(x, 0);
    Rounded fast;
    uint64_t normal;
    if (ka == K_NORMAL && store_normal(x, k, a, &normal, &fast)) {
        rounded(x, &fast);
        out_bytes(x, normal, size);
    } else if (ka == K_UNSUPPORTED) {
        if (raise(x, SW_IE)) return;
        out_bytes(x, store_indefinite[k & 7], size);
    } else {
        StoreCtx ctx = {k, canonical(a)};
        x87_sf_begin(rounding(x), 80);
        uint64_t bits = convert_store(&ctx);
        unsigned e = sf_exceptions();
        if ((k & 7) >= 2 && (e & SW_IE)) bits = store_indefinite[k & 7], e &= ~(unsigned)SW_PE;
        if (e & SW_IE) {
            if (raise(x, SW_IE)) return;
            e &= ~(unsigned)SW_IE;
        }
        // An unmasked overflow or underflow stores nothing either, and is not inexact.
        if (e & (SW_OE | SW_UE) & ~x->fcw) {
            raise(x, e & (SW_OE | SW_UE));
            return;
        }
        finish(x, ext_of_bits(bits, k), e, store_again, &ctx, 80);
        out_bytes(x, bits, size);
    }
    x->store = 1;
    if (do_pop) pop(x);
}

// FBSTP: ST(0) rounded to an integer, as 18 packed decimal digits and a sign.
static void store_bcd(X87 *x) {
    static const unsigned char indefinite_bcd[10] = {0, 0, 0, 0, 0, 0, 0, 0xc0, 0xff, 0xff};
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return;
        memcpy(x->out, indefinite_bcd, 10);
        x->store = 1;
        pop(x);
        return;
    }
    extFloat80_t a = get(x, 0);
    Kind ka = kind(a);
    set_c1(x, 0);
    int bad = ka == K_UNSUPPORTED || is_nan(ka) || ka == K_INF;
    uint64_t n = 0;
    int negative = sign_of(a);
    if (!bad) {
        x87_sf_begin(rounding(x), 80);
        extFloat80_t r = extF80_roundToInt(canonical(a), softfloat_roundingMode, true);
        unsigned e = sf_exceptions();
        unsigned exp = r.signExp & 0x7fff;
        if (kind(r) != K_ZERO && (exp > 0x3fff + 59 || (n = r.signif >> (0x3fff + 63 - exp)) > UINT64_C(999999999999999999)))
            bad = 1;
        else {
            if (kind(r) == K_ZERO) n = 0;
            int up = 0;
            if ((e & SW_PE) && rounding(x) != softfloat_round_minMag) {
                x87_sf_begin(softfloat_round_minMag, 80);
                up = !same(extF80_roundToInt(canonical(a), softfloat_round_minMag, false), r);
            }
            set_c1(x, up);
            raise(x, e);
        }
    }
    if (bad) {
        if (raise(x, SW_IE)) return;
        memcpy(x->out, indefinite_bcd, 10);
    } else {
        for (unsigned i = 0; i < 9; ++i) {
            unsigned lo = (unsigned)(n % 10);
            n /= 10;
            unsigned hi = (unsigned)(n % 10);
            n /= 10;
            x->out[i] = (unsigned char)(hi << 4 | lo);
        }
        x->out[9] = negative ? 0x80 : 0;
    }
    x->store = 1;
    pop(x);
}

static extFloat80_t load_bcd(const unsigned char *p) {
    int64_t n = 0;
    for (unsigned i = 9; i-- > 0;) n = n * 100 + (p[i] >> 4) * 10 + (p[i] & 15);
    extFloat80_t v = from_i64(n);
    if (p[9] & 0x80) v.signExp |= 0x8000;
    return v;
}

// ---- Operations on ST(0) (D9 E0 .. FF) ---------------------------------------------------------

static int unary_operand(X87 *x, extFloat80_t *a) {
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return -1;
        *a = indefinite();
        return 1;
    }
    *a = get(x, 0);
    return 0;
}

typedef struct {
    int which; // 0 sqrt, 1 round to integer
    extFloat80_t a;
} UnaryCtx;

static extFloat80_t unary_again(const void *ctx) {
    const UnaryCtx *c = ctx;
    return c->which ? extF80_roundToInt(c->a, softfloat_roundingMode, true) : extF80_sqrt(c->a);
}

// FSQRT and FRNDINT.
static void sqrt_or_round(X87 *x, int which) {
    extFloat80_t a;
    int u = unary_operand(x, &a);
    if (u < 0) return;
    if (u > 0) {
        put(x, 0, a);
        set_valid(x, 0);
        return;
    }
    Kind k = kind(a);
    set_c1(x, 0);
    if (k == K_UNSUPPORTED) {
        if (raise(x, SW_IE)) return;
        put(x, 0, indefinite());
        return;
    }
    if (!which && sign_of(a) && k != K_ZERO && !is_nan(k)) { // the square root of a negative: no DE
        set_c1(x, 0);
        if (raise(x, SW_IE)) return;
        put(x, 0, indefinite());
        return;
    }
    if (is_denormal(k) && raise(x, SW_DE)) return;
    UnaryCtx ctx = {which, canonical(a)};
    uint_fast8_t prec = which ? 80 : precision(x);
    x87_sf_begin(rounding(x), prec);
    extFloat80_t r = unary_again(&ctx);
    if (finish(x, r, sf_exceptions(), unary_again, &ctx, prec)) return;
    put(x, 0, r);
}

// FSCALE: ST(0) * 2^trunc(ST(1)).
static void fscale(X87 *x) {
    if (empty(x, 0) || empty(x, 1)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite());
        set_valid(x, 0);
        return;
    }
    extFloat80_t a = get(x, 0), b = get(x, 1), r;
    set_c1(x, 0);
    int c = check_operands(x, a, b, &r);
    if (c < 0) return;
    if (c > 0) {
        put(x, 0, r);
        return;
    }
    a = canonical(a), b = canonical(b);
    Kind ka = kind(a), kb = kind(b);
    if (is_nan(ka) || is_nan(kb)) {
        x87_sf_begin(softfloat_round_near_even, 80);
        struct uint128 n = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, b.signExp, b.signif);
        if (softfloat_exceptionFlags & softfloat_flag_invalid && raise(x, SW_IE)) return;
        put(x, 0, x87_ext((uint16_t)n.v64, n.v0));
        return;
    }
    int sa = sign_of(a), sb = sign_of(b);
    if (kb == K_INF) {
        if ((ka == K_ZERO && !sb) || (ka == K_INF && sb)) { // 0 * 2^inf, inf * 2^-inf
            if (raise(x, SW_IE)) return;
            put(x, 0, indefinite());
            return;
        }
        if (ka == K_ZERO || ka == K_INF) return;            // unchanged
        put(x, 0, sb ? x87_ext((uint16_t)(sa << 15), 0) : x87_ext((uint16_t)(sa << 15 | 0x7fff), UINT64_C(1) << 63));
        return;
    }
    if (ka == K_ZERO || ka == K_INF) return;
    // The scale: ST(1) truncated, as far as it can matter.
    int32_t n = 0;
    unsigned eb = b.signExp & 0x7fff;
    if (kb != K_ZERO && eb >= 0x3fff) n = eb > 0x3fff + 16 ? 0x10000 : (int32_t)(b.signif >> (0x3fff + 63 - eb));
    if (sb) n = -n;
    unsigned ea = a.signExp & 0x7fff;
    int32_t exp = ka == K_DENORMAL ? 1 : (int32_t)ea;
    x87_sf_begin(rounding(x), 80);
    r = softfloat_normRoundPackToExtF80((bool)sa, exp + n, a.signif, 0, 80);
    unsigned e = sf_exceptions();
    int up = 0;
    if ((e & SW_PE) && rounding(x) != softfloat_round_minMag) {
        x87_sf_begin(softfloat_round_minMag, 80);
        up = !same(softfloat_normRoundPackToExtF80((bool)sa, exp + n, a.signif, 0, 80), r);
    }
    if ((e & SW_OE) && kind(r) == K_INF) up = 1; // out of range even adjusted
    set_c1(x, up);
    raise(x, e);
    put(x, 0, r);
}

// FXTRACT: ST(0) becomes its exponent, and its significand is pushed.
static void fxtract(X87 *x) {
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite());
        set_valid(x, 0);
        push(x, indefinite()); // whether or not ST(7) is empty
        return;
    }
    if (!empty(x, 7)) {
        if (stack_fault(x, 1)) return;
        put(x, 0, indefinite());
        push(x, indefinite());
        return;
    }
    extFloat80_t a = get(x, 0), exp, sig;
    Kind k = kind(a);
    set_c1(x, 0);
    switch (k) {
    case K_UNSUPPORTED:
        if (raise(x, SW_IE)) return;
        exp = sig = indefinite();
        break;
    case K_SNAN:
        if (raise(x, SW_IE)) return;
        exp = sig = quiet(a);
        break;
    case K_QNAN: exp = sig = a; break;
    case K_INF:
        exp = x87_ext(0x7fff, UINT64_C(1) << 63);
        sig = a;
        break;
    case K_ZERO:
        if (raise(x, SW_ZE)) return;
        exp = x87_ext(0xffff, UINT64_C(1) << 63);
        sig = a;
        break;
    default: {
        if (is_denormal(k) && raise(x, SW_DE)) return;
        extFloat80_t c = canonical(a);
        int32_t e = (int32_t)(c.signExp & 0x7fff);
        uint64_t s = c.signif;
        if (e == 0) { // denormal: normalize (its exponent is 1)
            struct exp32_sig64 n = softfloat_normSubnormalExtF80Sig(s);
            e = 1 + n.exp, s = n.sig;
        }
        exp = from_i64(e - 0x3fff);
        sig = x87_ext((uint16_t)((c.signExp & 0x8000) | 0x3fff), s);
        break;
    }
    }
    put(x, 0, exp);
    push(x, sig);
}

// FPREM and FPREM1: the partial remainder of ST(0) by ST(1), and the quotient's low bits.
static void fprem(X87 *x, int ieee) {
    // Where it computes no remainder (a stack fault, an invalid operand, a NaN), C2 and C1 are
    // cleared and C0 and C3 kept.
    x->fsw &= (uint16_t)~SW_C2;
    if (empty(x, 0) || empty(x, 1)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite());
        set_valid(x, 0);
        return;
    }
    extFloat80_t a = get(x, 0), b = get(x, 1), r;
    set_c1(x, 0);
    {
        // An infinite dividend or a zero divisor is invalid before an operand is denormal.
        Kind ka = kind(a), kb = kind(b);
        if (ka == K_INF || kb == K_ZERO) {
            if (is_nan(ka) || is_nan(kb) || ka == K_UNSUPPORTED || kb == K_UNSUPPORTED) goto checks;
            if (raise(x, SW_IE)) return;
            put(x, 0, indefinite());
            return;
        }
    }
checks:;
    int c = check_operands(x, a, b, &r);
    if (c < 0) return;
    if (c > 0) {
        put(x, 0, r);
        return;
    }
    a = canonical(a), b = canonical(b);
    Kind ka = kind(a), kb = kind(b);
    if (is_nan(ka) || is_nan(kb)) {
        x87_sf_begin(softfloat_round_near_even, 80);
        struct uint128 n = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, b.signExp, b.signif);
        if (softfloat_exceptionFlags & softfloat_flag_invalid && raise(x, SW_IE)) return;
        put(x, 0, x87_ext((uint16_t)n.v64, n.v0));
        set_c1(x, 0);
        return;
    }
    if (ka == K_INF || kb == K_ZERO) {
        if (raise(x, SW_IE)) return;
        put(x, 0, indefinite());
        set_c1(x, 0);
        return;
    }
    if (ka == K_ZERO || kb == K_INF) { // the remainder is ST(0), canonical
        set_cc(x, 0);
        put(x, 0, a);
        return;
    }
    int32_t ea = (int32_t)(a.signExp & 0x7fff), eb = (int32_t)(b.signExp & 0x7fff);
    uint64_t ma = a.signif, mb = b.signif;
    if (ea == 0) { // denormals: normalized (their exponent is 1)
        struct exp32_sig64 n = softfloat_normSubnormalExtF80Sig(ma);
        ea = 1 + n.exp, ma = n.sig;
    }
    if (eb == 0) {
        struct exp32_sig64 n = softfloat_normSubnormalExtF80Sig(mb);
        eb = 1 + n.exp, mb = n.sig;
    }
    int sign = sign_of(a);
    int32_t d = ea - eb;
    uint64_t q = 0, rem = ma;
    int32_t rexp = ea;
    unsigned cc = 0;
    if (d >= 64) {
        // A partial remainder: reduces the exponent by 32 to 63 bits, then C2 says to go on.
        int32_t n = (d & 31) | 32;
        for (int32_t i = 0; i <= n; ++i) {
            if (i) {
                int carry = (int)(rem >> 63);
                rem <<= 1;
                q <<= 1;
                if (carry || rem >= mb) rem -= mb, q |= 1;
            } else if (rem >= mb) {
                rem -= mb, q = 1;
            }
        }
        rexp = ea - n;
        cc = SW_C2;
    } else if (d >= 0) {
        for (int32_t i = 0; i <= d; ++i) {
            if (i) {
                int carry = (int)(rem >> 63);
                rem <<= 1;
                q <<= 1;
                if (carry || rem >= mb) rem -= mb, q |= 1;
            } else if (rem >= mb) {
                rem -= mb, q = 1;
            }
        }
        rexp = eb;
        if (ieee && (rem > mb - rem || (rem == mb - rem && (q & 1)))) {
            rem = mb - rem;
            q += 1;
            sign = !sign;
        }
    } else if (ieee && d == -1 && ma > mb) {
        // |a| between |b|/2 and |b|: the nearest quotient is 1, and a - b is (2 mb - ma) 2^(eb - 1)
        // exactly; 2 mb - ma < mb, so the sum wraps to it.
        rem = mb - ma + mb;
        rexp = eb - 1;
        q = 1;
        sign = !sign;
    }
    if (!(cc & SW_C2)) cc = (q & 1 ? SW_C1 : 0) | (q & 2 ? SW_C3 : 0) | (q & 4 ? SW_C0 : 0);
    set_cc(x, cc);
    if (rem == 0) {
        put(x, 0, x87_ext((uint16_t)(sign_of(get(x, 0)) << 15), 0));
        return;
    }
    x87_sf_begin(rounding(x), 80);
    r = softfloat_normRoundPackToExtF80((bool)sign, rexp, rem, 0, 80);
    raise(x, sf_exceptions());
    put(x, 0, r);
}

// FXAM: the class of ST(0) in C3, C2, C0, its sign in C1.
static void fxam(X87 *x) {
    extFloat80_t a = get(x, 0);
    unsigned cc = sign_of(a) ? SW_C1 : 0;
    if (empty(x, 0)) cc |= SW_C3 | SW_C0;
    else
        switch (kind(a)) {
        case K_UNSUPPORTED: break;
        case K_QNAN: case K_SNAN: cc |= SW_C0; break;
        case K_NORMAL: cc |= SW_C2; break;
        case K_INF: cc |= SW_C2 | SW_C0; break;
        case K_ZERO: cc |= SW_C3; break;
        default: cc |= SW_C3 | SW_C2; break; // denormal, pseudo-denormal
        }
    set_cc(x, cc);
}

// ---- Transcendental functions ------------------------------------------------------------------

// Finishes a transcendental result: SoftFloat's flags from its rounding, C1 not computed (0).
static void transcendental_flags(X87 *x) {
    unsigned e = sf_exceptions();
    set_c1(x, 0);
    raise(x, e);
}

// Specials common to the one-operand functions: an unsupported or NaN operand. 1 when decided
// (*r set; or -1 when an unmasked exception stops it), 0 to compute.
static int nan_operand(X87 *x, extFloat80_t a, extFloat80_t *r) {
    Kind k = kind(a);
    if (k == K_UNSUPPORTED) {
        if (raise(x, SW_IE)) return -1;
        *r = indefinite();
        return 1;
    }
    if (k == K_SNAN) {
        if (raise(x, SW_IE)) return -1;
        *r = quiet(a);
        return 1;
    }
    if (k == K_QNAN) {
        *r = a;
        return 1;
    }
    return 0;
}

static int two_nan_operands(X87 *x, extFloat80_t a, extFloat80_t b, extFloat80_t *r) {
    Kind ka = kind(a), kb = kind(b);
    if (ka == K_UNSUPPORTED || kb == K_UNSUPPORTED) {
        if (raise(x, SW_IE)) return -1;
        *r = indefinite();
        return 1;
    }
    if (is_nan(ka) || is_nan(kb)) {
        x87_sf_begin(softfloat_round_near_even, 80);
        struct uint128 n = softfloat_propagateNaNExtF80UI(a.signExp, a.signif, b.signExp, b.signif);
        if (softfloat_exceptionFlags & softfloat_flag_invalid && raise(x, SW_IE)) return -1;
        *r = x87_ext((uint16_t)n.v64, n.v0);
        return 1;
    }
    return 0;
}

static const uint16_t TWO63_EXP = 0x3fff + 63;

// FSIN, FCOS, FSINCOS (which = 0, 1, 2) and FPTAN (3).
static void trig(X87 *x, int which) {
    // C2 says whether the operand was in range; C0 and C3 are kept.
    x->fsw &= (uint16_t)~SW_C2;
    int pushes = which >= 2;
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite());
        set_valid(x, 0);
        if (pushes && empty(x, 7)) push(x, indefinite());
        return;
    }
    if (pushes && !empty(x, 7)) {
        if (stack_fault(x, 1)) return;
        put(x, 0, indefinite());
        push(x, indefinite());
        return;
    }
    extFloat80_t a = get(x, 0), r;
    set_c1(x, 0);
    int s = nan_operand(x, a, &r);
    if (s < 0) return;
    Kind k = kind(a);
    if (!s && k == K_INF) {
        if (raise(x, SW_IE)) return;
        r = indefinite();
        s = 1;
    }
    if (s) {
        put(x, 0, r);
        if (pushes) push(x, r);
        return;
    }
    if ((a.signExp & 0x7fff) >= TWO63_EXP) { // out of range: C2, ST(0) as it was
        x->fsw |= SW_C2;
        return;
    }
    if (is_denormal(k) && raise(x, SW_DE)) return;
    a = canonical(a);
    uint_fast8_t rc = rounding(x);
    if (k == K_ZERO || k == K_DENORMAL) {
        // sin x = tan x = x for so small an x, inexact unless 0; cos x = 1, inexact unless 0.
        extFloat80_t one = x87_ext(0x3fff, UINT64_C(1) << 63);
        x87_sf_begin(rc, 80);
        if (k == K_DENORMAL) {
            softfloat_exceptionFlags = softfloat_flag_inexact | softfloat_flag_underflow;
            if (which == 1 || which == 2) {
                // cos: 1 - tiny, rounded
                if (rc == softfloat_round_min || rc == softfloat_round_minMag)
                    one = x87_ext(0x3ffe, UINT64_C(0xffffffffffffffff));
            }
        }
        unsigned e = sf_exceptions();
        raise(x, which == 1 ? e & ~(unsigned)SW_UE : e);
        switch (which) {
        case 0: put(x, 0, a); break;
        case 1: put(x, 0, one); break;
        case 2: put(x, 0, a), push(x, one); break;
        default: put(x, 0, a), push(x, x87_ext(0x3fff, UINT64_C(1) << 63)); break;
        }
        return;
    }
    if (which == 3) {
        r = x87_math_tan(a, rc);
        transcendental_flags(x);
        put(x, 0, r);
        push(x, x87_ext(0x3fff, UINT64_C(1) << 63));
        return;
    }
    extFloat80_t sn, cs;
    x87_math_sincos(a, rc, &sn, &cs);
    transcendental_flags(x);
    switch (which) {
    case 0: put(x, 0, sn); break;
    case 1: put(x, 0, cs); break;
    default: put(x, 0, sn), push(x, cs); break;
    }
}

// F2XM1.
static void f2xm1(X87 *x) {
    extFloat80_t a, r;
    int u = unary_operand(x, &a);
    if (u < 0) return;
    if (u > 0) {
        put(x, 0, a);
        set_valid(x, 0);
        return;
    }
    int s = nan_operand(x, a, &r);
    if (s < 0) return;
    if (!s) {
        Kind k = kind(a);
        set_c1(x, 0);
        if (k == K_INF) {
            r = sign_of(a) ? x87_ext(0xbfff, UINT64_C(1) << 63) : a;
        } else if (k == K_ZERO) {
            r = a;
        } else if ((a.signExp & 0x7fff) >= 0x4000) {
            return; // |x| >= 2, outside the domain: ST(0) stays as it is, as on this CPU
        } else {
            if (is_denormal(k) && raise(x, SW_DE)) return;
            if (k == K_DENORMAL) {
                // 2^x - 1 = x ln 2 for so small an x
                extFloat80_t ln2 = x87_ext(0x3ffe, UINT64_C(0xb17217f7d1cf79ac));
                x87_sf_begin(rounding(x), 80);
                r = extF80_mul(canonical(a), ln2);
                softfloat_exceptionFlags |= softfloat_flag_inexact;
                transcendental_flags(x);
            } else {
                r = x87_math_exp2m1(canonical(a), rounding(x));
                transcendental_flags(x);
            }
        }
    }
    put(x, 0, r);
}

// FPATAN, FYL2X, FYL2XP1: ST(1) = f(ST(1), ST(0)), then a pop.
static void binary_math(X87 *x, int which) {
    if (empty(x, 0) || empty(x, 1)) {
        if (stack_fault(x, 0)) return;
        put(x, 1, indefinite());
        set_valid(x, 1);
        pop(x);
        return;
    }
    extFloat80_t a = get(x, 0), b = get(x, 1), r;
    set_c1(x, 0);
    int s = two_nan_operands(x, b, a, &r);
    if (s < 0) return;
    if (!s) {
        Kind ka = kind(a), kb = kind(b);
        // The logarithm of a negative is invalid before its operands are denormal.
        int invalid = which == 1 && sign_of(a) && ka != K_ZERO;
        // That of zero divides by zero whatever it is multiplied by.
        int divides = which == 1 && ka == K_ZERO;
        if (!invalid && !divides && (is_denormal(ka) || is_denormal(kb)) && raise(x, SW_DE)) return;
        a = canonical(a), b = canonical(b);
        int sa = sign_of(a), sb = sign_of(b);
        uint_fast8_t rc = rounding(x);
        extFloat80_t inf = x87_ext(0x7fff, UINT64_C(1) << 63), zero = x87_ext(0, 0);
        extFloat80_t pi = x87_ext(0x4000, UINT64_C(0xc90fdaa22168c235)), pi2 = x87_ext(0x3fff, UINT64_C(0xc90fdaa22168c235)),
                     pi4 = x87_ext(0x3ffe, UINT64_C(0xc90fdaa22168c235)), pi34 = x87_ext(0x4000, UINT64_C(0x96cbe3f9990e91a8));
        if (which == 0) { // atan2(b, a)
            if (ka == K_INF || kb == K_INF || kb == K_ZERO || ka == K_ZERO) {
                x87_sf_begin(rc, 80);
                if (kb == K_ZERO && ka != K_INF) {
                    r = sa ? pi : zero; // atan2(+-0, x<0 or -0) = +-pi; (+-0, x>0 or +0) = +-0
                    if (sa) softfloat_exceptionFlags |= softfloat_flag_inexact;
                } else if (kb == K_INF && ka == K_INF) {
                    r = sa ? pi34 : pi4;
                    softfloat_exceptionFlags |= softfloat_flag_inexact;
                } else if (kb == K_INF || ka == K_ZERO) {
                    r = pi2;
                    softfloat_exceptionFlags |= softfloat_flag_inexact;
                } else { // a infinite, b finite nonzero
                    r = sa ? pi : zero;
                    if (sa) softfloat_exceptionFlags |= softfloat_flag_inexact;
                }
                r.signExp = (uint16_t)((r.signExp & 0x7fff) | sb << 15);
                transcendental_flags(x);
            } else {
                r = x87_math_atan2(b, a, rc);
                transcendental_flags(x);
            }
        } else if (which == 1) { // b * log2(a)
            if (sa && ka != K_ZERO) {
                if (raise(x, SW_IE)) return;
                r = indefinite();
            } else if (ka == K_ZERO) {
                if (kb == K_ZERO) {
                    if (raise(x, SW_IE)) return;
                    r = indefinite();
                } else {
                    if (kb != K_INF && raise(x, SW_ZE)) return;
                    r = inf;
                    r.signExp |= (uint16_t)(!sb << 15);
                }
            } else if (ka == K_INF) {
                if (kb == K_ZERO) {
                    if (raise(x, SW_IE)) return;
                    r = indefinite();
                } else {
                    r = inf;
                    r.signExp |= (uint16_t)(sb << 15);
                }
            } else if (kb == K_INF) {
                int c = compare(a, x87_ext(0x3fff, UINT64_C(1) << 63));
                if (c == 0) {
                    if (raise(x, SW_IE)) return;
                    r = indefinite();
                } else {
                    r = inf;
                    r.signExp |= (uint16_t)((sb ^ (c < 0)) << 15);
                }
            } else if (kb == K_ZERO) {
                int c = compare(a, x87_ext(0x3fff, UINT64_C(1) << 63));
                r = zero;
                r.signExp |= (uint16_t)((sb ^ (c < 0)) << 15);
            } else {
                r = x87_math_ylog2x(b, a, rc);
                transcendental_flags(x);
            }
        } else { // b * log2(1 + a)
            if (ka == K_INF) {
                if (sa || kb == K_ZERO) {
                    if (raise(x, SW_IE)) return;
                    r = indefinite();
                } else {
                    r = inf;
                    r.signExp |= (uint16_t)(sb << 15);
                }
            } else if (kb == K_INF) {
                if (ka == K_ZERO) {
                    if (raise(x, SW_IE)) return;
                    r = indefinite();
                } else {
                    r = inf;
                    r.signExp |= (uint16_t)((sb ^ sa) << 15);
                }
            } else if (ka == K_ZERO || kb == K_ZERO) {
                r = zero;
                r.signExp |= (uint16_t)((sb ^ sa) << 15);
            } else {
                r = x87_math_ylog2xp1(b, a, rc);
                transcendental_flags(x);
            }
        }
    }
    put(x, 1, r);
    pop(x);
}

// ---- The environment ---------------------------------------------------------------------------

// The tag word of FNSTENV and FNSAVE: two bits a physical register, from what it holds.
static uint16_t full_tag(const X87 *x) {
    uint16_t tw = 0;
    for (unsigned p = 0; p < 8; ++p) {
        unsigned tag = 3;
        if (x->ftw >> p & 1) {
            extFloat80_t v = register_at(image_register(x, p));
            switch (kind(v)) {
            case K_NORMAL: tag = 0; break;
            case K_ZERO: tag = 1; break;
            default: tag = 2; break;
            }
        }
        tw |= (uint16_t)(tag << (2 * p));
    }
    return tw;
}

static uint16_t status(const X87 *x) { return (uint16_t)(x->fsw | x->top << 11 | es_bits(x->fsw, x->fcw)); }

// The selectors of FIP and FDP, as FNSTENV, FNSAVE and the 32-bit FXSAVE store them: Intel's 0
// (CPUID's "FPU CS and FPU DS deprecated"); AMD's the code segment of the last non-control
// instruction and the data segment of the last with a memory operand (APM vol. 1, 6.3.5), here
// Linux's user segments (the interpreter keeps no others): 0x23 and 0x2b in 32-bit code, 0x33 and
// 0 in 64-bit code (measured on Zen 4c), and 0 where the pointer is 0 (FNINIT's)
// (refactor/37-ir.md, 11.6).
static void selectors(const X87 *x, const X86CpuState *s, uint16_t *fcs, uint16_t *fds) {
    *fcs = *fds = 0;
    if (x86_cpu_vendor(s) != GUEST_CPU_VENDOR_AMD) return;
    *fcs = x->fip ? (s->compat ? 0x23 : 0x33) : 0;
    *fds = x->fdp && s->compat ? 0x2b : 0;
}

// FNSTENV's 28 bytes (the protected-mode layout of 32 bits, which 64-bit mode uses), or 14 (o16).
static unsigned store_env(const X87 *x, unsigned char *p, int o16, const X86CpuState *s) {
    uint16_t fcs, fds;
    selectors(x, s, &fcs, &fds);
    if (o16) {
        wr16(p, x->fcw), wr16(p + 2, status(x)), wr16(p + 4, full_tag(x)), wr16(p + 6, (uint16_t)x->fip);
        wr16(p + 8, fcs), wr16(p + 10, (uint16_t)x->fdp), wr16(p + 12, fds);
        return 14;
    }
    wr32(p, 0xffff0000u | x->fcw);
    wr32(p + 4, 0xffff0000u | status(x));
    wr32(p + 8, 0xffff0000u | full_tag(x));
    wr32(p + 12, (uint32_t)x->fip);
    wr32(p + 16, (uint32_t)x->fop << 16 | fcs);
    wr32(p + 20, (uint32_t)x->fdp);
    wr32(p + 24, 0xffff0000u | fds);
    return 28;
}

static unsigned load_env(X87 *x, const unsigned char *p, int o16) {
    uint16_t fcw = rd16(p), fsw = rd16(p + (o16 ? 2 : 4)), tw = rd16(p + (o16 ? 4 : 8));
    x->fcw = (uint16_t)((fcw & CW_KEPT) | CW_RESERVED_ONE);
    x->top = (fsw >> 11) & 7;
    x->fsw = fsw & (uint16_t)~(SW_TOP | SW_ES | SW_B);
    x->ftw = 0;
    for (unsigned p8 = 0; p8 < 8; ++p8)
        if ((tw >> (2 * p8) & 3) != 3) x->ftw |= (uint8_t)(1u << p8);
    if (o16) {
        x->fip = rd16(p + 6);
        x->fdp = rd16(p + 10);
        x->fop = 0;
        return 14;
    }
    x->fip = rd32(p + 12);
    x->fop = (uint16_t)(rd32(p + 16) >> 16 & 0x7ff);
    x->fdp = rd32(p + 20);
    return 28;
}

static void finit(X87 *x) {
    x->fcw = 0x37f;
    x->fsw = 0;
    x->top = 0;
    x->ftw = 0;
    x->fop = 0;
    x->fip = x->fdp = 0;
}

// ---- Decoding ----------------------------------------------------------------------------------

int x86_x87_memory_bytes(unsigned fop, int mem, int o16, unsigned *load_bytes, unsigned *store_bytes) {
    unsigned op = fop >> 8 & 7, reg = fop >> 3 & 7, modrm = fop & 0xff;
    *load_bytes = *store_bytes = 0;
    if (!mem) {
        switch (op) {
        case 1: // D1..D7, E2, E3, E6, E7, EF
            return (modrm >= 0xd1 && modrm <= 0xd7) || modrm == 0xe2 || modrm == 0xe3 || modrm == 0xe6 ||
                           modrm == 0xe7 || modrm == 0xef
                       ? -1
                       : 0;
        case 2: return modrm < 0xe0 || modrm == 0xe9 ? 0 : -1;                       // FCMOVcc, FUCOMPP
        case 3: return (modrm >= 0xe5 && modrm <= 0xe7) || modrm >= 0xf8 ? -1 : 0;   // FCMOVNcc .. FCOMI
        case 5: return modrm >= 0xf0 ? -1 : 0;                                       // FFREE .. FUCOMP
        case 6: return modrm == 0xd8 || (modrm >= 0xda && modrm <= 0xdf) ? -1 : 0;   // FCOMPP is D9
        case 7: return (modrm >= 0xe1 && modrm <= 0xe7) || modrm >= 0xf8 ? -1 : 0;   // FNSTSW AX is E0
        default: return 0;
        }
    }
    static const signed char sizes[8][8] = {
        // D8: m32fp arithmetic
        {4, 4, 4, 4, 4, 4, 4, 4},
        // D9: FLD m32, -, FST m32, FSTP m32, FLDENV, FLDCW, FNSTENV, FNSTCW
        {4, -1, -4, -4, 28, 2, -28, -2},
        // DA: m32int arithmetic
        {4, 4, 4, 4, 4, 4, 4, 4},
        // DB: FILD m32, FISTTP m32, FIST m32, FISTP m32, -, FLD m80, -, FSTP m80
        {4, -4, -4, -4, -1, 10, -1, -10},
        // DC: m64fp arithmetic
        {8, 8, 8, 8, 8, 8, 8, 8},
        // DD: FLD m64, FISTTP m64, FST m64, FSTP m64, FRSTOR, -, FNSAVE, FNSTSW
        {8, -8, -8, -8, 108, -1, -108, -2},
        // DE: m16int arithmetic
        {2, 2, 2, 2, 2, 2, 2, 2},
        // DF: FILD m16, FISTTP m16, FIST m16, FISTP m16, FBLD, FILD m64, FBSTP, FISTP m64
        {2, -2, -2, -2, 10, 8, -10, -8},
    };
    int n = sizes[op][reg];
    if (n == -1) return -1;
    if (o16 && (n == 28 || n == -28)) n = n > 0 ? 14 : -14;
    if (o16 && (n == 108 || n == -108)) n = n > 0 ? 94 : -94;
    if (n > 0) *load_bytes = (unsigned)n;
    else *store_bytes = (unsigned)-n;
    return 0;
}

int x86_x87_is_control(unsigned fop, int mem) {
    unsigned op = fop >> 8 & 7, reg = fop >> 3 & 7, modrm = fop & 0xff;
    if (mem) return (op == 1 && reg >= 4) || (op == 5 && (reg == 4 || reg == 6 || reg == 7));
    return (op == 3 && modrm >= 0xe0 && modrm <= 0xe4) || (op == 7 && modrm == 0xe0);
}

int x86_x87_waits(unsigned fop, int mem) {
    unsigned op = fop >> 8 & 7, reg = fop >> 3 & 7, modrm = fop & 0xff;
    if (mem) return !((op == 1 && (reg == 6 || reg == 7)) || (op == 5 && (reg == 6 || reg == 7)));
    return !((op == 3 && modrm >= 0xe0 && modrm <= 0xe4) || (op == 7 && modrm == 0xe0));
}

// ---- The instruction ---------------------------------------------------------------------------

static void fcmov(X87 *x, unsigned i) {
    if (empty(x, 0) || empty(x, i)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite()); // whatever the condition
        set_valid(x, 0);
        return;
    }
    if (x->value) put(x, 0, get(x, i)); // C1 as it was
}

static void fxch(X87 *x, unsigned i) {
    if (empty(x, 0) || empty(x, i)) {
        if (stack_fault(x, 0)) return;
        if (empty(x, 0)) put(x, 0, indefinite()), set_valid(x, 0);
        if (empty(x, i)) put(x, i, indefinite()), set_valid(x, i);
    } else {
        set_c1(x, 0);
    }
    extFloat80_t t = get(x, 0);
    put(x, 0, get(x, i));
    put(x, i, t);
}

// FCOM, FCOMP, FCOMPP, FUCOM*, FICOM*, FTST: C3, C2, C0; then `pops` pops.
static void fcom(X87 *x, extFloat80_t b, int b_empty, int unordered_ok, int pops, int denormal_b) {
    int res;
    if (empty(x, 0) || b_empty) {
        set_cc(x, SW_C0 | SW_C2 | SW_C3);
        if (stack_fault(x, 0)) return;
    } else {
        set_c1(x, 0);
        res = -2;
        int stop = 0;
        if (denormal_b && !is_nan(kind(get(x, 0))) && kind(get(x, 0)) != K_UNSUPPORTED && raise(x, SW_DE)) {
            stop = 1; // the condition codes still say what the comparison would have
            res = compare(canonical(get(x, 0)), b);
        } else {
            stop = compare_checked(x, get(x, 0), b, unordered_ok, &res);
        }
        if (res != -2) set_cc(x, compare_cc(res));
        if (stop) return;
    }
    while (pops--) pop(x);
}

// FCOMI and friends: RFLAGS from the comparison; `flags` the arithmetic flags before it.
static uint64_t fcomi(X87 *x, unsigned i, int unordered_ok, int do_pop, uint64_t flags) {
    int res;
    uint64_t out = flags;
    if (empty(x, 0) || empty(x, i)) { // unordered, even when the exception is unmasked
        out = RF_ZF | RF_PF | RF_CF;
        if (stack_fault(x, 0)) return out;
    } else { // C1 as it was; the flags even when an exception stops the instruction
        res = -2;
        int stop = compare_checked(x, get(x, 0), get(x, i), unordered_ok, &res);
        if (res != -2) out = compare_flags(res);
        if (stop) return out;
    }
    if (do_pop) pop(x);
    return out;
}

static void arith_st(X87 *x, ArithOp op, unsigned i, int to_sti, int do_pop) {
    if (empty(x, 0) || empty(x, i)) {
        if (stack_fault(x, 0)) return;
        put(x, to_sti ? i : 0, indefinite());
        set_valid(x, to_sti ? i : 0);
    } else if (arith(x, op, get(x, 0), get(x, i), to_sti ? i : 0)) {
        return;
    }
    if (do_pop) pop(x);
}

static void arith_mem(X87 *x, unsigned op8, ArithOp op) {
    int denormal;
    extFloat80_t b = arith_operand(x, op8, &denormal);
    if (op == OP_COM || op == OP_COMP) {
        fcom(x, b, 0, 0, op == OP_COMP, denormal);
        return;
    }
    if (empty(x, 0)) {
        if (stack_fault(x, 0)) return;
        put(x, 0, indefinite());
        set_valid(x, 0);
        return;
    }
    if (denormal) {
        Kind ka = kind(get(x, 0));
        if (!is_nan(ka) && ka != K_UNSUPPORTED && kind(b) != K_SNAN && !by_zero(op, get(x, 0), b)) {
            set_c1(x, 0);
            if (raise(x, SW_DE)) return;
        }
    }
    arith(x, op, get(x, 0), b, 0);
}

static void run(X87 *x, unsigned a, X86CpuState *s) {
    unsigned fop = a & X86_X87_FOP, op = fop >> 8 & 7, modrm = fop & 0xff, reg = modrm >> 3 & 7, i = modrm & 7;
    int mem = (a & X86_X87_MEM) != 0, o16 = (a & X86_X87_O16) != 0;
    if (a & X86_X87_FXSAVE) {
        if (reg == 0) { // FXSAVE: the state as it is, in the image's layout
            save_control(x, x->out);
            memcpy(x->out + X86_FX_ST, x->image + X86_FX_ST, 128);
            x86_x87_export(x->out);
            memcpy(x->out + 24, s->fx + 24, 8); // MXCSR
            wr32(x->out + FX_MXCSR_MASK, MXCSR_MASK);
            memcpy(x->out + X86_FX_XMM, s->fx + X86_FX_XMM, 256);
            memset(x->out + 416, 0, 48);
            if (!(a & X86_X87_REX_W)) {
                uint16_t fcs, fds;
                selectors(x, s, &fcs, &fds);
                wr32(x->out + FX_FIP + 4, fcs);
                wr32(x->out + FX_FDP + 4, fds);
            }
            // AMD's saves FOP, FIP and FDP only while an unmasked exception is pending (ES): APM
            // vol. 5, FXSAVE; measured on Zen 4c, CPUID's XSaveErPtr notwithstanding.
            if (x86_cpu_vendor(s) == GUEST_CPU_VENDOR_AMD && !(rd16(x->out + FX_FSW) & SW_ES))
                memset(x->out + FX_FOP, 0, X86_FX_MXCSR - FX_FOP); // FOP, FIP (FCS), FDP (FDS)
            x->store = 1;
        } else { // FXRSTOR
            unsigned char image[512];
            memcpy(image, x->in, 512);
            if (!(a & X86_X87_REX_W)) {
                wr32(image + FX_FIP + 4, 0);
                wr32(image + FX_FDP + 4, 0);
            }
            x86_x87_normalize(image);
            // FOP, FIP and FDP whatever the image's ES, on AMD's too: measured on Zen 4c, FXRSTOR64
            // of an image with ES clear and a following FXSAVE64 show 0, a following FNSTENV the
            // image's (refactor/37-ir.md, 11.6). Only AMD's FXSAVE hides them.
            memcpy(s->fx, image, X86_FX_MXCSR);
            memcpy(s->fx + X86_FX_ST, image + X86_FX_ST, 128);
            load(x, s->fx);
            x->fx_restore = 1;
        }
        return;
    }
    if (mem) {
        switch (op) {
        case 0: case 2: case 4: case 6: arith_mem(x, op, (ArithOp)reg); return;
        case 1:
            switch (reg) {
            case 0: {
                int denormal;
                extFloat80_t v = from_f32((uint32_t)x->value, &denormal);
                push_checked(x, v, prepare_float_load, &denormal);
                return;
            }
            case 2: case 3: store_value(x, 0, reg == 3); return;
            case 4: load_env(x, x->in, o16); return;
            case 5: x->fcw = (uint16_t)((x->value & CW_KEPT) | CW_RESERVED_ONE); return;
            case 6:
                store_env(x, x->out, o16, s);
                x->store = 1;
                x->fcw |= SW_FLAGS; // every exception masked after
                return;
            default: return; // FNSTCW: the front end's
            }
        case 3:
            switch (reg) {
            case 0: push_checked(x, from_i64((int32_t)(uint32_t)x->value), NULL, NULL); return;
            case 1: store_value(x, 3 | 8, 1); return;
            case 2: case 3: store_value(x, 3, reg == 3); return;
            case 5: push_checked(x, rd80(x->in), NULL, NULL); return;
            case 7:
                if (empty(x, 0)) {
                    if (stack_fault(x, 0)) return;
                    wr80(x->out, indefinite());
                } else {
                    set_c1(x, 0);
                    wr80(x->out, get(x, 0));
                }
                x->store = 1;
                pop(x);
                return;
            default: return;
            }
        case 5:
            switch (reg) {
            case 0: {
                int denormal;
                extFloat80_t v = from_f64(x->value, &denormal);
                push_checked(x, v, prepare_float_load, &denormal);
                return;
            }
            case 1: store_value(x, 4 | 8, 1); return;
            case 2: case 3: store_value(x, 1, reg == 3); return;
            case 4: { // FRSTOR
                unsigned at = load_env(x, x->in, o16);
                for (unsigned k = 0; k < 8; ++k) put(x, k, rd80(x->in + at + 10 * k));
                return;
            }
            case 6: { // FNSAVE, then FNINIT
                unsigned at = store_env(x, x->out, o16, s);
                for (unsigned k = 0; k < 8; ++k) wr80(x->out + at + 10 * k, get(x, k));
                x->store = 1;
                finit(x);
                return;
            }
            default: return; // FNSTSW m16: the front end's
            }
        default:
            switch (reg) {
            case 0: push_checked(x, from_i64((int16_t)(uint16_t)x->value), NULL, NULL); return;
            case 1: store_value(x, 2 | 8, 1); return;
            case 2: case 3: store_value(x, 2, reg == 3); return;
            case 4: push_checked(x, load_bcd(x->in), NULL, NULL); return;
            case 5: push_checked(x, from_i64((int64_t)x->value), NULL, NULL); return;
            case 6: store_bcd(x); return;
            default: store_value(x, 4, 1); return;
            }
        }
    }
    switch (op) {
    case 0: // ST(0) op= ST(i)
        if (reg == OP_COM || reg == OP_COMP) fcom(x, get(x, i), empty(x, i), 0, reg == OP_COMP, 0);
        else arith_st(x, (ArithOp)reg, i, 0, 0);
        return;
    case 1:
        if (reg == 0) { // FLD ST(i)
            if (empty(x, i)) { // underflow, whether or not ST(7) is empty
                if (stack_fault(x, 0)) return;
                push(x, indefinite());
                return;
            }
            push_checked(x, get(x, i), NULL, NULL);
            return;
        }
        if (reg == 1) {
            fxch(x, i);
            return;
        }
        if (reg == 3) { // FSTP1, an alias of FSTP ST(i) but for an empty ST(0): no fault, only the pop
            if (empty(x, 0)) {
                set_c1(x, 0);
                pop(x);
                return;
            }
            goto fstp;
        }
        switch (modrm) {
        case 0xd0: return; // FNOP
        case 0xe0: case 0xe1: { // FCHS, FABS
            extFloat80_t v;
            int u = unary_operand(x, &v);
            if (u < 0) return;
            if (u > 0) {
                put(x, 0, v);
                set_valid(x, 0);
                return;
            }
            set_c1(x, 0);
            v.signExp = modrm == 0xe0 ? v.signExp ^ 0x8000 : v.signExp & 0x7fff;
            put(x, 0, v);
            return;
        }
        case 0xe4: fcom(x, x87_ext(0, 0), 0, 0, 0, 0); return; // FTST
        case 0xe5: fxam(x); return;
        case 0xe8: case 0xe9: case 0xea: case 0xeb: case 0xec: case 0xed: case 0xee:
            push_checked(x, constant(x, modrm - 0xe8), NULL, NULL);
            return;
        case 0xf0: f2xm1(x); return;
        case 0xf1: binary_math(x, 1); return;
        case 0xf2: trig(x, 3); return;
        case 0xf3: binary_math(x, 0); return;
        case 0xf4: fxtract(x); return;
        case 0xf5: fprem(x, 1); return;
        case 0xf6: x->top = (x->top - 1) & 7, set_c1(x, 0); return;
        case 0xf7: x->top = (x->top + 1) & 7, set_c1(x, 0); return;
        case 0xf8: fprem(x, 0); return;
        case 0xf9: binary_math(x, 2); return;
        case 0xfa: sqrt_or_round(x, 0); return;
        case 0xfb: trig(x, 2); return;
        case 0xfc: sqrt_or_round(x, 1); return;
        case 0xfd: fscale(x); return;
        case 0xfe: trig(x, 0); return;
        case 0xff: trig(x, 1); return;
        default: return;
        }
    case 2: // FCMOVB, FCMOVE, FCMOVBE, FCMOVU; FUCOMPP
        if (modrm == 0xe9) fcom(x, get(x, 1), empty(x, 1), 1, 2, 0);
        else fcmov(x, i);
        return;
    case 3:
        if (reg < 4) {
            fcmov(x, i);
            return;
        }
        if (modrm == 0xe2) { // FNCLEX
            x->fsw &= (uint16_t)~(SW_FLAGS | SW_SF);
            return;
        }
        if (modrm == 0xe3) {
            finit(x);
            return;
        }
        if (reg == 5 || reg == 6) x->ret = fcomi(x, i, reg == 5, 0, x->value);
        return; // FENI, FDISI, FSETPM: nothing
    case 4: // ST(i) op= ST(0)
        if (reg == OP_COM || reg == OP_COMP) fcom(x, get(x, i), empty(x, i), 0, reg == OP_COMP, 0);
        else arith_st(x, (ArithOp)reg, i, 1, 0);
        return;
    case 5:
        switch (reg) {
        case 0: set_empty(x, i), set_c1(x, 0); return; // FFREE
        case 1: fxch(x, i); return;
        case 2: case 3: goto fstp;
        case 4: case 5: fcom(x, get(x, i), empty(x, i), 1, reg == 5, 0); return;
        default: return;
        }
    case 6:
        if (reg == OP_COM || reg == OP_COMP) { // FCOMP5, an alias; FCOMPP
            if (reg == OP_COMP) fcom(x, get(x, 1), empty(x, 1), 0, 2, 0);
            else fcom(x, get(x, i), empty(x, i), 0, 1, 0);
        } else {
            arith_st(x, (ArithOp)reg, i, 1, 1);
        }
        return;
    default:
        switch (reg) {
        case 0: set_empty(x, i), set_c1(x, 0), pop(x); return; // FFREEP
        case 1: fxch(x, i); return;
        case 2: case 3: goto fstp;
        case 5: case 6: x->ret = fcomi(x, i, reg == 5, 1, x->value); return;
        default: return; // FNSTSW AX: the front end's
        }
    }
fstp: // FST ST(i) (DD D0+i), FSTP ST(i) and its aliases
    {
        int do_pop = !(op == 5 && reg == 2);
        if (empty(x, 0)) {
            if (stack_fault(x, 0)) return;
            put(x, i, indefinite());
            set_valid(x, i);
        } else {
            set_c1(x, 0);
            put(x, i, get(x, 0));
            set_valid(x, i);
        }
        if (do_pop) pop(x);
    }
}

// An unmasked overflow or underflow delivers the result with its exponent adjusted by 24576: until
// softfloat_extF80_wrap is 0 again.
static void wrap_exponents(uint16_t fcw) {
    softfloat_extF80_wrap = (uint_fast8_t)((fcw & SW_OE ? 0 : softfloat_extF80_wrapOverflow) |
                                           (fcw & SW_UE ? 0 : softfloat_extF80_wrapUnderflow));
}

static uint64_t execute(void *state, uint64_t a, uint64_t addr, uint64_t value, int commit) {
    X86CpuState *s = state;
    X87 x; // load gives it the registers; the rest is here
    load(&x, s->fx);
    x.raised = 0;
    x.out = s->scratch, x.in = s->scratch;
    x.store = 0, x.ret = 0, x.fx_restore = 0;
    x.value = value;
    uint16_t fcw_before = x.fcw;
    wrap_exponents(x.fcw);
    run(&x, (unsigned)a, s);
    softfloat_extF80_wrap = 0;
    // FOP and FDP: Intel's change only with an unmasked exception (CPUID FDP_EXCPTN_ONLY; FOP as
    // since the Pentium 4 by default), AMD's with every non-control instruction (APM vol. 1, 6.3.5
    // "Pointers and Opcode State"). FIP is the front end's (lift_x87.c), the same for both.
    unsigned fop = (unsigned)a & X86_X87_FOP;
    int mem = (a & X86_X87_MEM) != 0;
    if ((x.raised & ~fcw_before & SW_FLAGS) ||
        (x86_cpu_vendor(s) == GUEST_CPU_VENDOR_AMD && !(a & X86_X87_FXSAVE) && !x86_x87_is_control(fop, mem)))
        note_operand(&x, fop, mem, addr);
    x.fsw |= (uint16_t)x.raised;
    if (!commit) return (uint64_t)x.store;
    if (x.fx_restore) {
        uint32_t mxcsr = rd32(x.in + 24);
        save(&x);
        wr32(s->fx + 24, mxcsr);
        wr32(s->fx + FX_MXCSR_MASK, MXCSR_MASK);
        memcpy(s->fx + X86_FX_XMM, x.in + X86_FX_XMM, 16 * x86_cpu_vector_registers(s));
        return 0;
    }
    save(&x);
    return x.ret;
}

static uint64_t helper(void *state, uint64_t a, uint64_t b, uint64_t c) { return execute(state, a, b, c, 1); }
static uint64_t store_helper(void *state, uint64_t a, uint64_t b, uint64_t c) { return execute(state, a, b, c, 0); }

const IrHelper x86_x87_helper = {"x87", helper, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, X86_HELPER_X87, 1};
const IrHelper x86_x87_store_helper = {"x87_store", store_helper, IR_HELPER_READS_STATE | IR_HELPER_WRITES_SCRATCH,
                                      X86_HELPER_X87_STORE, 1};

// ---- Values without the state (x87.h) --------------------------------------------------------------


static extFloat80_t value_operand(uint64_t payload, unsigned tag, int *denormal) {
    *denormal = 0;
    switch (tag) {
    case X86_X87_TAG_SINGLE: return from_f32((uint32_t)payload, denormal);
    case X86_X87_TAG_LOADED: case X86_X87_TAG_DOUBLE: return from_f64(payload, denormal);
    default: return x87_ext((uint16_t)tag, payload);
    }
}

static uint64_t value_fn(void *state, uint64_t first, uint64_t second, uint64_t desc) {
    uint64_t payload = 0;
    unsigned op = X86_X87_VALUE_OP(desc);
    int da, db, is_value = 1;
    extFloat80_t a = value_operand(first, X86_X87_VALUE_TAG_A(desc), &da);
    extFloat80_t b = value_operand(second, X86_X87_VALUE_TAG_B(desc), &db);
    unsigned char image[X86_FX_ST + 16], stored[16] = {0}; // ST(0) alone, and valid
    X87 x;
    memset(&x, 0, sizeof x);
    x.fcw = X86_X87_VALUE_FCW(desc);
    x.image = image, x.ftw = 1, x.out = stored;
    put(&x, 0, a);
    wrap_exponents(x.fcw);
    switch (op) {
    case X86_X87_ADD: case X86_X87_MUL: case X86_X87_SUB: case X86_X87_SUBR: case X86_X87_DIV: case X86_X87_DIVR: {
        ArithOp arithmetic = (ArithOp)op;
        Kind ka = kind(a);
        if (db && !is_nan(ka) && ka != K_UNSUPPORTED && !by_zero(arithmetic, a, b)) raise(&x, SW_DE);
        if (!(x.raised & ~(unsigned)x.fcw)) arith(&x, arithmetic, a, b, 0);
        break;
    }
    case X86_X87_COMPARE: case X86_X87_COMPARE_QUIET: {
        int res = -2;
        if (db && !is_nan(kind(a)) && kind(a) != K_UNSUPPORTED) raise(&x, SW_DE);
        compare_checked(&x, a, b, op == X86_X87_COMPARE_QUIET, &res);
        set_cc(&x, compare_cc(res));
        payload = compare_flags(res), is_value = 0;
        break;
    }
    case X86_X87_LOAD:
        prepare_float_load(&x, &b, &db);
        put(&x, 0, b);
        break;
    case X86_X87_LOAD_INTEGER: put(&x, 0, from_i64((int64_t)second)); break;
    case X86_X87_CONSTANT: put(&x, 0, constant(&x, (unsigned)second)); break;
    case X86_X87_SQRT: sqrt_or_round(&x, 0); break;
    case X86_X87_ROUND: sqrt_or_round(&x, 1); break;
    default: // X86_X87_STORE + StoreCtx's kind
        store_value(&x, (int)(op - X86_X87_STORE), 0);
        payload = rd64(stored), is_value = 0;
        break;
    }
    softfloat_extF80_wrap = 0;
    unsigned tag = 0;
    if (is_value) {
        extFloat80_t r = get(&x, 0);
        unsigned exp = r.signExp & 0x7fff;
        uint64_t sign = (uint64_t)sign_of(r) << 63;
        payload = r.signif, tag = r.signExp;
        if (kind(r) == K_ZERO) payload = sign, tag = X86_X87_TAG_DOUBLE;
        else if (kind(r) == K_NORMAL && !(r.signif & 0x7ff) && exp >= X86_X87_DOUBLE_MIN && exp <= X86_X87_DOUBLE_MAX)
            payload = sign | (uint64_t)(exp - 0x3c00) << 52 | (r.signif << 1 >> 12), tag = X86_X87_TAG_DOUBLE;
    }
    uint64_t stops = x.raised & ~(unsigned)x.fcw & SW_FLAGS ? X86_X87_OUTCOME_STOPS : 0;
    wr64((unsigned char *)state + X86_SLOT_X87_OUTCOME, tag | (uint64_t)(x.fsw | x.raised) << X86_X87_OUTCOME_STATUS_SHIFT | stops);
    return payload;
}

const IrHelper x86_x87_value_helper = {"x87_value", value_fn, IR_HELPER_WRITES_SCRATCH, X86_HELPER_X87_VALUE, 1};
