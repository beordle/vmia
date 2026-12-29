// The IR's blocks and their builder (ir.h).

#include "ir.h"

#include <stdlib.h>
#include <string.h>

static const char *const type_names[IR_TYPE_COUNT] = {"void", "i8", "i16", "i32", "i64", "f32", "f64", "v128"};
static const char *const opcode_names[IR_OPCODE_COUNT] = {
#define IR_OPCODE_NAME(name) #name,
    IR_OPCODES(IR_OPCODE_NAME)
#undef IR_OPCODE_NAME
};

const char *ir_type_name(IrType ty) { return (unsigned)ty < IR_TYPE_COUNT ? type_names[ty] : "?"; }
const char *ir_opcode_name(IrOpcode op) { return (unsigned)op < IR_OPCODE_COUNT ? opcode_names[op] : "?"; }

unsigned ir_type_bytes(IrType ty) {
    static const unsigned char bytes[IR_TYPE_COUNT] = {0, 1, 2, 4, 8, 4, 8, 16};
    return (unsigned)ty < IR_TYPE_COUNT ? bytes[ty] : 0;
}

void ir_block_init(IrBlock *b, const IrGuest *guest) {
    memset(b, 0, sizeof *b);
    b->guest = guest;
}

void ir_block_destroy(IrBlock *b) {
    free(b->ops);
    free(b->insn_pc);
    if (b->full_room) ir_block_destroy(b->full_room), free(b->full_room);
    memset(b, 0, sizeof *b);
}

IrBlock *ir_block_full_room(IrBlock *b) {
    if (!b->full_room && (b->full_room = malloc(sizeof *b->full_room))) ir_block_init(b->full_room, b->guest);
    return b->full_room;
}

// An array of `*cap` elements down to `need` of them. A smaller realloc may move it, or fail and
// leave it as it was: either way what it holds stays.
static void fit(void **p, uint32_t *cap, uint32_t need, size_t size) {
    if (!need || need >= *cap) return;
    void *fitted = realloc(*p, (size_t)need * size);
    if (fitted) *p = fitted, *cap = need;
}

void ir_block_fit(IrBlock *b) {
    fit((void **)&b->ops, &b->op_cap, b->nops, sizeof *b->ops);
    fit((void **)&b->insn_pc, &b->insn_cap, b->ninsns, sizeof *b->insn_pc);
    if (b->full) ir_block_fit(b->full);
    else if (b->full_room) ir_block_destroy(b->full_room), free(b->full_room), b->full_room = NULL;
}

size_t ir_block_bytes(const IrBlock *b) {
    size_t bytes = (size_t)b->op_cap * sizeof *b->ops + (size_t)b->insn_cap * sizeof *b->insn_pc;
    return b->full_room ? bytes + sizeof *b->full_room + ir_block_bytes(b->full_room) : bytes;
}

void ir_block_reset(IrBlock *b, uint64_t pc) {
    b->pc = pc;
    b->len = 0;
    b->nranges = 1;
    b->ranges[0].pc = pc;
    b->ranges[0].len = 0;
    b->ninsns = 0;
    b->nops = 0;
    b->bulk = (IrBulkRep){0};
    b->native_fn = IR_NATIVE_NONE;
    b->spin_hint = 0;
    b->relocatable = 0;
    b->direct = 0;
    b->link_base = 0;
    b->full = NULL;
    b->oom = 0;
    memset(&b->term, 0, sizeof b->term);
}

uint32_t ir_begin_insn(IrBlock *b, uint64_t pc) {
    if (b->ninsns == b->insn_cap) {
        uint32_t cap = b->insn_cap ? 2 * b->insn_cap : 16;
        uint64_t *grown = realloc(b->insn_pc, cap * sizeof *grown);
        if (!grown) {
            b->oom = 1;
            return b->ninsns ? b->ninsns - 1 : 0;
        }
        b->insn_pc = grown, b->insn_cap = cap;
    }
    b->insn_pc[b->ninsns] = pc;
    return b->ninsns++;
}

static uint32_t current_insn(const IrBlock *b) { return b->ninsns ? b->ninsns - 1 : 0; }

IrValue ir_emit(IrBlock *b, const IrOp *op) {
    if (b->oom) return IR_NONE;
    if (b->nops == b->op_cap) {
        uint32_t cap = b->op_cap ? 2 * b->op_cap : 128;
        IrOp *grown = realloc(b->ops, cap * sizeof *grown);
        if (!grown) {
            b->oom = 1;
            return IR_NONE;
        }
        b->ops = grown, b->op_cap = cap;
    }
    IrOp *slot = &b->ops[b->nops];
    *slot = *op;
    slot->insn = current_insn(b);
    return b->nops++;
}

