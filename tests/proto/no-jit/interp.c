// A small AArch64 interpreter in three forms, to measure what an engine that generates no host code
// costs (runtime/refactor/32-no-jit.md, "原型"). Evidence, not product: it runs the kernels of
// kernels.c, and stops on any instruction it does not know.
//
//   switch     fetch, decode and execute one guest instruction at a time (a plain interpreter);
//   predecoded the guest code decoded once per block into an array of operations, run by a loop
//              that switches on each operation's kind;
//   threaded   the same arrays, each operation naming the function (a "gadget") that executes it,
//              which tail-calls the next one: no loop, no switch;
//   fused      threaded, with a compare and the conditional branch after it as one gadget;
//   nochain    threaded, every block going back to the dispatcher (no links between blocks).
//
// Guest memory is a linear window: guest address g is at host address base + g, and every access
// adds base, which each gadget has in a register (an argument), as translated code has x27. The guest
// stack pointer is a guest address. Direct branches between blocks are linked by storing a pointer
// into the branch's operation (data, not code); a return or another indirect branch looks its
// target up in a small per-thread table.
//
// Usage: interp GUEST.bin [ENGINE...] [-r ROUNDS] [-k KERNEL] [-q]
// Prints, per kernel and engine, the best time of ROUNDS runs and its ratio to native.
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#if defined(__clang__)
#define MUSTTAIL __attribute__((musttail))
#else
#error "needs clang's musttail"
#endif

// ---- Guest state --------------------------------------------------------------------------------

// Register slots: 0..30 the guest's x0..x30, 31 always zero (a ZR operand), 32 the stack pointer, 33
// where writes to ZR go. The decoder maps each register field to a slot by what 31 means for that
// field, so that no gadget tests for it.
enum { R_ZERO = 31, R_SP = 32, R_SINK = 33, R_SLOTS = 34 };

// Flags are lazy (as QEMU's and iSH's): the last flag-setting operation's kind and operands, from
// which NZCV is computed only when a condition is read.
enum { F_LOGIC64, F_LOGIC32, F_SUB64, F_SUB32, F_ADD64, F_ADD32 };

typedef struct Op Op;
typedef struct Cpu Cpu;
typedef uint64_t (*Gadget)(const Op *op, Cpu *c, uint8_t *base);

// One operation: 32 bytes. imm is an immediate, a branch's guest target, or a precomputed mask;
// link the operation a direct branch goes to once linked (NULL: ask the dispatcher).
struct Op {
    Gadget fn;
    uint64_t imm;
    Op *link;
    uint8_t rd, rn, kind, cond;
    uint8_t rm, ra, sh, sz; // a fused compare's immediate, or a BL's return address delta, in these four
};
_Static_assert(sizeof(Op) == 32, "an operation is 32 bytes");

#define JC_SIZE 1024

typedef struct Block {
    uint64_t pc;
    struct Block *next;
    uint32_t count, guest_bytes;
    Op ops[];
} Block;

struct Cpu {
    uint64_t x[R_SLOTS];
    uint64_t fa, fb, fr;
    uint32_t fk;
    volatile int poke;       // a safe point is wanted: chained branches go back to the dispatcher
    Op *site;                // the operation whose link the dispatcher fills in next
    struct { uint64_t pc; const Op *ops; } jc[JC_SIZE]; // indirect branch targets
    uint64_t steps;
};

#define STOP_PC 0xdead0ull

// ---- Conditions ---------------------------------------------------------------------------------

static inline uint32_t nzcv(const Cpu *c) {
    uint64_t a = c->fa, b = c->fb, r = c->fr;
    uint32_t n, z, cy = 0, v = 0;
    switch (c->fk) {
    case F_LOGIC64: n = r >> 63; z = r == 0; break;
    case F_LOGIC32: n = (uint32_t)r >> 31; z = (uint32_t)r == 0; break;
    case F_SUB64: n = r >> 63; z = r == 0; cy = a >= b; v = ((a ^ b) & (a ^ r)) >> 63; break;
    case F_SUB32:
        n = (uint32_t)r >> 31; z = (uint32_t)r == 0; cy = (uint32_t)a >= (uint32_t)b;
        v = (((uint32_t)a ^ (uint32_t)b) & ((uint32_t)a ^ (uint32_t)r)) >> 31;
        break;
    case F_ADD64: n = r >> 63; z = r == 0; cy = r < a; v = (~(a ^ b) & (a ^ r)) >> 63; break;
    default:
        n = (uint32_t)r >> 31; z = (uint32_t)r == 0; cy = (uint32_t)r < (uint32_t)a;
        v = (~((uint32_t)a ^ (uint32_t)b) & ((uint32_t)a ^ (uint32_t)r)) >> 31;
        break;
    }
    return n << 3 | z << 2 | cy << 1 | v;
}

// cond_table[cond] bit i: whether cond holds when NZCV is i.
static uint16_t cond_table[16];

static void cond_table_init(void) {
    for (unsigned cond = 0; cond < 16; ++cond)
        for (unsigned f = 0; f < 16; ++f) {
            unsigned n = f >> 3 & 1, z = f >> 2 & 1, cy = f >> 1 & 1, v = f & 1, r;
            switch (cond >> 1) {
            case 0: r = z; break;
            case 1: r = cy; break;
            case 2: r = n; break;
            case 3: r = v; break;
            case 4: r = cy && !z; break;
            case 5: r = n == v; break;
            case 6: r = n == v && !z; break;
            default: r = 1; break;
            }
            if ((cond & 1) && cond != 15) r = !r;
            cond_table[cond] |= (uint16_t)(r << f);
        }
}

static inline int cond_holds(const Cpu *c, unsigned cond) {
    return cond_table[cond] >> nzcv(c) & 1;
}

// ---- Semantics, shared by every engine ----------------------------------------------------------

#define R(i) (c->x[(i)])
#define W64(i, v) (c->x[(i)] = (uint64_t)(v))
#define W32(i, v) (c->x[(i)] = (uint32_t)(v))
#define FLAGS(kind, a, b, r) (c->fk = (kind), c->fa = (a), c->fb = (b), c->fr = (r))

static inline uint64_t shifted(uint64_t v, unsigned type, unsigned amount, int is64) {
    if (!is64) v = (uint32_t)v;
    switch (type) {
    case 0: v <<= amount; break;
    case 1: v >>= amount; break;
    case 2: v = is64 ? (uint64_t)((int64_t)v >> amount) : (uint32_t)((int32_t)(uint32_t)v >> amount); break;
    default: v = is64 ? (v >> amount | v << ((64 - amount) & 63))
                      : (uint32_t)((uint32_t)v >> amount | (uint32_t)v << ((32 - amount) & 31));
    }
    return v;
}

