#include "bits.h"

#include "arch/ir/ir_ops.h"

#define ALL (~UINT64_C(0))

static int is_int(IrType ty) { return ty >= IR_I8 && ty <= IR_I64; }

// Whether the operation is there for what it does, whoever wants its value.
static int has_effect(const RcSlots *slots, const IrOp *op) {
    switch ((IrOpcode)op->op) {
    case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_EXIT_IF:
    case IR_CALL: case IR_CALL_IF: case IR_LOAD_STATE: case IR_STORE_STATE:
        return 1;
    case IR_PUT: return !rc_slots_of(slots, op);
    default: return 0;
    }
}

// Every bit up to the highest of d: what an addition's operands give to d of its sum.
static uint64_t below(uint64_t d) {
    d |= d >> 1, d |= d >> 2, d |= d >> 4, d |= d >> 8, d |= d >> 16, d |= d >> 32;
    return d;
}

// The bits of an integer that lies at the bottom of a vector of which `bytes` are wanted, and back.
static uint64_t of_bytes(uint64_t bytes) {
    uint64_t bits = 0;
    for (int i = 0; i < 8; ++i) bits |= (bytes >> i & 1) * UINT64_C(0xff) << 8 * i;
    return bits;
}
static uint64_t to_bytes(uint64_t bits) {
    uint64_t bytes = 0;
    for (int i = 0; i < 8; ++i) bytes |= (uint64_t)((bits >> 8 * i & 0xff) != 0) << i;
    return bytes;
}

uint64_t rc_bits_wants(const RcSlots *slots, const IrBlock *b, const IrOp *op, int n, uint64_t wanted) {
    if (rc_fixed(op)) return 0;
    if (has_effect(slots, op)) {
        if (op->op == IR_STORE && n == 1 && is_int((IrType)op->sty)) return ir_mask((IrType)op->sty);
        return ALL;
    }
    if (op->op == IR_PUT) return wanted; // of a register: whoever reads it
    if (op->ty == IR_V128) {
        if (op->op == IR_AND || op->op == IR_OR || op->op == IR_XOR || op->op == IR_ANDN || op->op == IR_NOT) return wanted;
        if (op->op == IR_ZEXT && is_int((IrType)op->sty)) return of_bytes(wanted) & ir_mask((IrType)op->sty);
    }
    if (!is_int((IrType)op->ty)) return wanted ? ALL : 0;
    if (op->op == IR_TRUNC && op->sty == IR_V128) return to_bytes(wanted & ir_mask((IrType)op->ty));
    uint64_t d = wanted & ir_mask((IrType)op->ty);
    IrValue other = n == 0 ? op->b : n == 1 ? op->a : IR_NONE;
    const IrOp *k = other != IR_NONE && ir_is_plain_const(&b->ops[other]) ? &b->ops[other] : NULL;
    switch ((IrOpcode)op->op) {
    case IR_AND: return k ? d & k->imm : d;
    case IR_OR: case IR_XOR: case IR_NOT: case IR_TRUNC: return d;
    case IR_ZEXT: return is_int((IrType)op->sty) ? d & ir_mask((IrType)op->sty) : d ? ALL : 0;
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_NEG: return below(d);
    case IR_SHL: return n == 0 && k && k->imm < 64 ? d >> k->imm : d ? ALL : 0;
    case IR_SHR: return n == 0 && k && k->imm < 64 ? d << k->imm & ir_mask((IrType)op->ty) : d ? ALL : 0;
    default: return d ? ALL : 0;
    }
}

void rc_bits_run(const RcSsa *s, uint64_t *bits, const uint8_t *aside) {
    const RcFunc *f = s->f;
    uint32_t nops = s->base[f->nblocks];
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t d = s->ndefs; d-- > 0;) {
            const RcDef *def = &s->defs[d];
            uint64_t want = bits[nops + d];
            for (uint32_t a = 0; def->kind == RC_DEF_PHI && a < def->nargs; ++a) {
                RcValue w = s->phi_args[def->args + a];
                if (w != RC_NO_VALUE && (bits[w] | want) != bits[w]) bits[w] |= want, changed = 1;
            }
            // What a helper's call leaves of a register as it was, it is wanted of what it was.
            RcValue was = def->kind == RC_DEF_AFTER && def->after == RC_AFTER_HELPER ? s->before[d] : RC_NO_VALUE;
            uint64_t made = was != RC_NO_VALUE && want ? rc_slot_made_by(&s->slots->slots[def->slot], f->blocks[def->block], &f->blocks[def->block]->ops[def->op]) : 0;
            if (made && (bits[was] | (want & RC_VECTOR_BYTES & ~made)) != bits[was]) bits[was] |= want & RC_VECTOR_BYTES & ~made, changed = 1;
        }
        for (size_t i = f->nblocks; i-- > 0;) {
            const IrBlock *b = f->blocks[i];
            for (uint32_t k = b->nops; k-- > 0;) {
                const IrOp *op = &b->ops[k];
                RcValue v = s->base[i] + k;
                if (op->op == IR_GET) {
                    RcValue w = s->reach[v];
                    if (w != RC_NO_VALUE && (bits[w] | bits[v]) != bits[w]) bits[w] |= bits[v], changed = 1;
                    continue;
                }
                const IrValue operands[3] = {op->a, op->b, op->c};
                for (int n = 0; n < 3; ++n) {
                    if (operands[n] == IR_NONE || (n == 1 && aside && aside[v])) continue;
                    RcValue w = s->base[i] + operands[n];
                    uint64_t want = rc_bits_wants(s->slots, b, op, n, bits[v]);
                    if ((bits[w] | want) != bits[w]) bits[w] |= want, changed = 1;
                }
            }
        }
    }
}