static IrValue emit(IrBlock *b, IrOpcode opcode, IrType ty, IrType sty, unsigned aux, IrValue x, IrValue y,
                    IrValue z, uint64_t imm) {
    IrOp op = {.op = (uint8_t)opcode, .ty = (uint8_t)ty, .sty = (uint8_t)sty, .aux = (uint8_t)aux,
               .a = x, .b = y, .c = z, .imm = imm};
    return ir_emit(b, &op);
}

IrValue ir_const(IrBlock *b, IrType ty, uint64_t imm) {
    uint64_t mask = ir_type_bytes(ty) >= 8 ? UINT64_MAX : (UINT64_C(1) << (8 * ir_type_bytes(ty))) - 1;
    return emit(b, IR_CONST, ty, IR_VOID, 0, IR_NONE, IR_NONE, IR_NONE, imm & mask);
}

IrValue ir_const_pc(IrBlock *b, IrType ty, uint64_t address) {
    if (ty == IR_I32) address = (uint32_t)address;
    return emit(b, IR_CONST, ty, IR_VOID, IR_CONST_PC, IR_NONE, IR_NONE, IR_NONE, address);
}

static int near_pc(const IrBlock *b, uint64_t address) {
    int64_t d = (int64_t)(address - b->pc);
    return d >= INT32_MIN && d <= INT32_MAX;
}

// As near_pc, of where the block goes on. A compat block's pc may be a key: the address in the low
// 32 bits and what else selects the code above them (AArch32's ITSTATE), which does not move.
static int near_target(const IrBlock *b, uint64_t pc) {
    if (!b->compat) return near_pc(b, pc);
    int64_t d = (int64_t)(uint32_t)pc - (int64_t)(uint32_t)b->pc;
    return d >= INT32_MIN && d <= INT32_MAX;
}

int64_t ir_find_block(const IrBlock *const *blocks, const uint32_t *order, size_t count, uint64_t pc) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (blocks[order[middle]]->pc < pc) low = middle + 1;
        else high = middle;
    }
    return low < count && blocks[order[low]]->pc == pc ? (int64_t)order[low] : -1;
}

int ir_cut_at(const IrCuts *cuts, uint64_t pc) {
    size_t low = 0, high = cuts ? cuts->count : 0;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (cuts->pc[middle] < pc) low = middle + 1;
        else high = middle;
    }
    return cuts && low < cuts->count && cuts->pc[low] == pc;
}

int ir_block_movable(const IrBlock *b) {
    if (!b->relocatable) return 0;
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (ir_is_const_pc(op) && !near_pc(b, op->imm)) return 0;
        if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_NONE && !near_target(b, op->imm)) return 0;
        // A fetch trap's info is the address that could not be read: absolute.
        if (op->op == IR_EXIT_IF && op->aux == IR_TRAP_FETCH) return 0;
    }
    const IrTerm *t = &b->term;
    if (t->kind == IR_TERM_TRAP && t->trap == IR_TRAP_FETCH) return 0;
    if (t->kind != IR_TERM_JUMP_IND && !near_target(b, t->pc)) return 0;
    if ((t->kind == IR_TERM_BRANCH || t->hint == IR_HINT_CALL) && !near_target(b, t->pc_false)) return 0;
    if (t->ic_target) return 0;
    return 1;
}

IrValue ir_get(IrBlock *b, IrType ty, uint32_t offset) {
    return emit(b, IR_GET, ty, IR_VOID, 0, IR_NONE, IR_NONE, IR_NONE, offset);
}

void ir_put(IrBlock *b, uint32_t offset, IrValue v) {
    emit(b, IR_PUT, IR_VOID, ir_value_type(b, v), 0, v, IR_NONE, IR_NONE, offset);
}

IrValue ir_bin(IrBlock *b, IrOpcode op, IrValue x, IrValue y) {
    return emit(b, op, ir_value_type(b, x), IR_VOID, 0, x, y, IR_NONE, 0);
}

IrValue ir_un(IrBlock *b, IrOpcode op, IrValue x) {
    IrType ty = op == IR_PARITY8 ? IR_I32 : ir_value_type(b, x);
    return emit(b, op, ty, ir_value_type(b, x), 0, x, IR_NONE, IR_NONE, 0);
}

IrValue ir_cmp(IrBlock *b, IrOpcode op, IrValue x, IrValue y) {
    return emit(b, op, IR_I32, ir_value_type(b, x), 0, x, y, IR_NONE, 0);
}

IrValue ir_select(IrBlock *b, IrValue cond, IrValue x, IrValue y) {
    return emit(b, IR_SELECT, ir_value_type(b, x), IR_VOID, 0, cond, x, y, 0);
}

IrValue ir_conv(IrBlock *b, IrOpcode op, IrType to, IrValue x) {
    return emit(b, op, to, ir_value_type(b, x), 0, x, IR_NONE, IR_NONE, 0);
}