static inline uint64_t ld(const uint8_t *p, unsigned size) {
    switch (size) {
    case 0: return *p;
    case 1: { uint16_t v; memcpy(&v, p, 2); return v; }
    case 2: { uint32_t v; memcpy(&v, p, 4); return v; }
    default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}
static inline void st(uint8_t *p, unsigned size, uint64_t v) {
    switch (size) {
    case 0: *p = (uint8_t)v; break;
    case 1: { uint16_t w = (uint16_t)v; memcpy(p, &w, 2); break; }
    case 2: { uint32_t w = (uint32_t)v; memcpy(p, &w, 4); break; }
    default: memcpy(p, &v, 8); break;
    }
}
static inline uint64_t sext(uint64_t v, unsigned size) {
    switch (size) {
    case 0: return (uint64_t)(int64_t)(int8_t)v;
    case 1: return (uint64_t)(int64_t)(int16_t)v;
    default: return (uint64_t)(int64_t)(int32_t)v;
    }
}

// The memory operations: size (0..3: 1 to 8 bytes) and addressing mode are part of the kind, so that
// each gadget is straight-line code. IMM: [rn + imm]; POST: [rn], then rn += imm; PRE: rn += imm,
// then [rn]; REG: [rn + (rm << sh)].
#define ADDR_IMM (R(op->rn) + op->imm)
#define ADDR_POST (R(op->rn))
#define ADDR_PRE (R(op->rn) + op->imm)
#define ADDR_REG (R(op->rn) + (R(op->rm) << op->sh))
#define WB_IMM
#define WB_POST W64(op->rn, R(op->rn) + op->imm);
#define WB_PRE W64(op->rn, R(op->rn) + op->imm);
#define WB_REG

#define MEM_KINDS(X, MODE)                                                                             \
    X(LDB_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = ld(base + a, 0); WB_##MODE W64(op->rd, v); }) \
    X(LDH_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = ld(base + a, 1); WB_##MODE W64(op->rd, v); }) \
    X(LDW_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = ld(base + a, 2); WB_##MODE W64(op->rd, v); }) \
    X(LDX_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = ld(base + a, 3); WB_##MODE W64(op->rd, v); }) \
    X(LDSB_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = sext(ld(base + a, 0), 0); WB_##MODE W64(op->rd, v); }) \
    X(LDSH_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = sext(ld(base + a, 1), 1); WB_##MODE W64(op->rd, v); }) \
    X(LDSW_##MODE, { uint64_t a = ADDR_##MODE; uint64_t v = sext(ld(base + a, 2), 2); WB_##MODE W64(op->rd, v); }) \
    X(STB_##MODE, { uint64_t a = ADDR_##MODE; st(base + a, 0, R(op->rd)); WB_##MODE }) \
    X(STH_##MODE, { uint64_t a = ADDR_##MODE; st(base + a, 1, R(op->rd)); WB_##MODE }) \
    X(STW_##MODE, { uint64_t a = ADDR_##MODE; st(base + a, 2, R(op->rd)); WB_##MODE }) \
    X(STX_##MODE, { uint64_t a = ADDR_##MODE; st(base + a, 3, R(op->rd)); WB_##MODE })

// LDP and STP: rd and ra are the pair, sz 2 or 3.
#define PAIR_KINDS(X, MODE)                                                                            \
    X(LDP_##MODE, { uint64_t a = ADDR_##MODE; unsigned s = 1u << op->sz;                               \
                    uint64_t v0 = ld(base + a, op->sz), v1 = ld(base + a + s, op->sz);                 \
                    WB_##MODE W64(op->rd, v0); W64(op->ra, v1); })                                       \
    X(STP_##MODE, { uint64_t a = ADDR_##MODE; unsigned s = 1u << op->sz;                               \
                    st(base + a, op->sz, R(op->rd)); st(base + a + s, op->sz, R(op->ra)); WB_##MODE })

// Every kind whose operation falls through to the next one: (name, body). The body reads op, c and
// base.
#define PLAIN_KINDS(X)                                                                                 \
    X(NOP, {})                                                                                         \
    X(MOVI, { W64(op->rd, op->imm); })                                                                 \
    X(MOVK64, { W64(op->rd, (R(op->rd) & ~(0xffffull << op->sh)) | op->imm); })                        \
    X(MOVK32, { W32(op->rd, (R(op->rd) & ~(0xffffull << op->sh)) | op->imm); })                        \
    X(MOV64, { W64(op->rd, R(op->rm)); })                                                              \
    X(MOV32, { W32(op->rd, R(op->rm)); })                                                              \
    X(ADDI64, { W64(op->rd, R(op->rn) + op->imm); })                                                   \
    X(ADDI32, { W32(op->rd, R(op->rn) + op->imm); })                                                   \
    X(SUBI64, { W64(op->rd, R(op->rn) - op->imm); })                                                   \
    X(SUBI32, { W32(op->rd, R(op->rn) - op->imm); })                                                   \
    X(ADDSI64, { uint64_t a = R(op->rn), r = a + op->imm; FLAGS(F_ADD64, a, op->imm, r); W64(op->rd, r); }) \
    X(ADDSI32, { uint64_t a = R(op->rn), r = (uint32_t)(a + op->imm); FLAGS(F_ADD32, a, op->imm, r); W64(op->rd, r); }) \
    X(SUBSI64, { uint64_t a = R(op->rn), r = a - op->imm; FLAGS(F_SUB64, a, op->imm, r); W64(op->rd, r); }) \
    X(SUBSI32, { uint64_t a = R(op->rn), r = (uint32_t)(a - op->imm); FLAGS(F_SUB32, a, op->imm, r); W64(op->rd, r); }) \
    X(ADD64, { W64(op->rd, R(op->rn) + R(op->rm)); })                                                  \
    X(ADD32, { W32(op->rd, R(op->rn) + R(op->rm)); })                                                  \
    X(SUB64, { W64(op->rd, R(op->rn) - R(op->rm)); })                                                  \
    X(SUB32, { W32(op->rd, R(op->rn) - R(op->rm)); })                                                  \
    X(SUBS64, { uint64_t a = R(op->rn), b = R(op->rm), r = a - b; FLAGS(F_SUB64, a, b, r); W64(op->rd, r); }) \
    X(SUBS32, { uint64_t a = R(op->rn), b = R(op->rm), r = (uint32_t)(a - b); FLAGS(F_SUB32, a, b, r); W64(op->rd, r); }) \
    X(ADDS64, { uint64_t a = R(op->rn), b = R(op->rm), r = a + b; FLAGS(F_ADD64, a, b, r); W64(op->rd, r); }) \
    X(ADDS32, { uint64_t a = R(op->rn), b = R(op->rm), r = (uint32_t)(a + b); FLAGS(F_ADD32, a, b, r); W64(op->rd, r); }) \
    X(AND64, { W64(op->rd, R(op->rn) & R(op->rm)); })                                                  \
    X(ORR64, { W64(op->rd, R(op->rn) | R(op->rm)); })                                                  \
    X(EOR64, { W64(op->rd, R(op->rn) ^ R(op->rm)); })                                                  \
    X(AND32, { W32(op->rd, R(op->rn) & R(op->rm)); })                                                  \
    X(ORR32, { W32(op->rd, R(op->rn) | R(op->rm)); })                                                  \
    X(EOR32, { W32(op->rd, R(op->rn) ^ R(op->rm)); })                                                  \
    /* the shifted-register forms: type in cond, amount in sh, N (invert) in ra, 64-bit in sz */       \
    X(ADDSH, { uint64_t b = shifted(R(op->rm), op->cond, op->sh, op->sz); uint64_t r = R(op->rn) + b; \
               if (op->sz) W64(op->rd, r); else W32(op->rd, r); })                                     \
    X(SUBSH, { uint64_t b = shifted(R(op->rm), op->cond, op->sh, op->sz); uint64_t r = R(op->rn) - b; \
               if (op->sz) W64(op->rd, r); else W32(op->rd, r); })                                     \
    X(SUBSSH, { uint64_t a = R(op->rn), b = shifted(R(op->rm), op->cond, op->sh, op->sz), r = a - b;  \
                if (op->sz) { FLAGS(F_SUB64, a, b, r); W64(op->rd, r); }                               \
                else { r = (uint32_t)r; FLAGS(F_SUB32, a, b, r); W64(op->rd, r); } })                  \
    X(LOGSH, { uint64_t b = shifted(R(op->rm), op->cond, op->sh, op->sz); if (op->ra) b = ~b;          \
               uint64_t a = R(op->rn), r;                                                              \
               switch (op->imm) { case 0: case 3: r = a & b; break; case 1: r = a | b; break; default: r = a ^ b; } \
               if (!op->sz) r = (uint32_t)r;                                                           \
               if (op->imm == 3) FLAGS(op->sz ? F_LOGIC64 : F_LOGIC32, 0, 0, r);                       \
               W64(op->rd, r); })                                                                      \
    X(ANDI, { uint64_t r = R(op->rn) & op->imm; if (!op->sz) r = (uint32_t)r; W64(op->rd, r); })      \
    X(ORRI, { uint64_t r = R(op->rn) | op->imm; if (!op->sz) r = (uint32_t)r; W64(op->rd, r); })      \
    X(EORI, { uint64_t r = R(op->rn) ^ op->imm; if (!op->sz) r = (uint32_t)r; W64(op->rd, r); })      \
    X(ANDSI, { uint64_t r = R(op->rn) & op->imm; if (!op->sz) r = (uint32_t)r;                         \
               FLAGS(op->sz ? F_LOGIC64 : F_LOGIC32, 0, 0, r); W64(op->rd, r); })                      \
    /* UBFM as a right shift and mask, or a left shift and mask: sh the shift, imm the mask */         \
    X(UBFR, { W64(op->rd, (R(op->rn) >> op->sh) & op->imm); })                                         \
    X(UBFL, { W64(op->rd, (R(op->rn) << op->sh) & op->imm); })                                         \
    /* SBFM: sign-extends bits [cond, cond + ra) of rn, then shifts left by sh; width in sz */          \
    X(SBFM, { uint64_t v = R(op->rn) >> op->cond; unsigned w = op->ra;                                 \
              v = (uint64_t)((int64_t)(v << (64 - w)) >> (64 - w)) << op->sh;                         \
              if (op->sz) W64(op->rd, v); else W32(op->rd, v); })                                      \
    X(MADD64, { W64(op->rd, R(op->ra) + R(op->rn) * R(op->rm)); })                                     \
    X(MSUB64, { W64(op->rd, R(op->ra) - R(op->rn) * R(op->rm)); })                                     \
    X(MADD32, { W32(op->rd, R(op->ra) + R(op->rn) * R(op->rm)); })                                     \
    X(MSUB32, { W32(op->rd, R(op->ra) - R(op->rn) * R(op->rm)); })                                     \
    X(UMULH, { W64(op->rd, (uint64_t)(((unsigned __int128)R(op->rn) * R(op->rm)) >> 64)); })          \
    X(UDIV64, { uint64_t d = R(op->rm); W64(op->rd, d ? R(op->rn) / d : 0); })                         \
    X(SDIV64, { int64_t d = (int64_t)R(op->rm), n = (int64_t)R(op->rn);                                \
                W64(op->rd, d == 0 ? 0 : (d == -1 ? (uint64_t)0 - (uint64_t)n : (uint64_t)(n / d))); }) \
    X(LSLV64, { W64(op->rd, R(op->rn) << (R(op->rm) & 63)); })                                         \
    X(LSRV64, { W64(op->rd, R(op->rn) >> (R(op->rm) & 63)); })                                         \
    X(ASRV64, { W64(op->rd, (uint64_t)((int64_t)R(op->rn) >> (R(op->rm) & 63))); })                    \
    /* CSEL family: imm 0 CSEL, 1 CSINC, 2 CSINV, 3 CSNEG */                                           \
    X(CSEL, { uint64_t r;                                                                              \
              if (cond_holds(c, op->cond)) r = R(op->rn);                                              \
              else { r = R(op->rm); switch (op->imm) { case 1: r += 1; break; case 2: r = ~r; break; case 3: r = 0 - r; break; } } \
              if (op->sz) W64(op->rd, r); else W32(op->rd, r); })                                      \
    MEM_KINDS(X, IMM) MEM_KINDS(X, POST) MEM_KINDS(X, PRE) MEM_KINDS(X, REG)                           \
    PAIR_KINDS(X, IMM) PAIR_KINDS(X, POST) PAIR_KINDS(X, PRE)

// Kinds that end a block or branch. B: to imm. BCOND: to imm when cond holds, else on to the next
// operation (a B to the fall-through). CBZ, CBNZ: rn zero or not (sz: 64-bit). TBZ, TBNZ: bit sh of
// rn. BL: x30 = the return address (imm + the int32 in rm..sz), then to imm. BR, RET: to rn.
#define BRANCH_KINDS(X) X(B) X(BL) X(BCOND) X(CBZ) X(CBNZ) X(TBZ) X(TBNZ) X(BR) X(BLR) X(RET)

// The fused compare and branch (engine "fused"): SUBS (immediate or register) then B.cond, one
// operation, with the condition as part of the kind.
#define FUSED_CONDS(X) X(EQ, ==, uint64_t) X(NE, !=, uint64_t) X(HS, >=, uint64_t) X(LO, <, uint64_t) \
    X(HI, >, uint64_t) X(LS, <=, uint64_t) X(GE, >=, int64_t) X(LT, <, int64_t) X(GT, >, int64_t) X(LE, <=, int64_t)

enum Kind {
#define K(name, ...) K_##name,
    PLAIN_KINDS(K)
#undef K
#define K(name) K_##name,
    BRANCH_KINDS(K)
#undef K
#define K(cc, rel, type) K_CMPI64_##cc, K_CMPR64_##cc, K_CMPI32_##cc, K_CMPR32_##cc,
    FUSED_CONDS(K)
#undef K
    K_COUNT
};
static const unsigned char fused_cond_code[] = {0, 1, 2, 3, 8, 9, 10, 11, 12, 13};

// ---- Decoder: one guest instruction into an operation --------------------------------------------

static unsigned bits(uint32_t insn, unsigned lo, unsigned n) { return insn >> lo & ((1u << n) - 1); }
static int64_t sbits(uint32_t insn, unsigned lo, unsigned n) {
    return (int64_t)((uint64_t)bits(insn, lo, n) << (64 - n)) >> (64 - n);
}
static uint8_t zr(unsigned r) { return (uint8_t)r; }                 // a read: 31 is the zero slot
static uint8_t zw(unsigned r) { return (uint8_t)(r == 31 ? R_SINK : r); } // a write: 31 is the sink
static uint8_t sp(unsigned r) { return (uint8_t)(r == 31 ? R_SP : r); }

static uint64_t ones(unsigned n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }
static uint64_t ror(uint64_t v, unsigned r, unsigned w) {
    r %= w;
    return r ? ((v >> r) | (v << (w - r))) & ones(w) : v;
}
// DecodeBitMasks of the logical immediates; 0 for a reserved encoding.
static int bitmask(unsigned n, unsigned imms, unsigned immr, int is64, uint64_t *out) {
    unsigned len = 31 - (unsigned)__builtin_clz((n << 6) | (~imms & 0x3f));
    if (len < 1 || (!is64 && n)) return 0;
    unsigned size = 1u << len, s = imms & (size - 1), r = immr & (size - 1);
    if (s == size - 1) return 0;
    uint64_t e = ror(ones(s + 1), r, size), v = 0;
    for (unsigned i = 0; i < 64; i += size) v |= e << i;
    *out = is64 ? v : (uint32_t)v;
    return 1;
}

// Decodes `insn` at guest `pc` into *op. 0 when it is not an instruction this prototype carries.
static int decode(uint32_t insn, uint64_t pc, Op *op) {
    memset(op, 0, sizeof *op);
    unsigned rd = bits(insn, 0, 5), rn = bits(insn, 5, 5), rm = bits(insn, 16, 5);
    int is64 = insn >> 31;
    if (insn == 0xd503201f) { op->kind = K_NOP; return 1; }
    if ((insn & 0x1f000000) == 0x11000000) { // add/sub immediate
        unsigned sub = insn >> 30 & 1, s = insn >> 29 & 1;
        op->imm = (uint64_t)bits(insn, 10, 12) << (bits(insn, 22, 1) ? 12 : 0);
        op->rn = sp(rn);
        op->rd = s ? zw(rd) : sp(rd);
        op->kind = s ? (sub ? (is64 ? K_SUBSI64 : K_SUBSI32) : (is64 ? K_ADDSI64 : K_ADDSI32))
                     : (sub ? (is64 ? K_SUBI64 : K_SUBI32) : (is64 ? K_ADDI64 : K_ADDI32));
        return 1;
    }
    if ((insn & 0x1f800000) == 0x12000000) { // logical immediate
        unsigned opc = bits(insn, 29, 2);
        if (!bitmask(bits(insn, 22, 1), bits(insn, 10, 6), bits(insn, 16, 6), is64, &op->imm)) return 0;
        op->rn = zr(rn);
        op->rd = opc == 3 ? zw(rd) : sp(rd);
        op->sz = (uint8_t)is64;
        op->kind = opc == 0 ? K_ANDI : opc == 1 ? K_ORRI : opc == 2 ? K_EORI : K_ANDSI;
        return 1;
    }
    if ((insn & 0x1f800000) == 0x12800000) { // move wide
        unsigned opc = bits(insn, 29, 2), hw = bits(insn, 21, 2);
        uint64_t v = (uint64_t)bits(insn, 5, 16) << (16 * hw);
        op->rd = zw(rd);
        if (opc == 1 || (!is64 && hw > 1)) return 0;
        if (opc == 3) { op->kind = is64 ? K_MOVK64 : K_MOVK32; op->imm = v; op->sh = (uint8_t)(16 * hw); return 1; }
        op->kind = K_MOVI;
        op->imm = opc == 0 ? ~v : v;
        if (!is64) op->imm = (uint32_t)op->imm;
        return 1;
    }
    if ((insn & 0x1f800000) == 0x13000000) { // bitfield
        unsigned opc = bits(insn, 29, 2), immr = bits(insn, 16, 6), imms = bits(insn, 10, 6), w = is64 ? 64 : 32;
        op->rd = zw(rd);
        op->rn = zr(rn);
        if (opc == 2) { // UBFM
            if (imms >= immr) { op->kind = K_UBFR; op->sh = (uint8_t)immr; op->imm = ones(imms - immr + 1); }
            else { op->kind = K_UBFL; op->sh = (uint8_t)(w - immr); op->imm = ones(imms + 1) << (w - immr); }
            return 1;
        }
        if (opc == 0) { // SBFM
            op->kind = K_SBFM;
            op->sz = (uint8_t)is64;
            if (imms >= immr) { op->cond = (uint8_t)immr; op->ra = (uint8_t)(imms - immr + 1); op->sh = 0; }
            else { op->cond = 0; op->ra = (uint8_t)(imms + 1); op->sh = (uint8_t)(w - immr); }
            return 1;
        }
        return 0;
    }
    if ((insn & 0x1f000000) == 0x0a000000) { // logical shifted register
        unsigned opc = bits(insn, 29, 2), type = bits(insn, 22, 2), amount = bits(insn, 10, 6), n = bits(insn, 21, 1);
        op->rd = zw(rd);
        op->rn = zr(rn);
        op->rm = zr(rm);
        if (opc == 1 && rn == 31 && !n && amount == 0) { op->kind = is64 ? K_MOV64 : K_MOV32; return 1; }
        if (opc != 3 && !n && amount == 0) {
            static const unsigned char k64[] = {K_AND64, K_ORR64, K_EOR64}, k32[] = {K_AND32, K_ORR32, K_EOR32};
            op->kind = is64 ? k64[opc] : k32[opc];
            return 1;
        }
        op->kind = K_LOGSH;
        op->imm = opc;
        op->cond = (uint8_t)type;
        op->sh = (uint8_t)amount;
        op->ra = (uint8_t)n;
        op->sz = (uint8_t)is64;
        return 1;
    }
    if ((insn & 0x1f200000) == 0x0b000000) { // add/sub shifted register
        unsigned sub = insn >> 30 & 1, s = insn >> 29 & 1, type = bits(insn, 22, 2), amount = bits(insn, 10, 6);
        op->rd = zw(rd);
        op->rn = zr(rn);
        op->rm = zr(rm);
        if (amount == 0) {
            op->kind = s ? (sub ? (is64 ? K_SUBS64 : K_SUBS32) : (is64 ? K_ADDS64 : K_ADDS32))
                         : (sub ? (is64 ? K_SUB64 : K_SUB32) : (is64 ? K_ADD64 : K_ADD32));
            return 1;
        }
        if (s && !sub) return 0;
        op->kind = s ? K_SUBSSH : sub ? K_SUBSH : K_ADDSH;
        op->cond = (uint8_t)type;
        op->sh = (uint8_t)amount;
        op->sz = (uint8_t)is64;
        return 1;
    }
    if ((insn & 0x1f000000) == 0x1b000000) { // data processing, three sources
        unsigned op31 = bits(insn, 21, 3), o0 = bits(insn, 15, 1);
        op->rd = zw(rd);
        op->rn = zr(rn);
        op->rm = zr(rm);
        op->ra = zr(bits(insn, 10, 5));
        if (op31 == 0) { op->kind = o0 ? (is64 ? K_MSUB64 : K_MSUB32) : (is64 ? K_MADD64 : K_MADD32); return 1; }
        if (op31 == 6 && is64 && !o0) { op->kind = K_UMULH; return 1; }
        return 0;
    }
    if ((insn & 0x1fe00000) == 0x1a800000) { // conditional select
        unsigned o = bits(insn, 30, 1), op2 = bits(insn, 10, 2);
        if (op2 > 1 || bits(insn, 29, 1)) return 0;
        op->kind = K_CSEL;
        op->imm = o * 2 + op2;
        op->cond = (uint8_t)bits(insn, 12, 4);
        op->rd = zw(rd);
        op->rn = zr(rn);
        op->rm = zr(rm);
        op->sz = (uint8_t)is64;
        return 1;
    }
    if ((insn & 0x7fe00000) == 0x1ac00000 && is64) { // data processing, two sources (64-bit)
        static const struct { unsigned code; unsigned char kind; } table[] = {
            {2, K_UDIV64}, {3, K_SDIV64}, {8, K_LSLV64}, {9, K_LSRV64}, {10, K_ASRV64}};
        for (unsigned i = 0; i < sizeof table / sizeof table[0]; ++i)
            if (bits(insn, 10, 6) == table[i].code) {
                op->kind = table[i].kind;
                op->rd = zw(rd);
                op->rn = zr(rn);
                op->rm = zr(rm);
                return 1;
            }
        return 0;
    }
    if ((insn & 0x7c000000) == 0x14000000) { // B, BL
        op->kind = insn >> 31 ? K_BL : K_B;
        op->imm = pc + (uint64_t)(sbits(insn, 0, 26) * 4);
        if (op->kind == K_BL) {
            int32_t delta = (int32_t)(pc + 4 - op->imm);
            memcpy(&op->rm, &delta, 4);
        }
        return 1;
    }
    if ((insn & 0xff000010) == 0x54000000) { // B.cond
        op->kind = K_BCOND;
        op->cond = (uint8_t)bits(insn, 0, 4);
        op->imm = pc + (uint64_t)(sbits(insn, 5, 19) * 4);
        return 1;
    }
    if ((insn & 0x7e000000) == 0x34000000) { // CBZ, CBNZ
        op->kind = bits(insn, 24, 1) ? K_CBNZ : K_CBZ;
        op->rn = zr(rd);
        op->sz = (uint8_t)is64;
        op->imm = pc + (uint64_t)(sbits(insn, 5, 19) * 4);
        return 1;
    }
    if ((insn & 0x7e000000) == 0x36000000) { // TBZ, TBNZ
        op->kind = bits(insn, 24, 1) ? K_TBNZ : K_TBZ;
        op->rn = zr(rd);
        op->sh = (uint8_t)(bits(insn, 31, 1) << 5 | bits(insn, 19, 5));
        op->imm = pc + (uint64_t)(sbits(insn, 5, 14) * 4);
        return 1;
    }
    if ((insn & 0xfffffc1f) == 0xd61f0000) { op->kind = K_BR; op->rn = zr(rn); return 1; }
    if ((insn & 0xfffffc1f) == 0xd63f0000) { op->kind = K_BLR; op->rn = zr(rn); op->imm = pc + 4; return 1; }
    if ((insn & 0xfffffc1f) == 0xd65f0000) { op->kind = K_RET; op->rn = zr(rn); return 1; }
    if ((insn & 0x3a000000) == 0x28000000 && !bits(insn, 26, 1)) { // load/store pair
        unsigned opc = bits(insn, 30, 2), mode = bits(insn, 23, 2), load = bits(insn, 22, 1);
        if (opc == 1 || opc == 3 || mode == 0) return 0;
        op->sz = opc == 2 ? 3 : 2;
        op->imm = (uint64_t)(sbits(insn, 15, 7) << op->sz);
        op->rn = sp(rn);
        op->rd = load ? zw(rd) : zr(rd);
        op->ra = load ? zw(bits(insn, 10, 5)) : zr(bits(insn, 10, 5));
        static const unsigned char kl[] = {0, K_LDP_POST, K_LDP_IMM, K_LDP_PRE}, ks[] = {0, K_STP_POST, K_STP_IMM, K_STP_PRE};
        op->kind = load ? kl[mode] : ks[mode];
        return 1;
    }
    if ((insn & 0x3b000000) == 0x39000000 || (insn & 0x3b200000) == 0x38000000 ||
        (insn & 0x3b200c00) == 0x38200800) { // load/store register
        unsigned size = bits(insn, 30, 2), opc = bits(insn, 22, 2), mode;
        if (bits(insn, 26, 1)) return 0; // SIMD and FP
        if ((insn & 0x3b000000) == 0x39000000) { mode = 0; op->imm = (uint64_t)bits(insn, 10, 12) << size; }
        else if ((insn & 0x3b200000) == 0x38000000) {
            unsigned idx = bits(insn, 10, 2);
            if (idx == 2) return 0; // unprivileged
            mode = idx == 0 ? 0 : idx == 1 ? 1 : 2;
            op->imm = (uint64_t)sbits(insn, 12, 9);
        } else {
            unsigned option = bits(insn, 13, 3);
            if (option != 3 && option != 7) return 0; // the prototype carries LSL only
            mode = 3;
            op->rm = zr(rm);
            op->sh = (uint8_t)(bits(insn, 12, 1) ? size : 0);
        }
        op->rn = sp(rn);
        int kind;
        if (opc == 0) { op->rd = zr(rd); kind = K_STB_IMM + (int)size; }
        else if (opc == 1) { op->rd = zw(rd); kind = K_LDB_IMM + (int)size; }
        else if (opc == 2 && size < 3) { op->rd = zw(rd); kind = K_LDSB_IMM + (int)size; }
        else return 0; // PRFM, and sign extension to 32 bits
        static const int stride = K_LDB_POST - K_LDB_IMM;
        op->kind = (uint8_t)(kind + (int)mode * stride);
        return 1;
    }
    return 0;
}

static int ends_block(unsigned kind) { return kind >= K_B && kind <= K_RET; }

static uint32_t fetch(const uint8_t *base, uint64_t pc) {
    uint32_t insn;
    memcpy(&insn, base + pc, 4);
    return insn;
}

static void unknown(uint32_t insn, uint64_t pc) {
    fprintf(stderr, "interp: no decoding for %08x at guest pc 0x%" PRIx64 "\n", insn, pc);
    exit(3);
}

// ---- Engine 1: switch, decoding every instruction as it runs -------------------------------------

#define CASE(name, ...) case K_##name: __VA_ARGS__ break;

static void run_switch(Cpu *c, uint8_t *base, uint64_t pc, int count) {
    Op o, *op = &o;
    while (pc != STOP_PC) {
        uint32_t insn = fetch(base, pc);
        if (!decode(insn, pc, op)) unknown(insn, pc);
        if (count) ++c->steps;
        uint64_t next = pc + 4;
        switch (op->kind) {
            PLAIN_KINDS(CASE)
        case K_B: next = op->imm; break;
        case K_BL: { int32_t d; memcpy(&d, &op->rm, 4); W64(30, op->imm + (uint64_t)(int64_t)d); next = op->imm; break; }
        case K_BCOND: if (cond_holds(c, op->cond)) next = op->imm; break;
        case K_CBZ: if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) == 0) next = op->imm; break;
        case K_CBNZ: if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) != 0) next = op->imm; break;
        case K_TBZ: if (!(R(op->rn) >> op->sh & 1)) next = op->imm; break;
        case K_TBNZ: if (R(op->rn) >> op->sh & 1) next = op->imm; break;
        case K_BR: case K_RET: next = R(op->rn); break;
        case K_BLR: next = R(op->rn); W64(30, op->imm); break;
        default: unknown(insn, pc);
        }
        pc = next;
    }
}

// ---- Blocks: shared by the predecoded, threaded and fused engines --------------------------------

#define BLOCK_MAX 64
#define BLOCK_HASH (1u << 16)

typedef struct {
    Block *hash[BLOCK_HASH];
    int fuse;              // fuse SUBS with the B.cond after it
    const Gadget *gadgets; // the threaded engines' gadget of each kind; NULL for the predecoded one
    size_t blocks, ops, op_bytes, guest_bytes;
} Cache;

static unsigned block_slot(uint64_t pc) { return (unsigned)((pc >> 2) * 0x9E3779B1u) >> 16; }

static int fusable(const Op *cmp, const Op *br, unsigned *out) {
    if (br->kind != K_BCOND) return 0;
    if (cmp->kind != K_SUBSI64 && cmp->kind != K_SUBS64 && cmp->kind != K_SUBSI32 && cmp->kind != K_SUBS32) return 0;
    for (unsigned i = 0; i < sizeof fused_cond_code; ++i)
        if (fused_cond_code[i] == br->cond) {
            unsigned variant = cmp->kind == K_SUBSI64 ? 0 : cmp->kind == K_SUBS64 ? 1 : cmp->kind == K_SUBSI32 ? 2 : 3;
            *out = K_CMPI64_EQ + i * 4 + variant;
            return 1;
        }
    return 0;
}

// Decodes the block at pc: up to BLOCK_MAX instructions, to the first branch; a branch that may fall
// through, and a block cut short, end in a B to the next instruction.
static Block *translate(Cache *cache, const uint8_t *base, uint64_t pc) {
    Op ops[BLOCK_MAX * 2 + 2];
    unsigned n = 0;
    uint64_t at = pc;
    for (;;) {
        Op op;
        uint32_t insn = fetch(base, at);
        if (!decode(insn, at, &op)) unknown(insn, at);
        unsigned fused;
        if (cache->fuse && n > 0 && fusable(&ops[n - 1], &op, &fused)) {
            if (ops[n - 1].kind == K_SUBSI64 || ops[n - 1].kind == K_SUBSI32) {
                uint32_t imm = (uint32_t)ops[n - 1].imm;
                memcpy(&ops[n - 1].rm, &imm, 4);
            }
            ops[n - 1].kind = (uint8_t)fused;
            ops[n - 1].imm = op.imm;
        } else {
            ops[n++] = op;
        }
        at += 4;
        unsigned k = ops[n - 1].kind;
        if (ends_block(k) || k >= K_CMPI64_EQ) {
            if (k == K_BCOND || k == K_CBZ || k == K_CBNZ || k == K_TBZ || k == K_TBNZ || k >= K_CMPI64_EQ) {
                memset(&ops[n], 0, sizeof ops[n]);
                ops[n].kind = K_B;
                ops[n++].imm = at;
            }
            break;
        }
        if (at - pc >= BLOCK_MAX * 4) {
            memset(&ops[n], 0, sizeof ops[n]);
            ops[n].kind = K_B;
            ops[n++].imm = at;
            break;
        }
    }
    Block *block = malloc(sizeof *block + n * sizeof(Op));
    block->pc = pc;
    block->count = n;
    block->guest_bytes = (uint32_t)(at - pc);
    for (unsigned i = 0; i < n; ++i) {
        block->ops[i] = ops[i];
        if (cache->gadgets) block->ops[i].fn = cache->gadgets[ops[i].kind];
    }
    unsigned slot = block_slot(pc);
    block->next = cache->hash[slot];
    cache->hash[slot] = block;
    cache->blocks++;
    cache->ops += n;
    cache->op_bytes += sizeof *block + n * sizeof(Op);
    cache->guest_bytes += block->guest_bytes;
    return block;
}

static Block *lookup(Cache *cache, const uint8_t *base, uint64_t pc) {
    for (Block *b = cache->hash[block_slot(pc)]; b; b = b->next)
        if (b->pc == pc) return b;
    return translate(cache, base, pc);
}

static void cache_free(Cache *cache) {
    for (unsigned i = 0; i < BLOCK_HASH; ++i)
        for (Block *b = cache->hash[i], *next; b; b = next) {
            next = b->next;
            free(b);
        }
}

static unsigned jc_slot(uint64_t pc) { return (unsigned)(pc >> 2) & (JC_SIZE - 1); }

// ---- Engine 2: predecoded operations, a switch per operation -------------------------------------

static void run_predecoded(Cpu *c, uint8_t *base, uint64_t pc, Cache *cache) {
    while (pc != STOP_PC) {
        Block *block = lookup(cache, base, pc);
        if (c->site) { c->site->link = block->ops; c->site = NULL; }
        const Op *op = block->ops;
        for (;;) {
            uint64_t target;
            switch (op->kind) {
                PLAIN_KINDS(CASE)
            case K_BL: { int32_t d; memcpy(&d, &op->rm, 4); W64(30, op->imm + (uint64_t)(int64_t)d); goto direct; }
            case K_B: goto direct;
            case K_BCOND: if (cond_holds(c, op->cond)) goto direct; break;
            case K_CBZ: if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) == 0) goto direct; break;
            case K_CBNZ: if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) != 0) goto direct; break;
            case K_TBZ: if (!(R(op->rn) >> op->sh & 1)) goto direct; break;
            case K_TBNZ: if (R(op->rn) >> op->sh & 1) goto direct; break;
            case K_BLR: target = R(op->rn); W64(30, op->imm); goto indirect;
            case K_BR: case K_RET: target = R(op->rn); goto indirect;
            default: abort();
            }
            ++op;
            continue;
        direct:
            if (op->link && !c->poke) { op = op->link; continue; }
            c->site = (Op *)op;
            pc = op->imm;
            break;
        indirect:
            if (c->jc[jc_slot(target)].pc == target && target != STOP_PC) { op = c->jc[jc_slot(target)].ops; continue; }
            pc = target;
            break;
        }
        if (pc != STOP_PC) {
            Block *b = lookup(cache, base, pc);
            c->jc[jc_slot(pc)].pc = pc;
            c->jc[jc_slot(pc)].ops = b->ops;
        }
    }
}

// ---- Engines 3 to 5: threaded code -------------------------------------------------------------

#define NEXT(o) MUSTTAIL return (o)->fn((o), c, base)

#define GADGET(name, ...)                                                                              \
    static uint64_t g_##name(const Op *op, Cpu *c, uint8_t *base) {                                    \
        __VA_ARGS__ NEXT(op + 1);                                                                             \
    }
PLAIN_KINDS(GADGET)

// A direct branch: on through its link, or back to the dispatcher, which links it.
static inline uint64_t go_direct(const Op *op, Cpu *c) {
    c->site = (Op *)op;
    return op->imm;
}
#define DIRECT(op)                                                                                     \
    do {                                                                                               \
        const Op *t_ = (op)->link;                                                                     \
        if (__builtin_expect(t_ != NULL && !c->poke, 1)) NEXT(t_);                                     \
        return go_direct((op), c);                                                                     \
    } while (0)
#define INDIRECT(target)                                                                               \
    do {                                                                                               \
        uint64_t t_ = (target);                                                                        \
        unsigned s_ = jc_slot(t_);                                                                     \
        if (__builtin_expect(c->jc[s_].pc == t_ && !c->poke, 1)) NEXT(c->jc[s_].ops);                  \
        c->site = NULL;                                                                                \
        return t_;                                                                                     \
    } while (0)

static uint64_t g_B(const Op *op, Cpu *c, uint8_t *base) { DIRECT(op); }
static uint64_t g_BL(const Op *op, Cpu *c, uint8_t *base) {
    int32_t d;
    memcpy(&d, &op->rm, 4);
    W64(30, op->imm + (uint64_t)(int64_t)d);
    DIRECT(op);
}
static uint64_t g_BCOND(const Op *op, Cpu *c, uint8_t *base) {
    if (cond_holds(c, op->cond)) DIRECT(op);
    NEXT(op + 1);
}
static uint64_t g_CBZ(const Op *op, Cpu *c, uint8_t *base) {
    if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) == 0) DIRECT(op);
    NEXT(op + 1);
}
static uint64_t g_CBNZ(const Op *op, Cpu *c, uint8_t *base) {
    if ((op->sz ? R(op->rn) : (uint32_t)R(op->rn)) != 0) DIRECT(op);
    NEXT(op + 1);
}
static uint64_t g_TBZ(const Op *op, Cpu *c, uint8_t *base) {
    if (!(R(op->rn) >> op->sh & 1)) DIRECT(op);
    NEXT(op + 1);
}
static uint64_t g_TBNZ(const Op *op, Cpu *c, uint8_t *base) {
    if (R(op->rn) >> op->sh & 1) DIRECT(op);
    NEXT(op + 1);
}
static uint64_t g_BR(const Op *op, Cpu *c, uint8_t *base) { INDIRECT(R(op->rn)); }
static uint64_t g_RET(const Op *op, Cpu *c, uint8_t *base) { INDIRECT(R(op->rn)); }
static uint64_t g_BLR(const Op *op, Cpu *c, uint8_t *base) {
    uint64_t t = R(op->rn);
    W64(30, op->imm);
    INDIRECT(t);
}

// The fused compare's immediate: decode put it in imm, which the branch's target then took, so
// translate moves it to the rm..sz bytes (12 bits, shifted by at most 12: it fits in 32).
static inline uint64_t fused_imm(const Op *op) {
    uint32_t v;
    memcpy(&v, &op->rm, 4);
    return v;
}
#define FUSED(cc, rel, type)                                                                           \
    static uint64_t g_CMPI64_##cc(const Op *op, Cpu *c, uint8_t *base) {                               \
        uint64_t a = R(op->rn), b = fused_imm(op), r = a - b;                                          \
        FLAGS(F_SUB64, a, b, r); W64(op->rd, r);                                                       \
        if ((type)a rel(type) b) DIRECT(op);                                                           \
        NEXT(op + 1);                                                                                  \
    }                                                                                                  \
    static uint64_t g_CMPR64_##cc(const Op *op, Cpu *c, uint8_t *base) {                               \
        uint64_t a = R(op->rn), b = R(op->rm), r = a - b;                                              \
        FLAGS(F_SUB64, a, b, r); W64(op->rd, r);                                                       \
        if ((type)a rel(type) b) DIRECT(op);                                                           \
        NEXT(op + 1);                                                                                  \
    }                                                                                                  \
    static uint64_t g_CMPI32_##cc(const Op *op, Cpu *c, uint8_t *base) {                               \
        uint64_t a = R(op->rn), b = fused_imm(op), r = (uint32_t)(a - b);                              \
        FLAGS(F_SUB32, a, b, r); W64(op->rd, r);                                                       \
        if (cond_holds(c, fused_cond(K_CMPI32_##cc))) DIRECT(op);                                      \
        NEXT(op + 1);                                                                                  \
    }                                                                                                  \
    static uint64_t g_CMPR32_##cc(const Op *op, Cpu *c, uint8_t *base) {                               \
        uint64_t a = R(op->rn), b = R(op->rm), r = (uint32_t)(a - b);                                  \
        FLAGS(F_SUB32, a, b, r); W64(op->rd, r);                                                       \
        if (cond_holds(c, fused_cond(K_CMPR32_##cc))) DIRECT(op);                                      \
        NEXT(op + 1);                                                                                  \
    }
static inline unsigned fused_cond(unsigned kind) { return fused_cond_code[(kind - K_CMPI64_EQ) / 4]; }
FUSED_CONDS(FUSED)
#undef FUSED

static Gadget gadget_table[K_COUNT];

static void gadgets_init(void) {
#define G(name, ...) gadget_table[K_##name] = g_##name;
    PLAIN_KINDS(G)
#undef G
#define G(name) gadget_table[K_##name] = g_##name;
    BRANCH_KINDS(G)
#undef G
#define G(cc, rel, type) gadget_table[K_CMPI64_##cc] = g_CMPI64_##cc; gadget_table[K_CMPR64_##cc] = g_CMPR64_##cc; \
    gadget_table[K_CMPI32_##cc] = g_CMPI32_##cc; gadget_table[K_CMPR32_##cc] = g_CMPR32_##cc;
    FUSED_CONDS(G)
#undef G
}

static void run_threaded(Cpu *c, uint8_t *base, uint64_t pc, Cache *cache, int chain) {
    while (pc != STOP_PC) {
        Block *block = lookup(cache, base, pc);
        c->jc[jc_slot(pc)].pc = pc;
        c->jc[jc_slot(pc)].ops = block->ops;
        if (c->site) {
            if (chain) c->site->link = block->ops;
            c->site = NULL;
        }
        pc = block->ops[0].fn(block->ops, c, base);
    }
}

// ---- The harness --------------------------------------------------------------------------------

#define GUEST_SIZE (64u << 20)
#define GUEST_CODE 0x10000u
#define GUEST_DATA 0x200000u
#define GUEST_STACK_TOP (GUEST_SIZE - 64)

typedef struct {
    const char *name;
    uint64_t which, args[4]; // guest addresses where an argument is a pointer (relocated for native)
    unsigned pointers;       // bit i: args[i] is a guest address
} Kernel;

static const Kernel kernels[] = {
    {"loop", 0, {3000000}, 0},
    {"fib", 1, {24}, 0},
    {"hash", 2, {GUEST_DATA, 65536, 12}, 1},
    {"copy", 3, {GUEST_DATA + 0x100000, GUEST_DATA + 0x200000, 8192, 64}, 3},
    {"sort", 4, {GUEST_DATA + 0x300000, 60000, 12345}, 1},
};
enum { KERNELS = sizeof kernels / sizeof kernels[0] };

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void fill_data(uint8_t *base) {
    uint64_t x = 88172645463325252ull;
    for (uint32_t i = 0; i < 0x300000; ++i) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        base[GUEST_DATA + i] = (uint8_t)x;
    }
}

typedef uint64_t (*NativeEntry)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

#if defined(__aarch64__)
// On an AArch64 host native is the guest's own code, the same instructions: the blob is mapped
// executable and called with host addresses for the pointers.
static NativeEntry native_entry;
static void native_init(const uint8_t *blob, size_t size) {
    void *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(code, blob, size);
    mprotect(code, size, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)code, (char *)code + size);
    native_entry = (NativeEntry)code;
}
static uint64_t native_call(uint64_t which, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    return native_entry(which, a, b, c, d);
}
#define NATIVE_IS "the guest's own instructions"
#else
// On another host native is kernels.c compiled for it (build.sh), the same algorithm.
uint64_t k_loop(uint64_t);
uint64_t k_fib(uint64_t);
uint64_t k_hash(const uint8_t *, uint64_t, uint64_t);
uint64_t k_copy(uint64_t *, const uint64_t *, uint64_t, uint64_t);
uint64_t k_sort(uint32_t *, uint64_t, uint64_t);
static void native_init(const uint8_t *blob, size_t size) { (void)blob; (void)size; }
static uint64_t native_call(uint64_t which, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    switch (which) {
    case 0: return k_loop(a);
    case 1: return k_fib(a);
    case 2: return k_hash((const uint8_t *)a, b, c);
    case 3: return k_copy((uint64_t *)a, (const uint64_t *)b, c, d);
    default: return k_sort((uint32_t *)a, b, c);
    }
}
#define NATIVE_IS "kernels.c compiled for this host"
#endif

enum { E_NATIVE, E_SWITCH, E_PREDECODED, E_THREADED, E_FUSED, E_NOCHAIN, ENGINES };
static const char *engine_names[ENGINES] = {"native", "switch", "predecoded", "threaded", "fused", "nochain"};

typedef struct { double best; uint64_t result; size_t blocks, ops, op_bytes, guest_bytes; } Outcome;

static Outcome run(int engine, const Kernel *k, uint8_t *base, int rounds) {
    Outcome out = {1e30, 0, 0, 0, 0, 0};
    for (int round = 0; round < rounds; ++round) {
        fill_data(base);
        uint64_t args[4];
        for (int i = 0; i < 4; ++i)
            args[i] = k->args[i] + ((k->pointers >> i & 1) && engine == E_NATIVE ? (uint64_t)(uintptr_t)base : 0);
        static Cpu cpu;
        Cache *cache = NULL;
        if (engine >= E_PREDECODED) {
            cache = calloc(1, sizeof *cache);
            cache->fuse = engine == E_FUSED;
            cache->gadgets = engine == E_PREDECODED ? NULL : gadget_table;
        }
        memset(&cpu, 0, sizeof cpu);
        cpu.x[0] = k->which;
        for (int i = 0; i < 4; ++i) cpu.x[1 + i] = args[i];
        cpu.x[30] = STOP_PC;
        cpu.x[R_SP] = GUEST_STACK_TOP;
        // Translation is part of the time (a cold cache each round), as it is for a real run.
        double t0 = now();
        switch (engine) {
        case E_NATIVE: cpu.x[0] = native_call(k->which, args[0], args[1], args[2], args[3]); break;
        case E_SWITCH: run_switch(&cpu, base, GUEST_CODE, 0); break;
        case E_PREDECODED: run_predecoded(&cpu, base, GUEST_CODE, cache); break;
        default: run_threaded(&cpu, base, GUEST_CODE, cache, engine != E_NOCHAIN); break;
        }
        double t = now() - t0;
        if (t < out.best) out.best = t;
        out.result = cpu.x[0];
        if (cache) {
            out.blocks = cache->blocks;
            out.ops = cache->ops;
            out.op_bytes = cache->op_bytes;
            out.guest_bytes = cache->guest_bytes;
            cache_free(cache);
            free(cache);
        }
    }
    return out;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s GUEST.bin [ENGINE...] [-r ROUNDS] [-k KERNEL]\n", argv[0]);
        return 2;
    }
    int rounds = 5, want[ENGINES] = {0}, any = 0;
    const char *only = NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "-r") && i + 1 < argc) { rounds = atoi(argv[++i]); continue; }
        if (!strcmp(argv[i], "-k") && i + 1 < argc) { only = argv[++i]; continue; }
        int found = 0;
        for (int e = 0; e < ENGINES; ++e)
            if (!strcmp(argv[i], engine_names[e])) { want[e] = 1; found = any = 1; }
        if (!found) { fprintf(stderr, "unknown engine %s\n", argv[i]); return 2; }
    }
    if (!any) for (int e = 0; e < ENGINES; ++e) want[e] = 1;
    want[E_NATIVE] = 1;

    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    uint8_t *base = mmap(NULL, GUEST_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    size_t size = fread(base + GUEST_CODE, 1, GUEST_DATA - GUEST_CODE, f);
    fclose(f);
    native_init(base + GUEST_CODE, size);
    cond_table_init();
    gadgets_init();

    // Guest instructions per kernel, counted once by the switch engine (not timed).
    printf("# native: %s; window base %p; %d rounds, best\n", NATIVE_IS, (void *)base, rounds);
    printf("%-6s %-10s %10s %8s %12s %8s %s\n", "kernel", "engine", "ms", "x native", "ns/guest-ins", "ok", "decoded");
    for (int k = 0; k < KERNELS; ++k) {
        if (only && strcmp(only, kernels[k].name)) continue;
        static Cpu cpu;
        memset(&cpu, 0, sizeof cpu);
        fill_data(base);
        cpu.x[0] = kernels[k].which;
        for (int i = 0; i < 4; ++i) cpu.x[1 + i] = kernels[k].args[i];
        cpu.x[30] = STOP_PC;
        cpu.x[R_SP] = GUEST_STACK_TOP;
        run_switch(&cpu, base, GUEST_CODE, 1);
        uint64_t steps = cpu.steps;
        Outcome native = run(E_NATIVE, &kernels[k], base, rounds);
        for (int e = 0; e < ENGINES; ++e) {
            if (!want[e]) continue;
            Outcome o = e == E_NATIVE ? native : run(e, &kernels[k], base, rounds);
            char decoded[96] = "";
            if (o.blocks)
                snprintf(decoded, sizeof decoded, "%zu blocks, %zu ops, %zu B for %zu guest B", o.blocks, o.ops,
                         o.op_bytes, o.guest_bytes);
            printf("%-6s %-10s %10.2f %8.2f %12.2f %8s %s\n", kernels[k].name, engine_names[e], o.best * 1e3,
                   o.best / native.best, o.best * 1e9 / (double)steps, o.result == native.result ? "yes" : "NO",
                   decoded);
        }
        printf("%-6s %" PRIu64 " guest instructions\n", kernels[k].name, steps);
    }
    return 0;
}
