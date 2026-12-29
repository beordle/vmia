// See ir_loop.h.

#include "ir_loop.h"

#include "ir_ops.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum {
    WIDEST = 1 << 20, // the widest interval
    MOST = 4096,      // the most a register is taken
    FAR = 1 << 16,    // the farthest a register moves in one round
    AGAIN = IR_REGION_BLOCKS, // in Walk.in: where the back edges lead, the header once more
};

// base + sum(times * slot at the header) + t for some 0 <= t <= width, modulo 2^64, or with `half`
// modulo 2^32; the terms by slot, none of them 0 times. `low`: the value is below 2^32 itself, so that
// with `half` it is that sum's low half and nothing else. Not known: any value.
typedef struct {
    uint8_t known, pc, n, half, low;
    uint8_t slot[IR_LOOP_TERMS];
    int32_t times[IR_LOOP_TERMS];
    uint32_t width;
    uint64_t base;
} Value;

typedef struct {
    Value at;
    uint32_t bytes, op;
    uint8_t store;
} Access;

typedef Value Slots[IR_LOOP_SLOTS];

typedef struct {
    const IrBlock *const *blocks;
    const uint32_t *order;
    size_t count;
    const IrRegion *region;
    uint32_t header;
    uint64_t members;            // IrLoop.blocks
    uint32_t off[IR_LOOP_SLOTS]; // the 64-bit registers the loop names
    uint32_t slots;
    Slots *in;                         // by block: the slots as it is entered
    uint8_t seen[IR_REGION_BLOCKS + 1]; // whether anything led there yet
} Walk;

static const Value unknown;

static Value interval(uint64_t base, uint32_t width) { return (Value){.known = 1, .base = base, .width = width}; }

// Whether `v` is a number by itself, neither a register's nor the code's place.
static int plain(const Value *v) { return v->known && !v->n && !v->pc && !v->half; }

// How far `b`'s base is from `a`'s.
static int64_t apart(const Value *a, const Value *b, int half) {
    uint64_t by = b->base - a->base;
    return half ? (int32_t)(uint32_t)by : (int64_t)by;
}

static Value sum(Value a, Value b) {
    if (!a.known || !b.known || a.pc + b.pc > 1 || (uint64_t)a.width + b.width > WIDEST) return unknown;
    assert(a.n <= IR_LOOP_TERMS && b.n <= IR_LOOP_TERMS);
    a.base += b.base, a.width += b.width, a.pc += b.pc;
    a.half |= b.half, a.low = 0;
    for (unsigned i = 0; i < b.n; ++i) {
        unsigned j = 0;
        while (j < a.n && a.slot[j] < b.slot[i]) ++j;
        if (j < a.n && a.slot[j] == b.slot[i]) {
            int64_t times = (int64_t)a.times[j] + b.times[i];
            if (times > MOST || times < -MOST) return unknown;
            a.times[j] = (int32_t)times;
            if (times) continue;
            for (--a.n; j < a.n; ++j) a.slot[j] = a.slot[j + 1], a.times[j] = a.times[j + 1];
            continue;
        }
        if (a.n == IR_LOOP_TERMS) return unknown;
        for (unsigned k = a.n++; k > j; --k) a.slot[k] = a.slot[k - 1], a.times[k] = a.times[k - 1];
        a.slot[j] = b.slot[i], a.times[j] = b.times[i];
    }
    return a;
}

static Value scale(Value a, int64_t by) {
    if (!a.known || by > MOST || by < -MOST) return unknown;
    if (!by) return interval(0, 0);
    uint64_t width = a.width * (uint64_t)(by < 0 ? -by : by);
    if (a.pc || width > WIDEST) return unknown;
    a.base *= (uint64_t)by;
    if (by < 0) a.base -= width;
    a.width = (uint32_t)width, a.low = 0;
    assert(a.n <= IR_LOOP_TERMS);
    for (unsigned i = 0; i < a.n; ++i) {
        int64_t times = a.times[i] * by;
        if (times > MOST || times < -MOST) return unknown;
        a.times[i] = (int32_t)times;
    }
    return a;
}

// `a` as a value of type `ty`, whose bits above are gone: the same number when it is one of them for
// certain; else of 32 bits still the sum it was, modulo 2^32, and of fewer nothing but a number.
static Value narrow(Value a, IrType ty) {
    if (ty == IR_I64) return a;
    if (ty != IR_I8 && ty != IR_I16 && ty != IR_I32) return unknown;
    uint64_t mask = ir_mask(ty);
    if (plain(&a) && a.base <= mask && a.base + a.width <= mask) return a;
    if (ty != IR_I32) return interval(0, (uint32_t)mask);
    if (!a.known) return unknown;
    a.base &= mask;
    if (!a.n && !a.pc && a.base + a.width <= mask) return interval(a.base, a.width);
    a.half = a.low = 1;
    return a;
}