IrValue ir_div2(IrBlock *b, IrOpcode op, IrValue hi, IrValue lo, IrValue divisor) {
    IrType ty = op == IR_UDIV2_FAULTS || op == IR_SDIV2_FAULTS ? IR_I32 : IR_I64;
    return emit(b, op, ty, IR_I64, 0, hi, lo, divisor, 0);
}

IrValue ir_load(IrBlock *b, IrType ty, IrValue addr, unsigned flags) {
    return emit(b, IR_LOAD, ty, IR_VOID, flags, addr, IR_NONE, IR_NONE, 0);
}

void ir_store(IrBlock *b, IrValue addr, IrValue v, unsigned flags) {
    emit(b, IR_STORE, IR_VOID, ir_value_type(b, v), flags, addr, v, IR_NONE, 0);
}

IrValue ir_rmw(IrBlock *b, IrRmw rmw, IrValue addr, IrValue v, unsigned flags) {
    return emit(b, IR_ATOMIC_RMW, ir_value_type(b, v), IR_VOID, flags, addr, v, IR_NONE, rmw);
}

IrValue ir_cmpxchg(IrBlock *b, IrValue addr, IrValue expected, IrValue replacement, unsigned flags) {
    return emit(b, IR_CMPXCHG, ir_value_type(b, expected), IR_VOID, flags, addr, expected, replacement, 0);
}

void ir_load_state(IrBlock *b, IrValue addr, uint32_t offset, uint32_t bytes, unsigned flags) {
    emit(b, IR_LOAD_STATE, IR_VOID, IR_VOID, flags, addr, IR_NONE, IR_NONE, IR_STATE_SPAN(offset, bytes));
}

void ir_store_state(IrBlock *b, IrValue addr, uint32_t offset, uint32_t bytes, IrValue cond, unsigned flags) {
    emit(b, IR_STORE_STATE, IR_VOID, IR_VOID, flags, addr, cond, IR_NONE, IR_STATE_SPAN(offset, bytes));
}

IrValue ir_vec(IrBlock *b, IrOpcode op, unsigned lane_log2, IrValue x, IrValue y) {
    return emit(b, op, IR_V128, IR_VOID, lane_log2, x, y, IR_NONE, 0);
}

IrValue ir_vec_imm(IrBlock *b, IrOpcode op, IrValue x, uint64_t imm) {
    return emit(b, op, op == IR_VMOVMSK8 ? IR_I32 : IR_V128, IR_VOID, 0, x, IR_NONE, IR_NONE, imm);
}

IrValue ir_call(IrBlock *b, const IrHelper *helper, IrType ty, IrValue x, IrValue y, IrValue z) {
    return emit(b, IR_CALL, ty, IR_VOID, 0, x, y, z, (uint64_t)(uintptr_t)helper);
}

IrValue ir_call_if(IrBlock *b, IrValue cond, const IrHelper *helper, IrType ty, IrValue y, IrValue z) {
    return emit(b, IR_CALL_IF, ty, IR_VOID, 0, cond, y, z, (uint64_t)(uintptr_t)helper);
}

void ir_exit_if(IrBlock *b, IrValue cond, IrTrapKind trap, uint64_t info) {
    emit(b, IR_EXIT_IF, IR_VOID, IR_VOID, trap, cond, IR_NONE, IR_NONE, info);
}

static void term(IrBlock *b, IrTermKind kind) {
    memset(&b->term, 0, sizeof b->term);
    b->term.kind = (uint8_t)kind;
    b->term.insn = current_insn(b);
    b->term.cond = b->term.target = IR_NONE;
}

void ir_term_jump(IrBlock *b, uint64_t pc) {
    term(b, IR_TERM_JUMP);
    b->term.pc = pc;
}

void ir_term_branch(IrBlock *b, IrValue cond, uint64_t pc, uint64_t pc_false) {
    term(b, IR_TERM_BRANCH);
    b->term.cond = cond;
    b->term.pc = pc;
    b->term.pc_false = pc_false;
}

void ir_term_jump_ind(IrBlock *b, IrValue target, IrJumpHint hint) {
    term(b, IR_TERM_JUMP_IND);
    b->term.target = target;
    b->term.hint = (uint8_t)hint;
}

void ir_term_syscall(IrBlock *b, uint64_t next_pc) {
    term(b, IR_TERM_SYSCALL);
    b->term.pc = next_pc;
}

void ir_term_trap(IrBlock *b, IrTrapKind trap, uint64_t pc, uint64_t info) {
    term(b, IR_TERM_TRAP);
    b->term.trap = (uint8_t)trap;
    b->term.pc = pc;
    b->term.info = info;
}
