// The IR interpreter (ir_interp.h).

#include "ir_interp.h"
#include "ir_ops.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

void ir_interp_init(IrInterp *in) { memset(in, 0, sizeof *in); }

void ir_interp_links_clear(IrInterp *in) { memset(in->links, 0, sizeof in->links); }

void ir_interp_destroy(IrInterp *in) {
    free(in->values);
    ir_interp_code_destroy(&in->scratch);
    memset(in, 0, sizeof *in);
}

#if defined(__GNUC__) || defined(__clang__)
#define IR_NOINLINE __attribute__((noinline))
#else
#define IR_NOINLINE
#endif

// Whether the TLB may keep the host address of `addr` for later accesses of the same burst: not where
// another thread's first write moves the chunk meanwhile, since what that thread wrote would never be
// seen at the old address (window.h). In a build without threads there is no other.
static int paged_stays(const GuestWindow *w, uint64_t addr) {
#ifdef __wasm_atomics__
    w = guest_window_paged_of(w, &addr);
    return w && addr < w->size && !guest_window_paged_moves(w, addr >> w->shift);
#else
    (void)w, (void)addr;
    return 1;
#endif
}

static IR_NOINLINE void *paged_tlb_fill(IrInterp *in, const GuestWindow *w, uint64_t addr, unsigned size,
                                        unsigned need) {
    // Before the address is looked up: a chunk that stays now does so for the rest of the burst.
    const int stays = (need & GUEST_WINDOW_PAGE_WRITE) || paged_stays(w, addr);
    uintptr_t host = 0;
    const uintptr_t *table = (need & GUEST_WINDOW_PAGE_WRITE) ? w->store : w->load;
    uint64_t mask = (UINT64_C(1) << w->shift) - 1;
    if (addr < w->size) {
        uintptr_t slot = table[addr >> w->shift];
        if (slot && (addr & mask) <= mask + 1 - size) host = slot + (uintptr_t)(addr & mask);
    }
    if (!host) host = guest_window_paged_access(w, addr, size, need);
    if (host && stays && (addr & 0xfffu) <= 4096u - size) {
        IrInterpTlb *t = &in->tlb[(addr >> 12) & (IR_INTERP_TLB - 1)];
        uint64_t page = addr & ~UINT64_C(0xfff);
        uintptr_t delta = host - (uintptr_t)addr;
        t->rtag = page;
        t->rdelta = delta;
        if (need & GUEST_WINDOW_PAGE_WRITE) {
            t->wtag = page;
            t->wdelta = delta;
        } else if (t->wtag == page) {
            t->wdelta = delta;
        }
    }
    return (void *)host;
}

// A paged window's host address: checks the interpreter's 256-entry 4 KiB page TLB first, else
// fills it from the chunk table or guest_window_paged_access (arch/window.h), else NULL.
// Single-compare page-crossing check: empty slots hold UINT64_MAX (bit 0 set), and a filled slot
// at index `i` holds a page with `(tag >> 12) & 255 == i`. If `addr + size - 1` crosses into the
// next 4 KiB page, its page index is `(i + 1) & 255 != i`, so the tag compare always misses.
static inline void *paged_direct(IrInterp *in, const GuestWindow *w, uint64_t addr, unsigned size, int write) {
    const IrInterpTlb *t = &in->tlb[(addr >> 12) & (IR_INTERP_TLB - 1)];
    uint64_t end_page = (addr + (size - 1u)) & ~UINT64_C(0xfff);
    if (write) {
        if (t->wtag == end_page) return (void *)((uintptr_t)addr + t->wdelta);
    } else {
        if (t->rtag == end_page) return (void *)((uintptr_t)addr + t->rdelta);
    }
    return paged_tlb_fill(in, w, addr, size,
                          write ? (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE) : GUEST_WINDOW_PAGE_READ);
}

// The direct path's host address of `size` bytes at `addr`, for a read (or, `write`, a write too),
// or NULL.
static void *direct(IrInterp *in, const IrMemory *mem, uint64_t addr, unsigned size, int write) {
    if (mem->paged) return paged_direct(in, mem->paged, addr, size, write);
    if (addr < mem->limit && mem->limit - addr >= size) return (void *)(uintptr_t)(addr + mem->delta);
    return NULL;
}

static void paged_tlb_invalidate_range(IrInterp *in, const GuestWindow *w, uint64_t addr, unsigned size) {
    if (!size) return;
    uint64_t chunk_bytes = UINT64_C(1) << w->shift;
    uint64_t start = addr & ~(chunk_bytes - 1);
    uint64_t last = (addr + size - 1) & ~(chunk_bytes - 1);
    for (uint64_t c = start;; c += chunk_bytes) {
        for (uint64_t off = 0; off < chunk_bytes; off += 4096) {
            uint64_t p = c + off;
            IrInterpTlb *t = &in->tlb[(p >> 12) & (IR_INTERP_TLB - 1)];
            if (t->rtag == p) t->rtag = UINT64_MAX;
            if (t->wtag == p) t->wtag = UINT64_MAX;
        }
        if (c == last) break;
    }
}

static int mem_read(IrInterp *in, const IrMemory *mem, uint64_t addr, unsigned char *out, unsigned size) {
    void *p = direct(in, mem, addr, size, 0);
    if (p) {
        memcpy(out, p, size);
        return 0;
    }
    if (!mem->read) return IR_FAULT_MAPERR;
    int fault = mem->read(mem->ctx, addr, out, size);
    if (!fault && mem->paged) paged_tlb_invalidate_range(in, mem->paged, addr, size);
    return fault;
}

static int mem_write(IrInterp *in, const IrMemory *mem, uint64_t addr, const unsigned char *in_bytes, unsigned size) {
    unsigned char *p = direct(in, mem, addr, size, 1);
    if (p && mem->paged) { // the window's pages allow all of it
        memcpy(p, in_bytes, size);
        return 0;
    }
    if (p) {
        // A store across a page boundary (4 KiB, the smallest page of any guest) changes neither
        // page when either faults: the first page is probed by writing its first byte back, then
        // the second page is written, then the first. (Another thread's store to that byte in
        // between would be lost: a race that x86 does not order either, as the store is split.)
        unsigned first = 4096 - (unsigned)(addr & 4095);
        if (first < size) {
            volatile unsigned char *probe = p;
            *probe = *probe;
            memcpy(p + first, in_bytes + first, size - first);
            memcpy(p, in_bytes, first);
        } else {
            memcpy(p, in_bytes, size);
        }
        return 0;
    }
    if (!mem->write) return IR_FAULT_MAPERR;
    int fault = mem->write(mem->ctx, addr, in_bytes, size);
    // A slow-path paged store can split a copy-on-write chunk, moving the host backing of every
    // page in that chunk; drop cached read translations so subsequent loads see the new slot.
    if (!fault && mem->paged) {
        // ir_interp_invalidate takes effect at the next chain entry. A load in
        // this very instruction stream may already need the new backing.
        paged_tlb_invalidate_range(in, mem->paged, addr, size);
        ir_interp_invalidate(in);
    }
    return fault;
}

// An atomic read-modify-write at p, naturally aligned for `size`: the old value, or 0 with *done
// clear when it is not aligned (then the interpreter reads and writes as for one thread).
static uint64_t atomic_rmw(void *p, unsigned size, IrOpcode op, IrRmw rmw_op, uint64_t v, uint64_t expected, int *done) {
    *done = 1;
// type is a type name, which cannot be parenthesized in a declaration.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define IR_ATOMIC_CASE(type)                                                                       \
    {                                                                                              \
        type *q = p, x = (type)v, e = (type)expected;                                              \
        if (op == IR_CMPXCHG) {                                                                    \
            __atomic_compare_exchange_n(q, &e, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);          \
            return e;                                                                              \
        }                                                                                          \
        switch (rmw_op) {                                                                          \
        case IR_RMW_ADD: return __atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);                        \
        case IR_RMW_AND: return __atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);                        \
        case IR_RMW_OR: return __atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);                          \
        case IR_RMW_XOR: return __atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);                        \
        default: return __atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);                               \
        }                                                                                          \
    }
// NOLINTEND(bugprone-macro-parentheses)
    if (((uintptr_t)p & (size - 1)) == 0) {
        switch (size) {
        case 1: IR_ATOMIC_CASE(uint8_t)
        case 2: IR_ATOMIC_CASE(uint16_t)
        case 4: IR_ATOMIC_CASE(uint32_t)
        case 8: IR_ATOMIC_CASE(uint64_t)
        default: break;
        }
    }
#undef IR_ATOMIC_CASE
    *done = 0;
    return 0;
}

