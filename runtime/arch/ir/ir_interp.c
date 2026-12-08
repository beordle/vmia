// The IR interpreter (ir_interp.h).

#include "ir_interp.h"
#include "ir_ops.h"

#include <stdlib.h>
#include <string.h>

void ir_interp_init(IrInterp *in) { memset(in, 0, sizeof *in); }

void ir_interp_destroy(IrInterp *in) {
    free(in->values);
    memset(in, 0, sizeof *in);
}

static void *direct(const IrMemory *mem, uint64_t addr, unsigned size) {
    if (addr < mem->limit && mem->limit - addr >= size) return (void *)(uintptr_t)(addr + mem->delta);
    return NULL;
}

static int mem_read(const IrMemory *mem, uint64_t addr, unsigned char *out, unsigned size) {
    void *p = direct(mem, addr, size);
    if (p) {
        memcpy(out, p, size);
        return 0;
    }
    return mem->read ? mem->read(mem->ctx, addr, out, size) : IR_FAULT_MAPERR;
}

static int mem_write(const IrMemory *mem, uint64_t addr, const unsigned char *in, unsigned size) {
    unsigned char *p = direct(mem, addr, size);
    if (p) {
        // A store across a page boundary (4 KiB, the smallest page of any guest) changes neither
        // page when either faults: the first page is probed by writing its first byte back, then
        // the second page is written, then the first. (Another thread's store to that byte in
        // between would be lost: a race that x86 does not order either, as the store is split.)
        unsigned first = 4096 - (unsigned)(addr & 4095);
        if (first < size) {
            volatile unsigned char *probe = p;
            *probe = *probe;
            memcpy(p + first, in + first, size - first);
            memcpy(p, in, first);
        } else {
            memcpy(p, in, size);
        }
        return 0;
    }
    return mem->write ? mem->write(mem->ctx, addr, in, size) : IR_FAULT_MAPERR;
}