// An AND is at most each of its operands.
static int at_most(const Value *v, uint32_t *most) {
    if (!plain(v) || v->base > WIDEST || v->base + v->width > WIDEST) return 0;
    *most = (uint32_t)v->base + v->width;
    return 1;
}

// *a becomes what holds both it and `b`: 0 when there is none. Of a half and a whole one, a half one.
static int cover(Value *a, const Value *b) {
    if (!a->known || !b->known || a->pc != b->pc || a->n != b->n) return 0;
    assert(a->n <= IR_LOOP_TERMS);
    for (unsigned i = 0; i < a->n; ++i)
        if (a->slot[i] != b->slot[i] || a->times[i] != b->times[i]) return 0;
    int half = a->half | b->half;
    int64_t by = apart(a, b, half);
    if (by > WIDEST || by < -WIDEST) return 0;
    int64_t low = by < 0 ? by : 0, high = by + b->width > a->width ? by + b->width : a->width;
    if (high - low > WIDEST) return 0;
    a->base += (uint64_t)low, a->width = (uint32_t)(high - low);
    a->half = (uint8_t)half, a->low &= b->low;
    return 1;
}

// The n-th direct jump of `b`, a call none: 0 past the last. `op`: the exit's operation, or nops.
static int jump(const IrBlock *b, uint32_t *at, uint64_t *pc) {
    for (; *at < b->nops; ++*at)
        if (b->ops[*at].op == IR_EXIT_IF && b->ops[*at].aux == IR_TRAP_NONE) return *pc = b->ops[(*at)++].imm, 1;
    int direct = b->term.kind == IR_TERM_BRANCH || (b->term.kind == IR_TERM_JUMP && b->term.hint != IR_HINT_CALL);
    uint32_t n = (*at)++ - b->nops;
    if (!direct || n > (b->term.kind == IR_TERM_BRANCH)) return 0;
    *pc = n ? b->term.pc_false : b->term.pc;
    return 1;
}

// Where in Walk.in the jump of `from` to `pc` leads; -1: to no other block of the region, or into a
// loop past its header.
static int64_t place(const Walk *w, uint32_t from, uint64_t pc) {
    int64_t to = ir_find_block(w->blocks, w->order, w->count, pc);
    uint32_t at = 0;
    if (to < 0) return -1;
    IrRegionEdge edge = ir_region_edge(w->region, from, (uint32_t)to, &at);
    if (edge == IR_REGION_BACK && at == w->header) return AGAIN;
    return edge == IR_REGION_ON ? (int64_t)at : -1;
}

// The jump of `from` to `pc` is made with the slots as in `now`.
static void lead(Walk *w, uint32_t from, uint64_t pc, const Slots now) {
    int64_t at = place(w, from, pc);
    if (at < 0 || (at != AGAIN && !(w->members >> at & 1))) return;
    if (!w->seen[at]) {
        memcpy(w->in[at], now, sizeof(Slots)), w->seen[at] = 1;
        return;
    }
    for (uint32_t s = 0; s < w->slots; ++s)
        if (!cover(&w->in[at][s], &now[s])) w->in[at][s] = unknown;
}