static void set_pc(const IrBlock *b, void *state, uint64_t pc) {
    memcpy((unsigned char *)state + b->guest->pc_offset, &pc, sizeof pc);
}

// A value is a v128's room; integers sit in lo.
static IrV128 to_v128(IrType ty, uint64_t x) {
    IrV128 v = {x & ir_mask(ty), 0};
    return v;
}

static uint64_t rmw(IrRmw op, IrType ty, uint64_t old, uint64_t v) {
    switch (op) {
    case IR_RMW_ADD: return ir_op_add(ty, old, v);
    case IR_RMW_AND: return ir_op_and(ty, old, v);
    case IR_RMW_OR: return ir_op_or(ty, old, v);
    case IR_RMW_XOR: return ir_op_xor(ty, old, v);
    default: return v & ir_mask(ty); // IR_RMW_XCHG
    }
}


// ---- The interpreter's form of a block ---------------------------------------------------------
//
// Values live in 8-byte slots (a v128 in two, lo first): IrInterpCode.slot gives each operation's.
// An operation runs as an IrInterpInsn: its handler, the slots of its result (d) and operands
// (a, b, c), and an immediate. What the fields hold otherwise is said at each handler.

typedef struct IrInterpInsn {
    uintptr_t h;         // the handler: a label's address (IR_THREADED), else its number
    uint16_t d, a, b, c;
    uint64_t imm;
} IrInterpInsn;

#ifndef IR_THREADED // 0 to build the switch where labels as values would do
#if defined(__GNUC__) || defined(__clang__)
#define IR_THREADED 1 // labels as values: each handler jumps to the next one itself
#else
#define IR_THREADED 0
#endif
#endif

// Handlers of one operation of each integer type, in the order of ir_type_index.
#define IR_TYPED(X, name) X(name##8) X(name##16) X(name##32) X(name##64)

// Every handler. GENERIC runs any operation as the IR has it (imm: its index); the others are
// special forms. A name ending in I has a constant second operand in imm.
#define IR_HANDLERS(X)                                                                             \
    X(GENERIC) X(JUMP) X(JUMP_IND) X(BRANCH) X(TERM) X(EXIT_IF) X(CONST) X(MOV) X(SELECT)          \
    X(PARITY8) X(UMULH)                                                                            \
    X(SMULH) X(AND) X(ANDI) X(OR) X(ORI) X(XOR) X(XORI) X(ANDN) X(GET128) X(PUT128) X(LOAD128)      \
    X(STORE128) X(FADD64) X(FSUB64) X(FMUL64) X(FDIV64) X(FEQ64) X(FLT64) X(FLE64)                 \
    X(ST_MOV64) X(ST_ADDI64) X(GET_ADDI64) X(LOAD64_ST) X(LOAD64_PUT) X(LOAD64_ST_PUT)             \
    X(STORE64_STVAL) X(BR_EQI64) X(BR_NEI64) X(BR_EQ64) X(BR_NE64) X(BR_LTU64) X(BR_LTS64)         \
    X(BR_EQI32) X(BR_NEI32) X(BR_LTU32) X(BR_LTS32) X(BR_EQI8) X(BR_NEI8)                          \
    X(EXIT_EQI64) X(EXIT_NEI64)                                                                    \
    IR_TYPED(X, GET) IR_TYPED(X, PUT) IR_TYPED(X, PUTI) IR_TYPED(X, LOAD)                          \
    IR_TYPED(X, STORE) IR_TYPED(X, ADD) IR_TYPED(X, ADDI) IR_TYPED(X, SUB) IR_TYPED(X, SUBI)        \
    IR_TYPED(X, MUL) IR_TYPED(X, MULI) IR_TYPED(X, SHL) IR_TYPED(X, SHLI) IR_TYPED(X, SHR)          \
    IR_TYPED(X, SHRI) IR_TYPED(X, SAR) IR_TYPED(X, SARI) IR_TYPED(X, ROL) IR_TYPED(X, ROLI)         \
    IR_TYPED(X, ROR) IR_TYPED(X, RORI) IR_TYPED(X, NOT) IR_TYPED(X, NEG) IR_TYPED(X, BSWAP)         \
    IR_TYPED(X, TRUNC) IR_TYPED(X, SEXT) IR_TYPED(X, EQ) IR_TYPED(X, EQI) IR_TYPED(X, NE)           \
    IR_TYPED(X, NEI) IR_TYPED(X, LTU) IR_TYPED(X, LTUI) IR_TYPED(X, LTS) IR_TYPED(X, LTSI)          \
    IR_TYPED(X, LEU) IR_TYPED(X, LEUI) IR_TYPED(X, LES) IR_TYPED(X, LESI)

enum {
#define IR_HANDLER_ENUM(name) H_##name,
    IR_HANDLERS(IR_HANDLER_ENUM)
#undef IR_HANDLER_ENUM
    H_COUNT,
};

// 0 to 3 for i8 to i64, -1 for any other type.
static int ir_type_index(IrType ty) {
    switch (ty) {
    case IR_I8: return 0;
    case IR_I16: return 1;
    case IR_I32: return 2;
    case IR_I64: return 3;
    default: return -1;
    }
}

// An integer type of `bytes` bytes, for moves of bits (GET, PUT, LOAD, STORE of any type).
static int ir_size_index(unsigned bytes) {
    switch (bytes) {
    case 1: return 0;
    case 2: return 1;
    case 4: return 2;
    case 8: return 3;
    default: return -1;
    }
}

// ---- Values, as the IR has them ----------------------------------------------------------------

static IrV128 value(const IrInterpCode *code, const uint64_t *r, IrValue v) {
    IrV128 x = {0, 0};
    if (v == IR_NONE) return x;
    uint32_t s = code->slot[v];
    x.lo = r[s];
    if (code->block->ops[v].ty == IR_V128) x.hi = r[s + 1];
    return x;
}

static void set_value(const IrInterpCode *code, uint64_t *r, uint32_t i, IrV128 x) {
    IrType ty = (IrType)code->block->ops[i].ty;
    if (ty == IR_VOID) return;
    uint32_t s = code->slot[i];
    r[s] = x.lo;
    if (ty == IR_V128) r[s + 1] = x.hi;
}