// An atomic read-modify-write at p, naturally aligned for `size`: the old value, or 0 with *done
// clear when it is not aligned (then the interpreter reads and writes as for one thread).
static uint64_t atomic_rmw(void *p, unsigned size, IrOpcode op, IrRmw rmw_op, uint64_t v, uint64_t expected, int *done) {
    *done = 1;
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

int ir_interp_run(IrInterp *in, const IrBlock *b, void *state, const IrMemory *mem, IrExit *exit) {
    if (b->nops > in->capacity) {
        uint32_t cap = in->capacity ? in->capacity : 64;
        while (cap < b->nops) cap *= 2;
        void *grown = realloc(in->values, (size_t)cap * sizeof(IrV128));
        if (!grown) return -1;
        in->values = grown, in->capacity = cap;
    }
    IrV128 *v = in->values;
    unsigned char *st = state;
    memset(exit, 0, sizeof *exit);

    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
        uint64_t a = op->a != IR_NONE ? v[op->a].lo : 0, bb = op->b != IR_NONE ? v[op->b].lo : 0;
        uint64_t c = op->c != IR_NONE ? v[op->c].lo : 0, r = 0;
        switch ((IrOpcode)op->op) {
        case IR_NOP: continue;
        case IR_CONST: r = op->imm; break;
        case IR_GET:
            if (ty == IR_V128) {
                v[i] = ir_v128_from(st + op->imm);
                continue;
            }
            memcpy(&r, st + op->imm, ir_type_bytes(ty)); // little-endian hosts: the low bytes
            r &= ir_mask(ty);
            break;
        case IR_PUT:
            if (sty == IR_V128) {
                ir_v128_bytes(v[op->a], st + op->imm);
            } else {
                memcpy(st + op->imm, &a, ir_type_bytes(sty));
            }
            continue;
        case IR_ADD: r = ir_op_add(ty, a, bb); break;
        case IR_SUB: r = ir_op_sub(ty, a, bb); break;
        case IR_MUL: r = ir_op_mul(ty, a, bb); break;
        case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
            if (ty == IR_V128) {
                v[i] = ir_op_v128_bitwise((IrOpcode)op->op, v[op->a], v[op->b]);
                continue;
            }
            r = op->op == IR_AND ? ir_op_and(ty, a, bb) : op->op == IR_OR ? ir_op_or(ty, a, bb)
                : op->op == IR_XOR ? ir_op_xor(ty, a, bb) : ir_op_andn(ty, a, bb);
            break;
        case IR_SHL: r = ir_op_shl(ty, a, bb); break;
        case IR_SHR: r = ir_op_shr(ty, a, bb); break;
        case IR_SAR: r = ir_op_sar(ty, a, bb); break;
        case IR_ROL: r = ir_op_rol(ty, a, bb); break;
        case IR_ROR: r = ir_op_ror(ty, a, bb); break;
        case IR_NOT:
            if (ty == IR_V128) {
                v[i] = ir_op_v128_bitwise(IR_NOT, v[op->a], v[op->a]);
                continue;
            }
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
        case IR_EQ:
            if (sty == IR_V128) {
                r = v[op->a].lo == v[op->b].lo && v[op->a].hi == v[op->b].hi;
                break;
            }
            r = ir_op_eq(sty, a, bb);
            break;
        case IR_NE:
            if (sty == IR_V128) {
                r = v[op->a].lo != v[op->b].lo || v[op->a].hi != v[op->b].hi;
                break;
            }
            r = ir_op_ne(sty, a, bb);
            break;
        case IR_LTU: r = ir_op_ltu(sty, a, bb); break;
        case IR_LTS: r = ir_op_lts(sty, a, bb); break;
        case IR_LEU: r = ir_op_leu(sty, a, bb); break;
        case IR_LES: r = ir_op_les(sty, a, bb); break;
        case IR_SELECT: v[i] = a ? v[op->b] : v[op->c]; continue;
        case IR_ZEXT:
            if (sty == IR_V128) { // never: ZEXT from v128 is not well formed (ir_check)
                r = 0;
                break;
            }
            v[i] = to_v128(sty, a); // to an integer or to v128: zero above
            continue;
        case IR_SEXT: r = ir_op_sext(sty, ty, a); break;
        case IR_TRUNC: r = ir_op_trunc(ty, a); break; // from v128 too: its low lane
        case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: {
            IrType mty = op->op == IR_STORE ? sty : ty;
            unsigned size = ir_type_bytes(mty);
            unsigned char buf[16];
            int fault = 0, write = op->op != IR_LOAD;
            in->at = i;
            if ((op->aux & IR_MEM_ALIGNED) && (a & (size - 1))) fault = IR_FAULT_GENERAL;
            if (op->op == IR_STORE) {
                if (!fault) {
                    if (sty == IR_V128) ir_v128_bytes(v[op->b], buf);
                    else ir_store_le(buf, bb, size);
                    fault = mem_write(mem, a, buf, size);
                }
                if (!fault) continue;
            } else {
                void *p = op->op != IR_LOAD && !fault ? direct(mem, a, size) : NULL;
                if (p) {
                    int done;
                    uint64_t old = op->op == IR_CMPXCHG ? atomic_rmw(p, size, IR_CMPXCHG, IR_RMW_XCHG, c, bb, &done)
                                                        : atomic_rmw(p, size, IR_ATOMIC_RMW, (IrRmw)op->imm, bb, 0, &done);
                    if (done) {
                        r = old & ir_mask(mty);
                        break;
                    }
                }
                if (!fault) fault = mem_read(mem, a, buf, size), write = 0;
                if (!fault && op->op == IR_LOAD) {
                    v[i] = mty == IR_V128 ? ir_v128_from(buf) : to_v128(mty, ir_load_le(buf, size));
                    continue;
                }
                if (!fault) { // a read-modify-write, not atomic: unaligned, or through the callbacks
                    uint64_t old = ir_load_le(buf, size);
                    uint64_t next = op->op == IR_CMPXCHG ? (old == bb ? c : old) : rmw((IrRmw)op->imm, mty, old, bb);
                    ir_store_le(buf, next, size);
                    write = 1;
                    fault = mem_write(mem, a, buf, size);
                    if (!fault) {
                        r = old;
                        break;
                    }
                }
            }
            exit->kind = IR_EXIT_FAULT;
            exit->fault = (uint8_t)fault;
            exit->write = (uint8_t)write;
            exit->stack = (op->aux & IR_MEM_STACK) != 0;
            exit->insn = op->insn;
            exit->info = a;
            exit->pc = b->insn_pc[op->insn];
            set_pc(b, state, exit->pc);
            return 0;
        }
        case IR_LOAD_STATE: case IR_STORE_STATE: {
            unsigned char *at = st + ir_state_span_offset(op->imm);
            unsigned size = ir_state_span_bytes(op->imm);
            int write = op->op == IR_STORE_STATE, fault;
            if (write && op->b != IR_NONE && !bb) continue;
            in->at = i;
            fault = write ? mem_write(mem, a, at, size) : mem_read(mem, a, at, size);
            if (!fault) continue;
            exit->kind = IR_EXIT_FAULT;
            exit->fault = (uint8_t)fault;
            exit->write = (uint8_t)write;
            exit->stack = (op->aux & IR_MEM_STACK) != 0;
            exit->insn = op->insn;
            exit->info = a;
            exit->pc = b->insn_pc[op->insn];
            set_pc(b, state, exit->pc);
            return 0;
        }
        case IR_VADD: case IR_VSUB: case IR_VCMPEQ: case IR_VMINU: case IR_VMAXU:
            v[i] = ir_op_vlanes((IrOpcode)op->op, 1u << op->aux, v[op->a], v[op->b]);
            continue;
        case IR_VSHLI: case IR_VSHRI: case IR_VSARI:
            v[i] = ir_op_vshift((IrOpcode)op->op, 1u << op->aux, v[op->a], bb);
            continue;
        case IR_VBSHL: case IR_VBSHR: v[i] = ir_op_vbshift((IrOpcode)op->op, v[op->a], op->imm); continue;
        case IR_VSHUF32: v[i] = ir_op_vshuf32(v[op->a], op->imm); continue;
        case IR_VUNPCKL: case IR_VUNPCKH:
            v[i] = ir_op_vunpack((IrOpcode)op->op, 1u << op->aux, v[op->a], v[op->b]);
            continue;
        case IR_VMOVMSK8: r = ir_op_vmovmsk8(v[op->a]); break;
        case IR_CALL: {
            const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
            r = helper->fn(state, a, bb, c) & ir_mask(ty);
            break;
        }
        case IR_CALL_IF: {
            const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
            r = a ? helper->fn(state, bb, c, 0) & ir_mask(ty) : 0;
            break;
        }
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: r = ir_op_farith((IrOpcode)op->op, ty, a, bb); break;
        case IR_FSQRT: r = ir_op_fsqrt(ty, a); break;
        case IR_FEQ: case IR_FLT: case IR_FLE: r = ir_op_fcmp((IrOpcode)op->op, sty, a, bb); break;
        case IR_FTOSI: r = ir_op_ftosi(ty, sty, a); break;
        case IR_SITOF: r = ir_op_sitof(ty, sty, a); break;
        case IR_FCVT: r = ir_op_fcvt(ty, a); break;
        case IR_EXIT_IF:
            if (!a) continue;
            if (op->aux == IR_TRAP_NONE) {
                exit->kind = IR_EXIT_JUMP;
                exit->pc = op->imm;
            } else {
                exit->kind = IR_EXIT_TRAP;
                exit->trap = op->aux;
                exit->info = op->imm;
                exit->pc = b->insn_pc[op->insn];
            }
            exit->insn = op->insn;
            set_pc(b, state, exit->pc);
            return 0;
        case IR_OPCODE_COUNT: continue;
        }
        v[i] = to_v128(ty == IR_VOID ? IR_I64 : ty, r);
    }

    const IrTerm *t = &b->term;
    exit->insn = t->insn;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_BRANCH:
        exit->kind = IR_EXIT_JUMP;
        exit->pc = v[t->cond].lo ? t->pc : t->pc_false;
        break;
    case IR_TERM_JUMP_IND:
        exit->kind = IR_EXIT_JUMP;
        exit->hint = t->hint;
        exit->pc = v[t->target].lo;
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
        exit->pc = t->pc;
        break;
    }
    set_pc(b, state, exit->pc);
    return 0;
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
    }
    exit->insn = insn;
    exit->info = addr;
    exit->pc = b->insn_pc[insn];
    set_pc(b, state, exit->pc);
}