// Which blocks are in the loop, and the fewest that go round it. 0: it is not one for a plan.
static int members(Walk *w, IrLoop *loop, uint32_t *accesses, uint32_t *most) {
    const IrRegion *r = w->region;
    uint32_t least[IR_REGION_BLOCKS] = {0}, ops = 0;
    for (uint32_t i = r->count; i-- > w->header;) { // a block comes after those with an edge to it
        const IrBlock *b = w->blocks[r->block[i]];
        uint32_t at = 0;
        uint64_t pc;
        while (jump(b, &at, &pc)) {
            int64_t to = place(w, i, pc);
            uint32_t round = to < 0 ? 0 : to == AGAIN ? 1 : least[to] ? 1 + least[to] : 0;
            if (round && (!least[i] || round < least[i])) least[i] = round;
        }
        if (!least[i]) continue;
        ops += b->nops;
        if ((i != w->header && r->loop[i]) || ops > IR_LOOP_OPS) return 0;
        w->members |= UINT64_C(1) << i;
        if (b->nops > *most) *most = b->nops;
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *o = &b->ops[k];
            switch ((IrOpcode)o->op) {
            case IR_ATOMIC_RMW: case IR_CMPXCHG: return 0;
            case IR_CALL: case IR_CALL_IF: {
                const IrHelper *helper = (const IrHelper *)(uintptr_t)o->imm;
                if (!helper || helper->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) return 0;
                continue;
            }
            case IR_LOAD: case IR_STORE: case IR_LOAD_STATE: case IR_STORE_STATE: ++*accesses; continue;
            case IR_GET: if (o->ty != IR_I64 && !(b->compat && o->ty == IR_I32)) continue; break;
            case IR_PUT: if (o->sty != IR_I64 && !(b->compat && o->sty == IR_I32)) continue; break;
            default: continue;
            }
            uint32_t s = 0;
            while (s < w->slots && w->off[s] != o->imm) ++s;
            if (s == w->slots && s < IR_LOOP_SLOTS) w->off[w->slots++] = (uint32_t)o->imm;
        }
    }
    loop->blocks = w->members, loop->least = least[w->header];
    return loop->least && *accesses;
}

// The state's bytes [off, off + bytes) are written, with `v` when that is a register or its low half.
static void write_state(const Walk *w, Slots now, uint32_t off, uint32_t bytes, const Value *v) {
    for (uint32_t s = 0; s < w->slots; ++s)
        if (w->off[s] < off + bytes && off < w->off[s] + 8) {
            now[s] = v && w->off[s] == off ? *v : unknown;
            if (bytes < 8) now[s].half = 1, now[s].low = 0;
        }
}

// The number `v` as a factor of a product of type `ty`.
static int64_t factor(const Value *v, IrType ty) { return ty == IR_I32 ? (int32_t)(uint32_t)v->base : (int64_t)v->base; }

// Follows the registers through block `i`; `value` has room for its operations, `first` is its first
// one's number in the region. 0 at an access whose address is not known.
static int follow(Walk *w, uint32_t i, uint32_t first, Value *value, Access *access, uint32_t *accesses) {
    const IrBlock *b = w->blocks[w->region->block[i]];
    Slots now;
    memcpy(now, w->in[i], sizeof now);
    for (uint32_t k = 0; k < b->nops; ++k) {
        const IrOp *o = &b->ops[k];
        Value a = o->a < k ? value[o->a] : unknown, c = o->b < k ? value[o->b] : unknown, x = unknown;
        uint32_t most, bytes = 0;
        switch ((IrOpcode)o->op) {
        case IR_CONST: x = interval(o->imm, 0), x.pc = ir_is_const_pc(o) != 0; break;
        case IR_GET:
            for (uint32_t s = 0; s < w->slots; ++s)
                if (w->off[s] == o->imm) x = now[s];
            break;
        case IR_PUT: write_state(w, now, (uint32_t)o->imm, ir_type_bytes((IrType)o->sty), o->sty == IR_I64 || o->sty == IR_I32 ? &a : NULL); break;
        case IR_ADD: x = sum(a, c); break;
        case IR_SUB: x = sum(a, scale(c, -1)); break;
        case IR_MUL:
            if (plain(&c) && !c.width) x = scale(a, factor(&c, (IrType)o->ty));
            else if (plain(&a) && !a.width) x = scale(c, factor(&a, (IrType)o->ty));
            break;
        case IR_SHL:
            if (plain(&c) && !c.width && c.base <= 12) x = scale(a, INT64_C(1) << c.base);
            break;
        case IR_AND:
            if (at_most(&c, &most) || at_most(&a, &most)) x = interval(0, most);
            else if (plain(&c) && !c.width && c.base == UINT32_MAX) x = narrow(a, IR_I32);
            break;
        case IR_ZEXT: case IR_TRUNC: x = a; break;
        case IR_SELECT: {
            Value other = o->c < k ? value[o->c] : unknown;
            if (cover(&c, &other)) x = c;
            break;
        }
        case IR_LOAD: bytes = ir_type_bytes((IrType)o->ty); break;
        case IR_STORE: bytes = ir_type_bytes((IrType)o->sty); break;
        case IR_LOAD_STATE: write_state(w, now, ir_state_span_offset(o->imm), ir_state_span_bytes(o->imm), NULL); /* fall through */
        case IR_STORE_STATE: bytes = ir_state_span_bytes(o->imm); break;
        case IR_EXIT_IF:
            if (o->aux == IR_TRAP_NONE) lead(w, i, o->imm, now);
            break;
        default: break;
        }
        if (bytes) {
            if (!a.known || (a.half && !a.low)) return 0;
            access[(*accesses)++] = (Access){a, bytes, first + k, o->op == IR_STORE || o->op == IR_STORE_STATE};
        }
        value[k] = o->ty == IR_VOID ? unknown : narrow(x, (IrType)o->ty);
    }
    uint32_t at = b->nops; // the exits' slots were those of then
    uint64_t pc;
    while (jump(b, &at, &pc)) lead(w, i, pc, now);
    return 1;
}