// A pure operation (ir.h) of operands a, b, c.
static IrV128 pure_value(const IrOp *op, IrV128 va, IrV128 vb, IrV128 vc) {
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    uint64_t a = va.lo, bb = vb.lo, c = vc.lo, r = 0;
    switch ((IrOpcode)op->op) {
    case IR_CONST: r = op->imm; break;
    case IR_ADD: r = ir_op_add(ty, a, bb); break;
    case IR_SUB: r = ir_op_sub(ty, a, bb); break;
    case IR_MUL: r = ir_op_mul(ty, a, bb); break;
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
        if (ty == IR_V128) return ir_op_v128_bitwise((IrOpcode)op->op, va, vb);
        r = op->op == IR_AND ? ir_op_and(ty, a, bb) : op->op == IR_OR ? ir_op_or(ty, a, bb)
            : op->op == IR_XOR ? ir_op_xor(ty, a, bb) : ir_op_andn(ty, a, bb);
        break;
    case IR_SHL: r = ir_op_shl(ty, a, bb); break;
    case IR_SHR: r = ir_op_shr(ty, a, bb); break;
    case IR_SAR: r = ir_op_sar(ty, a, bb); break;
    case IR_ROL: r = ir_op_rol(ty, a, bb); break;
    case IR_ROR: r = ir_op_ror(ty, a, bb); break;
    case IR_NOT:
        if (ty == IR_V128) return ir_op_v128_bitwise(IR_NOT, va, va);
        r = ir_op_not(ty, a);
        break;
    case IR_NEG: r = ir_op_neg(ty, a); break;
    case IR_CLZ: r = ir_op_clz(ty, a); break;
    case IR_CTZ: r = ir_op_ctz(ty, a); break;
    case IR_POPCNT: r = ir_op_popcnt(ty, a); break;
    case IR_BSWAP: r = ir_op_bswap(ty, a); break;
    case IR_PARITY8: r = ir_op_parity8(a); break;
    case IR_UMULH: r = ir_op_umulh(a, bb); break;
    case IR_SMULH: r = ir_op_smulh(a, bb); break;
    case IR_UDIV: r = ir_op_udiv(ty, a, bb); break;
    case IR_UREM: r = ir_op_urem(ty, a, bb); break;
    case IR_SDIV: r = ir_op_sdiv(ty, a, bb); break;
    case IR_SREM: r = ir_op_srem(ty, a, bb); break;
    case IR_UDIV2: r = ir_op_udiv2(a, bb, c); break;
    case IR_UREM2: r = ir_op_urem2(a, bb, c); break;
    case IR_SDIV2: r = ir_op_sdiv2(a, bb, c); break;
    case IR_SREM2: r = ir_op_srem2(a, bb, c); break;
    case IR_UDIV2_FAULTS: r = ir_op_udiv2_faults(a, bb, c); break;
    case IR_SDIV2_FAULTS: r = ir_op_sdiv2_faults(a, bb, c); break;
    case IR_EQ: r = sty == IR_V128 ? (va.lo == vb.lo && va.hi == vb.hi) : ir_op_eq(sty, a, bb); break;
    case IR_NE: r = sty == IR_V128 ? (va.lo != vb.lo || va.hi != vb.hi) : ir_op_ne(sty, a, bb); break;
    case IR_LTU: r = ir_op_ltu(sty, a, bb); break;
    case IR_LTS: r = ir_op_lts(sty, a, bb); break;
    case IR_LEU: r = ir_op_leu(sty, a, bb); break;
    case IR_LES: r = ir_op_les(sty, a, bb); break;
    case IR_ADDV: r = ir_op_addv(sty, a, bb); break;
    case IR_SUBV: r = ir_op_subv(sty, a, bb); break;
    case IR_SELECT: return a ? vb : vc;
    case IR_ZEXT:
        if (sty == IR_V128) return to_v128(IR_I64, 0); // never: ZEXT from v128 is not well formed (ir_check)
        return to_v128(sty, a); // to an integer or to v128: zero above
    case IR_SEXT: r = ir_op_sext(sty, ty, a); break;
    case IR_TRUNC: r = ir_op_trunc(ty, a); break; // from v128 too: its low lane
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        return ir_op_vlanes((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VEXTMUL: return ir_op_vextmul(op->aux, va, vb);
    case IR_VSPLAT: return ir_op_vsplat(1u << op->aux, a);
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI: return ir_op_vshift((IrOpcode)op->op, 1u << op->aux, va, bb);
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV: return ir_op_vshiftv((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VPACKSS: case IR_VPACKUS: return ir_op_vpack((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VPMADDWD: return ir_op_vpmaddwd(va, vb);
    case IR_VPSADBW: return ir_op_vpsadbw(va, vb);
    case IR_VBSHL: case IR_VBSHR: return ir_op_vbshift((IrOpcode)op->op, va, op->imm);
    case IR_VSHUF32: return ir_op_vshuf32(va, op->imm);
    case IR_VUNPCKL: case IR_VUNPCKH: return ir_op_vunpack((IrOpcode)op->op, 1u << op->aux, va, vb);
    case IR_VSWIZZLE: return ir_op_vswizzle(va, vb);
    case IR_VMOVMSK8: r = ir_op_vmovmsk8(va); break;
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: r = ir_op_farith((IrOpcode)op->op, ty, a, bb); break;
    case IR_FSQRT: r = ir_op_fsqrt(ty, a); break;
    case IR_FEQ: case IR_FLT: case IR_FLE: r = ir_op_fcmp((IrOpcode)op->op, sty, a, bb); break;
    case IR_FTOSI: r = ir_op_ftosi(ty, sty, a); break;
    case IR_SITOF: r = ir_op_sitof(ty, sty, a); break;
    case IR_FCVT: r = ir_op_fcvt(ty, a); break;
    default: break; // not a pure operation: never asked
    }
    return to_v128(ty == IR_VOID ? IR_I64 : ty, r);
}

static void put_value(const IrInterpCode *code, const uint64_t *r, unsigned char *st, const IrOp *op) {
    IrV128 x = value(code, r, op->a);
    if (op->sty == IR_V128) ir_v128_bytes(x, st + op->imm);
    else memcpy(st + op->imm, &x.lo, ir_type_bytes((IrType)op->sty)); // little-endian hosts: the low bytes
}

// The block leaves early at operation `at`, which is not an EXIT_IF to an address (opt.c makes
// those read the whole state, so that no cold PUT before one is part of it): computes the cold
// values before `at` and applies the cold PUTs that are part of the state there (IR_OP_COLD).
static void recover(const IrInterpCode *code, uint64_t *r, unsigned char *st, uint32_t at) {
    const IrBlock *b = code->block;
    for (uint32_t i = 0; i < at && i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (!(op->flags & IR_OP_COLD)) continue;
        if (op->op == IR_PUT) {
            if (ir_op_cold_put_applies(b, i, at)) put_value(code, r, st, op);
        } else {
            set_value(code, r, i, pure_value(op, value(code, r, op->a), value(code, r, op->b), value(code, r, op->c)));
        }
    }
}

// Leaves the block at operation k, by a fault of its access at `addr`, or (trap 0) at a trap of an
// EXIT_IF or at an EXIT_IF to an address.
static void leave_fault(const IrInterpCode *code, uint64_t *r, unsigned char *st, uint32_t k, int fault, int write,
                        uint64_t addr, IrExit *exit) {
    const IrBlock *b = code->block;
    const IrOp *op = &b->ops[k];
    memset(exit, 0, sizeof *exit);
    exit->kind = IR_EXIT_FAULT;
    exit->fault = (uint8_t)fault;
    exit->write = write || (op->aux & IR_MEM_UPDATE);
    exit->stack = (op->aux & IR_MEM_STACK) != 0;
    exit->insn = op->insn;
    exit->info = addr;
    exit->pc = b->insn_pc[op->insn];
    if (code->cold) recover(code, r, st, k);
    set_pc(b, st, exit->pc);
}

static void leave_exit_if(const IrInterpCode *code, uint64_t *r, unsigned char *st, uint32_t k, IrExit *exit) {
    const IrBlock *b = code->block;
    const IrOp *op = &b->ops[k];
    memset(exit, 0, sizeof *exit);
    if (op->aux == IR_TRAP_NONE) {
        exit->kind = IR_EXIT_JUMP;
        exit->pc = op->imm;
    } else {
        exit->kind = IR_EXIT_TRAP;
        exit->trap = op->aux;
        exit->info = op->imm;
        exit->pc = b->insn_pc[op->insn];
        if (code->cold) recover(code, r, st, k);
    }
    exit->insn = op->insn;
    set_pc(b, st, exit->pc);
}

static void leave_term(const IrInterpCode *code, const uint64_t *r, unsigned char *st, IrExit *exit) {
    const IrBlock *b = code->block;
    const IrTerm *t = &b->term;
    memset(exit, 0, sizeof *exit);
    exit->insn = t->insn;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_BRANCH:
        exit->kind = IR_EXIT_JUMP;
        exit->pc = r[code->slot[t->cond]] ? t->pc : t->pc_false;
        break;
    case IR_TERM_JUMP_IND:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = r[code->slot[t->target]];
        break;
    case IR_TERM_SYSCALL:
        exit->kind = IR_EXIT_SYSCALL;
        exit->pc = t->pc;
        break;
    case IR_TERM_TRAP:
        exit->kind = IR_EXIT_TRAP;
        exit->trap = t->trap;
        exit->pc = t->pc;
        exit->info = t->info;
        break;
    default: // IR_TERM_JUMP (ir_check refuses a block without a terminator)
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = t->pc;
        break;
    }
    set_pc(b, st, exit->pc);
}

// Runs operation k of the block as the IR has it, with `addr` for its address when `have_addr`
// (a LOAD or STORE whose address the special form computed). 1 when the block left there (`exit`
// says how), else 0.
static int generic(IrInterp *in, const IrInterpCode *code, uint32_t k, unsigned char *st, const IrMemory *mem,
                   IrExit *exit, uint64_t addr, int have_addr) {
    const IrBlock *b = code->block;
    const IrOp *op = &b->ops[k];
    uint64_t *r = in->values;
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    IrV128 va = value(code, r, op->a), vb = value(code, r, op->b), vc = value(code, r, op->c);
    switch ((IrOpcode)op->op) {
    case IR_NOP: case IR_OPCODE_COUNT: return 0;
    case IR_GET: {
        unsigned char bytes[16] = {0};
        memcpy(bytes, st + op->imm, ir_type_bytes(ty));
        IrV128 x = ir_v128_from(bytes);
        if (ty != IR_V128) x = to_v128(ty, x.lo);
        set_value(code, r, k, x);
        return 0;
    }
    case IR_PUT: put_value(code, r, st, op); return 0;
    case IR_CALL: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        set_value(code, r, k, to_v128(ty == IR_VOID ? IR_I64 : ty, helper->fn(st, va.lo, vb.lo, vc.lo)));
        return 0;
    }
    case IR_CALL_IF: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        set_value(code, r, k, to_v128(ty == IR_VOID ? IR_I64 : ty, va.lo ? helper->fn(st, vb.lo, vc.lo, va.lo) : 0));
        return 0;
    }
    case IR_EXIT_IF:
        if (!va.lo) return 0;
        leave_exit_if(code, r, st, k, exit);
        return 1;
    case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: {
        uint64_t a = have_addr ? addr : va.lo;
        IrType mty = op->op == IR_STORE ? sty : ty;
        unsigned size = ir_type_bytes(mty);
        unsigned char buf[16];
        int fault = 0, write = op->op != IR_LOAD;
        in->at = k;
        if ((op->aux & IR_MEM_ALIGNED) && (a & (size - 1))) fault = IR_FAULT_GENERAL;
        if (op->op == IR_STORE) {
            if (!fault) {
                if (sty == IR_V128) ir_v128_bytes(vb, buf);
                else ir_store_le(buf, vb.lo, size);
                fault = mem_write(in, mem, a, buf, size);
            }
            if (!fault) return 0;
        } else if (op->op == IR_CMPXCHG && mty == IR_V128) {
            void *p = !fault ? direct(in, mem, a, 16, 1) : NULL;
            if (p && ((uintptr_t)p & 15u) == 0) {
#if defined(__x86_64__)
                uint64_t old_lo = vb.lo, old_hi = vb.hi;
                __asm__ __volatile__("lock cmpxchg16b %0"
                                     : "+m"(*(volatile struct { uint64_t lo, hi; } *)p),
                                       "+a"(old_lo), "+d"(old_hi)
                                     : "b"(vc.lo), "c"(vc.hi)
                                     : "cc", "memory");
                set_value(code, r, k, (IrV128){old_lo, old_hi});
                return 0;
#elif defined(__aarch64__)
                uint64_t old_lo, old_hi;
                uint32_t st_fail;
                __asm__ __volatile__("1:\n\t"
                                     "ldaxp %0, %1, [%3]\n\t"
                                     "cmp %0, %4\n\t"
                                     "ccmp %1, %5, #0, eq\n\t"
                                     "b.ne 2f\n\t"
                                     "stlxp %w2, %6, %7, [%3]\n\t"
                                     "cbnz %w2, 1b\n\t"
                                     "b 3f\n\t"
                                     "2:\n\t"
                                     "clrex\n\t"
                                     "3:\n\t"
                                     : "=&r"(old_lo), "=&r"(old_hi), "=&r"(st_fail)
                                     : "r"(p), "r"(vb.lo), "r"(vb.hi), "r"(vc.lo), "r"(vc.hi)
                                     : "cc", "memory");
                set_value(code, r, k, (IrV128){old_lo, old_hi});
                return 0;
#endif
            }
            if (!fault) fault = mem_read(in, mem, a, buf, 16), write = 0;
            if (!fault) {
                IrV128 old = ir_v128_from(buf);
                if (old.lo == vb.lo && old.hi == vb.hi) {
                    ir_v128_bytes(vc, buf);
                    write = 1;
                    fault = mem_write(in, mem, a, buf, 16);
                }
                if (!fault) {
                    set_value(code, r, k, old);
                    return 0;
                }
            }
        } else {
            void *p = op->op != IR_LOAD && !fault ? direct(in, mem, a, size, 1) : NULL;
            if (p) {
                int done;
                uint64_t old = op->op == IR_CMPXCHG ? atomic_rmw(p, size, IR_CMPXCHG, IR_RMW_XCHG, vc.lo, vb.lo, &done)
                                                    : atomic_rmw(p, size, IR_ATOMIC_RMW, (IrRmw)op->imm, vb.lo, 0, &done);
                if (done) {
                    set_value(code, r, k, to_v128(mty, old));
                    return 0;
                }
            }
            if (!fault) fault = mem_read(in, mem, a, buf, size), write = 0;
            if (!fault && op->op == IR_LOAD) {
                set_value(code, r, k, mty == IR_V128 ? ir_v128_from(buf) : to_v128(mty, ir_load_le(buf, size)));
                return 0;
            }
            if (!fault) { // a read-modify-write, not atomic: unaligned, or through the callbacks
                uint64_t old = ir_load_le(buf, size);
                uint64_t next = op->op == IR_CMPXCHG ? (old == vb.lo ? vc.lo : old) : rmw((IrRmw)op->imm, mty, old, vb.lo);
                ir_store_le(buf, next, size);
                write = 1;
                fault = mem_write(in, mem, a, buf, size);
                if (!fault) {
                    set_value(code, r, k, to_v128(mty, old));
                    return 0;
                }
            }
        }
        leave_fault(code, r, st, k, fault, write, a, exit);
        return 1;
    }
    case IR_LOAD_STATE: case IR_STORE_STATE: {
        unsigned char *at = st + ir_state_span_offset(op->imm);
        unsigned size = ir_state_span_bytes(op->imm);
        int write = op->op == IR_STORE_STATE, fault;
        if (write && op->b != IR_NONE && !vb.lo) return 0;
        in->at = k;
        fault = write ? mem_write(in, mem, va.lo, at, size) : mem_read(in, mem, va.lo, at, size);
        if (!fault) return 0;
        leave_fault(code, r, st, k, fault, write, va.lo, exit);
        return 1;
    }
    default: set_value(code, r, k, pure_value(op, va, vb, vc)); return 0;
    }
}

// ---- Running ------------------------------------------------------------------------------------

static int grow(void **p, uint32_t *cap, uint32_t need, size_t size);

// Runs up to `fuel` chained prepared blocks starting at `code`; with `labels`, only says where
// the handlers are (IR_THREADED).
static IR_NOINLINE int run(IrInterp *in, const IrInterpCode *code, unsigned char *st, const IrMemory *mem,
                           IrExit *exit, int fuel, int *ran, uint64_t *path, const void *const **labels) {
#if IR_THREADED
#define IR_HANDLER_LABEL(name) &&h_##name,
    static const void *const table[H_COUNT] = {IR_HANDLERS(IR_HANDLER_LABEL)};
#undef IR_HANDLER_LABEL
    if (labels) {
        *labels = table;
        return 0;
    }
#define DISPATCH() goto *(const void *)ip->h
#define NEXT()                                                                                     \
    do {                                                                                           \
        ++ip;                                                                                      \
        DISPATCH();                                                                                \
    } while (0)
#else
    (void)labels;
#define IR_HANDLER_CASE(name) case H_##name: goto h_##name;
#define DISPATCH() goto dispatch
#define NEXT()                                                                                     \
    do {                                                                                           \
        ++ip;                                                                                      \
        goto dispatch;                                                                             \
    } while (0)
#endif
#define D r[ip->d]
#define A r[ip->a]
#define B r[ip->b]
    uint64_t *r = in->values;
    const IrInterpInsn *ip = code->insns;
    const uintptr_t delta = mem->delta;
    const uint64_t limit = mem->limit;
    const GuestWindow *const paged = mem->paged;
    int executed = 0;
    uint64_t addr = 0;
    void *host;
    in->running = code;
#if !IR_THREADED
dispatch:
    switch (ip->h) {
        IR_HANDLERS(IR_HANDLER_CASE)
    default: goto h_GENERIC;
    }
#else
    DISPATCH();
#endif

finish_exit:
    if (exit->kind == IR_EXIT_JUMP) {
        addr = exit->pc;
        goto chain_exit;
    }
    if (path) path[executed] = code->block->pc;
    ++executed;
    if (ran) *ran = executed;
    return 0;

chain_br: {
    uint32_t exit_insn = code->block->term.insn;
    uint8_t exit_hint = 0;
    goto chain_common;
chain_exit:
    exit_insn = exit->insn;
    exit_hint = exit->hint;
    goto chain_common;
h_JUMP:
    addr = ip->imm;
    exit_insn = ip->a;
    exit_hint = (uint8_t)ip->b;
    goto chain_common;
h_JUMP_IND:
    addr = A;
    exit_insn = ip->c;
    exit_hint = (uint8_t)ip->b;
chain_common:
    if (path) path[executed] = code->block->pc;
    ++executed;
    if (executed < fuel && !code->block->term.no_chain) {
        const IrInterpLink *lk = &in->links[(addr ^ (addr >> 12)) & (IR_INTERP_LINKS - 1)];
        if (lk->code && lk->stamp == lk->code->stamp && lk->code->block && lk->code->block->pc == addr) {
            const IrInterpCode *next = lk->code;
            if (next->nslots > in->capacity) {
                if (grow((void **)&in->values, &in->capacity, next->nslots, sizeof *in->values)) {
                    set_pc(code->block, st, addr);
                    if (ran) *ran = executed;
                    return -1;
                }
                r = in->values;
            }
            code = next;
            in->running = code;
            ip = code->insns;
            DISPATCH();
        }
    }
    *exit = (IrExit){.kind = IR_EXIT_JUMP, .hint = exit_hint, .insn = exit_insn, .pc = addr};
    set_pc(code->block, st, addr);
    if (ran) *ran = executed;
    return 0;
}

h_GENERIC:
    if (generic(in, code, (uint32_t)ip->imm, st, mem, exit, 0, 0)) goto finish_exit;
    NEXT();
h_BRANCH:
    addr = A ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_TERM:
    leave_term(code, r, st, exit);
    goto finish_exit;
h_EXIT_IF:
    if (A) {
        leave_exit_if(code, r, st, ip->c, exit);
        goto finish_exit;
    }
    NEXT();
h_CONST:
    D = ip->imm;
    NEXT();
h_MOV:
    D = A;
    NEXT();
h_SELECT:
    D = A ? B : r[ip->c];
    NEXT();
h_PARITY8:
    D = ir_op_parity8(A);
    NEXT();
h_UMULH:
    D = ir_op_umulh(A, B);
    NEXT();
h_SMULH:
    D = ir_op_smulh(A, B);
    NEXT();
// Integers are zero-extended: the bitwise operations need no type.
h_AND:
    D = A & B;
    NEXT();
h_ANDI:
    D = A & ip->imm;
    NEXT();
h_OR:
    D = A | B;
    NEXT();
h_ORI:
    D = A | ip->imm;
    NEXT();
h_XOR:
    D = A ^ B;
    NEXT();
h_XORI:
    D = A ^ ip->imm;
    NEXT();
h_ANDN:
    D = ~A & B;
    NEXT();
h_FADD64:
    D = ir_f64_bits(ir_f64_of(A) + ir_f64_of(B));
    NEXT();
h_FSUB64:
    D = ir_f64_bits(ir_f64_of(A) - ir_f64_of(B));
    NEXT();
h_FMUL64:
    D = ir_f64_bits(ir_f64_of(A) * ir_f64_of(B));
    NEXT();
h_FDIV64:
    D = ir_f64_bits(ir_f64_of(A) / ir_f64_of(B));
    NEXT();
h_FEQ64:
    D = ir_f64_of(A) == ir_f64_of(B);
    NEXT();
h_FLT64:
    D = ir_f64_of(A) < ir_f64_of(B);
    NEXT();
h_FLE64:
    D = ir_f64_of(A) <= ir_f64_of(B);
    NEXT();
h_ST_MOV64: {
    uint64_t x;
    memcpy(&x, st + ip->a, 8);
    memcpy(st + ip->b, &x, 8);
    NEXT();
}
h_ST_ADDI64: {
    uint64_t x;
    memcpy(&x, st + ip->a, 8);
    x += ip->imm;
    memcpy(st + ip->b, &x, 8);
    NEXT();
}
h_GET_ADDI64: {
    uint64_t x;
    memcpy(&x, st + ip->a, 8);
    D = x + ip->imm;
    NEXT();
}
h_BR_EQI64:
    addr = (A == ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_NEI64:
    addr = (A != ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_EQ64:
    addr = (A == B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_NE64:
    addr = (A != B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_LTU64:
    addr = (A < B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_LTS64:
    addr = ((int64_t)A < (int64_t)B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_EQI32:
    addr = ((uint32_t)A == (uint32_t)ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_NEI32:
    addr = ((uint32_t)A != (uint32_t)ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_LTU32:
    addr = ((uint32_t)A < (uint32_t)B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_LTS32:
    addr = ((int32_t)A < (int32_t)B) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_EQI8:
    addr = ((uint8_t)A == (uint8_t)ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_BR_NEI8:
    addr = ((uint8_t)A != (uint8_t)ip->imm) ? code->block->term.pc : code->block->term.pc_false;
    goto chain_br;
h_EXIT_EQI64:
    if (A == ip->imm) {
        leave_exit_if(code, r, st, ip->c, exit);
        goto finish_exit;
    }
    NEXT();
h_EXIT_NEI64:
    if (A != ip->imm) {
        leave_exit_if(code, r, st, ip->c, exit);
        goto finish_exit;
    }
    NEXT();
// GET and PUT: b is the offset in the state; PUTI puts imm.
h_GET128:
    memcpy(&D, st + ip->b, 16);
    NEXT();
h_PUT128:
    memcpy(st + ip->b, &A, 16);
    NEXT();
#define IR_STATE_HANDLERS(bits)                                                                    \
    h_GET##bits : {                                                                                \
        uint##bits##_t x;                                                                          \
        memcpy(&x, st + ip->b, sizeof x);                                                          \
        D = x;                                                                                     \
        NEXT();                                                                                    \
    }                                                                                              \
    h_PUT##bits : {                                                                                \
        uint##bits##_t x = (uint##bits##_t)A;                                                      \
        memcpy(st + ip->b, &x, sizeof x);                                                          \
        NEXT();                                                                                    \
    }                                                                                              \
    h_PUTI##bits : {                                                                               \
        uint##bits##_t x = (uint##bits##_t)ip->imm;                                                \
        memcpy(st + ip->b, &x, sizeof x);                                                          \
        NEXT();                                                                                    \
    }
    IR_STATE_HANDLERS(8)
    IR_STATE_HANDLERS(16)
    IR_STATE_HANDLERS(32)
    IR_STATE_HANDLERS(64)
// LOAD and STORE: the address is A + imm; c is the operation (IrInterp.at); a LOAD128's b, a
// STORE128's d, is the alignment mask. The direct path (IrMemory) of a load, and of a store, which in
// a linear window stays within one page; anything else runs as the IR has it (`slow`), at that address.
#define IR_DIRECT(bytes) (addr < limit && limit - addr >= (bytes))
#define IR_LOAD_AT(bytes)                                                                          \
    (paged ? paged_direct(in, paged, addr, (bytes), 0)                                             \
           : IR_DIRECT(bytes) ? (void *)(uintptr_t)(addr + delta) : NULL)
#define IR_STORE_AT(bytes)                                                                         \
    (paged ? paged_direct(in, paged, addr, (bytes), 1)                                             \
           : IR_DIRECT(bytes) && (addr & 4095) <= 4096 - (bytes) ? (void *)(uintptr_t)(addr + delta) : NULL)
#define IR_MEMORY_HANDLERS(bits)                                                                   \
    h_LOAD##bits : addr = A + ip->imm;                                                             \
    if ((host = IR_LOAD_AT((bits) / 8))) {                                                         \
        uint##bits##_t x;                                                                          \
        if (!paged) in->at = ip->c;                                                                \
        memcpy(&x, host, sizeof x);                                                                \
        D = x;                                                                                     \
        NEXT();                                                                                    \
    }                                                                                              \
    goto slow;                                                                                     \
    h_STORE##bits : addr = A + ip->imm;                                                            \
    if ((host = IR_STORE_AT((bits) / 8))) {                                                         \
        uint##bits##_t x = (uint##bits##_t)B;                                                      \
        if (!paged) in->at = ip->c;                                                                \
        memcpy(host, &x, sizeof x);                                                                \
        NEXT();                                                                                    \
    }                                                                                              \
    goto slow;
    IR_MEMORY_HANDLERS(8)
    IR_MEMORY_HANDLERS(16)
    IR_MEMORY_HANDLERS(32)
    IR_MEMORY_HANDLERS(64)
h_LOAD128:
    addr = A + ip->imm;
    if (!(addr & ip->b) && (host = IR_LOAD_AT(16))) {
        if (!paged) in->at = ip->c;
        memcpy(&D, host, 16);
        NEXT();
    }
    goto slow;
h_STORE128:
    addr = A + ip->imm;
    if (!(addr & ip->d) && (host = IR_STORE_AT(16))) {
        if (!paged) in->at = ip->c;
        memcpy(host, &B, 16);
        NEXT();
    }
    goto slow;
h_LOAD64_ST: {
    uint64_t base;
    memcpy(&base, st + ip->a, 8);
    addr = base + ip->imm;
    if ((host = IR_LOAD_AT(8))) {
        uint64_t x;
        if (!paged) in->at = ip->c;
        memcpy(&x, host, 8);
        D = x;
        NEXT();
    }
    goto slow;
}
h_LOAD64_PUT:
    addr = A + ip->imm;
    if ((host = IR_LOAD_AT(8))) {
        uint64_t x;
        if (!paged) in->at = ip->c;
        memcpy(&x, host, 8);
        memcpy(st + ip->d, &x, 8);
        NEXT();
    }
    if (generic(in, code, ip->c, st, mem, exit, addr, 1)) goto finish_exit;
    memcpy(st + ip->d, &r[code->slot[ip->c]], 8);
    NEXT();
h_LOAD64_ST_PUT: {
    uint64_t base;
    memcpy(&base, st + ip->a, 8);
    addr = base + ip->imm;
    if ((host = IR_LOAD_AT(8))) {
        uint64_t x;
        if (!paged) in->at = ip->c;
        memcpy(&x, host, 8);
        memcpy(st + ip->d, &x, 8);
        NEXT();
    }
    if (generic(in, code, ip->c, st, mem, exit, addr, 1)) goto finish_exit;
    memcpy(st + ip->d, &r[code->slot[ip->c]], 8);
    NEXT();
}
h_STORE64_STVAL:
    addr = A + ip->imm;
    if ((host = IR_STORE_AT(8))) {
        uint64_t x;
        memcpy(&x, st + ip->b, 8);
        if (!paged) in->at = ip->c;
        memcpy(host, &x, 8);
        NEXT();
    }
    memcpy(&r[code->slot[code->block->ops[ip->c].b]], st + ip->b, 8);
    goto slow;
slow:
    if (generic(in, code, ip->c, st, mem, exit, addr, 1)) goto finish_exit;
    NEXT();
#define IR_ARITH_HANDLERS(bits)                                                                    \
    h_ADD##bits : D = ir_op_add(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_ADDI##bits : D = ir_op_add(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_SUB##bits : D = ir_op_sub(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_SUBI##bits : D = ir_op_sub(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_MUL##bits : D = ir_op_mul(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_MULI##bits : D = ir_op_mul(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_SHL##bits : D = ir_op_shl(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_SHLI##bits : D = ir_op_shl(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_SHR##bits : D = ir_op_shr(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_SHRI##bits : D = ir_op_shr(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_SAR##bits : D = ir_op_sar(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_SARI##bits : D = ir_op_sar(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_ROL##bits : D = ir_op_rol(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_ROLI##bits : D = ir_op_rol(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_ROR##bits : D = ir_op_ror(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_RORI##bits : D = ir_op_ror(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_NOT##bits : D = ir_op_not(IR_I##bits, A);                                                    \
    NEXT();                                                                                        \
    h_NEG##bits : D = ir_op_neg(IR_I##bits, A);                                                    \
    NEXT();                                                                                        \
    h_BSWAP##bits : D = ir_op_bswap(IR_I##bits, A);                                                \
    NEXT();                                                                                        \
    h_TRUNC##bits : D = ir_op_trunc(IR_I##bits, A);                                                \
    NEXT();                                                                                        \
    /* from i<bits>; imm is the mask of the result's type */                                       \
    h_SEXT##bits : D = ir_sext64(IR_I##bits, A) & ip->imm;                                         \
    NEXT();                                                                                        \
    h_EQ##bits : D = ir_op_eq(IR_I##bits, A, B);                                                   \
    NEXT();                                                                                        \
    h_EQI##bits : D = ir_op_eq(IR_I##bits, A, ip->imm);                                            \
    NEXT();                                                                                        \
    h_NE##bits : D = ir_op_ne(IR_I##bits, A, B);                                                   \
    NEXT();                                                                                        \
    h_NEI##bits : D = ir_op_ne(IR_I##bits, A, ip->imm);                                            \
    NEXT();                                                                                        \
    h_LTU##bits : D = ir_op_ltu(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_LTUI##bits : D = ir_op_ltu(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_LTS##bits : D = ir_op_lts(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_LTSI##bits : D = ir_op_lts(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_LEU##bits : D = ir_op_leu(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_LEUI##bits : D = ir_op_leu(IR_I##bits, A, ip->imm);                                          \
    NEXT();                                                                                        \
    h_LES##bits : D = ir_op_les(IR_I##bits, A, B);                                                 \
    NEXT();                                                                                        \
    h_LESI##bits : D = ir_op_les(IR_I##bits, A, ip->imm);                                          \
    NEXT();
    IR_ARITH_HANDLERS(8)
    IR_ARITH_HANDLERS(16)
    IR_ARITH_HANDLERS(32)
    IR_ARITH_HANDLERS(64)
#undef IR_ARITH_HANDLERS
#undef IR_MEMORY_HANDLERS
#undef IR_DIRECT
#undef IR_LOAD_AT
#undef IR_STORE_AT
#undef IR_STATE_HANDLERS
#undef D
#undef A
#undef B
#undef NEXT
#undef DISPATCH
}

// ---- Preparing ----------------------------------------------------------------------------------

static int has_effect(const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_EXIT_IF:
    case IR_LOAD_STATE: case IR_STORE_STATE: return 1;
    case IR_CALL: case IR_CALL_IF: {
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        return !helper || helper->effects;
    }
    default: return 0;
    }
}

static int is_const(const IrBlock *b, IrValue v) { return v != IR_NONE && b->ops[v].op == IR_CONST; }

// What the interpreter's form of operation i is (`*out`): which of its operands it has folded
// (bit 0: a, 1: b, 2: c), and in `*base` the value whose slot it reads instead of a for an address
// that is base + constant (else IR_NONE). Slots come from code->slot.
static unsigned form(const IrInterpCode *code, uint32_t i, IrInterpInsn *out, IrValue *base) {
    const IrBlock *b = code->block;
    const IrOp *op = &b->ops[i];
    const uint32_t *slot = code->slot;
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    int t = ir_type_index(ty), st = ir_type_index(sty);
    *base = IR_NONE;
    *out = (IrInterpInsn){.h = H_GENERIC, .imm = i};
    if (code->nslots > 65535 || b->nops > 65535 || (b->guest && b->guest->state_size > 65535)) return 0;
    uint16_t d = ty != IR_VOID ? (uint16_t)slot[i] : 0, a = op->a != IR_NONE ? (uint16_t)slot[op->a] : 0,
             bs = op->b != IR_NONE ? (uint16_t)slot[op->b] : 0;
    // A binary operation of an integer type: H_<name><bits>, or with a constant b H_<name>I<bits>.
#define IR_BINARY(name, index)                                                                     \
    do {                                                                                           \
        if ((index) < 0) return 0;                                                                 \
        if (is_const(b, op->b)) {                                                                  \
            *out = (IrInterpInsn){.h = (uintptr_t)(H_##name##I8 + (index)), .d = d, .a = a, .imm = b->ops[op->b].imm}; \
            return 2;                                                                              \
        }                                                                                          \
        *out = (IrInterpInsn){.h = (uintptr_t)(H_##name##8 + (index)), .d = d, .a = a, .b = bs};   \
        return 0;                                                                                  \
    } while (0)
#define IR_UNARY(name, index)                                                                      \
    do {                                                                                           \
        if ((index) < 0) return 0;                                                                 \
        *out = (IrInterpInsn){.h = (uintptr_t)(H_##name##8 + (index)), .d = d, .a = a};            \
        return 0;                                                                                  \
    } while (0)
    switch ((IrOpcode)op->op) {
    case IR_CONST: *out = (IrInterpInsn){.h = H_CONST, .d = d, .imm = op->imm}; return 0;
    case IR_GET: {
        int s = ir_size_index(ir_type_bytes(ty));
        if (ty == IR_V128) *out = (IrInterpInsn){.h = H_GET128, .d = d, .b = (uint32_t)op->imm};
        else if (s >= 0) *out = (IrInterpInsn){.h = (uintptr_t)(H_GET8 + s), .d = d, .b = (uint32_t)op->imm};
        return 0;
    }
    case IR_PUT: {
        int s = ir_size_index(ir_type_bytes(sty));
        if (sty == IR_V128) {
            *out = (IrInterpInsn){.h = H_PUT128, .a = a, .b = (uint32_t)op->imm};
        } else if (s >= 0 && is_const(b, op->a)) {
            *out = (IrInterpInsn){.h = (uintptr_t)(H_PUTI8 + s), .b = (uint32_t)op->imm, .imm = b->ops[op->a].imm};
            return 1;
        } else if (s >= 0) {
            *out = (IrInterpInsn){.h = (uintptr_t)(H_PUT8 + s), .a = a, .b = (uint32_t)op->imm};
        }
        return 0;
    }
    case IR_ADD: IR_BINARY(ADD, t);
    case IR_SUB: IR_BINARY(SUB, t);
    case IR_MUL: IR_BINARY(MUL, t);
    case IR_SHL: IR_BINARY(SHL, t);
    case IR_SHR: IR_BINARY(SHR, t);
    case IR_SAR: IR_BINARY(SAR, t);
    case IR_ROL: IR_BINARY(ROL, t);
    case IR_ROR: IR_BINARY(ROR, t);
    case IR_EQ: IR_BINARY(EQ, st);
    case IR_NE: IR_BINARY(NE, st);
    case IR_LTU: IR_BINARY(LTU, st);
    case IR_LTS: IR_BINARY(LTS, st);
    case IR_LEU: IR_BINARY(LEU, st);
    case IR_LES: IR_BINARY(LES, st);
    case IR_AND: case IR_OR: case IR_XOR: {
        if (t < 0) return 0;
        int h = op->op == IR_AND ? H_AND : op->op == IR_OR ? H_OR : H_XOR; // each followed by its I form
        if (is_const(b, op->b)) {
            *out = (IrInterpInsn){.h = (uintptr_t)(h + 1), .d = d, .a = a, .imm = b->ops[op->b].imm};
            return 2;
        }
        *out = (IrInterpInsn){.h = (uintptr_t)h, .d = d, .a = a, .b = bs};
        return 0;
    }
    case IR_ANDN:
        if (t >= 0) *out = (IrInterpInsn){.h = H_ANDN, .d = d, .a = a, .b = bs};
        return 0;
    case IR_NOT: IR_UNARY(NOT, t);
    case IR_NEG: IR_UNARY(NEG, t);
    case IR_BSWAP: IR_UNARY(BSWAP, t);
    case IR_TRUNC: if (st < 0) return 0; IR_UNARY(TRUNC, t);
    case IR_SEXT:
        if (t >= 0 && st >= 0) *out = (IrInterpInsn){.h = (uintptr_t)(H_SEXT8 + st), .d = d, .a = a, .imm = ir_mask(ty)};
        return 0;
    case IR_ZEXT:
        if (t >= 0 && st >= 0) *out = (IrInterpInsn){.h = H_MOV, .d = d, .a = a};
        return 0;
    case IR_SELECT:
        if (t >= 0) *out = (IrInterpInsn){.h = H_SELECT, .d = d, .a = a, .b = bs, .c = slot[op->c]};
        return 0;
    case IR_PARITY8: *out = (IrInterpInsn){.h = H_PARITY8, .d = d, .a = a}; return 0;
    case IR_UMULH: *out = (IrInterpInsn){.h = H_UMULH, .d = d, .a = a, .b = bs}; return 0;
    case IR_SMULH: *out = (IrInterpInsn){.h = H_SMULH, .d = d, .a = a, .b = bs}; return 0;
    case IR_FADD:
        if (ty == IR_I64) *out = (IrInterpInsn){.h = H_FADD64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FSUB:
        if (ty == IR_I64) *out = (IrInterpInsn){.h = H_FSUB64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FMUL:
        if (ty == IR_I64) *out = (IrInterpInsn){.h = H_FMUL64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FDIV:
        if (ty == IR_I64) *out = (IrInterpInsn){.h = H_FDIV64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FEQ:
        if (sty == IR_I64) *out = (IrInterpInsn){.h = H_FEQ64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FLT:
        if (sty == IR_I64) *out = (IrInterpInsn){.h = H_FLT64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_FLE:
        if (sty == IR_I64) *out = (IrInterpInsn){.h = H_FLE64, .d = d, .a = a, .b = bs};
        return 0;
    case IR_EXIT_IF: *out = (IrInterpInsn){.h = H_EXIT_IF, .a = a, .c = (uint16_t)i}; return 0;
    case IR_LOAD: case IR_STORE: {
        IrType mty = op->op == IR_LOAD ? ty : sty;
        unsigned bytes = ir_type_bytes(mty);
        int s = ir_size_index(bytes);
        uint32_t align = (op->aux & IR_MEM_ALIGNED) ? bytes - 1 : 0;
        if (s < 0 && mty != IR_V128) return 0;
        if (align && mty != IR_V128) return 0;
        // The address: base + constant, the constant in imm.
        uint64_t offset = 0;
        const IrOp *at = &b->ops[op->a];
        if (at->op == IR_ADD && at->ty == IR_I64 && is_const(b, at->b)) {
            *base = at->a;
            a = slot[at->a];
            offset = b->ops[at->b].imm;
        }
        if (op->op == IR_LOAD)
            *out = (IrInterpInsn){.h = (uintptr_t)(mty == IR_V128 ? H_LOAD128 : H_LOAD8 + s), .d = d, .a = a,
                                  .b = align, .c = i, .imm = offset};
        else
            *out = (IrInterpInsn){.h = (uintptr_t)(mty == IR_V128 ? H_STORE128 : H_STORE8 + s), .d = align, .a = a,
                                  .b = bs, .c = i, .imm = offset};
        return *base != IR_NONE ? 1 : 0;
    }
    default: return 0;
    }
#undef IR_BINARY
#undef IR_UNARY
}

static int grow(void **p, uint32_t *cap, uint32_t need, size_t size) {
    if (need <= *cap) return 0;
    uint32_t n = *cap ? *cap : 64;
    while (n < need) n *= 2;
    void *grown = realloc(*p, (size_t)n * size);
    if (!grown) return -1;
    *p = grown, *cap = n;
    return 0;
}

static int can_alias_zext(const IrBlock *b, uint32_t i) {
    const IrOp *op = &b->ops[i];
    if (op->op != IR_ZEXT || op->a == IR_NONE || op->a >= i) return 0;
    if ((op->flags & IR_OP_COLD) || (b->ops[op->a].flags & IR_OP_COLD)) return 0;
    return ir_type_index((IrType)op->ty) >= 0 && ir_type_index((IrType)op->sty) >= 0;
}

int ir_interp_prepare(IrInterpCode *code, const IrBlock *b) {
    uint32_t n = b->nops;
    ++code->stamp; // before anything changes: no link leads into it from here on
    code->block = b;
    code->ninsns = 0;
    code->cold = 0;
    if (grow((void **)&code->slot, &code->slot_cap, n + 1, sizeof *code->slot)) return -1;
    uint32_t slots = 0;
    for (uint32_t i = 0; i < n; ++i) {
        IrType ty = (IrType)b->ops[i].ty;
        if (can_alias_zext(b, i)) {
            code->slot[i] = code->slot[b->ops[i].a];
        } else {
            code->slot[i] = slots;
            if (ty != IR_VOID) slots += ty == IR_V128 ? 2 : 1;
        }
        if (b->ops[i].flags & IR_OP_COLD) code->cold = 1;
    }
    code->nslots = slots ? slots : 1;
    // Backwards: which operations must run (their value is used, by a cold operation too, or
    // they act), and which of their operands their form folds away.
    uint32_t *uses = calloc(n ? n : 1, sizeof *uses);
    if (!uses) return -1;
    const IrTerm *t = &b->term;
    if (t->kind == IR_TERM_BRANCH && t->cond < n) ++uses[t->cond];
    if (t->kind == IR_TERM_JUMP_IND && t->target < n) ++uses[t->target];
    uint32_t emitted = 0;
    for (uint32_t i = n; i-- > 0;) {
        const IrOp *op = &b->ops[i];
        if (op->op == IR_NOP || (!uses[i] && !has_effect(op))) {
            uses[i] = 0;
            continue;
        }
        if (can_alias_zext(b, i)) {
            uses[op->a] += uses[i];
            uses[i] = 0;
            continue;
        }
        unsigned folded = 0;
        IrValue base = IR_NONE;
        if (!(op->flags & IR_OP_COLD)) {
            IrInterpInsn insn;
            folded = form(code, i, &insn, &base);
            ++emitted;
        }
        if (!uses[i]) uses[i] = 1; // what acts runs (marked by a use of its own)
        const IrValue operands[3] = {op->a, op->b, op->c};
        for (int k = 0; k < 3; ++k)
            if (operands[k] != IR_NONE && !(folded & (1u << k))) ++uses[operands[k]];
        if (base != IR_NONE) ++uses[base];
    }
    if (grow((void **)&code->insns, &code->insn_cap, emitted + 1, sizeof *code->insns)) {
        free(uses);
        return -1;
    }
#if IR_THREADED
    const void *const *labels;
    run(NULL, NULL, NULL, NULL, NULL, 0, NULL, NULL, &labels);
#define IR_HANDLER(h) ((uintptr_t)labels[h])
#else
#define IR_HANDLER(h) ((uintptr_t)(h))
#endif
    uint8_t *single = calloc(emitted + 1, 1);
    if (!single) {
        free(uses);
        return -1;
    }
    IrInterpInsn *out = code->insns;
    for (uint32_t i = 0; i < n; ++i) {
        const IrOp *op = &b->ops[i];
        if (!uses[i] || (op->flags & IR_OP_COLD)) continue;
        IrValue base;
        form(code, i, out, &base);
        single[out - code->insns] = uses[i] == 1;
        ++out;
    }
    free(uses);
    if (t->kind == IR_TERM_JUMP && t->insn <= 65535)
        *out = (IrInterpInsn){.h = H_JUMP, .a = (uint16_t)t->insn, .b = t->hint, .imm = t->pc};
    else if (t->kind == IR_TERM_JUMP_IND && t->target < n && code->slot[t->target] <= 65535 && t->insn <= 65535)
        *out = (IrInterpInsn){.h = H_JUMP_IND, .a = (uint16_t)code->slot[t->target], .b = t->hint,
                              .c = (uint16_t)t->insn};
    else if (t->kind == IR_TERM_BRANCH && code->slot[t->cond] <= 65535)
        *out = (IrInterpInsn){.h = H_BRANCH, .a = (uint16_t)code->slot[t->cond]};
    else
        *out = (IrInterpInsn){.h = H_TERM};
    uint32_t raw_n = (uint32_t)(out - code->insns) + 1;
    assert(raw_n <= emitted + 1); // the second pass forms what the first counted, and the end
    // Peephole fusion of adjacent single-use instructions into super-instructions.
    uint32_t w = 0;
    for (uint32_t r = 0; r < raw_n; ++r) {
        IrInterpInsn cur = code->insns[r];
        if (r + 1 < raw_n && single[r]) {
            const IrInterpInsn *nx = &code->insns[r + 1];
            if (cur.h == H_GET64 && nx->h == H_PUT64 && nx->a == cur.d) {
                cur = (IrInterpInsn){.h = H_ST_MOV64, .a = cur.b, .b = nx->b};
                ++r;
            } else if (cur.h == H_GET64 && nx->h == H_ADDI64 && nx->a == cur.d) {
                if (r + 2 < raw_n && single[r + 1] && code->insns[r + 2].h == H_PUT64 &&
                    code->insns[r + 2].a == nx->d) {
                    cur = (IrInterpInsn){.h = H_ST_ADDI64, .a = cur.b, .b = code->insns[r + 2].b, .imm = nx->imm};
                    r += 2;
                } else {
                    cur = (IrInterpInsn){.h = H_GET_ADDI64, .d = nx->d, .a = cur.b, .imm = nx->imm};
                    ++r;
                }
            } else if (cur.h == H_GET64 && nx->h == H_LOAD64 && nx->a == cur.d) {
                if (r + 2 < raw_n && single[r + 1] && code->insns[r + 2].h == H_PUT64 &&
                    code->insns[r + 2].a == nx->d) {
                    cur = (IrInterpInsn){.h = H_LOAD64_ST_PUT, .d = code->insns[r + 2].b, .a = cur.b, .c = nx->c,
                                         .imm = nx->imm};
                    r += 2;
                } else {
                    cur = (IrInterpInsn){.h = H_LOAD64_ST, .d = nx->d, .a = cur.b, .c = nx->c, .imm = nx->imm};
                    ++r;
                }
            } else if (cur.h == H_LOAD64 && nx->h == H_PUT64 && nx->a == cur.d) {
                cur = (IrInterpInsn){.h = H_LOAD64_PUT, .d = nx->b, .a = cur.a, .c = cur.c, .imm = cur.imm};
                ++r;
            } else if (cur.h == H_GET64 && nx->h == H_STORE64 && nx->b == cur.d && nx->a != cur.d) {
                cur = (IrInterpInsn){.h = H_STORE64_STVAL, .a = nx->a, .b = cur.b, .c = nx->c, .imm = nx->imm};
                ++r;
            } else if (nx->h == H_BRANCH && nx->a == cur.d) {
                if (cur.h == H_EQI64) cur = (IrInterpInsn){.h = H_BR_EQI64, .a = cur.a, .imm = cur.imm}, ++r;
                else if (cur.h == H_NEI64) cur = (IrInterpInsn){.h = H_BR_NEI64, .a = cur.a, .imm = cur.imm}, ++r;
                else if (cur.h == H_EQ64) cur = (IrInterpInsn){.h = H_BR_EQ64, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_NE64) cur = (IrInterpInsn){.h = H_BR_NE64, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_LTU64) cur = (IrInterpInsn){.h = H_BR_LTU64, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_LTS64) cur = (IrInterpInsn){.h = H_BR_LTS64, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_EQI32) cur = (IrInterpInsn){.h = H_BR_EQI32, .a = cur.a, .imm = cur.imm}, ++r;
                else if (cur.h == H_NEI32) cur = (IrInterpInsn){.h = H_BR_NEI32, .a = cur.a, .imm = cur.imm}, ++r;
                else if (cur.h == H_LTU32) cur = (IrInterpInsn){.h = H_BR_LTU32, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_LTS32) cur = (IrInterpInsn){.h = H_BR_LTS32, .a = cur.a, .b = cur.b}, ++r;
                else if (cur.h == H_EQI8) cur = (IrInterpInsn){.h = H_BR_EQI8, .a = cur.a, .imm = cur.imm}, ++r;
                else if (cur.h == H_NEI8) cur = (IrInterpInsn){.h = H_BR_NEI8, .a = cur.a, .imm = cur.imm}, ++r;
            } else if (nx->h == H_EXIT_IF && nx->a == cur.d) {
                if (cur.h == H_EQI64)
                    cur = (IrInterpInsn){.h = H_EXIT_EQI64, .a = cur.a, .c = nx->c, .imm = cur.imm}, ++r;
                else if (cur.h == H_NEI64)
                    cur = (IrInterpInsn){.h = H_EXIT_NEI64, .a = cur.a, .c = nx->c, .imm = cur.imm}, ++r;
            }
        }
        cur.h = IR_HANDLER(cur.h);
        code->insns[w++] = cur;
    }
    free(single);
#undef IR_HANDLER
    code->ninsns = w;
    return 0;
}

// As ir.c's: an array of `*cap` elements down to `need` of them, its contents kept.
static void fit(void **p, uint32_t *cap, uint32_t need, size_t size) {
    if (!need || need >= *cap) return;
    void *fitted = realloc(*p, (size_t)need * size);
    if (fitted) *p = fitted, *cap = need;
}

void ir_interp_code_fit(IrInterpCode *code) {
    fit((void **)&code->insns, &code->insn_cap, code->ninsns, sizeof *code->insns);
    fit((void **)&code->slot, &code->slot_cap, code->block->nops + 1, sizeof *code->slot);
}

size_t ir_interp_code_bytes(const IrInterpCode *code) {
    return (size_t)code->insn_cap * sizeof *code->insns + (size_t)code->slot_cap * sizeof *code->slot;
}

void ir_interp_code_destroy(IrInterpCode *code) {
    free(code->insns);
    free(code->slot);
    memset(code, 0, sizeof *code);
}

int ir_interp_exec_chain(IrInterp *in, const IrInterpCode *code, void *state, const IrMemory *mem, IrExit *exit,
                         int fuel, int *ran, uint64_t *path) {
    if (mem->paged != in->tlb_window) {
        memset(in->tlb, 0xff, sizeof in->tlb);
        in->tlb_window = mem->paged;
    }
    if (fuel < 1) fuel = 1;
    if (code->nslots > in->capacity && grow((void **)&in->values, &in->capacity, code->nslots, sizeof *in->values)) {
        if (ran) *ran = 0;
        return -1;
    }
    return run(in, code, state, mem, exit, fuel, ran, path, NULL);
}

int ir_interp_exec(IrInterp *in, const IrInterpCode *code, void *state, const IrMemory *mem, IrExit *exit) {
    return ir_interp_exec_chain(in, code, state, mem, exit, 1, NULL, NULL);
}

int ir_interp_run(IrInterp *in, const IrBlock *b, void *state, const IrMemory *mem, IrExit *exit) {
    if (ir_interp_prepare(&in->scratch, b)) return -1;
    return ir_interp_exec(in, &in->scratch, state, mem, exit);
}

void ir_interp_abandon(const IrInterp *in, const IrBlock *b, void *state, int fault, uint64_t addr, IrExit *exit) {
    memset(exit, 0, sizeof *exit);
    uint32_t insn = in->at < b->nops ? b->ops[in->at].insn : 0;
    int write = in->at < b->nops && b->ops[in->at].op != IR_LOAD && b->ops[in->at].op != IR_LOAD_STATE;
    exit->kind = IR_EXIT_FAULT;
    exit->fault = (uint8_t)fault;
    exit->write = (uint8_t)write;
    if (in->at < b->nops) {
        const IrOp *op = &b->ops[in->at];
        exit->stack = (op->aux & IR_MEM_STACK) != 0; // a memory operation's
        exit->write |= (op->aux & IR_MEM_UPDATE) != 0;
    }
    exit->insn = insn;
    exit->info = addr;
    exit->pc = b->insn_pc[insn];
    const IrInterpCode *code = in->running;
    if (code && code->block == b && code->cold && in->at < b->nops) recover(code, in->values, state, in->at);
    set_pc(b, state, exit->pc);
}