// How far the stream at `v` moves in one round. 0: that is not known, or too far.
static int moves(const Walk *w, const Value *v, IrStream *t) {
    int64_t back = 0, ahead = 0;
    for (unsigned j = 0; j < v->n; ++j) {
        const Value *end = &w->in[AGAIN][v->slot[j]]; // the register plus its step
        int64_t low = v->half ? (int32_t)(uint32_t)end->base : (int64_t)end->base;
        if (!end->known || end->pc || end->n != 1 || end->half > v->half || end->slot[0] != v->slot[j] || end->times[0] != 1) return 0;
        if (low < -FAR || low > FAR || low + end->width > FAR) return 0;
        int64_t high = low + end->width, times = v->times[j];
        back += times * (times > 0 ? low : high), ahead += times * (times > 0 ? high : low);
        t->off[j] = w->off[v->slot[j]], t->times[j] = v->times[j];
    }
    if (back > 0) back = 0;
    if (ahead < 0) ahead = 0;
    t->back = (int32_t)back, t->ahead = (int32_t)ahead;
    return back >= -IR_LOOP_STEP && ahead <= IR_LOOP_STEP;
}

// The accesses as streams. 0: too many, or one that covers or moves too much, or none that moves.
static int streams(const Walk *w, const Access *access, uint32_t accesses, IrLoop *loop, uint8_t *of) {
    Value cover_of[IR_LOOP_STREAMS] = {{0}};
    for (uint32_t n = 0; n < accesses; ++n) {
        Value v = access[n].at;
        v.width += access[n].bytes; // to the access's end
        if (v.width > IR_LOOP_BYTES) return 0;
        uint32_t s = 0;
        for (; s < loop->count; ++s) {
            Value both = cover_of[s];
            if (both.half != v.half || !cover(&both, &v) || both.width > IR_LOOP_BYTES) continue;
            cover_of[s] = both;
            break;
        }
        if (s == IR_LOOP_STREAMS) return 0;
        if (s == loop->count) cover_of[loop->count++] = v;
        loop->stream[s].store |= access[n].store;
        if (of) of[access[n].op] = (uint8_t)(s + 1);
    }
    int moving = 0;
    for (uint32_t s = 0; s < loop->count; ++s) {
        IrStream *t = &loop->stream[s];
        const Value *v = &cover_of[s];
        t->terms = v->n, t->pc = v->pc, t->half = v->half, t->base = v->base, t->bytes = v->width;
        if (!moves(w, v, t)) return 0;
        moving |= t->back || t->ahead;
    }
    return moving;
}

int ir_loop_plan(const IrBlock *const *blocks, const uint32_t *order, size_t count, const IrRegion *region,
                 uint32_t header, IrLoop *loop, uint8_t *of) {
    Walk w = {.blocks = blocks, .order = order, .count = count, .region = region, .header = header};
    uint32_t accesses = 0, most = 1, first = 0;
    memset(loop, 0, sizeof *loop);
    if (!members(&w, loop, &accesses, &most)) return 0;
    Value *value = malloc(most * sizeof *value);
    Access *access = malloc(accesses * sizeof *access);
    w.in = malloc((IR_REGION_BLOCKS + 1) * sizeof *w.in);
    int ok = value && access && w.in;
    accesses = 0;
    if (ok) {
        for (uint32_t s = 0; s < IR_LOOP_SLOTS; ++s) w.in[header][s] = (Value){.known = 1, .n = 1, .slot = {(uint8_t)s}, .times = {1}};
        w.seen[header] = 1;
    }
    for (uint32_t i = 0; ok && i < region->count; ++i) {
        if (w.members >> i & 1) ok = w.seen[i] && follow(&w, i, first, value, access, &accesses);
        first += blocks[region->block[i]]->nops;
    }
    if (ok && of) memset(of, 0, first);
    ok = ok && w.seen[AGAIN] && streams(&w, access, accesses, loop, of);
    free(value), free(access), free(w.in);
    return ok;
}
