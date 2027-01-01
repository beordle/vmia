#include "recompiler/globals.h"
#include "recompiler/records.h"
#include "recompiler/skips.h"
#include "recompiler/tidy.h"
#include "emit_c.h"

#include "arch/ir/ir_ops.h"

#include "slots.h"
#include "structure.h"

#include "../arch/ir/ir_flags.h"

#include <inttypes.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char *type_id(IrType ty) {
    static const char *const names[IR_TYPE_COUNT] = {"IR_VOID", "IR_I8", "IR_I16", "IR_I32",
                                                     "IR_I64",  "IR_F32", "IR_F64", "IR_V128"};
    return (unsigned)ty < IR_TYPE_COUNT ? names[ty] : "IR_VOID";
}

static uint32_t helper_index(const IrGuest *g, const IrHelper *h) {
    return h && h->id < g->helper_count && g->helpers[h->id] == h ? h->id : UINT32_MAX;
}

// Why the function cannot be written, or NULL.
static const char *refusal(const RcFunc *f) {
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op >= IR_OPCODE_COUNT) return "an operation the IR does not have";
            if (op->op == IR_CMPXCHG && op->ty == IR_V128) return "a 16-byte compare and exchange";
            if (op->op == IR_ATOMIC_RMW && op->ty == IR_V128) return "a 16-byte atomic operation";
            if ((op->op == IR_CALL || op->op == IR_CALL_IF) &&
                helper_index(f->guest, (const IrHelper *)(uintptr_t)op->imm) == UINT32_MAX)
                return "a helper that is not in its guest's table";
        }
        if (b->term.kind == IR_TERM_NONE) return "a block without a terminator";
    }
    return NULL;
}

// ---- Slots --------------------------------------------------------------------------------------
//
// A slot is a range of the guest's state that GETs and PUTs of the function name: a register, a
// flag. At RC_LEVEL_LOCALS a slot is a C variable when every GET and PUT that touches any of its
// bytes names exactly that range, as one kind (integer or vector), and it is not the program
// counter (which leaving writes); other ranges stay bytes of the state. The variables hold the
// state's bytes between RC_IN (reads them all) and RC_OUT (writes back those the function
// writes): RC_IN where the function is entered, RC_OUT where it leaves, and RC_OUT before and
// RC_IN after an operation that may read or write the state on its own (CALL, CALL_IF,
// LOAD_STATE, STORE_STATE).

typedef RcSlot Slot;

typedef struct Ctx {
    FILE *out;
    const RcFunc *f;
    const IrBlock *b;
    Slot *slots; // sorted by offset, then bytes; NULL at RC_LEVEL_STATE
    size_t nslots;
    // RC_LEVEL_FLAGS ("The flags"): the function's plan or NULL, the block's part of it, the
    // operation being written (nops: the terminator), and what is written before a leave there.
    const IrFlagsPlan *plan;
    const IrFlagsBlock *fb;
    uint32_t at;
    struct Prelude *pre;
    // RC_LEVEL_VALUES: the function's values, and the index of the block being written.
    const RcFuncValues *values;
    uint32_t bi;
    // RC_LEVEL_EXPRESSIONS: of each operation of the block, whether it is written where it is used.
    const uint8_t *folded;
    // RC_LEVEL_STRUCTURE: the function's scopes.
    const RcStructure *structure;
    uint8_t *spare;       // room to write a block inside another (RC_GO_COPY): as `folded`, and as fold()'s three arrays
    uint32_t *spare_room;
    uint32_t most;        // the most operations a block of the function has
    const RcStack *stack;     // RC_LEVEL_CHECKED: what calls and returns are taken to do
    const RcTypes *types;     // the reading form: what parameters and results are, or NULL
    const RcRecords *records; // the reading form: the records reached through addresses, or NULL
    const RcGlobals *globals; // the reading form: the variables at constant addresses, or NULL
    int (*helper_text)(const IrHelper *helper, uint64_t a, uint64_t b, uint64_t c, RcHelperText *text); // RcEmitC.helper_text
    const RcFuncStack *own;
    const RcFrames *frames;   // RC_LEVEL_FRAME, in the copy entered at the entry: the cells held in variables
    size_t fi;
    int whole;
    int reading;              // RcEmitC.reading
    int signatures;           // RC_LEVEL_SIGNATURES
    int cells;                // RC_LEVEL_CELLS: local cells in variables too
    int framed;               // the reading form of a frame known whole: no stack pointer, the frame's objects by name
    const uint8_t *alias;     // framed: by slot, a register that is nothing but an address of the frame between its entry values
    // The reading form: by value, what is not written because nobody reads it; by slot, whether the
    // variable is read before the function assigns it.
    const uint8_t *unread, *entry_read;
    // The reading form: of each value of the function, the bits somebody wants (rc_stack_wants), or NULL.
    uint64_t *want;
    // The reading form: of each value of the function, whether somebody reads it: a needed GET
    // reads it, a block that leaves the function ends with it there, or it is one of the writers
    // that meet in a value somebody reads. Or NULL.
    uint8_t *value_read;
    const char *body_text; // the reading form, while its head is written: the text of the function's body, or NULL
    uint8_t *named; // the reading form: by slot, then by held cell: the text names the variable the function starts with (a register as entered, a saved copy)
    // The reading form: a register's variables (webs_build). web[] of a writer: 0 the one the register is
    // entered with, else the variable; of each variable its structure or UINT32_MAX, its number in the
    // text (0: not named yet) and its slot; of each slot how many are numbered.
    uint32_t *web, *web_layout, *web_number, *web_slot, *web_count, nwebs;
    uint8_t *web_entered; // of each variable: it is the one the function is entered with
    uint8_t *web_copy;    // of each writer: 1 it only gives its variable another's one value, and is not written; 2 see value_put
    RcValue *names_before; // with names: rc_ssa_before
    const uint32_t *last_user; // with names: of each operation of the block, the last statement one of its users is written in (fold)
    const uint32_t *names; // RC_LEVEL_NAMES, the code that runs: of each writer, the variable the reading form has for it (as `web` there)
    uint32_t *value_put;  // of each operation: 1 + the writer whose variable its value is declared as, where it is declared
    const uint8_t *reading_in; // while that is worked out: [block][slot] read from the block's start on
    const uint8_t *call_result; // reading: by block, a call by address there is read for its result
} Ctx;

// A block that ends the function's run of it is written again where it is jumped from when it has
// no more statements than this (structure.h, RcStructure.copied).
#define RC_COPY_STATEMENTS 24
#define RC_COPY_THROUGH 6 // one that goes on to another block

typedef struct Prelude {
    char *text;
    const IrBlock *b; // the block and the operation `text` is of; NULL: none
    uint32_t at;
} Prelude;

// The variable of a GET's or PUT's range, or NULL when it is bytes of the state.
static const Slot *slot_local(const Ctx *c, const IrOp *op) {
    return c->slots ? rc_slots_of(&(RcSlots){c->slots, c->nslots}, op) : NULL;
}

// Whether the function is taken to return with slot s as entered (the stack pointer: moved by a
// known distance), and could have changed it.
static int entry_kept(const Ctx *c, const Slot *s) {
    if (!c->own || !s->local || s->bytes != 8 || s->v128 || s->flag || !s->written) return 0;
    if (s->offset == c->f->guest->stack_offsets[0]) return c->own->returns.kind == RC_SP_PLUS;
    return rc_stack_bit(c->own->keeps, s->offset);
}

// The function's variables, RC_IN and RC_OUT.
static int hidden(const Ctx *c, const Slot *s) { return c->framed && s->offset == c->f->guest->stack_offsets[0]; }

static void slots_macros(const Ctx *c) {
    FILE *out = c->out;
    fputs("#define RC_IN() do {", out);
    for (size_t i = 0; i < c->nslots; ++i) {
        const Slot *s = &c->slots[i];
        if (!s->local || hidden(c, s)) continue;
        if (s->v128) fprintf(out, " %s = rc_load_v128(st + %" PRIu32 ");", s->name, s->offset);
        else fprintf(out, " %s = rc_load(st + %" PRIu32 ", %" PRIu32 ");", s->name, s->offset, s->bytes);
    }
    fputs(" } while (0)\n#define RC_OUT() do {", out);
    for (size_t i = 0; i < c->nslots; ++i) {
        const Slot *s = &c->slots[i];
        if (!s->local || !s->written || hidden(c, s)) continue;
        if (s->v128) fprintf(out, " rc_store_v128(st + %" PRIu32 ", %s);", s->offset, s->name);
        else fprintf(out, " rc_store(st + %" PRIu32 ", %s, %" PRIu32 ");", s->offset, s->name, s->bytes);
    }
    fputs(" } while (0)\n", out);
}

static void slots_declare(const Ctx *c) {
    for (size_t i = 0; i < c->nslots; ++i)
        if (c->slots[i].local) fprintf(c->out, "    %s %s;\n", c->slots[i].v128 ? "IrV128" : "uint64_t", c->slots[i].name);
    slots_macros(c);
    fputs("    RC_IN();\n", c->out);
}


static void expression(const Ctx *c, IrValue v, int top);
static void lo(const Ctx *c, IrValue v);
// A value between brackets of its own (an index): its expression where it is written where it is
// used, else its name. Never the expression of a value that has a name: what it read may have
// been stored to since.
static void inside(const Ctx *c, IrValue v) {
    if (v != IR_NONE && c->folded && c->folded[v]) expression(c, v, 1);
    else lo(c, v);
}
static void load_reading(const Ctx *c, uint32_t k);

// Whether value v of the block is, in a framed function, an address of the frame: where.
// (Of a function with a variable number of arguments that is not framed: whether it is an address
// of its caller's words on the stack, which are `stack_args`.)
static int frame_at(const Ctx *c, IrValue v, int64_t *at) {
    if (!c->reading || v == IR_NONE || ir_value_type(c->b, v) != IR_I64) return 0;
    if (!c->framed && !(c->own && c->values && rc_stack_words(c->stack, c->fi))) return 0;
    RcSp x = c->own->of[c->values->ssa.base[c->bi] + v];
    if (!c->framed && (x.kind != RC_SP_PLUS || !rc_sp_frame(c->stack, x) || x.plus < rc_stack_words(c->stack, c->fi))) return 0;
    if (!rc_sp_frame_or_weak(c->stack, x)) return 0;
    *at = x.plus;
    return 1;
}

static void frame_address(const Ctx *c, int64_t at) {
    const int64_t words = rc_stack_words(c->stack, c->fi);
    if (words && at >= words) { // an argument after the named ones
        if (at == words) fputs("stack_args", c->out);
        else fprintf(c->out, "(stack_args + %" PRId64 "ull)", at - words);
        return;
    }
    const RcObject *o = rc_frame_object(c->frames, c->fi, at);
    if (!o) o = at < 0 ? rc_frame_object(c->frames, c->fi, at - 1) : NULL; // one past its end
    if (!o) fprintf(c->out, "rc_frame(%" PRId64 ")", at);
    else if (at == o->at) fprintf(c->out, "addr(frame_%" PRId64 ")", -o->at);
    else fprintf(c->out, "(addr(frame_%" PRId64 ") + %" PRId64 ")", -o->at, at - o->at);
}

static int frame_sum(const Ctx *c, IrValue v, int64_t *at, int64_t *less, IrValue *index);
// The scalar object that an access of `bytes` at address value v is all of, or NULL.
// The name the `bytes` at the address v have, when they are all of a scalar of the frame and, in
// the reading form, a field of one of its records or an element of one of its arrays: 0 when they
// have none; else *index is IR_NONE, or the value (of the block) that counts the elements, for an
// address that is the array's with that value times the element added. frame_name() writes it.
static const RcObject *frame_named(const Ctx *c, IrValue v, unsigned bytes, IrValue *index) {
    int64_t at;
    *index = IR_NONE;
    if (!frame_at(c, v, &at)) {
        int64_t less;
        IrValue other;
        if (!frame_sum(c, v, &at, &less, &other) || less) return NULL;
        const RcObject *o = rc_frame_object(c->frames, c->fi, at);
        if (!o || o->at != at || o->element != bytes) return NULL;
        const IrOp *scaled = &c->b->ops[other];
        const IrOp *by = scaled->b != IR_NONE ? &c->b->ops[scaled->b] : NULL;
        if (bytes == 1) return *index = other, o;
        if (scaled->op == IR_SHL && by && ir_is_plain_const(by) && (UINT64_C(1) << (by->imm & 63)) == bytes && scaled->ty == IR_I64) return *index = scaled->a, o;
        return NULL;
    }
    const RcObject *o = rc_frame_object(c->frames, c->fi, at);
    if (!o) return NULL;
    if (o->scalar) return o->at == at && o->bytes == bytes ? o : NULL;
    if (!c->reading) return NULL;
    if (o->element) return (at - o->at) % o->element == 0 && bytes == o->element ? o : NULL;
    const RcCell *cell = o->record ? rc_frame_cell(c->frames, c->fi, at) : NULL;
    return cell && cell->bytes == bytes ? o : NULL;
}

// From the sum k down to the value `index` it is made of: the first value on the way that is not
// written only here (so the text names it), with the constants it holds besides taken from *less.
static IrValue index_named(const Ctx *c, IrValue k, IrValue index, int64_t *less) {
    const IrOp *op = &c->b->ops[k];
    const IrValue operands[2] = {op->a, op->b};
    for (int n = 0; n < 2; ++n) {
        IrValue v = operands[n], found;
        if (v == index) return index;
        if (v == IR_NONE || (c->b->ops[v].op != IR_ADD && c->b->ops[v].op != IR_SUB) || (found = index_named(c, v, index, less)) == IR_NONE) continue;
        if (c->folded && c->folded[v]) return found;
        for (IrValue at = v; at != found;) { // constants alone stand between the two
            const IrOp *add = &c->b->ops[at];
            int first = add->op == IR_ADD && ir_is_plain_const(&c->b->ops[add->a]);
            if (!first && !ir_is_plain_const(&c->b->ops[add->b])) return IR_NONE; // the frame's address is in it
            int64_t by = (int64_t)c->b->ops[first ? add->a : add->b].imm;
            *less += add->op == IR_ADD ? by : -by;
            at = first ? add->b : add->a;
        }
        return v;
    }
    return IR_NONE;
}

// An address of the frame with an index added (rc_frame_indexed), to be written as one sum: every
// sum it is made of is written only here. A sum with a place of the frame where nothing is, which
// the block goes on to add a constant to, is counted from the object that one is in.
static int frame_sum(const Ctx *c, IrValue v, int64_t *at, int64_t *less, IrValue *index) {
    if (!c->reading || !c->framed || v == IR_NONE || !rc_frame_indexed(c->stack, c->fi, c->bi, v, at, less, index)) return 0;
    if ((*index = index_named(c, v, *index, less)) == IR_NONE) return 0;
    for (uint32_t u = v + 1; u < c->b->nops && !rc_frame_object(c->frames, c->fi, *at); ++u) {
        const IrOp *op = &c->b->ops[u];
        if ((op->op != IR_ADD && op->op != IR_SUB) || op->a != v || op->b == IR_NONE || !ir_is_plain_const(&c->b->ops[op->b])) continue;
        int64_t by = op->op == IR_ADD ? (int64_t)c->b->ops[op->b].imm : -(int64_t)c->b->ops[op->b].imm;
        if (rc_frame_object(c->frames, c->fi, *at + by)) *at += by, *less += by;
    }
    return 1;
}

static void expression(const Ctx *c, IrValue v, int top);
static void load_reading(const Ctx *c, uint32_t k);
static void frame_name(const Ctx *c, IrValue v, unsigned bytes) {
    IrValue index;
    int64_t at = 0;
    const RcObject *o = frame_named(c, v, bytes, &index);
    if (index != IR_NONE) {
        fprintf(c->out, "frame_%" PRId64 "[", -o->at);
        inside(c, index);
        fputs("]", c->out);
        return;
    }
    frame_at(c, v, &at);
    if (o->scalar) fprintf(c->out, "frame_%" PRId64, -o->at);
    else if (o->element) fprintf(c->out, "frame_%" PRId64 "[%" PRId64 "]", -o->at, (at - o->at) / o->element);
    else fprintf(c->out, "frame_%" PRId64 ".f_%" PRId64, -o->at, at - o->at);
}

// The number in a value's name: the operation's in its block; in the reading form, where blocks
// have no braces of their own, its number in the function (tidy_reading() numbers them anew).
static uint32_t vn(const Ctx *c, IrValue v) {
    return c->reading ? c->values->ssa.base[c->bi] + v : v;
}

// In the reading form, whether the load or store k is a field of the record its address is in: the
// record's layout, the field's place, and the value of this block the place is counted from.
static int field_at(const Ctx *c, uint32_t k, uint32_t *layout, int64_t *at, IrValue *base) {
    int64_t sum = 0;
    if (!c->reading || !c->records || !rc_records_field(c->records, c->fi, c->bi, k, layout, at)) return 0;
    IrValue v = c->b->ops[k].a;
    for (;;) {
        const IrOp *op = &c->b->ops[v];
        if (op->ty != IR_I64 || (op->op != IR_ADD && op->op != IR_SUB)) break;
        if (op->op == IR_ADD && ((ir_is_plain_const(&c->b->ops[op->b]) && rc_program_address(c->stack->v->p, c->b->ops[op->b].imm)) ||
                                 (ir_is_plain_const(&c->b->ops[op->a]) && rc_program_address(c->stack->v->p, c->b->ops[op->a].imm)))) break;
        if (ir_is_plain_const(&c->b->ops[op->b])) sum += op->op == IR_ADD ? (int64_t)c->b->ops[op->b].imm : -(int64_t)c->b->ops[op->b].imm, v = op->a;
        else if (op->op == IR_ADD && ir_is_plain_const(&c->b->ops[op->a])) sum += (int64_t)c->b->ops[op->a].imm, v = op->b;
        else break;
    }
    *base = v;
    return sum == *at; // else the address the record is counted from is not a value of this block
}

// The layout of the structure the field the load or store k is of holds an address of, or UINT32_MAX.
static uint32_t field_points(const Ctx *c, uint32_t k) {
    uint32_t layout;
    int64_t at;
    IrValue base;
    const IrOp *op = &c->b->ops[k];
    if (!((op->op == IR_LOAD && op->ty == IR_I64) || (op->op == IR_STORE && op->sty == IR_I64))) return UINT32_MAX;
    if (frame_at(c, op->a, &at) || !field_at(c, k, &layout, &at, &base)) return UINT32_MAX;
    return rc_records_points(c->records, layout, at);
}

// In the reading form, the layout of the structure the value v is declared as an address of
// (`struct sN *const v7`), or UINT32_MAX: it is a number like the others.
static uint32_t pointer(const Ctx *c, IrValue v) {
    uint32_t layout;
    int64_t at;
    if (!c->records || v == IR_NONE || ir_value_type(c->b, v) != IR_I64 || (c->folded && c->folded[v]) || frame_at(c, v, &at)) return UINT32_MAX;
    switch ((IrOpcode)c->b->ops[v].op) { // what define() opens a line for and one expression closes
    case IR_GET: case IR_LOAD: case IR_ADD: case IR_SUB: break;
    default: return UINT32_MAX;
    }
    if (rc_records_pointer(c->records, c->fi, c->bi, v, &layout)) return layout;
    return UINT32_MAX;
}

static int param_narrowed(const RcStack *st, const RcTypes *types, size_t fi, uint32_t offset);
static uint32_t program_result(const Ctx *c);
static uint32_t result_of(const Ctx *c, const RcFuncStack *fs);
static int is_int(IrType ty);
static IrValue written_as(const IrBlock *b, IrValue v);

// The structure the function's parameter in the register at `offset` is declared an address of, or UINT32_MAX.
static uint32_t param_layout(const RcStack *st, const RcTypes *types, const RcRecords *records, size_t fi, uint32_t offset) {
    const RcSsa *ssa = &st->v->funcs[fi].ssa;
    const RcSlots *sl = &st->v->funcs[fi].slots;
    uint32_t layout;
    if (!records || !rc_stack_bit(st->funcs[fi].takes, offset) || param_narrowed(st, types, fi, offset)) return UINT32_MAX;
    for (size_t k = 0; k < ssa->ndefs; ++k) {
        const RcSlot *slot = &sl->slots[ssa->defs[k].slot];
        if (ssa->defs[k].kind != RC_DEF_ENTRY || slot->offset != offset || slot->bytes != 8 || slot->v128 || !slot->local) continue;
        return rc_records_value(records, fi, ssa->base[ssa->f->nblocks] + (RcValue)k, &layout) ? layout : UINT32_MAX;
    }
    return UINT32_MAX;
}

// The structure the function's result is declared an address of, or UINT32_MAX (records.h).
static uint32_t result_layout(const RcStack *st, const RcTypes *types, const RcRecords *records, size_t fi) {
    uint32_t r = rc_records_result(records, fi);
    if (r != UINT32_MAX && types && types->result != UINT32_MAX && rc_stack_bit(st->funcs[fi].gives, types->result) && rc_types_gives(types, fi).bits != 64) return UINT32_MAX;
    return r;
}

// ---- The reading form: a register's variables ---------------------------------------------------
//
// A register is as many variables as it holds unrelated things: its writers (the PUTs, and the
// definitions of ssa.h) that come together where paths meet are one variable, and so is what a
// call, a helper or a jump keeps with what was there before it. The one the function is entered
// with has the register's name (`r_rbx`), the others a number after it (`r_rbx_2`), in the order
// the text first names them. One whose writers are all addresses of the same structure is
// declared as that (`struct s71 *r_rbx_2`).

static uint32_t web_find(uint32_t *parent, uint32_t x) {
    while (parent[x] != x) x = parent[x] = parent[parent[x]];
    return x;
}

// The function's slot (values.h) of the emitter's, or UINT32_MAX.
static uint32_t value_slot(const Ctx *c, const Slot *s) {
    const RcSlots *vs = &c->values->slots;
    for (uint32_t t = 0; t < vs->n; ++t)
        if (vs->slots[t].offset == s->offset && vs->slots[t].bytes == s->bytes) return t;
    return UINT32_MAX;
}

static RcValue before_operation(const Ctx *c, uint32_t k, uint32_t t);
static int web_register(const RcSlot *s) { return s->local && s->bytes == 8 && !s->v128 && !s->flag; }

static void webs_destroy(Ctx *c) {
    free(c->web), free(c->web_layout), free(c->web_number), free(c->web_slot), free(c->web_count), free(c->web_entered), free(c->web_copy), free(c->value_put);
    c->web_entered = c->web_copy = NULL;
    c->value_put = NULL;
    c->web = c->web_layout = c->web_number = c->web_slot = c->web_count = NULL;
    c->nwebs = 0;
}

// 0, or -1 without memory (a register is then one variable).
static int webs_build(Ctx *c) {
    const RcSsa *ssa = &c->values->ssa;
    const RcSlots *vs = &c->values->slots;
    uint32_t nops = ssa->base[c->f->nblocks], n = nops + (uint32_t)ssa->ndefs;
    uint32_t *parent = malloc((n + 1) * sizeof *parent), *id = calloc(n + 1, sizeof *id), *to = malloc((vs->n + 1) * sizeof *to);
    RcValue *before = malloc((ssa->ndefs + 1) * sizeof *before);
    uint8_t *named = NULL;
    uint8_t *state = calloc(n + 1, 1); // of a root: 1 it has the entry's definition; of a web's number: 2 its writers do not agree
    c->web = calloc(n + 1, sizeof *c->web);
    c->web_count = calloc(c->nslots + 1, sizeof *c->web_count);
    int r = -1;
    if (!parent || !id || !to || !before || !state || !c->web || !c->web_count) goto done;
    for (uint32_t x = 0; x < n; ++x) parent[x] = x;
    for (uint32_t t = 0; t < vs->n; ++t) {
        to[t] = UINT32_MAX;
        for (size_t i = 0; i < c->nslots; ++i)
            if (c->slots[i].offset == vs->slots[t].offset && c->slots[i].bytes == vs->slots[t].bytes && web_register(&c->slots[i])) to[t] = (uint32_t)i;
    }
    rc_ssa_before(ssa, before);
    for (size_t k = 0; k < ssa->ndefs; ++k) {
        const RcDef *d = &ssa->defs[k];
        if (d->kind == RC_DEF_ENTRY) state[web_find(parent, nops + (uint32_t)k)] = 1;
    }
    // What comes together where paths meet is one variable only where the text names it there: a GET
    // reads it, a call is given it or the function returns it, or one that is so named is it. A
    // register that is dead where paths meet stays the variables it was.
    named = calloc(ssa->ndefs + 1, 1);
    if (!named) goto done;
    for (RcValue v = 0; v < nops; ++v)
        if (ssa->reach[v] != RC_NO_VALUE && ssa->reach[v] >= nops) named[ssa->reach[v] - nops] = 1;
    for (uint32_t i = 0; i < c->f->nblocks; ++i) { // a helper is handed it (helper_before)
        Ctx in = *c;
        in.b = c->f->blocks[i], in.bi = i;
        for (uint32_t k = 0; k < in.b->nops; ++k) {
            const IrOp *op = &in.b->ops[k];
            if ((op->op != IR_CALL && op->op != IR_CALL_IF) || !ssa->live[ssa->base[i] + k]) continue;
            for (uint32_t t = 0; t < vs->n; ++t) {
                if (to[t] == UINT32_MAX || !(rc_slot_read_by(&vs->slots[t], in.b, op) || rc_slot_written_by(&vs->slots[t], in.b, op))) continue;
                RcValue w = before_operation(&in, k, t);
                if (w != RC_NO_VALUE && w >= nops) named[w - nops] = 1;
            }
        }
    }
    size_t at = 0;
    uint32_t result = program_result(c);
    for (uint32_t i = 0; i < c->f->nblocks; ++i) {
        RcLeave leave;
        if (!rc_stack_leave(c->stack, c->fi, i, &at, &leave)) continue;
        for (uint32_t t = 0; t < vs->n; ++t) {
            RcValue w = c->own->pre[(size_t)i * vs->n + t];
            int given = vs->slots[t].offset == result || rc_stack_bit(c->own->gives, vs->slots[t].offset);
            for (size_t o = 0; !given && o < c->stack->norder; ++o) given = c->stack->order[o] == vs->slots[t].offset;
            if (given && w != RC_NO_VALUE && w >= nops) named[w - nops] = 1;
        }
    }
    for (int more = 1; more;) {
        more = 0;
        for (size_t k = 0; k < ssa->ndefs; ++k) {
            const RcDef *d = &ssa->defs[k];
            if (!named[k]) continue;
            for (uint32_t a = 0; d->kind == RC_DEF_PHI && a < d->nargs; ++a) {
                RcValue w = ssa->phi_args[d->args + a];
                if (w != RC_NO_VALUE && w >= nops && !named[w - nops]) named[w - nops] = 1, more = 1;
            }
            RcValue w = d->kind == RC_DEF_AFTER && rc_stack_carried(c->stack, c->fi, d) ? before[k] : RC_NO_VALUE;
            if (w != RC_NO_VALUE && w >= nops && !named[w - nops]) named[w - nops] = 1, more = 1;
        }
    }
    for (size_t k = 0; k < ssa->ndefs; ++k) {
        const RcDef *d = &ssa->defs[k];
        uint32_t x = web_find(parent, nops + (uint32_t)k), y = x;
        if (!named[k]) continue;
        for (uint32_t a = 0; d->kind == RC_DEF_PHI && a < d->nargs; ++a) {
            if (ssa->phi_args[d->args + a] == RC_NO_VALUE) continue;
            y = web_find(parent, ssa->phi_args[d->args + a]);
            state[x] |= state[y], parent[y] = x;
        }
        if (d->kind == RC_DEF_AFTER && before[k] != RC_NO_VALUE && rc_stack_carried(c->stack, c->fi, d)) {
            y = web_find(parent, before[k]);
            state[x] |= state[y], parent[y] = x;
        }
    }
    // The variables, in the order of their first writer.
    uint32_t nwebs = 0;
    for (uint32_t i = 0; i < c->f->nblocks; ++i)
        for (uint32_t k = 0; k < c->f->blocks[i]->nops; ++k) {
            const IrOp *op = &c->f->blocks[i]->ops[k];
            const Slot *s = op->op == IR_PUT ? slot_local(c, op) : NULL;
            uint32_t root = web_find(parent, ssa->base[i] + k);
            if (s && web_register(s) && !id[root]) id[root] = ++nwebs;
        }
    for (size_t k = 0; k < ssa->ndefs; ++k) {
        uint32_t root = web_find(parent, nops + (uint32_t)k);
        if (to[ssa->defs[k].slot] != UINT32_MAX && !id[root]) id[root] = ++nwebs;
    }
    c->web_layout = malloc((nwebs + 1) * sizeof *c->web_layout);
    c->web_number = calloc(nwebs + 1, sizeof *c->web_number);
    c->web_slot = calloc(nwebs + 1, sizeof *c->web_slot);
    c->web_entered = calloc(nwebs + 1, 1);
    if (!c->web_layout || !c->web_number || !c->web_slot || !c->web_entered) goto done;
    for (uint32_t x = 0; x < n; ++x)
        if (parent[x] == x && state[x] && id[x]) c->web_entered[id[x]] = 1;
    memset(state, 0, n + 1);
    for (uint32_t w = 0; w <= nwebs; ++w) c->web_layout[w] = UINT32_MAX;
    // A web's writers: its PUTs, and what an operation that does not keep the register leaves in it.
    for (uint32_t i = 0; i < c->f->nblocks; ++i)
        for (uint32_t k = 0; k < c->f->blocks[i]->nops; ++k) {
            const IrOp *op = &c->f->blocks[i]->ops[k];
            const Slot *s = op->op == IR_PUT ? slot_local(c, op) : NULL;
            uint32_t w = s && web_register(s) ? id[web_find(parent, ssa->base[i] + k)] : 0, layout = UINT32_MAX;
            c->web[ssa->base[i] + k] = w;
            if (!w) continue;
            c->web_slot[w] = (uint32_t)(s - c->slots);
            if (c->web_entered[w]) continue;
            // A null address is an address of any structure.
            const IrOp *from = op->a != IR_NONE ? &c->f->blocks[i]->ops[op->a] : NULL;
            if (from && ((ir_is_plain_const(from) && !from->imm) || rc_fixed(from) == RC_FIXED_ZERO)) continue;
            // A writer of which nothing is known (an address stepped along an array, one only handed on) says
            // nothing; two that are addresses of different structures leave the variable a number.
            if (!c->records || !rc_records_value(c->records, c->fi, ssa->base[i] + k, &layout)) continue;
            if (c->web_layout[w] != UINT32_MAX && c->web_layout[w] != layout) state[w] = 2;
            else c->web_layout[w] = layout;
        }
    for (size_t k = 0; k < ssa->ndefs; ++k) {
        const RcDef *d = &ssa->defs[k];
        uint32_t w = to[d->slot] == UINT32_MAX ? 0 : id[web_find(parent, nops + (uint32_t)k)], layout = UINT32_MAX;
        c->web[nops + k] = w;
        if (!w) continue;
        c->web_slot[w] = to[d->slot];
        if (c->web_entered[w] || d->kind != RC_DEF_AFTER || (before[k] != RC_NO_VALUE && rc_stack_carried(c->stack, c->fi, d))) continue;
        // What a call leaves in a register that is not its result is nothing anybody reads on purpose.
        if (vs->slots[d->slot].offset != result) continue;
        if (!c->records || !rc_records_value(c->records, c->fi, nops + (RcValue)k, &layout)) continue;
        if (c->web_layout[w] != UINT32_MAX && c->web_layout[w] != layout) state[w] = 2;
        else c->web_layout[w] = layout;
    }
    // The one a parameter is entered with is declared as the signature has it, whatever else is put in it.
    for (uint32_t w = 1; w <= nwebs; ++w) {
        if (state[w] == 2) c->web_layout[w] = UINT32_MAX;
        if (c->web_entered[w]) c->web_layout[w] = param_layout(c->stack, c->types, c->records, c->fi, c->slots[c->web_slot[w]].offset);
    }
    // One value, one name. A variable whose one writer gives it what another variable holds, when
    // that one has one writer too (or is what the function was entered with and nothing else) and
    // is declared the same, is that variable: the statement only moved the value to another
    // register, which nothing outside the function sees. The writer is not written and the
    // variable's readers name the other.
    {
        uint32_t *count = calloc(nwebs + 1, sizeof *count), *alias = calloc(nwebs + 1, sizeof *alias);
        c->web_copy = calloc(n + 1, 1);
        c->value_put = calloc(nops + 1, sizeof *c->value_put);
        if (!count || !alias || !c->web_copy || !c->value_put) {
            free(count), free(alias);
            goto done;
        }
        for (uint32_t w = 1; w <= nwebs; ++w) count[w] = c->web_entered[w];
        for (uint32_t i = 0; i < c->f->nblocks; ++i)
            for (uint32_t k = 0; k < c->f->blocks[i]->nops; ++k)
                if (c->f->blocks[i]->ops[k].op == IR_PUT && ssa->live[ssa->base[i] + k]) count[c->web[ssa->base[i] + k]]++;
        // What a call leaves is a writer for its result's register, and for any other register
        // whose value after the call is needed: a variable that may hold such a value is no copy
        // of another, whether or not reading_left() says the value (`rc_left`). What else it changes is no statement, and no
        // writer here. (What a helper leaves, inside a block, counts.)
        for (size_t k = 0; k < ssa->ndefs; ++k) {
            const RcDef *d = &ssa->defs[k];
            if (d->kind != RC_DEF_AFTER || (before[k] != RC_NO_VALUE && rc_stack_carried(c->stack, c->fi, d))) continue;
            size_t site = 0;
            RcLeave leave;
            int written = 1;
            if (d->op == c->f->blocks[d->block]->nops) {
                for (uint32_t i = 0; i < d->block; ++i) rc_stack_leave(c->stack, c->fi, i, &site, &leave);
                if (rc_stack_leave(c->stack, c->fi, d->block, &site, &leave))
                    written = ssa->live[nops + k] ||
                              vs->slots[d->slot].offset == (leave.callee != RC_NO_FUNC ? result_of(c, &c->stack->funcs[leave.callee]) : result);
            }
            count[c->web[nops + k]] += (uint32_t)written;
        }
        for (uint32_t i = 0; i < c->f->nblocks; ++i)
            for (uint32_t k = 0; k < c->f->blocks[i]->nops; ++k) {
                const IrBlock *b = c->f->blocks[i];
                IrValue a = b->ops[k].op == IR_PUT ? written_as(b, b->ops[k].a) : IR_NONE;
                const IrOp *from = a != IR_NONE ? &b->ops[a] : NULL;
                uint32_t x = c->web[ssa->base[i] + k];
                if (!from || !x || count[x] != 1 || c->web_entered[x] || !ssa->live[ssa->base[i] + k]) continue;
                if (from->op != IR_GET && from->op != IR_CONST && is_int((IrType)from->ty)) { // a value computed here: declared a number of 64 bits, as the variable is
                    uint32_t *put = &c->value_put[ssa->base[i] + a];
                    if (!*put) *put = ssa->base[i] + k + 1, c->web_copy[ssa->base[i] + k] = 2;
                    else if (c->web_copy[*put - 1] == 2 && c->web[*put - 1] != x && c->web_layout[c->web[*put - 1]] == c->web_layout[x]) alias[x] = c->web[*put - 1], c->web_copy[ssa->base[i] + k] = 1;
                    continue;
                }
                const Slot *s = from->op == IR_GET ? slot_local(c, from) : NULL;
                RcValue w = s && web_register(s) ? ssa->reach[ssa->base[i] + a] : RC_NO_VALUE;
                uint32_t y = w == RC_NO_VALUE ? 0 : c->web[w];
                if (!y || y == x || count[y] != 1 || c->web_layout[x] != c->web_layout[y]) continue;
                alias[x] = y, c->web_copy[ssa->base[i] + k] = 1;
            }
        for (uint32_t x = 0; x < n; ++x) {
            uint32_t w = c->web[x];
            for (int steps = 0; alias[w] && steps < 64; ++steps) w = alias[w];
            if (alias[w]) w = c->web[x]; // never: a variable is not a copy of itself
            c->web[x] = w;
        }
        // A value computed here and put into a variable with other writers is given to the
        // variable where it is computed, when nothing reads the variable's earlier value from there
        // to the PUT and the value's readers come before the variable is written again: fold()
        // says, which knows where each is written (3: it has not yet; 4: no).
        for (uint32_t i = 0; i < c->f->nblocks; ++i)
            for (uint32_t k = 0; k < c->f->blocks[i]->nops; ++k) {
                const IrBlock *b = c->f->blocks[i];
                IrValue a = b->ops[k].op == IR_PUT ? written_as(b, b->ops[k].a) : IR_NONE;
                const IrOp *from = a != IR_NONE ? &b->ops[a] : NULL;
                uint32_t x = c->web[ssa->base[i] + k];
                if (!from || !x || (count[x] == 1 && !c->web_entered[x]) || !ssa->live[ssa->base[i] + k] || c->web_copy[ssa->base[i] + k]) continue;
                if (from->op == IR_GET || from->op == IR_CONST || !is_int((IrType)from->ty) || c->value_put[ssa->base[i] + a]) continue;
                // Not the variable of a register the function is entered with and does not take: one
                // only written would then be read, as the value's name, and so be declared as entered.
                if (c->web_entered[x] && !rc_stack_bit(c->own->takes, c->slots[c->web_slot[x]].offset)) continue;
                c->value_put[ssa->base[i] + a] = ssa->base[i] + k + 1, c->web_copy[ssa->base[i] + k] = 3;
            }
        free(count), free(alias);
    }
    c->nwebs = nwebs;
    r = 0;
done:
    free(parent), free(id), free(to), free(before), free(state), free(named);
    if (r) webs_destroy(c);
    return r;
}

// The variable of register s that the writer w is: named after its own register, which is not s
// where the variable is one that s's was only a copy of.
static void frame_address(const Ctx *c, int64_t at);
// The variable the value w of the slot is kept in: to be given a value.
static void var_target(const Ctx *c, const Slot *s, RcValue w) {
    uint32_t web = c->web && w != RC_NO_VALUE ? c->web[w] : 0;
    fputs(web ? c->slots[c->web_slot[web]].name : s->name, c->out);
    if (c->named && (!web || c->web_entered[web])) c->named[web ? c->web_slot[web] : (size_t)(s - c->slots)] = 1;
    if (!web || c->web_entered[web]) return;
    if (!c->web_number[web]) c->web_number[web] = ++c->web_count[c->web_slot[web]] + 1;
    fprintf(c->out, "_%" PRIu32, c->web_number[web]);
}
// The value w of the slot, to be read.
static void var(const Ctx *c, const Slot *s, RcValue w) {
    // Where the frame is known whole, a value that is an address of it is written as that address,
    // whichever register holds it (one that only points into the frame has no variable at all,
    // operation(); the stack pointer has none either), also where it is read at a block's end.
    if (c->framed && c->own && w != RC_NO_VALUE && rc_sp_frame_or_weak(c->stack, c->own->of[w])) {
        frame_address(c, c->own->of[w].plus);
        return;
    }
    var_target(c, s, w);
}
static uint32_t var_layout(const Ctx *c, RcValue w) { return c->web && w != RC_NO_VALUE ? c->web_layout[c->web[w]] : UINT32_MAX; }
// The same where a number is wanted.
static void var_number(const Ctx *c, const Slot *s, RcValue w) {
    if (var_layout(c, w) != UINT32_MAX) fputs("(uint64_t)", c->out);
    var(c, s, w);
}
// The writer the GET v of the block reads, the one the block's end has in slot s, and the one
// what the block ends with leaves in it.
static RcValue read_of(const Ctx *c, IrValue v) { return c->web ? c->values->ssa.reach[c->values->ssa.base[c->bi] + v] : RC_NO_VALUE; }
static RcValue end_of(const Ctx *c, const Slot *s) {
    uint32_t t = c->web && c->own ? value_slot(c, s) : UINT32_MAX;
    return t == UINT32_MAX ? RC_NO_VALUE : c->own->pre[(size_t)c->bi * c->values->slots.n + t];
}
static RcValue after_of(const Ctx *c, const Slot *s) {
    const RcSsa *ssa = &c->values->ssa;
    uint32_t t = c->web ? value_slot(c, s) : UINT32_MAX;
    for (size_t d = 0; t != UINT32_MAX && d < ssa->ndefs; ++d)
        if (ssa->defs[d].kind == RC_DEF_AFTER && ssa->defs[d].block == c->bi && ssa->defs[d].op == c->b->nops && ssa->defs[d].slot == t)
            return ssa->base[c->f->nblocks] + (RcValue)d;
    return RC_NO_VALUE;
}

// The variables the text named, declared: before the text. The numbers of a register in a line.
static void webs_declare(const Ctx *c) {
    for (size_t i = 0; c->web && i < c->nslots; ++i) {
        int n = 0;
        for (uint32_t number = 2; number <= c->web_count[i] + 1; ++number)
            for (uint32_t w = 1; w <= c->nwebs; ++w)
                if (c->web_slot[w] == i && c->web_number[w] == number && c->web_layout[w] == UINT32_MAX)
                    fprintf(c->out, "%s%s_%" PRIu32, n++ ? ", " : "    uint64_t ", c->slots[i].name, number);
        if (n) fputs(";\n", c->out);
        for (uint32_t number = 2; number <= c->web_count[i] + 1; ++number)
            for (uint32_t w = 1; w <= c->nwebs; ++w)
                if (c->web_slot[w] == i && c->web_number[w] == number && c->web_layout[w] != UINT32_MAX)
                    fprintf(c->out, "    struct s%" PRIu32 " *%s_%" PRIu32 ";\n", c->web_layout[w], c->slots[i].name, number);
    }
}

static void lo(const Ctx *c, IrValue v);
static int field_name(const Ctx *c, uint32_t k);
static void value_name(const Ctx *c, IrValue v);

// The structure operand v is declared an address of, as a value or as the variable it only reads; or UINT32_MAX.
static uint32_t address_layout(const Ctx *c, IrValue v) {
    if (v == IR_NONE || ir_value_type(c->b, v) != IR_I64) return UINT32_MAX;
    if (c->folded && c->folded[v] && c->b->ops[v].op == IR_GET && slot_local(c, &c->b->ops[v])) return var_layout(c, read_of(c, v));
    if (c->folded && c->folded[v] && c->b->ops[v].op == IR_LOAD) return field_points(c, v); // a load written where it is read
    return pointer(c, v);
}
// The operation whose value v is written as: v itself, or what it only widens (a value of fewer
// bits is a number with the rest zero already, so widening it is no text).
static int widens(const IrBlock *b, IrValue v) {
    const IrOp *op = &b->ops[v];
    return op->op == IR_ZEXT && is_int((IrType)op->ty) && is_int((IrType)op->sty) && op->a != IR_NONE && is_int(ir_value_type(b, op->a)) &&
           ir_bits(ir_value_type(b, op->a)) <= ir_bits((IrType)op->sty);
}
static IrValue written_as(const IrBlock *b, IrValue v) {
    while (v != IR_NONE && widens(b, v)) v = b->ops[v].a;
    return v;
}

// The writer whose variable the value of operation v is declared as, or RC_NO_VALUE: the value is
// put into a register's variable that has no other writer, so the variable is the value's name
// from where the value is computed, and the PUT is not written. (Not a value written where it is
// used, not an address of the frame, and not one declared an address of another structure than the
// variable.)
static RcValue value_writer(const Ctx *c, IrValue v) {
    uint32_t put = c->web && c->value_put && v != IR_NONE ? c->value_put[c->values->ssa.base[c->bi] + v] : 0;
    int64_t at;
    if (!put || c->web_copy[put - 1] != 2 || (c->folded && c->folded[v]) || pointer(c, v) != c->web_layout[c->web[put - 1]]) return RC_NO_VALUE;
    // An address of the frame is no statement either: it is written where it is used, as the
    // address it is, so the register it is put into is given it by the PUT.
    if (frame_at(c, v, &at)) return RC_NO_VALUE;
    return put - 1;
}
// The name of the value of operation v, which is written as a statement.
static void value_name(const Ctx *c, IrValue v) {
    RcValue w = value_writer(c, v);
    if (w != RC_NO_VALUE) var(c, &c->slots[c->web_slot[c->web[w]]], w);
    else fprintf(c->out, "v%" PRIu32, vn(c, v));
}

// Operand v where an address is wanted: its own name when it is declared one.
static void address(const Ctx *c, IrValue v) {
    if (address_layout(c, v) == UINT32_MAX) lo(c, v);
    else if (c->folded && c->folded[v] && c->b->ops[v].op == IR_LOAD) field_name(c, v);
    else if (c->folded && c->folded[v]) var(c, slot_local(c, &c->b->ops[v]), read_of(c, v));
    else value_name(c, v);
}

// Operand v as an integer (the low lane of a vector), and as a vector.
static void lo(const Ctx *c, IrValue v) {
    int64_t at;
    if (v == IR_NONE) fputs("0", c->out);
    else if (frame_at(c, v, &at)) frame_address(c, at);
    else if (c->folded && c->folded[v]) expression(c, v, 0);
    else if (pointer(c, v) != UINT32_MAX) fputs("(uint64_t)", c->out), value_name(c, v);
    else if (ir_value_type(c->b, v) == IR_V128) fprintf(c->out, "v%" PRIu32 ".lo", vn(c, v));
    else value_name(c, v);
}

static void vec(const Ctx *c, IrValue v) {
    if (v == IR_NONE) {
        fputs("(IrV128){0, 0}", c->out);
    } else if (ir_value_type(c->b, v) == IR_V128) {
        fprintf(c->out, "v%" PRIu32, vn(c, v));
    } else {
        fputs("(IrV128){", c->out);
        lo(c, v);
        fputs(", 0}", c->out);
    }
}

// name(prefix operands...): `spec` says which, a letter an operand: a b c integers, A B C vectors,
// t the result's type, s the operand type, o the opcode, x 1 << aux, u aux, i the immediate.
static void call(const Ctx *c, const IrOp *op, const char *name, const char *spec) {
    fprintf(c->out, "%s(", name);
    for (const char *p = spec; *p; ++p) {
        if (p != spec) fputs(", ", c->out);
        switch (*p) {
        case 'a': lo(c, op->a); break;
        case 'b': lo(c, op->b); break;
        case 'c': lo(c, op->c); break;
        case 'A': vec(c, op->a); break;
        case 'B': vec(c, op->b); break;
        case 'C': vec(c, op->c); break;
        case 't': fputs(type_id((IrType)op->ty), c->out); break;
        case 's': fputs(type_id((IrType)op->sty), c->out); break;
        case 'o': fprintf(c->out, "IR_%s", ir_opcode_name((IrOpcode)op->op)); break;
        case 'x': fprintf(c->out, "%uu", 1u << op->aux); break;
        case 'u': fprintf(c->out, "%uu", (unsigned)op->aux); break;
        default: fprintf(c->out, "UINT64_C(0x%" PRIx64 ")", op->imm); break;
        }
    }
    fputs(")", c->out);
}

// What an operation is whatever its operand holds (rc_fixed).
static const char *fixed_text(const IrOp *op) {
    if (op->ty != IR_V128) return "0ull";
    return rc_fixed(op) == RC_FIXED_ONES ? "(IrV128){~0ull, ~0ull}" : "(IrV128){0, 0}";
}

// The expression of a pure operation, as the interpreter's pure_value computes it. 1 when it is a
// vector whatever the result's type says, 0 an integer still to be masked to the result's type.
static int pure(const Ctx *c, const IrOp *op) {
    int v128 = op->ty == IR_V128, sv128 = op->sty == IR_V128;
    if (c->values && rc_fixed(op)) { // its operand is not there
        return fputs(fixed_text(op), c->out), v128;
    }
    switch ((IrOpcode)op->op) {
    case IR_CONST: fprintf(c->out, "UINT64_C(0x%" PRIx64 ")", op->imm); return 0;
    case IR_ADD: call(c, op, "ir_op_add", "tab"); return 0;
    case IR_SUB: call(c, op, "ir_op_sub", "tab"); return 0;
    case IR_MUL: call(c, op, "ir_op_mul", "tab"); return 0;
    case IR_AND: case IR_OR: case IR_XOR: case IR_ANDN:
        if (v128) return call(c, op, "ir_op_v128_bitwise", "oAB"), 1;
        call(c, op, op->op == IR_AND ? "ir_op_and" : op->op == IR_OR ? "ir_op_or" : op->op == IR_XOR ? "ir_op_xor"
                                                                                                    : "ir_op_andn",
             "tab");
        return 0;
    case IR_SHL: call(c, op, "ir_op_shl", "tab"); return 0;
    case IR_SHR: call(c, op, "ir_op_shr", "tab"); return 0;
    case IR_SAR: call(c, op, "ir_op_sar", "tab"); return 0;
    case IR_ROL: call(c, op, "ir_op_rol", "tab"); return 0;
    case IR_ROR: call(c, op, "ir_op_ror", "tab"); return 0;
    case IR_NOT:
        if (v128) return call(c, op, "ir_op_v128_bitwise", "oAA"), 1;
        call(c, op, "ir_op_not", "ta");
        return 0;
    case IR_NEG: call(c, op, "ir_op_neg", "ta"); return 0;
    case IR_CLZ: call(c, op, "ir_op_clz", "ta"); return 0;
    case IR_CTZ: call(c, op, "ir_op_ctz", "ta"); return 0;
    case IR_POPCNT: call(c, op, "ir_op_popcnt", "ta"); return 0;
    case IR_BSWAP: call(c, op, "ir_op_bswap", "ta"); return 0;
    case IR_PARITY8: call(c, op, "ir_op_parity8", "a"); return 0;
    case IR_UMULH: call(c, op, "ir_op_umulh", "ab"); return 0;
    case IR_SMULH: call(c, op, "ir_op_smulh", "ab"); return 0;
    case IR_UDIV: call(c, op, "ir_op_udiv", "tab"); return 0;
    case IR_UREM: call(c, op, "ir_op_urem", "tab"); return 0;
    case IR_SDIV: call(c, op, "ir_op_sdiv", "tab"); return 0;
    case IR_SREM: call(c, op, "ir_op_srem", "tab"); return 0;
    case IR_UDIV2: call(c, op, "ir_op_udiv2", "abc"); return 0;
    case IR_UREM2: call(c, op, "ir_op_urem2", "abc"); return 0;
    case IR_SDIV2: call(c, op, "ir_op_sdiv2", "abc"); return 0;
    case IR_SREM2: call(c, op, "ir_op_srem2", "abc"); return 0;
    case IR_UDIV2_FAULTS: call(c, op, "ir_op_udiv2_faults", "abc"); return 0;
    case IR_SDIV2_FAULTS: call(c, op, "ir_op_sdiv2_faults", "abc"); return 0;
    case IR_EQ: case IR_NE:
        if (sv128) {
            fputs(op->op == IR_EQ ? "rc_v128_eq(" : "!rc_v128_eq(", c->out);
            vec(c, op->a);
            fputs(", ", c->out);
            vec(c, op->b);
            fputs(")", c->out);
        } else {
            call(c, op, op->op == IR_EQ ? "ir_op_eq" : "ir_op_ne", "sab");
        }
        return 0;
    case IR_LTU: call(c, op, "ir_op_ltu", "sab"); return 0;
    case IR_LTS: call(c, op, "ir_op_lts", "sab"); return 0;
    case IR_LEU: call(c, op, "ir_op_leu", "sab"); return 0;
    case IR_LES: call(c, op, "ir_op_les", "sab"); return 0;
    case IR_ADDV: call(c, op, "ir_op_addv", "sab"); return 0;
    case IR_SUBV: call(c, op, "ir_op_subv", "sab"); return 0;
    case IR_SELECT:
        lo(c, op->a);
        fputs(" ? ", c->out);
        vec(c, op->b);
        fputs(" : ", c->out);
        vec(c, op->c);
        return 1;
    case IR_ZEXT:
        if (sv128) return fputs("(IrV128){0, 0}", c->out), 1; // not well formed (ir_check); as the interpreter has it
        fputs("(IrV128){", c->out);
        call(c, op, "ir_op_zext", "sa");
        fputs(", 0}", c->out);
        return 1;
    case IR_SEXT: call(c, op, "ir_op_sext", "sta"); return 0;
    case IR_TRUNC: call(c, op, "ir_op_trunc", "ta"); return 0;
    case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
    case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
    case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        return call(c, op, "ir_op_vlanes", "oxAB"), 1;
    case IR_VEXTMUL: return call(c, op, "ir_op_vextmul", "uAB"), 1;
    case IR_VSPLAT: return call(c, op, "ir_op_vsplat", "xa"), 1;
    case IR_VSHLI: case IR_VSHRI: case IR_VSARI: return call(c, op, "ir_op_vshift", "oxAb"), 1;
    case IR_VSHLV: case IR_VSHRV: case IR_VSARV: return call(c, op, "ir_op_vshiftv", "oxAB"), 1;
    case IR_VPACKSS: case IR_VPACKUS: return call(c, op, "ir_op_vpack", "oxAB"), 1;
    case IR_VPMADDWD: return call(c, op, "ir_op_vpmaddwd", "AB"), 1;
    case IR_VPSADBW: return call(c, op, "ir_op_vpsadbw", "AB"), 1;
    case IR_VBSHL: case IR_VBSHR: return call(c, op, "ir_op_vbshift", "oAi"), 1;
    case IR_VSHUF32: return call(c, op, "ir_op_vshuf32", "Ai"), 1;
    case IR_VUNPCKL: case IR_VUNPCKH: return call(c, op, "ir_op_vunpack", "oxAB"), 1;
    case IR_VSWIZZLE: return call(c, op, "ir_op_vswizzle", "AB"), 1;
    case IR_VMOVMSK8: call(c, op, "ir_op_vmovmsk8", "A"); return 0;
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: call(c, op, "ir_op_farith", "otab"); return 0;
    case IR_FSQRT: call(c, op, "ir_op_fsqrt", "ta"); return 0;
    case IR_FEQ: case IR_FLT: case IR_FLE: call(c, op, "ir_op_fcmp", "osab"); return 0;
    case IR_FTOSI: call(c, op, "ir_op_ftosi", "tsa"); return 0;
    case IR_SITOF: call(c, op, "ir_op_sitof", "tsa"); return 0;
    case IR_FCVT: call(c, op, "ir_op_fcvt", "ta"); return 0;
    default: fputs("0", c->out); return 0;
    }
}

// ---- Expressions --------------------------------------------------------------------------------
//
// At RC_LEVEL_EXPRESSIONS a value is written where it is used, not as a statement of its own, when
// that computes the same: a constant; an integer computed from other values without memory or a
// helper, used once; a read of a register variable used once, when between the read and the
// statement it ends up in (through the values it is folded into) nothing writes that variable: no
// PUT of it, nothing that reads the variables back from the state. A value is an integer of its
// type, in 64 bits (as every statement leaves it), so an expression is a uint64_t: u8, u16 and u32
// narrow it.

static int is_int(IrType ty) { return ty == IR_I8 || ty == IR_I16 || ty == IR_I32 || ty == IR_I64; }

// Whether C has the operation as an operator on uint64_t (narrowed to the type).
static int native(const IrBlock *b, const IrOp *op) {
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    switch ((IrOpcode)op->op) {
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_AND: case IR_OR: case IR_XOR: case IR_NOT: case IR_NEG:
    case IR_TRUNC: return is_int(ty);
    case IR_SHL: case IR_SHR:
        return is_int(ty) && op->b != IR_NONE && b->ops[op->b].op == IR_CONST && b->ops[op->b].imm < (uint64_t)ir_bits(ty);
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LEU:
    case IR_ZEXT: return is_int(sty) && is_int(ty);
    default: return 0;
    }
}

static const char *narrow(IrType ty) { return ty == IR_I8 ? "u8" : ty == IR_I16 ? "u16" : ty == IR_I32 ? "u32" : ""; }

// Operand v narrowed to ty when its own type is wider.
static void narrowed(const Ctx *c, IrValue v, IrType ty) {
    if (v != IR_NONE && is_int(ir_value_type(c->b, v)) && ir_bits(ir_value_type(c->b, v)) <= ir_bits(ty)) {
        lo(c, v);
        return;
    }
    fprintf(c->out, "%s(", narrow(ty));
    lo(c, v);
    fputs(")", c->out);
}

// The value of operation v as an expression; `top`: it is all of a statement's right side or a
// condition, and needs no brackets.
// The operand (0 or 1) of the OR or XOR k of the block that gives the result no bit anybody
// wants, or -1: an AND with a constant none of whose bits is wanted of the result. A write of part
// of a register is such an operation (`sete al`: what rax held, without its low byte, and the new
// byte); where only the part written is read after, what the register held is not read at all,
// which is also what stack.h says of it (the same wants, bits.h). The reading form writes the
// other operand alone.
static int idle_operand(const Ctx *c, uint32_t k) {
    const IrOp *op = &c->b->ops[k];
    if (!c->want || (op->op != IR_OR && op->op != IR_XOR) || !is_int((IrType)op->ty)) return -1;
    uint64_t wanted = c->want[c->values->ssa.base[c->bi] + k];
    const IrValue operands[2] = {op->a, op->b};
    for (int n = 0; n < 2; ++n) {
        if (operands[n] == IR_NONE || operands[n] >= k || operands[1 - n] == IR_NONE) continue;
        const IrOp *x = &c->b->ops[operands[n]];
        if (x->op != IR_AND || x->a == IR_NONE || x->b == IR_NONE) continue;
        const IrOp *m = ir_is_plain_const(&c->b->ops[x->b]) ? &c->b->ops[x->b] : ir_is_plain_const(&c->b->ops[x->a]) ? &c->b->ops[x->a] : NULL;
        if (m && !(m->imm & wanted)) return n;
    }
    return -1;
}

static int native(const IrBlock *b, const IrOp *op);
// How many bits the C type of the text of operand v has. Every value is a uint64_t but a load
// written where it is read, which is an object of the size of the access: C computes with an int,
// or with a uint32_t, where every operand is one.
static int text_bits(const Ctx *c, IrValue v) {
    int64_t at;
    v = written_as(c->b, v);
    if (v == IR_NONE || !c->folded || !c->folded[v] || frame_at(c, v, &at)) return 64;
    const IrOp *op = &c->b->ops[v];
    IrType ty = (IrType)op->ty;
    if (op->op == IR_LOAD) return is_int(ty) ? ir_bits(ty) : 64;
    if (ty != IR_I64 || !native(c->b, op) || rc_fixed(op)) return 64; // u8, u16, u32 and (uint64_t) say so
    int idle = idle_operand(c, v);
    if (idle >= 0) return text_bits(c, idle ? op->a : op->b);
    if (op->op == IR_SHR) return text_bits(c, op->a);
    if (op->op != IR_AND && op->op != IR_OR && op->op != IR_XOR) return 64; // see widened()
    int a = text_bits(c, op->a), b = text_bits(c, op->b);
    return a > b ? a : b;
}
// Whether an operation of type ty whose result has bits its operands do not have (a sum, a shift
// to the left) must be given its first operand as a uint64_t: the text of none is one, and C's own
// arithmetic would lose bits of the result, or overflow an int.
static int widened(const Ctx *c, const IrOp *op) {
    IrOpcode o = (IrOpcode)op->op;
    if (o != IR_ADD && o != IR_SUB && o != IR_MUL && o != IR_SHL && o != IR_NOT && o != IR_NEG) return 0;
    int a = text_bits(c, op->a), b = o == IR_NOT || o == IR_NEG || o == IR_SHL ? 0 : text_bits(c, op->b);
    if (a == 64 || b == 64) return 0;
    if (op->ty == IR_I64) return 1;
    if (a == 32 || b == 32) return 0; // a uint32_t's arithmetic, whose bits are all wanted
    return (o == IR_MUL ? a + b : o == IR_SHL ? a + (int)c->b->ops[op->b].imm : 0) > 31;
}

// The operands of operation k that the reading form writes.
static void operands_written(const Ctx *c, uint32_t k, IrValue operands[3]) {
    const IrOp *op = &c->b->ops[k];
    operands[0] = op->a, operands[1] = op->b, operands[2] = op->c;
    int idle = idle_operand(c, k);
    if (idle >= 0) operands[idle] = IR_NONE;
}

static void expression(const Ctx *c, IrValue v, int top) {
    const IrOp *op = &c->b->ops[v];
    FILE *out = c->out;
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    int64_t at;
    if (frame_at(c, v, &at)) {
        frame_address(c, at);
        return;
    }
    int64_t less;
    IrValue index;
    if (frame_sum(c, v, &at, &less, &index)) {
        fputs(top ? "" : "(", out);
        frame_address(c, at);
        fputs(" + ", out);
        lo(c, index);
        if (less) fprintf(out, " %c %" PRId64 "ull", less > 0 ? '-' : '+', less > 0 ? less : -less);
        fputs(top ? "" : ")", out);
        return;
    }
    if (op->op == IR_LOAD) { // the reading form, where fold() lets a load be written where it is used
        load_reading(c, v);
        return;
    }
    if (op->op == IR_CONST && is_int(ty)) {
        uint64_t x = op->imm & ir_mask(ty);
        fprintf(out, x < 10 ? "%" PRIu64 "ull" : "0x%" PRIx64 "ull", x);
        return;
    }
    if (op->op == IR_GET && slot_local(c, op) && ty != IR_V128) {
        var_number(c, slot_local(c, op), read_of(c, v));
        return;
    }
    if (op->op == IR_GET && c->reading && is_int(ty)) {
        fprintf(out, "rc_load(st + %" PRIu64 ", %u)", op->imm, ir_type_bytes(ty));
        return;
    }
    if (op->op == IR_ANDN && c->reading && is_int(ty)) {
        fputs(top ? "" : "(", out);
        lo(c, op->b);
        fputs(" & ~", out);
        lo(c, op->a);
        fputs(top ? "" : ")", out);
        return;
    }
    if (rc_fixed(op)) {
        fputs(fixed_text(op), out);
        return;
    }
    if (!native(c->b, op)) {
        if (ty == IR_V128) {
            fputs("rc_as_v128(", out);
            (void)pure(c, op);
            fputs(")", out);
        } else {
            fputs(top ? "rc_as_u64(" : "(rc_as_u64(", out);
            (void)pure(c, op);
            fprintf(out, top ? ") & ir_mask(%s)" : ") & ir_mask(%s))", type_id(ty == IR_VOID ? IR_I64 : ty));
        }
        return;
    }
    const char *sign = NULL;
    switch ((IrOpcode)op->op) {
    case IR_ADD: sign = "+"; break;
    case IR_SUB: sign = "-"; break;
    case IR_MUL: sign = "*"; break;
    case IR_AND: sign = "&"; break;
    case IR_OR: sign = "|"; break;
    case IR_XOR: sign = "^"; break;
    case IR_SHL: sign = "<<"; break;
    case IR_SHR: sign = ">>"; break;
    case IR_EQ: sign = "=="; break;
    case IR_NE: sign = "!="; break;
    case IR_LTU: sign = "<"; break;
    case IR_LEU: sign = "<="; break;
    default: break;
    }
    if (idle_operand(c, v) >= 0) { // the other operand alone
        IrValue other = idle_operand(c, v) ? op->a : op->b;
        if (ty == IR_I64) expression(c, other, top);
        else narrowed(c, other, ty);
        return;
    }
    switch ((IrOpcode)op->op) {
    case IR_ZEXT: narrowed(c, op->a, sty); return;
    case IR_TRUNC: narrowed(c, op->a, ty); return;
    case IR_EQ: case IR_NE: case IR_LTU: case IR_LEU:
        // An int in C: a uint64_t where it is an operand.
        fputs(top ? "" : "(uint64_t)(", out);
        if (sty == IR_I64 && address_layout(c, op->a) != UINT32_MAX &&
            (address_layout(c, op->b) == address_layout(c, op->a) || (op->b != IR_NONE && ir_is_plain_const(&c->b->ops[op->b]) && !c->b->ops[op->b].imm))) {
            // Two addresses of one structure, or an address and none: compared as they are.
            address(c, op->a);
            fprintf(out, " %s ", sign);
            if (address_layout(c, op->b) != UINT32_MAX) address(c, op->b);
            else fputs("0", out);
        } else {
            narrowed(c, op->a, sty);
            fprintf(out, " %s ", sign);
            narrowed(c, op->b, sty);
        }
        fputs(top ? "" : ")", out);
        return;
    case IR_SHR: // the operand's bits of the type, then the shift
        fputs(top ? "" : "(", out);
        narrowed(c, op->a, ty);
        fprintf(out, " >> %" PRIu64, c->b->ops[op->b].imm);
        fputs(top ? "" : ")", out);
        return;
    case IR_SHL:
        fprintf(out, "%s%s%s", narrow(ty), top && ty == IR_I64 ? "" : "(", widened(c, op) ? "(uint64_t)" : "");
        lo(c, op->a);
        fprintf(out, " << %" PRIu64 "%s", c->b->ops[op->b].imm, top && ty == IR_I64 ? "" : ")");
        return;
    case IR_NOT: case IR_NEG:
        fprintf(out, "%s(%s%s", narrow(ty), op->op == IR_NOT ? "~" : "-", widened(c, op) ? "(uint64_t)" : "");
        lo(c, op->a);
        fputs(")", out);
        return;
    default:
        if (op->op == IR_ADD && ty == IR_I64 && op->b != IR_NONE && ir_is_plain_const(&c->b->ops[op->b]) && address_layout(c, op->a) != UINT32_MAX &&
            rc_records_declares(c->records, address_layout(c, op->a), (int64_t)c->b->ops[op->b].imm)) {
            // The address of a field of the structure.
            fputs("(uint64_t)&", out);
            address(c, op->a);
            fprintf(out, "->f_%" PRIx64, c->b->ops[op->b].imm);
            return;
        }
        fprintf(out, "%s%s%s", narrow(ty), top && ty == IR_I64 ? "" : "(", widened(c, op) ? "(uint64_t)" : "");
        lo(c, op->a);
        fprintf(out, " %s ", sign);
        lo(c, op->b);
        fputs(top && ty == IR_I64 ? "" : ")", out);
        return;
    }
}

// Which operations of the block are written where they are used: folded[k]. `uses`, `user` and
// `root` are room for the block's operations and one more.
static void fold(const Ctx *c, uint8_t *folded, uint32_t *uses, uint32_t *user, uint32_t *root) {
    const IrBlock *b = c->b;
    const uint8_t *live = c->values->ssa.live + c->values->ssa.base[c->bi];
    uint32_t n = b->nops;
    memset(folded, 0, n);
    memset(uses, 0, n * sizeof *uses);
    memset(user, 0, n * sizeof *user); // of an operation: the last statement one of its users is written in
    for (uint32_t k = 0; k < n; ++k) {
        IrValue operands[3];
        operands_written(c, k, operands);
        for (int i = 0; live[k] && i < 3; ++i)
            if (operands[i] != IR_NONE && operands[i] < k) uses[operands[i]]++;
    }
    // The terminator is the statement at n.
    if (b->term.kind == IR_TERM_BRANCH && b->term.cond != IR_NONE) uses[b->term.cond]++, user[b->term.cond] = n;
    if (b->term.kind == IR_TERM_JUMP_IND && b->term.target != IR_NONE) uses[b->term.target]++, user[b->term.target] = n;
    root[n] = n;
    for (uint32_t k = n; k-- > 0;) { // users before what they use
        const IrOp *op = &b->ops[k];
        IrType ty = (IrType)op->ty;
        root[k] = k;
        if (k + 1 < n && live[k + 1]) { // the roots of everything after k are known
            IrValue operands[3 + 4];
            operands_written(c, k + 1, operands);
            // To be read, an access is written from what its address is made of (a field of the
            // address it is added to, an element at an index): those are read where the access
            // is written, whether or not the sum has a name of its own.
            const IrOp *access = &b->ops[k + 1];
            int more = 3;
            if (c->reading && (access->op == IR_LOAD || access->op == IR_STORE) && access->a != IR_NONE && b->ops[access->a].op == IR_ADD) {
                const IrOp *sum = &b->ops[access->a];
                const IrValue parts[2] = {sum->a, sum->b};
                for (int i = 0; i < 2; ++i) {
                    if (parts[i] == IR_NONE) continue;
                    operands[more++] = parts[i];
                    if (b->ops[parts[i]].op == IR_SHL && b->ops[parts[i]].a != IR_NONE) operands[more++] = b->ops[parts[i]].a;
                }
            }
            for (int i = 0; i < more; ++i)
                if (operands[i] != IR_NONE && operands[i] <= k && user[operands[i]] < root[k + 1]) user[operands[i]] = root[k + 1];
        }
        if (!live[k] || !is_int(ty) || !uses[k]) continue;
        if (op->op == IR_CONST) {
            folded[k] = 1;
            continue;
        }
        // A register read more than once is the register's variable wherever it is read, as one
        // read once is: which operation fetched it is nothing anybody sees. (Not where the value is
        // declared an address of another structure than the variable: there the value's own name
        // says so once.)
        int register_read = op->op == IR_GET && slot_local(c, op) && (pointer(c, k) == UINT32_MAX || pointer(c, k) == var_layout(c, read_of(c, k)));
        // A widening that is no text is its operand wherever it is read, which then has its readers.
        int renamed = widens(b, k);
        if (uses[k] != 1 && !register_read && !renamed) continue;
        uint32_t r = user[k];
        if (op->op == IR_GET) {
            const Slot *slot = slot_local(c, op);
            int moves = slot != NULL || c->reading; // to be read, also a word of the state (what everybody shares)
            for (uint32_t j = k + 1; moves && j < r; ++j) {
                const IrOp *o = &b->ops[j];
                if (!live[j]) continue;
                if (o->op == IR_CALL || o->op == IR_CALL_IF || o->op == IR_LOAD_STATE || o->op == IR_STORE_STATE) moves = 0;
                // A write of the register stops the read, but where the text gives what is written
                // another name than what was read (another variable of the register: Ctx.web).
                if (o->op == IR_PUT && !slot) {
                    if (!slot_local(c, o) && o->imm < op->imm + ir_type_bytes(ty) && op->imm < o->imm + ir_type_bytes((IrType)o->sty)) moves = 0;
                } else if (o->op == IR_PUT && slot_local(c, o) == slot) {
                    RcValue base = c->values->ssa.base[c->bi], was = c->values->ssa.reach[base + k];
                    if (!(c->reading && c->web && was != RC_NO_VALUE && c->web[was] != c->web[base + j])) moves = 0;
                }
            }
            if (!moves) continue;
        } else if (op->op == IR_LOAD && c->reading) {
            // To be read, a load read once is written where it is read when nothing between may
            // write what it reads: no store, no helper. (The code that runs keeps it a statement:
            // it may fail.)
            int moves = !(b->term.kind == IR_TERM_JUMP_IND && b->term.target == k);
            for (uint32_t j = k + 1; moves && j < r; ++j) {
                const IrOp *o = &b->ops[j];
                if (!live[j]) continue;
                moves = o->op != IR_STORE && o->op != IR_ATOMIC_RMW && o->op != IR_CMPXCHG && o->op != IR_CALL && o->op != IR_CALL_IF &&
                        o->op != IR_LOAD_STATE && o->op != IR_STORE_STATE;
            }
            if (!moves) continue;
        } else {
            switch ((IrOpcode)op->op) { // what reads or writes more than its operands stays a statement
            case IR_PUT: case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_LOAD_STATE:
            case IR_STORE_STATE: case IR_CALL: case IR_CALL_IF: case IR_EXIT_IF: case IR_NOP: continue;
            default: break;
            }
            const IrValue operands[3] = {op->a, op->b, op->c};
            int vector = op->sty == IR_V128;
            for (int i = 0; i < 3; ++i) vector |= operands[i] != IR_NONE && ir_value_type(b, operands[i]) == IR_V128;
            if (vector) continue;
            if (renamed && uses[k] > 1) uses[op->a] += uses[k] - 1;
        }
        folded[k] = 1;
        root[k] = r;
    }
    // The values to be given to a variable with other writers where they are computed (webs_build).
    // Operation a's value into the variable of the PUT k: the text then writes the variable at a
    // and reads it wherever the value is read, which is the same when no read of the variable's
    // earlier value is written after a, nothing between a and k may read or write the register
    // otherwise (a helper), and the variable is not written again before the last statement that
    // reads the value.
    const uint32_t *web = c->web ? c->web : c->names;
    for (uint32_t k = 0; web && c->web_copy && k < n; ++k) {
        uint8_t *state = &c->web_copy[c->values->ssa.base[c->bi] + k];
        if (*state != 3) continue;
        const IrOp *put = &b->ops[k];
        IrValue a = written_as(b, put->a);
        const Slot *slot = slot_local(c, put);
        uint32_t x = web[c->values->ssa.base[c->bi] + k];
        int ok = slot && a != IR_NONE && a < k && live[a] && !(c->unread && c->unread[c->values->ssa.base[c->bi] + k]);
        for (uint32_t j = 0; ok && j < n; ++j) {
            const IrOp *o = &b->ops[j];
            if (!live[j] || j == k) continue;
            int state_op = o->op == IR_CALL || o->op == IR_CALL_IF || o->op == IR_LOAD_STATE || o->op == IR_STORE_STATE;
            if (o->op == IR_GET && slot_local(c, o) == slot && j < k) { // a read of the earlier value: written at or before a
                RcValue w = c->values->ssa.reach[c->values->ssa.base[c->bi] + j];
                if (w != RC_NO_VALUE && web[w] == x && (folded[j] ? root[j] : j) > a) ok = 0;
            }
            if (j > a && j < k && (state_op || (o->op == IR_PUT && slot_local(c, o) == slot))) ok = 0;
            if (j > k && j <= user[a] && (state_op || (o->op == IR_PUT && slot_local(c, o) == slot))) ok = 0;
        }
        *state = ok ? 2 : 4;
    }
}

// `v<k> = ` for an operation with a result; the caller writes the expression and `;`.
static void define(const Ctx *c, uint32_t k) {
    uint32_t layout = pointer(c, k);
    if (layout != UINT32_MAX) { // tidy_reading() closes the bracket where the statement ends
        const IrOp *op = &c->b->ops[k];
        int same = (op->op == IR_GET && slot_local(c, op) && var_layout(c, read_of(c, k)) == layout) || (op->op == IR_LOAD && field_points(c, k) == layout);
        if (value_writer(c, k) != RC_NO_VALUE) fputs("    ", c->out), value_name(c, k), fputs(" = ", c->out);
        else fprintf(c->out, "    struct s%" PRIu32 " *const v%" PRIu32 " = ", layout, vn(c, k));
        if (!same) fprintf(c->out, "S%" PRIu32 "(", layout);
        return;
    }
    if (value_writer(c, k) != RC_NO_VALUE) {
        fputs("    ", c->out), value_name(c, k), fputs(" = ", c->out);
        return;
    }
    fprintf(c->out, "    const %s v%" PRIu32 " = ", c->b->ops[k].ty == IR_V128 ? "IrV128" : "uint64_t", vn(c, k));
}

static void operation(const Ctx *c, uint32_t k);

// ---- The flags ----------------------------------------------------------------------------------
//
// At RC_LEVEL_FLAGS a block does not compute the flags it ends with where nothing may read them
// before they are set again (arch/ir/ir_flags.h, whose plan of the function's blocks this follows):
// the block hands on which function of which values they are, in the function's variables fl (a
// recipe; 0: the flag variables hold the flags) and fl0, fl1 (its leaves). They are computed where
// the guest's state is needed whole: where the function leaves, and before whatever reads the
// state on its own.
//
// Where a block is, the flags are one of three things, known when the C is written:
//   - as the block was entered with them (the block is entered pending and has not set one yet):
//     fl says; rc_flags_ENTRY computes a recipe into the state;
//   - the block's own, deferred: its operations marked IR_FLAGS_ONLY and its PUTs marked
//     IR_FLAGS_PUT are not written in line, and are written where they are needed (flags_write);
//   - in the flag variables.
// A block is entered at the function's switch with fl 0: an indirect jump sets the flags first.

static int flags_deferred(const Ctx *c, uint32_t i) {
    return c->fb && c->fb->recipe && (c->fb->mark[i] & (IR_FLAGS_PUT | IR_FLAGS_ONLY)) != 0;
}

static int flags_from_entry(const Ctx *c, uint32_t i) { return c->fb && c->fb->pending_in && i <= c->fb->first_write; }

// Whether the block's recipe gives the flags as they are at operation i: every deferred PUT is
// behind, and the state holds what the recipe reads there, which is known of the block's end.
static int flags_whole(const Ctx *c, uint32_t i) {
    const IrFlagsBlock *fb = c->fb;
    if (!fb || !fb->recipe || flags_from_entry(c, i)) return 0;
    if (fb->held && i < c->b->nops) return 0;
    for (uint32_t k = i; k < c->b->nops; ++k)
        if (fb->mark[k] & IR_FLAGS_PUT) return 0;
    return 1;
}

// The flags the block has set and deferred before operation i, into the flag variables.
static void flags_write(const Ctx *c, uint32_t i, FILE *out) {
    const IrFlagsBlock *fb = c->fb;
    if (!fb || !fb->recipe || flags_from_entry(c, i)) return;
    uint32_t last = i < c->b->nops ? i : c->b->nops;
    while (last > 0 && !(fb->mark[last - 1] & IR_FLAGS_PUT)) --last;
    Ctx in = *c;
    in.out = out;
    in.fb = NULL; // written whatever their marks
    for (uint32_t k = 0; k < last; ++k)
        if (fb->mark[k] & (IR_FLAGS_ONLY | IR_FLAGS_PUT)) operation(&in, k);
}

// The statements that write the flags as they are at the operation being written, where the block
// has made them by then; else "".
static const char *flags_here(const Ctx *c) {
    if (!c->plan || flags_from_entry(c, c->at)) return "";
    Prelude *p = c->pre;
    if (p->b == c->b && p->at == c->at) return p->text;
    char *text = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&text, &size);
    if (!out) return "#error out of memory\n";
    fputs("\n", out);
    flags_write(c, c->at, out);
    fputs("    ", out);
    if (fclose(out)) return "#error out of memory\n";
    free(p->text);
    p->text = text;
    p->b = c->b;
    p->at = c->at;
    return text;
}

// The state made whole at the operation being written, by a function that goes on.
static void state_out(const Ctx *c) {
    if (!c->slots) return;
    if (c->whole) {
        fputs("RC_FRAME_OUT(); RC_OUT(); ", c->out);
        return;
    }
    fprintf(c->out, "%sRC_OUT(); ", flags_here(c));
    if (c->plan && flags_from_entry(c, c->at)) fprintf(c->out, "if (fl) rc_flags_%" PRIx64 "(st, fl, fl0, fl1); ", c->f->entry);
}

// What a leave at the operation being written starts with, inside its braces. It then says how it
// leaves and goes to `leave`, which makes the state whole, once for the function (leave_here).
static void leave_out(const Ctx *c) {
    if (!c->slots || c->whole || !c->plan || flags_from_entry(c, c->at)) return;
    fprintf(c->out, "%sfl = 0; ", flags_here(c));
}

// The end of the function: where it is left from everywhere. `leave_frame`: the state is another's
// already (a callee's), and only the cells held in variables are still to be written.
static void leave_here(const Ctx *c) {
    fputs("leave:\n", c->out);
    if (c->slots) fputs("    RC_OUT();\n", c->out);
    if (c->slots && c->plan && !c->whole) fprintf(c->out, "    if (fl) rc_flags_%" PRIx64 "(st, fl, fl0, fl1);\n", c->f->entry);
    if (c->whole) fputs("leave_frame:\n    RC_FRAME_OUT();\n", c->out);
    fputs("    return;\n", c->out);
}

// Before an operation that reads or writes the state on its own, and after it.
static void barrier_before(const Ctx *c) {
    if (c->reading) return; // helper_before
    if (!c->slots) return;
    fputs("    { ", c->out);
    state_out(c);
    fputs(c->plan && flags_from_entry(c, c->at) ? "fl = 0; }\n" : "}\n", c->out);
}

static void barrier_after(const Ctx *c) {
    if (c->slots && !c->reading) fputs("    RC_IN();\n", c->out);
}

// The function that computes a recipe's flags into the state (where the registers are by then).
static void flags_function(const Ctx *c) {
    FILE *out = c->out;
    const IrFlagsPlan *plan = c->plan;
    fprintf(out, "static inline void rc_flags_%" PRIx64 "(unsigned char *st, unsigned fl, uint64_t fl0, uint64_t fl1) {\n"
                 "    (void)st, (void)fl0, (void)fl1;\n    switch (fl) {\n", c->f->entry);
    for (uint32_t r = 0; r < plan->recipes; ++r) {
        Ctx in = *c;
        in.b = c->f->blocks[plan->recipe_block[r]];
        in.slots = NULL; // the state itself
        in.nslots = 0;
        in.plan = NULL;
        in.fb = NULL;
        const IrFlagsBlock *at = &plan->blocks[plan->recipe_block[r]];
        fprintf(out, "    case %" PRIu32 ": {\n", r + 1);
        for (uint32_t k = 0; k < at->leaves; ++k)
            fprintf(out, "    const uint64_t v%" PRIu32 " = fl%" PRIu32 " & ir_mask(%s);\n", at->leaf[k], k,
                    type_id(ir_value_type(in.b, at->leaf[k])));
        for (uint32_t k = 0; k < at->held; ++k)
            fprintf(out, "    const uint64_t v%" PRIu32 " = rc_load(st + %" PRIu32 ", %u);\n", at->held_value[k], at->held_at[k],
                    ir_type_bytes(ir_value_type(in.b, at->held_value[k])));
        for (uint32_t i = 0; i < in.b->nops; ++i)
            if (at->mark[i] & (IR_FLAGS_RECIPE | IR_FLAGS_PUT)) operation(&in, i);
        fputs("    return;\n    }\n", out);
    }
    fputs("    default: return;\n    }\n}\n\n", out);
}

// The block goes on at operation i to the function's block at pc: the flags as that block takes them.
static void flags_edge(const Ctx *c, uint32_t i, uint64_t pc) {
    if (!c->plan) return;
    size_t to = 0;
    while (c->f->blocks[to]->pc != pc) to++;
    int pending = c->plan->blocks[to].pending_in;
    if (flags_from_entry(c, i)) return; // what entering pending means: the next block is entered so too
    if (pending && flags_whole(c, i)) {
        fprintf(c->out, "fl = %" PRIu32 "; ", c->fb->recipe);
        for (uint32_t k = 0; k < c->fb->leaves && k < 2; ++k) {
            fprintf(c->out, "fl%" PRIu32 " = ", k);
            lo(c, c->fb->leaf[k]);
            fputs("; ", c->out);
        }
        return;
    }
    fputs("\n", c->out);
    flags_write(c, i, c->out);
    fputs(pending ? "    fl = 0; " : "    ", c->out);
}

// RC_LEVEL_VALUES: what a leave says when the flags are not kept right for it (values.h): a failed
// access or a trap (`fault`), the block's call, a return. Other leaves show the flags.
typedef enum { LEAVE_FAULT, LEAVE_CALL, LEAVE_RETURN, LEAVE_OTHER } LeaveKind;

static const char *stale(const Ctx *c, LeaveKind kind) {
    const RcFuncValues *v = c->values;
    int shown = 1;
    if (!v) return "";
    if (kind == LEAVE_FAULT) shown = 0; // the level's premise (emit_c.h): whoever handles it does not read them
    if (kind == LEAVE_RETURN) shown = v->return_shows;
    for (size_t i = 0; kind == LEAVE_CALL && i < c->f->ncalls; ++i)
        if (c->f->calls[i].block == c->bi) shown = v->call_shows[i];
    return shown ? "" : "env->flags_unspecified = 1; ";
}

// The guest goes on at pc: inside the function, or it leaves (with the jump's hint).
// RC_LEVEL_STRUCTURE: the jump from the block being written to the function's block at pc, as the
// structure has it; `end`: from the block's end (from inside it, going on is not the block's end).
static int tidy_reading(const char *text, FILE *out);
static void body(Ctx *c, uint8_t *folded, uint32_t *room);
static void statements(Ctx *c, uint8_t *folded, uint32_t *room);

static void jump(const Ctx *c, uint64_t pc, int end) {
    RcGo how = rc_structure_go(c->structure, c->bi, rc_func_block_index(c->f, pc), c->reading);
    if (how == RC_GO_ON && end) return;
    if (how == RC_GO_NEVER) { // after a call that does not return
        fputs("rc_never();", c->out);
        return;
    }
    if (how == RC_GO_COPY) { // the block at pc, here
        Ctx d = *c;
        d.bi = rc_func_block_index(c->f, pc);
        d.b = c->f->blocks[d.bi];
        d.fb = c->plan ? &c->plan->blocks[d.bi] : NULL;
        fputs("\n", c->out);
        if (c->structure->copied[d.bi] == 2) { // and from here on to where it goes
            statements(&d, c->spare, c->spare_room);
            int again = c->structure->copied[rc_func_block_index(c->f, d.b->term.pc)] != 0; // its values have the same names
            fputs(again ? "    { " : "    ", c->out);
            jump(c, d.b->term.pc, end);
            if (again) fputs("}\n    ", c->out);
            return;
        }
        body(&d, c->spare, c->spare_room);
        fputs("    ", c->out);
        return;
    }
    if (how == RC_GO_CONTINUE) fputs("continue; ", c->out);
    else if (how == RC_GO_BREAK) fputs("break; ", c->out);
    else fprintf(c->out, "goto L_%" PRIx64 "; ", pc);
}

// The reading form. The variable of the function for the register at `offset`, or NULL.
static const Slot *slot_at(const Ctx *c, uint32_t offset) {
    for (size_t i = 0; i < c->nslots; ++i)
        if (c->slots[i].local && c->slots[i].offset == offset && (c->slots[i].bytes == 8 || c->slots[i].v128)) return &c->slots[i];
    return NULL;
}

static const char *register_name(const Ctx *c, uint32_t offset) {
    const char *name = c->f->guest->slot_name ? c->f->guest->slot_name(offset) : NULL;
    return name ? name : "state";
}

// The first register of `bits` at or after `from`, as its offset in the state, or UINT32_MAX.
static uint32_t next_register(const Ctx *c, const uint64_t *bits, uint32_t from) {
    for (uint32_t o = from; o / 8 < c->stack->words * 64; o += 8)
        if (rc_stack_bit(bits, o)) return o;
    return UINT32_MAX;
}

// What the function's result is: the first register it gives, or UINT32_MAX.
static uint32_t result_of(const Ctx *c, const RcFuncStack *fs) { return next_register(c, fs->gives, 0); }

// Whether the register at `offset` is a vector's: some function of the program holds it as one.
static int vector_at(const RcStack *st, uint32_t offset) {
    for (size_t i = 0; i < st->v->p->nfuncs; ++i) {
        const RcSlots *sl = &st->v->funcs[i].slots;
        for (size_t k = 0; k < sl->n; ++k)
            if (sl->slots[k].offset == offset && sl->slots[k].local) return sl->slots[k].v128;
    }
    return 0;
}

// `uint64_t f_1234(uint64_t r_rdi, IrV128 r_xmm0)`: function fi's, with the names its body uses.
// Whether the function assigns the register at `offset`: a parameter narrower than the register
// is then a name of its own, and the register a variable that starts as it.
static int assigned(const RcStack *st, size_t fi, uint32_t offset) {
    const RcFunc *f = st->v->p->funcs[fi];
    const RcSlots *sl = &st->v->funcs[fi].slots;
    for (size_t i = 0; i < f->nblocks; ++i)
        for (uint32_t k = 0; k < f->blocks[i]->nops; ++k) {
            const IrOp *op = &f->blocks[i]->ops[k];
            const RcSlot *to = op->op == IR_PUT ? rc_slots_of(sl, op) : NULL;
            if (to && to->offset <= offset && offset < to->offset + to->bytes) return 1;
        }
    return 0;
}

static int param_narrowed(const RcStack *st, const RcTypes *types, size_t fi, uint32_t offset) {
    return types && !vector_at(st, offset) && rc_types_takes(types, fi, offset).bits != 64 && !rc_types_takes(types, fi, offset).address && assigned(st, fi, offset);
}

// The slot a parameter at state offset o is a variable in: its name, or NULL.
static const char *param_name(const RcSlots *sl, uint32_t o) {
    for (size_t k = 0; k < sl->n; ++k)
        if (sl->slots[k].local && sl->slots[k].offset == o && (sl->slots[k].bytes == 8 || sl->slots[k].v128)) return sl->slots[k].name;
    return NULL;
}

// The function's head. The arguments after the named ones of a function with a variable number of
// them (stack.h) are C's `...`; `last` (or NULL), of 64 bytes, gets the name of the parameter
// before them, empty when there is none.
static void signature(FILE *out, const RcStack *st, const RcTypes *types, const RcRecords *records, size_t fi, char *last) {
    const RcProgram *p = st->v->p;
    const RcFuncStack *fs = &st->funcs[fi];
    const RcSlots *sl = &st->v->funcs[fi].slots;
    uint32_t r = UINT32_MAX;
    for (uint32_t o = 0; o / 8 < st->words * 64 && r == UINT32_MAX; o += 8)
        if (rc_stack_bit(fs->gives, o)) r = o;
    uint32_t gives = result_layout(st, types, records, fi);
    if (gives != UINT32_MAX) fprintf(out, "struct s%" PRIu32 " *f_%" PRIx64 "(", gives, p->funcs[fi]->entry);
    else
        fprintf(out, "%s f_%" PRIx64 "(", r == UINT32_MAX ? "void" : vector_at(st, r) ? "IrV128" : types && r == types->result ? rc_type_name(rc_types_gives(types, fi)) : "uint64_t", p->funcs[fi]->entry);
    int n = 0;
    char before[64] = "";
    // C wants the parameter before `...` to be of a type that is passed as it is declared: the
    // last register parameter of such a function is written whole, when no word of the stack follows.
    uint32_t whole = UINT32_MAX;
    for (size_t at = 0; fs->rest && !fs->nrest_vectors && !fs->stack_takes && !rc_stack_words(st, fi) && at < st->norder; ++at)
        if (rc_stack_bit(fs->takes, st->order[at]) && !rc_stack_rest(st, fi, st->order[at]) && !vector_at(st, st->order[at])) whole = st->order[at];
    for (size_t at = 0; at < st->norder; ++at) {
        uint32_t o = st->order[at];
        if (!rc_stack_bit(fs->takes, o) || rc_stack_rest(st, fi, o)) continue;
        const char *name = param_name(sl, o);
        const char *reg = p->guest->slot_name ? p->guest->slot_name(o) : NULL;
        const char *ty = vector_at(st, o) ? "IrV128" : types && o != whole ? rc_type_name(rc_types_takes(types, fi, o)) : "uint64_t";
        uint32_t layout = name ? param_layout(st, types, records, fi, o) : UINT32_MAX;
        if (layout != UINT32_MAX) fprintf(out, "%sstruct s%" PRIu32 " *%s", n++ ? ", " : "", layout, name), snprintf(before, sizeof before, "%s", name);
        else if (name && param_narrowed(st, types, fi, o))
            fprintf(out, "%s%s a_%s", n++ ? ", " : "", ty, reg ? reg : name), snprintf(before, sizeof before, "a_%s", reg ? reg : name);
        else
            fprintf(out, "%s%s %s%s", n++ ? ", " : "", ty, name ? "" : "p_", name ? name : reg ? reg : "state"),
                snprintf(before, sizeof before, "%s%s", name ? "" : "p_", name ? name : reg ? reg : "state");
    }
    for (unsigned k = 0; k < 64; ++k)
        if (fs->stack_takes >> k & 1) fprintf(out, "%suint64_t stack_%u", n++ ? ", " : "", 8 * k), snprintf(before, sizeof before, "stack_%u", 8 * k);
    if (rc_stack_words(st, fi)) fprintf(out, "%suint64_t stack_args", n++ ? ", " : ""), snprintf(before, sizeof before, "stack_args");
    if (fs->nrest_vectors) fprintf(out, "%sint vectors", n++ ? ", " : ""), snprintf(before, sizeof before, "vectors");
    if (fs->rest) fputs(", ...", out); // it has a named parameter (stack.h)
    if (last) snprintf(last, 64, "%s", before);
    fputs(n ? ")" : "void)", out);
}

// The k-th function that function fi calls or jumps to directly, or RC_NO_FUNC when there are fewer.
static uint32_t run_callee(const RcProgram *p, size_t fi, size_t k) {
    const RcFunc *f = p->funcs[fi];
    if (k < f->ncalls) return rc_program_func(p, f->calls[k].target);
    k -= f->ncalls;
    return k < p->jumps_of[fi + 1] - p->jumps_of[fi] ? p->jumps[p->jumps_of[fi] + k].callee : RC_NO_FUNC;
}
static size_t run_callees(const RcProgram *p, size_t fi) { return p->funcs[fi]->ncalls + (p->jumps_of[fi + 1] - p->jumps_of[fi]); }

void rc_emit_c_reading_run(FILE *out, const RcStack *st, const RcTypes *types, const RcRecords *records, const uint8_t *written,
                           const char *reading) {
    const RcProgram *p = st->v->p;
    uint32_t sp = p->guest->stack_offsets[0];
    fprintf(out, "// Written by the recompiler (runtime/recompiler/emit_c.c): each function of the reading form\n"
                 "// called from a state, to run it by itself.\n#include \"%s\"\n\n", reading);
    for (size_t fi = 0; fi < p->nfuncs; ++fi) {
        const RcFuncStack *fs = &st->funcs[fi];
        const RcSlots *sl = &st->v->funcs[fi].slots;
        if (!(written[fi] & 1)) continue;
        uint32_t r = UINT32_MAX;
        for (uint32_t o = 0; o / 8 < st->words * 64 && r == UINT32_MAX; o += 8)
            if (rc_stack_bit(fs->gives, o)) r = o;
        fprintf(out, "__attribute__((no_instrument_function)) static void rc_run_%" PRIx64 "(const unsigned char *s, unsigned char *r) {\n    (void)s, (void)r;\n    ", p->funcs[fi]->entry);
        if (r != UINT32_MAX) fputs(vector_at(st, r) ? "IrV128 v = " : "uint64_t v = (uint64_t)(uintptr_t)", out);
        fprintf(out, "f_%" PRIx64 "(", p->funcs[fi]->entry);
        int n = 0;
        for (size_t at = 0; at < st->norder; ++at) {
            uint32_t o = st->order[at];
            if (!rc_stack_bit(fs->takes, o) || rc_stack_rest(st, fi, o)) continue;
            uint32_t layout = param_name(sl, o) ? param_layout(st, types, records, fi, o) : UINT32_MAX;
            fputs(n++ ? ", " : "", out);
            if (vector_at(st, o)) fprintf(out, "rc_run_v128(s, %" PRIu32 ")", o);
            else if (layout != UINT32_MAX) fprintf(out, "(struct s%" PRIu32 " *)(uintptr_t)rc_run_u64(s, %" PRIu32 ")", layout, o);
            else fprintf(out, "(%s)rc_run_u64(s, %" PRIu32 ")", types ? rc_type_name(rc_types_takes(types, fi, o)) : "uint64_t", o);
        }
        for (unsigned k = 0; k < 64; ++k) // the words above where it returns to
            if (fs->stack_takes >> k & 1)
                fprintf(out, "%smem64(rc_run_u64(s, %" PRIu32 ") + %" PRId64 ")", n++ ? ", " : "", sp, fs->returns.plus + 8 * (int64_t)k);
        if (rc_stack_words(st, fi)) fprintf(out, "%src_run_u64(s, %" PRIu32 ") + %" PRId64 , n++ ? ", " : "", sp, rc_stack_words(st, fi));
        if (fs->nrest_vectors) fprintf(out, "%s%u", n++ ? ", " : "", fs->nrest_vectors);
        for (size_t k = 0; k < fs->nrest_vectors; ++k) fprintf(out, ", rc_double(rc_run_v128(s, %" PRIu32 "))", fs->rest_vectors[k]);
        for (size_t at = 0; fs->rest && at < st->passing; ++at) // every register an argument after the named ones may be in
            if (rc_stack_bit(fs->rest, st->order[at])) fprintf(out, "%src_run_u64(s, %" PRIu32 ")", n++ ? ", " : "", st->order[at]);
        fputs(");\n", out);
        if (r != UINT32_MAX) fputs("    __builtin_memcpy(r, &v, sizeof v);\n", out);
        fputs("}\n", out);
    }
    // Which run by themselves: the model has the function leave only by returning, its calls are
    // direct ones of functions of the program, and its text names nothing a call would have to
    // bring back. Called by another (`inner`) it also reads nothing as it was entered: only the
    // first function run has the state it was entered with.
    uint8_t *own = calloc(p->nfuncs + 1, 1), *inner = calloc(p->nfuncs + 1, 1);
    for (size_t fi = 0; own && inner && fi < p->nfuncs; ++fi) {
        const RcFunc *f = p->funcs[fi];
        int ok = (written[fi] & 1) && !(written[fi] & (RC_NAMES_LEFT | RC_NAMES_MACHINE)) && !f->open && !f->truncated &&
                 st->funcs[fi].returns.kind == RC_SP_PLUS;
        for (uint32_t j = p->jumps_of[fi]; j < p->jumps_of[fi + 1]; ++j) ok &= !p->jumps[j].seen;
        for (size_t i = 0; i < f->nblocks; ++i) ok &= f->blocks[i]->term.kind != IR_TERM_SYSCALL && f->blocks[i]->term.kind != IR_TERM_TRAP;
        for (size_t k = 0; k < f->ncalls; ++k) ok &= !f->calls[k].indirect && rc_program_func(p, f->calls[k].target) != RC_NO_FUNC;
        own[fi] = (uint8_t)ok;
        inner[fi] = (uint8_t)(ok && !(written[fi] & RC_NAMES_ENTRY));
    }
    for (int changed = 1; own && inner && changed;) {
        changed = 0;
        for (size_t fi = 0; fi < p->nfuncs; ++fi)
            for (size_t k = 0; inner[fi] && k < run_callees(p, fi); ++k)
                if (!inner[run_callee(p, fi, k)]) inner[fi] = 0, changed = 1;
    }
    uint32_t vectors[8];
    size_t nvectors = rc_stack_vectors(st, vectors);
    fputs("\nconst RcReadingRun rc_reading_run[] = {\n", out);
    size_t count = 0;
    for (size_t fi = 0; fi < p->nfuncs; ++fi) {
        const RcFunc *f = p->funcs[fi];
        const RcFuncStack *fs = &st->funcs[fi];
        if (!(written[fi] & 1)) continue;
        uint32_t r = UINT32_MAX;
        for (uint32_t o = 0; o / 8 < st->words * 64 && r == UINT32_MAX; o += 8)
            if (rc_stack_bit(fs->gives, o)) r = o;
        RcType ty = types && r != UINT32_MAX && r == types->result ? rc_types_gives(types, fi) : (RcType){64, 0, 0};
        unsigned bytes = r == UINT32_MAX ? 0 : vector_at(st, r) ? 16 : result_layout(st, types, records, fi) != UINT32_MAX || ty.address || !ty.bits ? 8 : ty.bits / 8u;
        int alone = own && inner && own[fi];
        for (size_t k = 0; alone && k < run_callees(p, fi); ++k) alone = inner[run_callee(p, fi, k)];
        uint32_t passing = 0, vectors_taken = 0, others = fs->stack_takes != 0;
        for (size_t at = 0; at < st->norder; ++at)
            if (rc_stack_bit(fs->takes, st->order[at])) {
                if (at < st->passing && at < 32) passing |= UINT32_C(1) << at;
                else {
                    size_t k = 0;
                    while (k < nvectors && vectors[k] != st->order[at]) ++k;
                    if (k < nvectors) vectors_taken |= UINT32_C(1) << k;
                    else others = 1;
                }
            }
        fprintf(out, "    {UINT64_C(0x%" PRIx64 "), rc_run_%" PRIx64 ", %" PRIu32 "u, %u, %d, 0x%" PRIx32 ", 0x%" PRIx32 ", %" PRIu32 ", 0x%" PRIx64 "},", f->entry, f->entry, r, bytes,
                alone ? run_callees(p, fi) ? 2 : 1 : 0, passing, vectors_taken, others, fs->stack_takes);
        // Why not, the first that holds.
        const char *why = NULL;
        uint64_t callee = 0;
        int syscalls = 0, by_address = 0, outside = 0;
        for (size_t i = 0; i < f->nblocks; ++i) syscalls |= f->blocks[i]->term.kind == IR_TERM_SYSCALL || f->blocks[i]->term.kind == IR_TERM_TRAP;
        for (uint32_t j = p->jumps_of[fi]; j < p->jumps_of[fi + 1]; ++j) by_address |= p->jumps[j].seen;
        for (size_t k = 0; k < f->ncalls; ++k) by_address |= f->calls[k].indirect, outside |= !f->calls[k].indirect && rc_program_func(p, f->calls[k].target) == RC_NO_FUNC;
        if (alone) why = NULL;
        else if (syscalls) why = "a system call or a trap";
        else if (fs->returns.kind != RC_SP_PLUS) why = "it does not return";
        else if (f->open || f->truncated) why = "it jumps out";
        else if (by_address) why = "a call or jump by address";
        else if (outside) why = "a call of what is no function of the program";
        else if (written[fi] & RC_NAMES_MACHINE) why = "its text names the machine";
        else if (written[fi] & RC_NAMES_LEFT) why = "what a call left in a register";
        else
            for (size_t k = 0; own && inner && !why && k < run_callees(p, fi); ++k) {
                uint32_t to = run_callee(p, fi, k);
                if (inner[to]) continue;
                callee = p->funcs[to]->entry;
                why = !own[to] ? "a callee that does not run by itself:" : (written[to] & RC_NAMES_ENTRY) ? "a callee that reads a register as entered:" : "a callee whose callees do not:";
            }
        if (why && callee) fprintf(out, " // not: %s %" PRIx64, why, callee);
        else if (why) fprintf(out, " // not: %s", why);
        fputs("\n", out);
        count++;
    }
    free(own), free(inner);
    if (!count) fputs("    {0, 0, 0, 0, 0, 0, 0, 0, 0},\n", out);
    fputs("};\n", out);
    // Where in a state the registers arguments are passed in are, in their order.
    fputs("const uint32_t rc_reading_passing[] = {", out);
    for (size_t i = 0; i < st->passing; ++i) fprintf(out, "%s%" PRIu32, i ? ", " : "", st->order[i]);
    fprintf(out, "%s};\n", st->passing ? "" : "0");
    fputs("const uint32_t rc_reading_vectors[] = {", out); // and those vectors are passed in
    for (size_t i = 0; i < nvectors; ++i) fprintf(out, "%s%" PRIu32, i ? ", " : "", vectors[i]);
    fprintf(out, "%s};\nconst char *const rc_reading_vector_names[] = {", nvectors ? "" : "0");
    for (size_t i = 0; i < nvectors; ++i) fprintf(out, "%s\"%s\"", i ? ", " : "", p->guest->slot_name ? p->guest->slot_name(vectors[i]) : "");
    fprintf(out, "%s};\n", nvectors ? "" : "0");
    // The registers no function of the program writes (the thread's own address, for one): whatever
    // runs of the program, they are what they were when the first function was entered.
    size_t nall = 0, ncalls = 0, call_cap = 0;
    for (size_t fi = 0; fi < p->nfuncs; ++fi) nall += st->v->funcs[fi].slots.n;
    RcSlot *all = calloc(nall + 1, sizeof *all);
    struct { const IrBlock *b; const IrOp *op; } *calls = NULL;
    int failed = !all;
    nall = 0;
    for (size_t fi = 0; !failed && fi < p->nfuncs; ++fi) {
        const RcSlots *sl = &st->v->funcs[fi].slots;
        for (size_t t = 0; t < sl->n; ++t) {
            size_t k = 0;
            while (k < nall && (all[k].offset != sl->slots[t].offset || all[k].bytes != sl->slots[t].bytes)) k++;
            if (k == nall) all[nall] = sl->slots[t], all[nall++].local = 0; // local: written by somebody
        }
    }
    for (size_t fi = 0; !failed && fi < p->nfuncs; ++fi)
        for (size_t bi = 0; !failed && bi < p->funcs[fi]->nblocks; ++bi) {
            const IrBlock *b = p->funcs[fi]->blocks[bi];
            for (uint32_t k = 0; k < b->nops; ++k) {
                const IrOp *op = &b->ops[k];
                if (op->op == IR_PUT) {
                    uint32_t from = (uint32_t)op->imm, to = from + ir_type_bytes((IrType)op->sty);
                    for (size_t t = 0; t < nall; ++t) all[t].local |= all[t].offset < to && from < all[t].offset + all[t].bytes;
                } else if (op->op == IR_CALL || op->op == IR_CALL_IF || op->op == IR_LOAD_STATE) {
                    if (ncalls == call_cap) {
                        call_cap = call_cap ? 2 * call_cap : 256;
                        void *grown = realloc(calls, call_cap * sizeof *calls);
                        if (!grown) { failed = 1; break; }
                        calls = grown;
                    }
                    calls[ncalls].b = b, calls[ncalls++].op = op;
                }
            }
        }
    for (size_t t = 0; !failed && t < nall; ++t)
        for (size_t k = 0; !all[t].local && k < ncalls; ++k) all[t].local = rc_slot_written_by(&all[t], calls[k].b, calls[k].op) != 0;
    fputs("const uint32_t rc_reading_unwritten[] = {", out);
    size_t unwritten = 0;
    for (size_t t = 0; !failed && t < nall; ++t)
        if (!all[t].local) fprintf(out, "%s%" PRIu32, unwritten++ ? ", " : "", all[t].offset);
    fprintf(out,
            "%s};\nconst RcReadingProgram rc_reading_program = {rc_reading_run, %zu, rc_reading_passing, %zu, rc_reading_vectors, rc_reading_vector_names, %zu, "
            "rc_reading_unwritten, %zu};\n",
            unwritten ? "" : "0", count, st->passing, nvectors, unwritten);
    free(all), free(calls);
}

// ---- The reading form: helpers as functions ------------------------------------------------------

// Whether the call of a helper is a function of vector registers (RcHelperText): what the helper
// says the call touches is the two registers, whole, and what everybody shares; the same of the
// call on the other registers, so that nothing the operation has of its own is among them.
enum { TEXT_READS_INTO = 1, TEXT_READS_FROM = 2, TEXT_WRITES = 4 };
static int text_touches(const IrHelper *h, uint64_t a, uint64_t b, uint64_t c, uint32_t into, uint32_t from, unsigned *touches) {
    IrHelperTouch t;
    if (!h->touch || !h->touch(a, b, c, &t)) return 0;
    *touches = 0;
    for (int writes = 0; writes < 2; ++writes)
        for (const uint64_t *span = writes ? t.writes : t.reads; *span; ++span) {
            uint32_t at = ir_state_span_offset(*span);
            if (ir_state_span_bytes(*span) < 8) continue; // no register: a word everybody shares (RcSlot.shared), which stays in the state
            if (ir_state_span_bytes(*span) != 16 || (at != into && (writes || at != from))) return 0;
            if (writes) *touches |= TEXT_WRITES;
            else *touches |= (at == into ? TEXT_READS_INTO : 0) | (at == from ? TEXT_READS_FROM : 0);
        }
    return 1;
}
static int helper_as_text(int (*of)(const IrHelper *, uint64_t, uint64_t, uint64_t, RcHelperText *), const IrBlock *b, const IrOp *op,
                          RcHelperText *t, unsigned *touches) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    const IrValue operands[3] = {op->a, op->b, op->c};
    uint64_t args[3] = {0, 0, 0};
    unsigned here;
    if (!of || op->op != IR_CALL || !h || !h->name) return 0;
    for (int i = 0; i < 3; ++i) {
        if (operands[i] == IR_NONE) continue;
        if (!ir_is_plain_const(&b->ops[operands[i]])) return 0;
        args[i] = b->ops[operands[i]].imm;
    }
    return of(h, args[0], args[1], args[2], t) && text_touches(h, args[0], args[1], args[2], t->into, t->from, &here) &&
           text_touches(h, t->a, t->b, t->c, t->at_into, t->at_from, touches) &&
           !(here & ~*touches & TEXT_WRITES) && !(*touches & ~here & TEXT_WRITES);
}

// Their definitions, once each, for the text's top.
static int helper_functions(RcEmitC *e, const RcProgram *p) {
    char(*names)[sizeof((RcHelperText *)0)->name] = NULL;
    size_t n = 0, cap = 0;
    for (size_t fi = 0; e->helper_text && fi < p->nfuncs; ++fi)
        for (size_t i = 0; i < p->funcs[fi]->nblocks; ++i) {
            const IrBlock *b = p->funcs[fi]->blocks[i];
            for (uint32_t k = 0; k < b->nops; ++k) {
                RcHelperText t;
                unsigned touches;
                if (b->ops[k].op != IR_CALL || !helper_as_text(e->helper_text, b, &b->ops[k], &t, &touches)) continue;
                size_t j = 0;
                while (j < n && strcmp(names[j], t.name)) j++;
                if (j < n) continue;
                if (n == cap) {
                    cap = cap ? 2 * cap : 32;
                    void *more = realloc(names, cap * sizeof *names);
                    if (!more) return free(names), -1;
                    names = more;
                }
                memcpy(names[n++], t.name, sizeof t.name);
                int into = (touches & TEXT_READS_INTO) != 0, from = (touches & TEXT_READS_FROM) != 0, gives = (touches & TEXT_WRITES) != 0;
                fprintf(e->out, "static inline %s %s(%s%s%s) {\n", gives ? "IrV128" : "uint64_t", t.name, into ? "IrV128 into" : "", into && from ? ", " : "",
                        from ? "IrV128 from" : into ? "" : "void");
                if (!into) fputs("    IrV128 into = {0, 0};\n", e->out);
                fprintf(e->out, "    %src_helper_of(\"%s\", 0x%" PRIx64 "ull, 0x%" PRIx64 "ull, 0x%" PRIx64 "ull, %" PRIu32 ", &into, %" PRIu32 ", %s);\n",
                        gives ? "(void)" : "return ", ((const IrHelper *)(uintptr_t)b->ops[k].imm)->name, t.a, t.b, t.c, t.at_into, t.at_from,
                        from ? "from" : "(IrV128){0, 0}");
                fputs(gives ? "    return into;\n}\n" : "}\n", e->out);
            }
        }
    if (n) fputs("\n", e->out);
    free(names);
    return 0;
}

void rc_emit_c_reading_begin(RcEmitC *e, const RcStack *stack, const RcTypes *types, const RcRecords *records, const RcGlobals *globals) {
    e->reading = 1;
    e->types = types;
    e->records = records;
    e->globals = globals;
    fputs("#include \"recompiler/reading.h\"\n\n", e->out);
    // The structures are declared once it is known which the text names (rc_emit_c_end).
    FILE *text = open_memstream(&e->text, &e->text_size);
    if (text) e->held = e->out, e->out = text;
    else if (records) rc_records_declare(records, NULL, e->out);
    if (globals) rc_globals_declare(globals, e->out);
    if (helper_functions(e, stack->v->p)) e->failed = 1;
    for (size_t i = 0; i < stack->v->p->nfuncs; ++i) {
        signature(e->out, stack, e->types, e->records, i, NULL);
        fputs(";\n", e->out);
    }
    fputs("\n", e->out);
}

static uint32_t result_of(const Ctx *c, const RcFuncStack *fs);
// What a jump out of the function's result is, when it has one.
static const char *reading_out(const Ctx *c) {
    if (result_of(c, c->own) == UINT32_MAX) return "";
    return result_layout(c->stack, c->types, c->records, c->fi) != UINT32_MAX ? "return (void *)" : "return ";
}
static int reading_vector(const Ctx *c) { return result_of(c, c->own) != UINT32_MAX && vector_at(c->stack, result_of(c, c->own)); }

// ---- The reading form: arguments on the stack, and calls by address -----------------------------

static int usable(const Ctx *c, const RcCell *cell);
static const RcCell *variable(const Ctx *c, unsigned n);

// Where the function does not know its frame at the end of the block, its stack pointer is a
// variable, and the arguments it hands callee `to` on the stack are in memory above where that
// variable is: the slot of the variable they are read through, or NULL.
static int callee_starts(const Ctx *c, int64_t *at);
static const Slot *stack_through(const Ctx *c, const RcFuncStack *to) {
    int64_t at;
    if ((!to->stack_takes || to->returns.kind != RC_SP_PLUS) && !rc_stack_words(c->stack, (size_t)(to - c->stack->funcs))) return NULL;
    if (!c->own || callee_starts(c, &at)) return NULL;
    const Slot *s = slot_at(c, c->f->guest->stack_offsets[0]);
    return s && s->local && !hidden(c, s) ? s : NULL;
}

// Whether the frame's place `at` is the function's own argument n on the stack (stack.h's stack_takes).
static int own_argument(const Ctx *c, int64_t at, unsigned *n) {
    if (!c->framed || c->own->returns.kind != RC_SP_PLUS || at < c->own->returns.plus || (at - c->own->returns.plus) % 8) return 0;
    *n = (unsigned)((at - c->own->returns.plus) / 8);
    return *n < 64 && (c->own->stack_takes >> *n & 1);
}

// The held local variable that is the 8 bytes at `at`, or -1.
static int local_word(const Ctx *c, int64_t at) {
    const RcCell *cell;
    for (unsigned n = 0; c->whole && (cell = variable(c, n)) != NULL; ++n)
        if (cell->at == at) return cell->kind == RC_CELL_LOCAL && cell->bytes == 8 && usable(c, cell) ? (int)n : -1;
    return -1;
}

// The 8 bytes of the frame at `at`, as the reading form names them.
// Whether the `bytes` at the address a are arguments of the function's on the stack, whole from
// the start of argument *n on: those of more than 8 bytes (a long double, a vector) are several.
static int own_arguments(const Ctx *c, IrValue a, uint32_t bytes, unsigned *n) {
    int64_t at;
    unsigned m;
    if (!c->reading || !frame_at(c, a, &at) || !own_argument(c, at, n)) return 0;
    for (uint32_t o = 8; o < bytes; o += 8)
        if (!own_argument(c, at + o, &m)) return 0;
    return 1;
}
// Argument n's first `bytes` bytes become the value written next, which has no more than those.
static void own_argument_to(const Ctx *c, unsigned n, uint32_t bytes) {
    fprintf(c->out, "    stack_%u = ", 8 * n);
    if (bytes < 8) fprintf(c->out, "(stack_%u & ~0x%" PRIx64 "ull) | ", 8 * n, (UINT64_C(1) << 8 * bytes) - 1);
}
static void frame_word(const Ctx *c, int64_t at) {
    unsigned n;
    const RcObject *o = rc_frame_object(c->frames, c->fi, at);
    if (own_argument(c, at, &n)) fprintf(c->out, "stack_%u", 8 * n);
    else if (local_word(c, at) >= 0) fprintf(c->out, "local_%d", local_word(c, at));
    else if (o && o->scalar && o->at == at && o->bytes == 8) fprintf(c->out, "frame_%" PRId64, -o->at);
    else fputs("mem64(", c->out), frame_address(c, at), fputs(")", c->out);
}

// Where the callee of the call or jump that ends the block starts, in the frame; 0 when not known.
static int callee_starts(const Ctx *c, int64_t *at) {
    if (!c->framed || !rc_sp_frame_or_weak(c->stack, c->own->end[c->bi])) return 0;
    *at = c->own->end[c->bi].plus;
    return 1;
}

// A call by address. Nothing says what the callee takes or gives; the reading form reads it by what
// the program's own functions do. The result is the first register some function gives. The
// arguments are the registers functions take, in the order of stack.h, for as long as each holds
// something this function put there for the call: what it computed, or what it was itself given,
// and not what an earlier call left. A reading, and no more: nothing else rests on it.

// How many of the registers that hold a callee's arguments after its named ones (stack.h: `rest`)
// a call or jump at the end of block bi passes: in the order arguments are passed in, for as long
// as each holds something this function put there for the call (rc_stack_fresh, as for a call by
// address: the callee keeps them all and nothing says how many it reads). Those on the stack are
// not counted.
static size_t vectors_passed(const Ctx *c, uint32_t bi, const RcFuncStack *callee);
static size_t rest_passed(const Ctx *c, uint32_t bi, const RcFuncStack *callee) {
    const RcSlots *vs = &c->values->slots;
    size_t n = 0;
    for (size_t at = 0; callee->rest && at < c->stack->passing; ++at) {
        uint32_t o = c->stack->order[at];
        if (!rc_stack_bit(callee->rest, o)) continue;
        size_t vq = 0;
        while (vq < vs->n && vs->slots[vq].offset != o) vq++;
        if (!slot_at(c, o) && rc_stack_rest(c->stack, c->fi, o)) { // as entered (reading_head: `p_`)
            n++;
            continue;
        }
        if (!slot_at(c, o) || vq == vs->n) break;
        RcValue w = c->own->pre[(size_t)bi * vs->n + vq];
        RcSp x = w == RC_NO_VALUE ? (RcSp){RC_SP_NOT, 0, 0} : c->own->of[w]; // one of the function's own after its named ones
        if (!rc_stack_fresh(c->stack, c->fi, w) && !(rc_stack_rest(c->stack, c->fi, o) && x.kind == RC_SP_PLUS && x.base == o && !x.plus)) break;
        n++;
    }
    return n;
}

static uint32_t program_result(const Ctx *c) {
    const RcStack *st = c->stack;
    for (uint32_t o = 0; o / 8 < st->words * 64; o += 8)
        for (size_t fi = 0; fi < st->v->p->nfuncs; ++fi)
            if (rc_stack_bit(st->funcs[fi].gives, o)) return o;
    return UINT32_MAX;
}

// `x = ` for the register a call's result is left in. 1 when it opened a bracket for the call to close.
// `gives`: the structure the callee's result is declared an address of, or UINT32_MAX.
static int call_into(const Ctx *c, const Slot *into, uint32_t gives) {
    RcValue w = after_of(c, into);
    var_target(c, into, w);
    fputs(" = ", c->out);
    if (var_layout(c, w) == gives) return 0;
    if (var_layout(c, w) == UINT32_MAX) fputs("(uint64_t)", c->out);
    else fprintf(c->out, "S%" PRIu32 "(", var_layout(c, w));
    return var_layout(c, w) != UINT32_MAX;
}

// The register of the function's result when the function never names it: a function it called
// left it there. To be read it is a variable all the same, `r_<register>`, given by each call that
// gives it; UINT32_MAX when the result is none or has a slot.
static uint32_t unnamed_result(const Ctx *c) {
    uint32_t r = result_of(c, c->own);
    return r == UINT32_MAX || slot_at(c, r) || vector_at(c->stack, r) ? UINT32_MAX : r;
}

// Whether that variable is read, at a return, on a way from the entry on which no call gave it.
static int unnamed_from_entry(const Ctx *c, uint32_t r) {
    const RcFunc *f = c->f;
    const RcProgram *p = c->stack->v->p;
    uint8_t *seen = calloc(f->nblocks ? f->nblocks : 1, 1);
    uint32_t *work = malloc((f->nblocks ? f->nblocks : 1) * sizeof *work);
    uint32_t entry = rc_func_block_index(f, f->entry);
    size_t n = 0;
    int reached = !seen || !work;
    for (uint32_t i = 0; !reached && i < f->nblocks; ++i)
        if (f->blocks[i]->term.kind == IR_TERM_JUMP_IND && f->blocks[i]->term.hint == IR_HINT_RETURN) seen[i] = 1, work[n++] = i;
    while (!reached && n) {
        uint32_t at = work[--n];
        if (at == entry) reached = 1;
        for (size_t e = 0; e < f->nedges; ++e) {
            const RcEdge *x = &f->edges[e];
            if (x->to != at || seen[x->from]) continue;
            int gives = 0;
            for (size_t site = 0; x->kind == RC_EDGE_AFTER_CALL && site < f->ncalls; ++site) {
                if (f->calls[site].block != x->from) continue;
                uint32_t callee = f->calls[site].indirect ? RC_NO_FUNC : rc_program_func(p, f->calls[site].target);
                gives = callee == RC_NO_FUNC || rc_stack_bit(c->stack->funcs[callee].gives, r);
            }
            if (!gives) seen[x->from] = 1, work[n++] = x->from;
        }
    }
    free(seen);
    free(work);
    return reached;
}

static void reading_left(const Ctx *c, uint32_t result);
static void reading_by_address(const Ctx *c, IrValue target);
static void reading_call_by_address(const Ctx *c, IrValue target, int never) {
    const RcStack *st = c->stack;
    FILE *out = c->out;
    uint32_t r = program_result(c);
    const Slot *into = r == UINT32_MAX || vector_at(st, r) ? NULL : slot_at(c, r);
    int typed = into && c->call_result && c->call_result[c->bi] && call_into(c, into, UINT32_MAX);
    if (!into && r != UINT32_MAX && r == unnamed_result(c)) fprintf(out, "r_%s = ", register_name(c, r));
    reading_by_address(c, target);
    fputs(typed ? ");" : ";", out);
    if (!never) reading_left(c, (into && c->call_result && c->call_result[c->bi]) || (!into && r != UINT32_MAX && r == unnamed_result(c)) ? r : UINT32_MAX);
}
// A jump by address in place of a return: the call, whose result is the function's when that is in
// the register functions give theirs in; what it leaves in another nobody says.
static void reading_tail_by_address(const Ctx *c, IrValue target) {
    uint32_t r = result_of(c, c->own);
    int same = r != UINT32_MAX && r == program_result(c);
    if (same) fputs(reading_out(c), c->out);
    reading_by_address(c, target);
    fputs(";", c->out);
    if (r == UINT32_MAX) fputs(" return;", c->out);
    else if (!same) fprintf(c->out, " %src_left%s(%s);", reading_out(c), vector_at(c->stack, r) ? "_vector" : "", register_name(c, r));
}
// Whether the vector register's value w is a whole register's the function also uses otherwise:
// memory copied or cleared 16 bytes at a time by way of the register. A number there is 8 bytes.
static int only_moves(const Ctx *c, RcValue w) {
    const RcSsa *ssa = &c->values->ssa;
    if (w >= ssa->base[c->f->nblocks]) return 0;
    size_t i = 0;
    while (ssa->base[i + 1] <= w) ++i;
    const IrBlock *b = c->f->blocks[i];
    const IrValue v = b->ops[w - ssa->base[i]].a;
    if (v == IR_NONE || b->ops[v].ty != IR_V128 || (b->ops[v].op == IR_ZEXT && b->ops[v].sty != IR_V128)) return 0;
    for (uint32_t k = v + 1; k < b->nops; ++k)
        if (b->ops[k].op != IR_PUT && (b->ops[k].a == v || b->ops[k].b == v || b->ops[k].c == v)) return 1;
    return 0;
}
// The vector registers a call by address passes: those that hold something the function put there
// that nothing of its own reads (a register only used on the way is read), and whatever a function
// a run saw called here takes.
static size_t vectors_handed(const Ctx *c, uint32_t at[8]) {
    const RcSlots *vs = &c->values->slots;
    const RcSsa *ssa = &c->values->ssa;
    size_t n = rc_stack_vectors(c->stack, at), count = 0;
    int guessed = 1;
    for (size_t k = 0; k < n; ++k) {
        const Slot *s = slot_at(c, at[k]);
        size_t vq = 0;
        while (vq < vs->n && vs->slots[vq].offset != at[k]) vq++;
        if (!s || !s->local || vq == vs->n) break;
        RcValue w = c->own->pre[c->bi * vs->n + vq];
        if (w == RC_NO_VALUE || !rc_stack_fresh_or_given(c->stack, c->fi, w)) guessed = 0;
        for (RcValue v = 0; guessed && v < ssa->base[c->f->nblocks]; ++v) guessed = ssa->reach[v] != w || !ssa->live[v];
        if (guessed) guessed = !only_moves(c, w);
        if (guessed || rc_stack_seen_takes(c->stack, c->fi, c->bi, at[k])) count = k + 1;
    }
    return count;
}
// The first vector register some function gives a result in, or UINT32_MAX.
static uint32_t vector_result(const Ctx *c) {
    const RcStack *st = c->stack;
    for (uint32_t o = 0; o / 8 < st->words * 64; o += 8)
        for (size_t fi = 0; fi < st->v->p->nfuncs; ++fi)
            if (rc_stack_bit(st->funcs[fi].gives, o) && vector_at(st, o)) return o;
    return UINT32_MAX;
}
// The call itself: whom, and the arguments.
static void reading_by_address(const Ctx *c, IrValue target) {
    const RcStack *st = c->stack;
    FILE *out = c->out;
    const RcSlots *vs = &c->values->slots;
    uint32_t vectors[8];
    const size_t nvectors = vectors_handed(c, vectors);
    fputs(nvectors ? "rc_call_vectors(" : "rc_call(", out);
    lo(c, target);
    for (size_t k = 0; k < nvectors; ++k) fprintf(out, "%s%s", k ? ", " : ", rc_vectors(", slot_at(c, vectors[k])->name);
    if (nvectors) fputs(")", out);
    int guessed = 1;
    size_t count = 0;
    // What the function wrote for the call, in the order arguments are passed; and whatever a
    // function a run saw called here takes. They are written by position, as the arguments of a
    // call are: up to the last of them, a register between that is neither is written too.
    for (size_t i = 0; i < st->passing; ++i) {
        const Slot *s = slot_at(c, st->order[i]);
        size_t vq = 0;
        while (vq < vs->n && vs->slots[vq].offset != st->order[i]) vq++;
        if (!s || vq == vs->n || !rc_stack_fresh(c->stack, c->fi, c->own->pre[c->bi * vs->n + vq])) guessed = 0;
        if (guessed || rc_stack_seen_takes(st, c->fi, c->bi, st->order[i])) count = i + 1;
    }
    for (size_t i = 0; i < count; ++i) {
        const Slot *s = slot_at(c, st->order[i]);
        fputs(", ", out);
        if (s) var_number(c, s, end_of(c, s));
        else if (rc_stack_bit(c->own->takes, st->order[i])) fprintf(out, "p_%s", register_name(c, st->order[i]));
        else fprintf(out, "rc_entry(%s, %" PRIu32 ")", register_name(c, st->order[i]), st->order[i]);
    }
    fputs(")", out);
}

// A call of the program's function at `target`, or of code that is none: `x = f_...(a, b)`.
static void reading_return(const Ctx *c);
static void reading_gives(const Ctx *c, const RcFuncStack *through);
// Whether a jump to `to` in place of a return leaves the register at `offset`, which the function
// gives its callers, as the function has it: `to` does not say it gives it, and keeps it.
static int past(const Ctx *c, const RcFuncStack *to, uint32_t offset, uint32_t bytes) {
    const uint64_t *keeps = to->returns.kind == RC_SP_NOT ? c->stack->guess_keeps : to->keeps;
    return rc_stack_bit(c->own->gives, offset) && !rc_stack_bit(to->gives, offset) && rc_stack_bit(keeps, offset) &&
           rc_stack_bit(keeps, offset + bytes - 8);
}
// The same of a leave of the function: read there, though `to` is not handed it.
static int read_past(const Ctx *c, const RcLeave *leave, const RcSlot *s) {
    return !leave->call && !leave->callers && leave->callee != RC_NO_FUNC && s->bytes >= 8 && past(c, &c->stack->funcs[leave->callee], s->offset, s->bytes);
}
// The end of a jump to `to` in place of a return, written after the call of it: the function's
// result is `to`'s (`name`, the variable it was put in), one `to` gives beside its own, the
// function's own where `to` keeps it, or what nobody says.
static void reading_return_through(const Ctx *c, const RcFuncStack *to, const char *name) {
    uint32_t r = result_of(c, c->own);
    const Slot *s = r == UINT32_MAX ? NULL : slot_at(c, r);
    if (!name && s && past(c, to, r, s->bytes)) {
        reading_return(c);
        return;
    }
    reading_gives(c, to);
    if (r == UINT32_MAX) {
        fputs("return;", c->out);
        return;
    }
    uint32_t layout = result_layout(c->stack, c->types, c->records, c->fi);
    fputs("return ", c->out);
    if (layout != UINT32_MAX) fprintf(c->out, "S%" PRIu32 "(", layout);
    if (name) fputs(name, c->out);
    else fprintf(c->out, "rc_%s%s(%s)", rc_stack_bit(to->gives, r) ? "given" : "left", vector_at(c->stack, r) ? "_vector" : "", register_name(c, r));
    fputs(layout != UINT32_MAX ? ");" : ";", c->out);
}
// `never`: the call does not return, so nothing is read of what it left.
// The same of the vector registers, which are passed apart from the others (stack.h: rest_vectors).
static size_t vectors_passed(const Ctx *c, uint32_t bi, const RcFuncStack *callee) {
    const RcSlots *vs = &c->values->slots;
    size_t n = 0;
    int said = callee->nrest_vectors ? rc_stack_vectors_said(c->stack, c->fi, bi, (uint32_t)(callee - c->stack->funcs)) : 0;
    for (; n < (said < 0 ? callee->nrest_vectors : (size_t)said); ++n) {
        size_t vq = 0;
        while (vq < vs->n && vs->slots[vq].offset != callee->rest_vectors[n]) vq++;
        if (!slot_at(c, callee->rest_vectors[n]) || vq == vs->n || (said < 0 && !rc_stack_fresh_or_given(c->stack, c->fi, c->own->pre[(size_t)bi * vs->n + vq]))) break;
    }
    return n;
}

static void reading_call(const Ctx *c, uint64_t target, int tail, int never) {
    FILE *out = c->out;
    uint32_t fi = rc_program_func(c->stack->v->p, target);
    if (fi == RC_NO_FUNC) {
        if (!tail) fprintf(out, "rc_call(UINT64_C(0x%" PRIx64 "));", target);
        else fprintf(out, "%src_jump%s(UINT64_C(0x%" PRIx64 "));", reading_out(c), reading_vector(c) ? "_vector" : "", target);
        return;
    }
    const RcFuncStack *fs = &c->stack->funcs[fi];
    uint32_t r = result_of(c, fs);
    const Slot *into = r == UINT32_MAX ? NULL : slot_at(c, r);
    int typed = 0;
    // A jump there in place of a return: the function's result is the callee's when both have it in
    // the same register; what the function gives besides and the callee keeps is said between.
    int same = tail && r != UINT32_MAX && result_of(c, c->own) == r, besides = 0;
    for (uint32_t o = same ? next_register(c, c->own->gives, r + 8) : UINT32_MAX; o != UINT32_MAX; o = next_register(c, c->own->gives, o + 8))
        besides |= slot_at(c, o) && past(c, fs, o, slot_at(c, o)->bytes);
    int returns = same && !besides;
    if (same && besides)
        fprintf(out, "const %s = %s", vector_at(c->stack, r) ? "IrV128 its" : "uint64_t its",
                result_layout(c->stack, c->types, c->records, fi) != UINT32_MAX ? "(uint64_t)" : "");
    if (returns) {
        uint32_t own = result_layout(c->stack, c->types, c->records, c->fi), its = result_layout(c->stack, c->types, c->records, fi);
        fputs("return ", out);
        if (own != its && own != UINT32_MAX) fprintf(out, "S%" PRIu32 "(", own), typed = 1;
        else if (own != its) fputs("(uint64_t)", out);
    }
    else if (into && !tail) typed = call_into(c, into, result_layout(c->stack, c->types, c->records, fi));
    else if (!tail && r != UINT32_MAX && r == unnamed_result(c))
        fprintf(out, "r_%s = %s", register_name(c, r), result_layout(c->stack, c->types, c->records, fi) != UINT32_MAX ? "(uint64_t)" : "");
    const int again = fs->again && !tail; // it may come back here once more
    if (again) fprintf(out, "rc_again(&here_%" PRIx64 ", ", c->b->pc);
    fprintf(out, "f_%" PRIx64 "(", target);
    int n = 0;
    for (size_t at = 0; at < c->stack->norder; ++at) {
        uint32_t o = c->stack->order[at];
        if (!rc_stack_bit(fs->takes, o) || rc_stack_rest(c->stack, fi, o)) continue;
        const Slot *s = slot_at(c, o);
        uint32_t layout = param_layout(c->stack, c->types, c->records, fi, o); // as the callee declares it
        fputs(n++ ? ", " : "", out);
        if (s && layout != UINT32_MAX && var_layout(c, end_of(c, s)) == layout) {
            var(c, s, end_of(c, s));
            continue;
        }
        if (layout != UINT32_MAX) fprintf(out, "S%" PRIu32 "(", layout);
        if (s && layout != UINT32_MAX) var(c, s, end_of(c, s));
        else if (s) var_number(c, s, end_of(c, s));
        else if (rc_stack_bit(c->own->takes, o)) fprintf(out, "p_%s", register_name(c, o));
        else fprintf(out, "rc_entry%s(%s, %" PRIu32 ")", vector_at(c->stack, o) ? "_vector" : "", register_name(c, o), o);
        if (layout != UINT32_MAX) fputs(")", out);
    }
    int64_t starts;
    for (unsigned k = 0; k < 64 && fs->returns.kind == RC_SP_PLUS; ++k) { // those on the stack: the words above where it returns to
        if (!(fs->stack_takes >> k & 1)) continue;
        fputs(n++ ? ", " : "", out);
        if (callee_starts(c, &starts)) frame_word(c, starts + fs->returns.plus + 8 * (int64_t)k);
        else if (stack_through(c, fs)) {
            const Slot *sp = stack_through(c, fs);
            fputs("mem64(", out);
            var_number(c, sp, end_of(c, sp));
            fprintf(out, " + %" PRId64 "ull)", fs->returns.plus + 8 * (int64_t)k);
        } else fprintf(out, "rc_stack(%u)", k);
    }
    if (rc_stack_words(c->stack, fi)) { // the address of those on the stack, as far as the function put some there
        const int64_t up = rc_stack_words(c->stack, fi), own = rc_stack_words(c->stack, c->fi);
        const Slot *sp = stack_through(c, fs);
        fputs(n++ ? ", " : "", out);
        if (callee_starts(c, &starts) && (rc_frame_object(c->frames, c->fi, starts + up) || (own && starts + up >= own))) frame_address(c, starts + up);
        else if (sp) var_number(c, sp, end_of(c, sp)), fprintf(out, " + %" PRId64 "ull", up);
        else fputs("0ull", out);
    }
    // The arguments after the callee's named ones (rest_passed): how many are in vector registers,
    // those, then the others.
    size_t vectors = vectors_passed(c, c->bi, fs);
    if (fs->nrest_vectors) fprintf(out, "%s%zu", n++ ? ", " : "", vectors);
    for (size_t k = 0; k < vectors; ++k) {
        const Slot *s = slot_at(c, fs->rest_vectors[k]);
        fputs(", rc_double(", out), var(c, s, end_of(c, s)), fputs(")", out);
    }
    size_t passed = rest_passed(c, c->bi, fs);
    for (size_t at = 0; passed && at < c->stack->passing; ++at) {
        uint32_t o = c->stack->order[at];
        if (!rc_stack_bit(fs->rest, o)) continue;
        const Slot *s = slot_at(c, o);
        fputs(n++ ? ", " : "", out);
        if (s) var_number(c, s, end_of(c, s));
        else fprintf(out, "p_%s", register_name(c, o));
        passed--;
    }
    fputs(again ? "))" : ")", out);
    fputs(typed ? ");" : ";", out);
    if (tail && !returns) {
        fputs(" ", out);
        reading_return_through(c, fs, same ? "its" : NULL);
    }
    for (uint32_t o = r == UINT32_MAX ? r : next_register(c, fs->gives, r + 8); o != UINT32_MAX; o = next_register(c, fs->gives, o + 8))
        fprintf(out, " /* and gives %s */", register_name(c, o));
    if (!tail && !never) reading_left(c, into || r == unnamed_result(c) ? r : UINT32_MAX);
}

// To be read, a helper is called by its name, and works on the state: the variables it may read or
// write are put there before the call, and those it may have written that are read afterwards are
// taken from there after it. (Which they are is what the helper says of itself, IrHelper.reads and
// writes: of every call of it alike.)
static RcValue before_operation(const Ctx *c, uint32_t k, uint32_t t) {
    const RcSsa *ssa = &c->values->ssa;
    RcValue w = ssa->in[(size_t)c->bi * c->values->slots.n + t], nops = ssa->base[c->f->nblocks];
    uint32_t at = 0; // one more than the operation that wrote it last
    for (uint32_t j = 0; j < k; ++j) {
        const RcSlot *slot = c->b->ops[j].op == IR_PUT ? rc_slots_of(&c->values->slots, &c->b->ops[j]) : NULL;
        if (slot && (uint32_t)(slot - c->values->slots.slots) == t) w = ssa->base[c->bi] + j, at = j + 1;
    }
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        if (def->kind == RC_DEF_AFTER && def->after == RC_AFTER_HELPER && def->block == c->bi && def->slot == t && def->op < k && def->op + 1 > at)
            w = nops + (RcValue)d, at = def->op + 1;
    }
    return w;
}
static int value_used(const Ctx *c, uint32_t k) {
    const RcSsa *ssa = &c->values->ssa;
    for (uint32_t j = k + 1; j < c->b->nops; ++j)
        if (ssa->live[ssa->base[c->bi] + j] && (c->b->ops[j].a == k || c->b->ops[j].b == k || c->b->ops[j].c == k)) return 1;
    return c->b->term.cond == k || c->b->term.target == k;
}
// The call of a helper as the function it is: x = addsd(x, y). 0: it is written as a call of the helper.
static int helper_written(const Ctx *c, uint32_t k) {
    const RcSsa *ssa = &c->values->ssa;
    const IrOp *op = &c->b->ops[k];
    RcHelperText t;
    unsigned touches;
    if (!helper_as_text(c->helper_text, c->b, op, &t, &touches)) return 0;
    const Slot *into = slot_at(c, t.into), *from = slot_at(c, t.from);
    int used = value_used(c, k), read = 0;
    if ((touches & (TEXT_READS_INTO | TEXT_WRITES) && (!into || !into->v128 || hidden(c, into))) ||
        (touches & TEXT_READS_FROM && (!from || !from->v128 || hidden(c, from))) || (used && (touches & TEXT_WRITES || op->ty != IR_I64)))
        return 0;
    for (size_t d = 0; d < ssa->ndefs && !read; ++d) {
        const RcDef *def = &ssa->defs[d];
        read = def->kind == RC_DEF_AFTER && def->after == RC_AFTER_HELPER && def->block == c->bi && def->op == k && ssa->live[ssa->base[c->f->nblocks] + d] &&
               c->values->slots.slots[def->slot].offset == t.into;
    }
    if (used) define(c, k);
    else if (touches & TEXT_WRITES && read) fprintf(c->out, "    %s = ", into->name);
    else fputs("    (void)", c->out);
    fprintf(c->out, "%s(%s%s%s);\n", t.name, touches & TEXT_READS_INTO ? into->name : "", (touches & TEXT_READS_INTO) && (touches & TEXT_READS_FROM) ? ", " : "",
            touches & TEXT_READS_FROM ? from->name : "");
    if (c->named && into && touches & TEXT_READS_INTO) c->named[into - c->slots] = 1;
    if (c->named && into && touches & TEXT_WRITES && read) c->named[into - c->slots] = 1;
    if (c->named && from && touches & TEXT_READS_FROM) c->named[from - c->slots] = 1;
    return 1;
}
static void helper_before(const Ctx *c, uint32_t k) {
    const IrOp *op = &c->b->ops[k];
    for (size_t i = 0; i < c->nslots; ++i) {
        const Slot *s = &c->slots[i];
        if (!s->local || hidden(c, s) || !(rc_slot_read_by(s, c->b, op) || rc_slot_written_by(s, c->b, op))) continue;
        uint32_t t = value_slot(c, s);
        if (s->v128) fprintf(c->out, "    rc_store_v128(st + %" PRIu32 ", %s);\n", s->offset, s->name);
        else {
            fprintf(c->out, "    rc_store(st + %" PRIu32 ", ", s->offset);
            if (web_register(s) && c->web && t != UINT32_MAX) var_number(c, s, before_operation(c, k, t));
            else fputs(s->name, c->out);
            fprintf(c->out, ", %" PRIu32 ");\n", s->bytes);
        }
        if (c->named) c->named[i] = 1;
    }
}
static void helper_after(const Ctx *c, uint32_t k) {
    const RcSsa *ssa = &c->values->ssa;
    RcValue nops = ssa->base[c->f->nblocks];
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        if (def->kind != RC_DEF_AFTER || def->after != RC_AFTER_HELPER || def->block != c->bi || def->op != k || !ssa->live[nops + d]) continue;
        const RcSlot *reg = &c->values->slots.slots[def->slot];
        const Slot *s = NULL;
        for (size_t i = 0; i < c->nslots && !s; ++i)
            if (c->slots[i].local && c->slots[i].offset == reg->offset && c->slots[i].bytes == reg->bytes) s = &c->slots[i];
        if (!s || hidden(c, s)) continue;
        if (s->v128) {
            fprintf(c->out, "    %s = rc_load_v128(st + %" PRIu32 ");\n", s->name, s->offset);
            if (c->named) c->named[s - c->slots] = 1;
            continue;
        }
        if (web_register(s) && c->web && !c->web[nops + d]) continue;
        fputs("    ", c->out);
        if (web_register(s) && c->web) var_target(c, s, nops + (RcValue)d);
        else fputs(s->name, c->out);
        fprintf(c->out, " = rc_load(st + %" PRIu32 ", %" PRIu32 ");\n", s->offset, s->bytes);
    }
}

// After the call or the system call the block ends with: what it leaves in each register that is
// read afterwards and that is neither kept by it (the variable it was) nor its result `result`
// (the call's own statement gives that). The stack pointer after a callee that returns with it
// moved by a known distance is that; anything else is what the callee left there, `rc_left`.
// Ctx.value_read, or NULL without memory.
static uint8_t *values_read(const Ctx *c) {
    const RcSsa *ssa = &c->values->ssa;
    RcValue nops = ssa->base[c->f->nblocks];
    size_t n = c->values->slots.n;
    uint8_t *read = calloc(nops + ssa->ndefs + 1, 1);
    if (!read) return NULL;
    for (RcValue x = 0; x < nops; ++x)
        if (ssa->reach[x] != RC_NO_VALUE && ssa->live[x]) read[ssa->reach[x]] = 1;
    for (uint32_t i = 0; i < c->f->nblocks; ++i) { // what a helper is handed: helper_before
        Ctx in = *c;
        in.b = c->f->blocks[i], in.bi = i;
        for (uint32_t k = 0; k < in.b->nops; ++k) {
            const IrOp *op = &in.b->ops[k];
            if ((op->op != IR_CALL && op->op != IR_CALL_IF) || !ssa->live[ssa->base[i] + k]) continue;
            for (uint32_t t = 0; t < n; ++t) {
                const RcSlot *slot = &c->values->slots.slots[t];
                if (!slot->local || !(rc_slot_read_by(slot, in.b, op) || rc_slot_written_by(slot, in.b, op))) continue;
                RcValue w = before_operation(&in, k, t);
                if (w != RC_NO_VALUE) read[w] = 1;
            }
        }
    }
    size_t site = 0;
    for (uint32_t i = 0; i < c->f->nblocks; ++i) { // what a leave is handed: by the rule of reading_live
        RcLeave leave;
        if (!rc_stack_leave(c->stack, c->fi, i, &site, &leave)) continue;
        const RcFuncStack *to = leave.callee != RC_NO_FUNC ? &c->stack->funcs[leave.callee] : NULL;
        for (size_t q = 0; q < n; ++q) {
            const RcSlot *s = &c->values->slots.slots[q];
            RcValue w = c->own->pre[(size_t)i * n + q];
            int may = to && s->bytes == 8 && !s->v128 && (rc_stack_bit(to->maybe, s->offset) || (to->rest && rc_stack_bit(to->rest, s->offset)));
            if (w != RC_NO_VALUE && (rc_stack_hands(c->stack, &leave, s) || may || read_past(c, &leave, s))) read[w] = 1;
            if (w != RC_NO_VALUE && to && to->stack_takes && s->offset == c->f->guest->stack_offsets[0]) read[w] = 1; // stack_through
        }
        for (size_t k = to ? vectors_passed(c, i, to) : 0; k-- > 0;) // the numbers after its named arguments
            for (size_t q = 0; q < n; ++q)
                if (c->values->slots.slots[q].offset == to->rest_vectors[k]) read[c->own->pre[(size_t)i * n + q]] = 1;
    }
    for (int more = 1; more;) { // the writers that meet in a value somebody reads
        more = 0;
        for (size_t k = 0; k < ssa->ndefs; ++k) {
            const RcDef *d = &ssa->defs[k];
            if (d->kind != RC_DEF_PHI || !read[nops + k]) continue;
            for (uint32_t i = 0; i < d->nargs; ++i) {
                RcValue arg = ssa->phi_args[d->args + i];
                if (arg != RC_NO_VALUE && !read[arg]) read[arg] = 1, more = 1;
            }
        }
    }
    return read;
}
static void reading_left(const Ctx *c, uint32_t result) {
    const RcSsa *ssa = &c->values->ssa;
    RcValue nops = ssa->base[c->f->nblocks];
    size_t n = c->values->slots.n, site = 0;
    uint32_t sp = c->f->guest->stack_offsets[0];
    RcLeave leave = {.callee = RC_NO_FUNC};
    RcSp by = {RC_SP_NOT, 0, 0}; // how the callee returns with the stack pointer
    for (uint32_t i = 0; c->own && i <= c->bi; ++i)
        if (!rc_stack_leave(c->stack, c->fi, i, &site, &leave)) leave = (RcLeave){.callee = RC_NO_FUNC};
    if (leave.call && leave.callee != RC_NO_FUNC) by = c->stack->funcs[leave.callee].returns;
    for (size_t k = 0; c->web && c->own && k < ssa->ndefs; ++k) {
        const RcDef *d = &ssa->defs[k];
        if (d->kind != RC_DEF_AFTER || d->block != c->bi || d->op != c->b->nops) continue;
        if (d->after != RC_AFTER_CALL && d->after != RC_AFTER_SYSCALL) continue;
        RcValue w = nops + (RcValue)k, before = c->own->pre[(size_t)c->bi * n + d->slot];
        const RcSlot *reg = &c->values->slots.slots[d->slot];
        uint32_t web = c->web[w];
        int given = leave.call && (leave.callee != RC_NO_FUNC ? rc_stack_bit(c->stack->funcs[leave.callee].gives, reg->offset)
                                                              : reg->v128 && reg->offset == vector_result(c)); // as a call by address says it
        if (!ssa->live[w] || reg->offset == result) continue;
        if (before != RC_NO_VALUE && rc_stack_carried(c->stack, c->fi, d)) continue;
        if (!web) {
            // A vector register is one variable, with no values of its own to tell apart: said
            // where what the call left is read.
            const Slot *v = reg->v128 ? slot_at(c, reg->offset) : NULL;
            if (!v || !v->local || !(c->value_read && c->value_read[w])) continue;
            fprintf(c->out, "\n    %s = rc_%s_vector(%s);", v->name, given ? "given" : "left", register_name(c, reg->offset));
            if (c->named) c->named[v - c->slots] = 1;
            continue;
        }
        const Slot *s = &c->slots[c->web_slot[web]];
        if (hidden(c, s) || (c->framed && c->alias && c->alias[c->web_slot[web]])) continue;
        // A variable that also has a value of the function's own (it writes it, or it is as it was
        // entered) is said here only where this very value is read (a GET reads it, or a block ends
        // with it there): saying it after every call it is not read after says nothing. One that
        // only ever holds what calls left is said after each of them. (Where such a value is
        // read only through a meeting of paths it is said too: value_read.)
        size_t own = 0;
        for (RcValue x = 0; x < nops + ssa->ndefs && !own; ++x) {
            if (c->web[x] != web) continue;
            if (x < nops) own += c->web_copy[x] != 1; // a PUT that is not a copy inside the variable
            else if (ssa->defs[x - nops].kind == RC_DEF_ENTRY) own++;
            else if (ssa->defs[x - nops].kind == RC_DEF_AFTER)
                own += ssa->defs[x - nops].after != RC_AFTER_CALL && ssa->defs[x - nops].after != RC_AFTER_SYSCALL;
        }
        if (own && !(c->value_read && c->value_read[w])) continue;
        uint32_t layout = var_layout(c, w);
        fputs("\n    ", c->out); // a line of its own: one that nobody reads goes (tidy.h)
        var_target(c, s, w);
        fputs(" = ", c->out);
        if (d->after == RC_AFTER_CALL && reg->offset == sp && before != RC_NO_VALUE && by.kind == RC_SP_PLUS && layout == UINT32_MAX) {
            var_number(c, s, before);
            fprintf(c->out, " %c %" PRId64 "ull;", by.plus < 0 ? '-' : '+', by.plus < 0 ? -by.plus : by.plus);
            continue;
        }
        if (layout != UINT32_MAX) fprintf(c->out, "S%" PRIu32 "(", layout);
        // What the callee gives beside its result is what it said it gives (reading_gives).
        fprintf(c->out, "rc_%s%s(%s)", given ? "given" : "left", reg->v128 ? "_vector" : "", register_name(c, reg->offset));
        fputs(layout != UINT32_MAX ? ");" : ";", c->out);
    }
    // The function's result where its own code never names the register (unnamed_result): what
    // this call did to it. A callee that keeps it leaves it as it was.
    uint32_t unnamed = c->own ? unnamed_result(c) : UINT32_MAX;
    if (unnamed == UINT32_MAX || unnamed == result) return;
    const RcFuncStack *to = leave.call && leave.callee != RC_NO_FUNC ? &c->stack->funcs[leave.callee] : NULL;
    if (to ? rc_stack_bit(to->keeps, unnamed) : rc_stack_bit(c->stack->guess_keeps, unnamed)) return;
    fprintf(c->out, "\n    r_%s = rc_%s(%s);", register_name(c, unnamed), to && rc_stack_bit(to->gives, unnamed) ? "given" : "left", register_name(c, unnamed));
}

// The system call the block ends with: `rc_syscall(number, arguments...)`, the registers the guest's
// description says (IrGuest), as many arguments as the kernel is said to read (stack.h), or where
// nobody says for as long as each holds something this function put there for the call (rc_stack_fresh,
// as for a call by address), its result given to the variable that reads it. Returns the result's register where that
// statement gave it, else UINT32_MAX; without a description it is `rc_syscall()` and what the
// kernel leaves is what a call leaves.
static uint32_t reading_syscall(const Ctx *c) {
    const IrGuest *g = c->f->guest;
    const RcSsa *ssa = &c->values->ssa;
    const RcSlots *vs = &c->values->slots;
    RcValue nops = ssa->base[c->f->nblocks];
    FILE *out = c->out;
    if (!g->syscall_argument_count || !c->own || !c->web) return fputs("rc_syscall();", out), UINT32_MAX;
    uint32_t given = UINT32_MAX, layout = UINT32_MAX;
    for (size_t k = 0; k < ssa->ndefs && given == UINT32_MAX; ++k) {
        const RcDef *d = &ssa->defs[k];
        if (d->kind != RC_DEF_AFTER || d->block != c->bi || d->op != c->b->nops || d->after != RC_AFTER_SYSCALL) continue;
        RcValue w = nops + (RcValue)k;
        if (vs->slots[d->slot].offset != g->syscall_result_offset || !c->web[w] || !ssa->live[w]) continue;
        const Slot *s = &c->slots[c->web_slot[c->web[w]]];
        if (hidden(c, s)) continue;
        var_target(c, s, w);
        fputs(" = ", out);
        given = g->syscall_result_offset;
        layout = var_layout(c, w);
    }
    if (layout != UINT32_MAX) fprintf(out, "S%" PRIu32 "(", layout);
    fputs("rc_syscall(", out);
    size_t count = 0, site = 0;
    RcLeave leave = {.callee = RC_NO_FUNC};
    for (uint32_t i = 0; i <= c->bi; ++i)
        if (!rc_stack_leave(c->stack, c->fi, i, &site, &leave)) leave = (RcLeave){.callee = RC_NO_FUNC};
    if (leave.syscall) count = leave.arguments;
    for (size_t i = 0; !leave.syscall && i < g->syscall_argument_count && count == i; ++i) {
        size_t vq = 0;
        while (vq < vs->n && vs->slots[vq].offset != g->syscall_argument_offsets[i]) vq++;
        if (slot_at(c, g->syscall_argument_offsets[i]) && vq < vs->n && rc_stack_fresh(c->stack, c->fi, c->own->pre[c->bi * vs->n + vq])) count = i + 1;
    }
    for (size_t i = 0; i <= count; ++i) { // the number, then the arguments
        uint32_t o = i ? g->syscall_argument_offsets[i - 1] : g->syscall_number_offset;
        const Slot *s = slot_at(c, o);
        if (i) fputs(", ", out);
        if (s) var_number(c, s, end_of(c, s));
        else if (rc_stack_bit(c->own->takes, o)) fprintf(out, "p_%s", register_name(c, o));
        else fprintf(out, "rc_entry(%s, %" PRIu32 ")", register_name(c, o), o);
    }
    fputs(layout != UINT32_MAX ? "));" : ");", out);
    return given;
}

// `return` with the function's result.
// What the function gives beside its result (C returns one value): said before the return, each
// by its register's name, and read by name where the call returned (reading_left).
// (What is given is what was said since the function was entered: reading.h.)
// `through`: the function left with a jump there in place of a return, and says only what it keeps.
static void reading_gives(const Ctx *c, const RcFuncStack *through) {
    uint32_t r = result_of(c, c->own);
    for (uint32_t o = r == UINT32_MAX ? r : next_register(c, c->own->gives, r + 8); o != UINT32_MAX; o = next_register(c, c->own->gives, o + 8)) {
        const Slot *s = slot_at(c, o);
        // One the function has no variable for it does not write: it is given by whom the function
        // left through (a jump in place of a return), who said so itself.
        if (!s || (through && !past(c, through, o, s->bytes))) continue;
        fprintf(c->out, "rc_give%s(%s, ", vector_at(c->stack, o) ? "_vector" : "", register_name(c, o));
        var_number(c, s, end_of(c, s));
        fputs("); ", c->out);
    }
}
static void reading_return(const Ctx *c) {
    uint32_t r = result_of(c, c->own);
    const Slot *s = r == UINT32_MAX ? NULL : slot_at(c, r);
    reading_gives(c, NULL);
    if (r == UINT32_MAX) fputs("return;", c->out);
    else if (s) {
        uint32_t gives = result_layout(c->stack, c->types, c->records, c->fi);
        fputs("return ", c->out);
        if (gives == UINT32_MAX) var_number(c, s, end_of(c, s));
        else if (var_layout(c, end_of(c, s)) == gives) var(c, s, end_of(c, s));
        else fprintf(c->out, "S%" PRIu32 "(", gives), var(c, s, end_of(c, s)), fputs(")", c->out);
        fputs(";", c->out);
    } else if (r == unnamed_result(c)) {
        uint32_t gives = result_layout(c->stack, c->types, c->records, c->fi);
        if (gives == UINT32_MAX) fprintf(c->out, "return r_%s;", register_name(c, r));
        else fprintf(c->out, "return S%" PRIu32 "(r_%s);", gives, register_name(c, r));
    } else fprintf(c->out, "return rc_entry%s(%s, %" PRIu32 ");", vector_at(c->stack, r) ? "_vector" : "", register_name(c, r), r);
}

static void go(const Ctx *c, uint64_t pc, unsigned hint) {
    if (c->structure && rc_func_block(c->f, pc)) {
        fputs("{ ", c->out);
        jump(c, pc, c->at == c->b->nops);
        fputs("}", c->out);
        return;
    }
    if (rc_func_block(c->f, pc)) {
        fputs("{ ", c->out);
        flags_edge(c, c->at, pc);
        fprintf(c->out, "goto L_%" PRIx64 "; }", pc);
        return;
    }
    if (c->reading) { // a jump to another function is a call of it that returns its result
        fputs("{ ", c->out);
        reading_call(c, pc, 1, 0);
        fputs(" }", c->out);
        return;
    }
    fputs("{ ", c->out);
    leave_out(c);
    if (hint) fprintf(c->out, "env->exit.hint = %u; ", hint);
    fprintf(c->out, "rc_leave(env, IR_EXIT_JUMP, UINT64_C(0x%" PRIx64 ")); goto leave; }", pc);
}

// The block ends with a direct call to `target`, which is not a block of the function (emitted.h):
// the callee's code runs from the whole state, and the function goes on at `ret` when the callee
// left for there.
// The cells this copy of the function holds in variables, in the frame's order.
static int usable(const Ctx *c, const RcCell *cell) {
    return (cell->variable && (cell->kind == RC_CELL_SAVED || c->cells)) || ((cell->kept || cell->argument) && c->framed);
}

static const RcCell *variable(const Ctx *c, unsigned n) {
    const RcFrame *fr = &c->frames->funcs[c->fi];
    for (size_t i = 0; i < fr->ncells; ++i)
        if (usable(c, &fr->cells[i]) && !n--) return &fr->cells[i];
    return NULL;
}

static void names_after(const Ctx *c, uint32_t k, uint32_t result);
// The reading form, after a call written: whether the code it would return to (`ret`) is never got
// to, and the way on to it.
static int reading_never(const Ctx *c, uint64_t ret) {
    return c->structure && rc_func_block(c->f, ret) && rc_structure_go(c->structure, c->bi, rc_func_block_index(c->f, ret), 1) == RC_GO_NEVER;
}
static void reading_on(const Ctx *c, uint64_t ret, int never) {
    fputs(never ? " " : "\n    ", c->out); // `f(); rc_never();` stays one statement's line
    if (!rc_func_block(c->f, ret)) reading_return(c);
    else if (never) jump(c, ret, 1);
    else if (c->structure) fputs("{ ", c->out), jump(c, ret, 1), fputs("}", c->out);
    else fprintf(c->out, "goto L_%" PRIx64 ";", ret);
}

static void call_direct(const Ctx *c, uint64_t target, uint64_t ret) {
    if (c->reading) {
        int never = reading_never(c, ret);
        reading_call(c, target, 0, never); // and, each a line, what it left that is read (reading_left)
        reading_on(c, ret, never);
        return;
    }
    // The callee runs with the cells this copy holds still in its variables: they are written only
    // if it does not come back here. But a held cell below the stack pointer the callee starts with
    // (the frame was given up before a jump to another function; a push that was taken back) is
    // where the callee's own frame goes: it is written before, and no longer held. Where the stack
    // pointer there is not known, that is every cell.
    const char *out_of_it = c->whole ? "goto leave_frame;" : "return;"; // the state is whole, or the callee's
    if (c->whole) {
        RcSp end = c->own->end[c->bi];
        int known_end = end.kind == RC_SP_PLUS && end.base == c->f->guest->stack_offsets[0];
        const RcCell *cell;
        fputs("{ ", c->out);
        for (unsigned n = 0; (cell = variable(c, n)) != NULL; ++n)
            if (!known_end || cell->at < end.plus) fprintf(c->out, "RC_CELL_OUT_%u(); ", n);
        fputs("}\n    ", c->out);
    }
    fputs("{ ", c->out);
    if (c->whole) fputs("RC_OUT(); ", c->out);
    else state_out(c);
    fprintf(c->out, "RcCode callee = env->resolve ? env->resolve(env, UINT64_C(0x%" PRIx64 "), UINT64_C(0x%" PRIx64
                    ")) : 0;\n", target, ret);
    uint32_t known = c->signatures ? rc_program_func(c->stack->v->p, target) : RC_NO_FUNC;
    const uint64_t *callee_keeps = NULL;
    if (known != RC_NO_FUNC) { // the callee starts with nothing but what it is said to take
        RcSp returns;
        int guess;
        const RcFuncStack *fs = &c->stack->funcs[known];
        callee_keeps = rc_stack_call(c->stack, target, &returns, &guess);
        unsigned n = 0;
        for (uint32_t o = next_register(c, c->stack->registers, 0); o != UINT32_MAX; o = next_register(c, c->stack->registers, o + 8))
            if (o != c->f->guest->stack_offsets[0] && !rc_stack_bit(fs->takes, o) && !rc_stack_bit(fs->through, o) && !rc_stack_bit(fs->maybe, o) &&
                !rc_stack_bit(callee_keeps, o) && !rc_stack_bit(c->stack->guess_keeps, o) && !rc_stack_bit(c->stack->ambient, o))
                fprintf(c->out, "%s%" PRIu32, n++ ? ", " : "      { static const uint32_t unsaid[] = {", o);
        if (n) fprintf(c->out, "}; rc_poison(env, unsaid, %u); }\n", n);
    }
    fprintf(c->out, "      if (!callee) { %senv->exit.hint = %u; rc_leave(env, IR_EXIT_JUMP, UINT64_C(0x%" PRIx64 ")); %s }\n",
            stale(c, LEAVE_CALL), (unsigned)IR_HINT_CALL, target, out_of_it);
    fprintf(c->out, "      env->depth++; callee(env, UINT64_C(0x%" PRIx64 ")); env->depth--;\n", target);
    if (!rc_func_block(c->f, ret)) {
        fprintf(c->out, "      %s }", out_of_it);
        return;
    }
    fprintf(c->out, "      if (env->exit.kind != IR_EXIT_JUMP || env->exit.pc != UINT64_C(0x%" PRIx64 ")) %s\n", ret, out_of_it);
    if (c->stack) { // the callee did what it is taken to do: the state against the variables, which are as at the call
        RcSp returns;
        int guess;
        const uint64_t *keeps = rc_stack_call(c->stack, target, &returns, &guess);
        uint32_t sp = c->f->guest->stack_offsets[0];
        for (size_t i = 0; i < c->nslots; ++i) {
            const Slot *s = &c->slots[i];
            if (!s->local || s->bytes != 8 || s->v128 || s->flag) continue;
            if (s->offset == sp && returns.kind == RC_SP_PLUS)
                fprintf(c->out, "      rc_check(env, rc_load(st + %" PRIu32 ", 8) == %s + UINT64_C(%" PRId64 "), UINT64_C(0x%" PRIx64 "));\n",
                        s->offset, s->name, returns.plus, ret);
            else if (s->offset != sp && (rc_stack_bit(keeps, s->offset) || (c->signatures && rc_stack_bit(c->stack->guess_keeps, s->offset))))
                fprintf(c->out, "      RC_KEPT(%" PRIu32 ", %s, 0x%" PRIx64 ");\n", s->offset, s->name, ret);
        }
    }
    if (known != RC_NO_FUNC) { // and it comes back with nothing but what it is said to give
        const RcFuncStack *fs = &c->stack->funcs[known];
        unsigned n = 0;
        for (uint32_t o = next_register(c, c->stack->registers, 0); o != UINT32_MAX; o = next_register(c, c->stack->registers, o + 8))
            if (o != c->f->guest->stack_offsets[0] && !rc_stack_bit(fs->gives, o) && !rc_stack_bit(callee_keeps, o) && !rc_stack_bit(c->stack->guess_keeps, o) &&
                !rc_stack_bit(c->stack->ambient, o))
                fprintf(c->out, "%s%" PRIu32, n++ ? ", " : "      { static const uint32_t unsaid[] = {", o);
        if (n) fprintf(c->out, "}; rc_poison(env, unsaid, %u); }\n", n);
    }
    fprintf(c->out, "      memset(&env->exit, 0, sizeof env->exit); env->flags_unspecified = 0; %s%s", c->slots ? "RC_IN(); " : "",
            c->plan ? "fl = 0; " : "");
    if (c->names) { // the reading form writes the callee's result into a variable
        uint32_t fi = rc_program_func(c->stack->v->p, target), r = fi == RC_NO_FUNC ? UINT32_MAX : result_of(c, &c->stack->funcs[fi]);
        if (r != UINT32_MAX && !vector_at(c->stack, r)) names_after(c, c->b->nops, r);
    }
    if (c->structure) jump(c, ret, 1);
    else fprintf(c->out, "goto L_%" PRIx64 "; ", ret);
    fputs("}", c->out);
}

// The variable of the function for the 8 bytes of the state at `offset`, or NULL.
static const char *saved_name(const Ctx *c, uint32_t offset) {
    for (size_t i = 0; i < c->nslots; ++i)
        if (c->slots[i].local && c->slots[i].bytes == 8 && !c->slots[i].v128 && c->slots[i].offset == offset) return c->slots[i].name;
    return NULL;
}

// The cells of the function that are held in variables, in the order of their bits: the n-th.
// Whether the access of `op` is of a cell this copy of the function holds in a variable, and its
// bit: 1 a saved register, 2 a local.
static int held(const Ctx *c, const IrOp *op, unsigned *bit) {
    if (!c->whole) return 0;
    RcSp at = c->own->of[c->values->ssa.base[c->bi] + op->a];
    const RcCell *cell = rc_sp_frame(c->stack, at) ? rc_frame_cell(c->frames, c->fi, at.plus) : NULL;
    if (!cell || !usable(c, cell)) return 0;
    for (*bit = 0;; ++*bit)
        if (variable(c, *bit)->at == at.plus) return 1 + (cell->kind == RC_CELL_LOCAL);
}

// p = the host bytes of the access of operation k, or the function leaves with its fault: of the
// alignment, a write's when `write`; of the window, when `write_outside` (a read-modify-write reads
// first, and a fault of the read is a read's, as the interpreter has them).
static void access(const Ctx *c, uint32_t k, unsigned bytes, int write, int write_outside) {
    const IrOp *op = &c->b->ops[k];
    uint64_t pc = c->b->insn_pc[op->insn];
    int stack = (op->aux & IR_MEM_STACK) != 0;
    if (c->reading) { // a load or a store is written as one; the others take the address
        if (op->op == IR_LOAD || op->op == IR_STORE) return;
        fprintf(c->out, "    unsigned char *const p%" PRIu32 " = rc_at(", vn(c, k));
        lo(c, op->a);
        fputs(");\n", c->out);
        return;
    }
    fprintf(c->out, "    unsigned char *const p%" PRIu32 " = rc_mem(env, ", vn(c, k));
    lo(c, op->a);
    fprintf(c->out, ", %u);\n", bytes);
    if (op->aux & IR_MEM_ALIGNED) {
        fputs("    if (", c->out);
        lo(c, op->a);
        fprintf(c->out, " & %uu) { ", bytes - 1);
        leave_out(c);
        fprintf(c->out, "%sRC_FAULT(IR_FAULT_GENERAL, %d, %d, 0x%" PRIx64 ", ", stale(c, LEAVE_FAULT), write, stack, pc);
        lo(c, op->a);
        fputs("); }\n", c->out);
    }
    const char *unread = stale(c, LEAVE_FAULT);
    if (!c->slots || c->whole || !c->plan || flags_from_entry(c, c->at)) { // leave_out writes nothing
        fprintf(c->out, "    %s(p%" PRIu32 ", %d, %d, 0x%" PRIx64 ", ", *unread ? "RC_MAPPED_UNREAD" : "RC_MAPPED", vn(c, k), write_outside, stack, pc);
        lo(c, op->a);
        fputs(");\n", c->out);
        return;
    }
    fprintf(c->out, "    if (!p%" PRIu32 ") { ", vn(c, k));
    leave_out(c);
    fprintf(c->out, "%sRC_FAULT(IR_FAULT_MAPERR, %d, %d, 0x%" PRIx64 ", ", unread, write_outside, stack, pc);
    lo(c, op->a);
    fputs("); }\n", c->out);
}

// The reading form: what the load at k reads, as an expression: an argument on the stack, an
// object of the frame, a cell held in a variable, or memory.
// In the reading form, the load or store k as a field of the record its address is in: `SN(p)->f_18`,
// where the address is the value p plus the field's place in this block. 0 when it is not written so.
static int field_name(const Ctx *c, uint32_t k) {
    uint32_t layout;
    int64_t at;
    IrValue v;
    if (!field_at(c, k, &layout, &at, &v)) return 0;
    if (address_layout(c, v) == layout) { // a value or a variable declared its address, or a field that holds it
        address(c, v);
        fprintf(c->out, "->f_%" PRIx64, (uint64_t)at);
        return 1;
    }
    fprintf(c->out, "S%" PRIu32 "(", layout);
    address(c, v);
    fprintf(c->out, ")->f_%" PRIx64, (uint64_t)at);
    return 1;
}

// In the reading form, the load or store k as a variable at a constant address or an element of an
// array there (globals.h), or as an element of the array at an address: `u32s(p)[i]`, where the
// address is p plus i times the access's size. 0 when it is not written so.
static int element_name(const Ctx *c, uint32_t k) {
    uint64_t at;
    uint32_t bytes;
    IrValue index;
    const RcGlobal *g = c->globals && rc_globals_access(c->stack->v->p, c->b, k, &at, &bytes, &index) ? rc_globals_at(c->globals, at, bytes) : NULL;
    if (g) {
        fprintf(c->out, "g_%" PRIx64, at);
        if (index != IR_NONE) fputs("[", c->out), inside(c, index), fputs("]", c->out);
        else if (g->array) fputs("[0]", c->out);
        return 1;
    }
    const IrOp *op = &c->b->ops[k], *sum = &c->b->ops[op->a];
    bytes = ir_type_bytes((IrType)(op->op == IR_LOAD ? op->ty : op->sty));
    if (!c->globals || bytes < 2 || sum->op != IR_ADD || sum->ty != IR_I64) return 0;
    for (int n = 0; n < 2; ++n) {
        IrValue base = n ? sum->b : sum->a;
        const IrOp *scaled = &c->b->ops[n ? sum->a : sum->b];
        const IrOp *by = scaled->op == IR_SHL && scaled->ty == IR_I64 ? &c->b->ops[scaled->b] : NULL;
        if (!by || !ir_is_plain_const(by) || by->imm > 4 || (UINT32_C(1) << by->imm) != bytes) continue;
        const IrOp *other = &c->b->ops[base];
        if (other->op == IR_SHL || other->op == IR_CONST) return 0; // which of the two is the address is not known
        fprintf(c->out, bytes == 16 ? "v128s(" : "u%us(", 8 * bytes);
        lo(c, base);
        fputs(")[", c->out);
        inside(c, scaled->a);
        fputs("]", c->out);
        return 1;
    }
    return 0;
}

static void load_reading(const Ctx *c, uint32_t k) {
    const IrOp *op = &c->b->ops[k];
    FILE *out = c->out;
    IrType ty = (IrType)op->ty;
    unsigned n, bit = 0;
    int64_t at;
    IrValue index;
    if (ty == IR_V128 && own_arguments(c, op->a, 16, &n)) fprintf(out, "(IrV128){stack_%u, stack_%u}", 8 * n, 8 * n + 8);
    else if (is_int(ty) && own_arguments(c, op->a, ir_type_bytes(ty), &n)) {
        if (ty == IR_I64) fprintf(out, "stack_%u", 8 * n);
        else fprintf(out, "u%u(stack_%u)", 8 * ir_type_bytes(ty), 8 * n);
    } else if (!held(c, op, &bit) && frame_named(c, op->a, ir_type_bytes(ty), &index)) {
        frame_name(c, op->a, ir_type_bytes(ty));
    } else if (ty == IR_I64 && c->own && c->own->again && frame_at(c, op->a, &at) && at == 0) {
        fputs("back", out);
    } else if (held(c, op, &bit) == 2) {
        fprintf(out, "local_%u", bit);
    } else if (held(c, op, &bit)) {
        fprintf(out, "saved_%u", bit);
        if (c->named) c->named[c->nslots + bit] = 1;
    } else {
        // Where it is read as a number, or by a value declared another structure's address.
        if (field_points(c, k) != UINT32_MAX && pointer(c, k) != field_points(c, k)) fputs("(uint64_t)", out);
        if (!field_name(c, k) && !element_name(c, k)) {
            fprintf(out, "mem%u(", 8 * ir_type_bytes(ty));
            lo(c, op->a);
            fputs(")", out);
        }
    }
}

static void operation(const Ctx *c, uint32_t k) {
    unsigned bit = 0;
    const IrOp *op = &c->b->ops[k];
    FILE *out = c->out;
    IrType ty = (IrType)op->ty, sty = (IrType)op->sty;
    if (c->framed) {
        int64_t at;
        switch ((IrOpcode)op->op) {
        case IR_PUT:
            if (op->imm == c->f->guest->stack_offsets[0]) return; // there is no stack pointer
            if (c->alias && slot_local(c, op) && c->alias[slot_local(c, op) - c->slots]) return; // nor a register that points into the frame
            break;
        case IR_STORE: case IR_STORE_STATE: case IR_CALL: case IR_CALL_IF: case IR_EXIT_IF: case IR_ATOMIC_RMW: case IR_CMPXCHG:
        case IR_LOAD_STATE: case IR_NOP: break;
        default:
            if (frame_at(c, k, &at)) return; // written where it is used, as the address it is
        }
    }
    switch ((IrOpcode)op->op) {
    case IR_NOP: return;
    case IR_GET:
        define(c, k);
        if (slot_local(c, op)) {
            if (pointer(c, k) != UINT32_MAX) var(c, slot_local(c, op), read_of(c, k)); // inside SN( ): any address will do
            else var_number(c, slot_local(c, op), read_of(c, k));
            fputs(";\n", out);
            return;
        }
        if (ty == IR_V128) fprintf(out, "rc_load_v128(st + %" PRIu64 ");\n", op->imm);
        else fprintf(out, "rc_load(st + %" PRIu64 ", %u);\n", op->imm, ir_type_bytes(ty));
        return;
    case IR_PUT:
        if (slot_local(c, op)) {
            if (c->web && c->web_copy[c->values->ssa.base[c->bi] + k] == 1) return; // its variable is the one it reads
            if (c->web && c->web_copy[c->values->ssa.base[c->bi] + k] == 2 && value_writer(c, written_as(c->b, op->a)) != RC_NO_VALUE) return; // written where the value is
            fputs("    ", out);
            var_target(c, slot_local(c, op), c->web ? c->values->ssa.base[c->bi] + k : RC_NO_VALUE);
            fputs(" = ", out);
            uint32_t into = var_layout(c, c->web ? c->values->ssa.base[c->bi] + k : RC_NO_VALUE), from = sty == IR_I64 ? address_layout(c, op->a) : UINT32_MAX;
            if (into != UINT32_MAX && from != UINT32_MAX) { // an address into an address
                if (into != from) fprintf(out, "S%" PRIu32 "(", into);
                address(c, op->a);
                fputs(into != from ? ");\n" : ";\n", out);
                return;
            }
            if (c->web && var_layout(c, c->values->ssa.base[c->bi] + k) != UINT32_MAX) // tidy_reading() closes the bracket
                fprintf(out, "S%" PRIu32 "(", var_layout(c, c->values->ssa.base[c->bi] + k));
            if (sty == IR_V128) {
                vec(c, op->a);
                fputs(";\n", out);
            } else if (c->folded && is_int(sty)) {
                if (op->a != IR_NONE && c->folded[op->a] && ir_bits(ir_value_type(c->b, op->a)) <= ir_bits(sty)) expression(c, op->a, 1);
                else narrowed(c, op->a, sty);
                fputs(";\n", out);
            } else {
                lo(c, op->a);
                fprintf(out, " & ir_mask(%s);\n", type_id(sty));
            }
            return;
        }
        if (sty == IR_V128) {
            fprintf(out, "    rc_store_v128(st + %" PRIu64 ", ", op->imm);
            vec(c, op->a);
            fputs(");\n", out);
        } else {
            fprintf(out, "    rc_store(st + %" PRIu64 ", ", op->imm);
            lo(c, op->a);
            fprintf(out, ", %u);\n", ir_type_bytes(sty));
        }
        return;
    case IR_CALL: case IR_CALL_IF: {
        uint32_t id = helper_index(c->f->guest, (const IrHelper *)(uintptr_t)op->imm);
        IrType rty = ty == IR_VOID ? IR_I64 : ty;
        barrier_before(c);
        if (c->reading && helper_written(c, k)) {
            barrier_after(c);
            return;
        }
        if (c->reading) helper_before(c, k);
        int unused = ty == IR_VOID || (c->reading && !value_used(c, k)); // to be read, a result nobody reads is not named
        if (!unused) define(c, k);
        else fputs(c->reading ? "    " : "    (void)", out);
        if (ty == IR_V128 && !unused) fputs("(IrV128){", out);
        if (!unused || !c->reading) fputs("(", out);
        const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
        if (c->reading) { // by name
            if (op->op == IR_CALL_IF) lo(c, op->a), fputs(" ? ", out);
            fprintf(out, "rc_helper(\"%s\", ", helper && helper->name ? helper->name : "?");
            lo(c, op->op == IR_CALL_IF ? op->b : op->a);
            fputs(", ", out);
            lo(c, op->op == IR_CALL_IF ? op->c : op->b);
            fputs(", ", out);
            if (op->op == IR_CALL_IF) fputs("0) : 0", out);
            else lo(c, op->c), fputs(")", out);
        } else if (op->op == IR_CALL_IF) {
            lo(c, op->a);
            fprintf(out, " ? rc_helper_call(env, %" PRIu32 ", ", id);
            lo(c, op->b);
            fputs(", ", out);
            lo(c, op->c);
            fputs(", 0) : 0", out);
        } else {
            fprintf(out, "rc_helper_call(env, %" PRIu32 ", ", id);
            lo(c, op->a);
            fputs(", ", out);
            lo(c, op->b);
            fputs(", ", out);
            lo(c, op->c);
            fputs(")", out);
        }
        if (!unused || !c->reading) fprintf(out, ") & ir_mask(%s)", type_id(rty));
        fputs(ty == IR_V128 && !unused ? ", 0};\n" : ";\n", out);
        barrier_after(c);
        if (c->reading) helper_after(c, k);
        return;
    }
    case IR_EXIT_IF: {
        fputs("    if (", out);
        if (c->folded && op->a != IR_NONE && c->folded[op->a]) expression(c, op->a, 1);
        else lo(c, op->a);
        fputs(") ", out);
        if (op->aux == IR_TRAP_NONE) {
            go(c, op->imm, 0);
        } else if (c->reading) {
            fprintf(out, "{ rc_trap(%u, UINT64_C(0x%" PRIx64 ")); }", (unsigned)op->aux, c->b->insn_pc[op->insn]);
        } else {
            fputs("{ ", out);
            leave_out(c);
            fprintf(out, "%src_leave_trap(env, %u, UINT64_C(0x%" PRIx64 "), UINT64_C(0x%" PRIx64 ")); goto leave; }",
                    stale(c, LEAVE_FAULT), (unsigned)op->aux, c->b->insn_pc[op->insn], op->imm);
        }
        fputs("\n", out);
        return;
    }
    case IR_LOAD:
        if (c->framed && c->b->term.kind == IR_TERM_JUMP_IND && c->b->term.hint == IR_HINT_RETURN && c->b->term.target == k) {
            int64_t at;
            if (frame_at(c, op->a, &at) && at == 0) return; // the return address: the return is it
        }
        if (c->reading) {
            define(c, k);
            load_reading(c, k);
            fputs(";\n", out);
            return;
        }
        IrValue index;
        if (!held(c, op, &bit) && frame_named(c, op->a, ir_type_bytes(ty), &index)) {
            define(c, k);
            frame_name(c, op->a, ir_type_bytes(ty));
            fputs(";\n", out);
            return;
        }
        if (held(c, op, &bit) == 2) { // a local: the variable once it was stored, the memory before
            access(c, k, ir_type_bytes(ty), 0, 0);
            define(c, k);
            fprintf(out, "held & UINT64_C(0x%" PRIx64 ") ? local_%u : rc_load(p%" PRIu32 ", %u);\n", UINT64_C(1) << bit, bit, vn(c, k), ir_type_bytes(ty));
            return;
        }
        if (held(c, op, &bit)) { // the cell was stored in this run of the function: the variable has it
            define(c, k);
            fprintf(out, "saved_%u;\n    held &= ~UINT64_C(0x%" PRIx64 ");\n", bit, UINT64_C(1) << bit);
            return;
        }
        access(c, k, ir_type_bytes(ty), 0, 0);
        define(c, k);
        if (ty == IR_V128) fprintf(out, "rc_load_v128(p%" PRIu32 ");\n", vn(c, k));
        else fprintf(out, "rc_load(p%" PRIu32 ", %u);\n", vn(c, k), ir_type_bytes(ty));
        return;
    case IR_STORE:
        access(c, k, ir_type_bytes(sty), 1, 1);
        if (c->reading && held(c, op, &bit) == 2) {
            fprintf(out, "    local_%u = ", bit);
            lo(c, op->b);
            fputs(";\n", out);
            return;
        }
        if (c->reading) {
            int64_t at;
            if (held(c, op, &bit)) return; // the register is kept in a variable, not here
            if (frame_at(c, op->a, &at) && rc_frame_cell(c->frames, c->fi, at) && rc_frame_cell(c->frames, c->fi, at)->link) return; // the call is it
            unsigned n;
            if (is_int((IrType)sty) && own_arguments(c, op->a, ir_type_bytes(sty), &n)) {
                own_argument_to(c, n, ir_type_bytes(sty));
                lo(c, op->b);
                fputs(";\n", out);
                return;
            }
            IrValue index;
            if (frame_named(c, op->a, ir_type_bytes(sty), &index)) {
                fputs("    ", out);
                frame_name(c, op->a, ir_type_bytes(sty));
                fputs(" = ", out);
                lo(c, op->b);
                fputs(";\n", out);
                return;
            }
            fputs("    ", out);
            if (!field_name(c, k) && !element_name(c, k)) {
                fprintf(out, "mem%u(", 8 * ir_type_bytes(sty));
                lo(c, op->a);
                fputs(")", out);
            }
            fputs(" = ", out);
            uint32_t points = field_points(c, k);
            if (sty == IR_V128) vec(c, op->b);
            else if (points == UINT32_MAX) lo(c, op->b);
            else if (address_layout(c, op->b) == points) address(c, op->b);
            else if (op->b != IR_NONE && ir_is_plain_const(&c->b->ops[op->b]) && !c->b->ops[op->b].imm) fputs("0", out);
            else fprintf(out, "S%" PRIu32 "(", points), lo(c, op->b), fputs(")", out);
            fputs(";\n", out);
            return;
        }
        if (held(c, op, &bit) == 2) { // a local: the variable has it from here on
            fprintf(out, "    (void)p%" PRIu32 "; local_%u = (", vn(c, k), bit);
            lo(c, op->b);
            fprintf(out, ") & UINT64_C(0x%" PRIx64 "); held |= UINT64_C(0x%" PRIx64 "); rc_elided(env, ",
                    ir_type_bytes(sty) == 8 ? ~UINT64_C(0) : (UINT64_C(1) << (8 * ir_type_bytes(sty))) - 1, UINT64_C(1) << bit);
            lo(c, op->a);
            fprintf(out, ", local_%u, %u);\n", bit, ir_type_bytes(sty));
            return;
        }
        if (held(c, op, &bit)) { // the access is tested as the guest's would be; the store is not made
            fprintf(out, "    (void)p%" PRIu32 "; held |= UINT64_C(0x%" PRIx64 "); rc_elided(env, ", vn(c, k), UINT64_C(1) << bit);
            lo(c, op->a);
            fprintf(out, ", saved_%u, 8);\n", bit);
            return;
        }
        if (sty == IR_V128) {
            fprintf(out, "    rc_store_v128(p%" PRIu32 ", ", vn(c, k));
            vec(c, op->b);
            fputs(");\n", out);
        } else {
            fprintf(out, "    rc_store(p%" PRIu32 ", ", vn(c, k));
            lo(c, op->b);
            fprintf(out, ", %u);\n", ir_type_bytes(sty));
        }
        return;
    case IR_ATOMIC_RMW:
        access(c, k, ir_type_bytes(ty), 1, 0);
        define(c, k);
        fprintf(out, "rc_atomic_rmw(p%" PRIu32 ", (IrRmw)%" PRIu64 ", ", vn(c, k), op->imm);
        lo(c, op->b);
        fprintf(out, ", %u) & ir_mask(%s);\n", ir_type_bytes(ty), type_id(ty));
        return;
    case IR_CMPXCHG:
        access(c, k, ir_type_bytes(ty), 1, 0);
        define(c, k);
        fprintf(out, "rc_cmpxchg(p%" PRIu32 ", ", vn(c, k));
        lo(c, op->b);
        fputs(", ", out);
        lo(c, op->c);
        fprintf(out, ", %u) & ir_mask(%s);\n", ir_type_bytes(ty), type_id(ty));
        return;
    case IR_LOAD_STATE:
        if (own_arguments(c, op->a, ir_state_span_bytes(op->imm), &bit)) {
            for (uint32_t o = 0, all = ir_state_span_bytes(op->imm); o < all; o += 8)
                fprintf(out, "    rc_store(st + %" PRIu32 ", stack_%u, %" PRIu32 ");\n", ir_state_span_offset(op->imm) + o, 8 * bit + o, all - o < 8 ? all - o : 8);
            return;
        }
        barrier_before(c);
        access(c, k, ir_state_span_bytes(op->imm), 0, 0);
        fprintf(out, "    memcpy(st + %" PRIu32 ", p%" PRIu32 ", %" PRIu32 ");\n", ir_state_span_offset(op->imm), vn(c, k),
                ir_state_span_bytes(op->imm));
        barrier_after(c);
        return;
    case IR_STORE_STATE:
        barrier_before(c);
        if (op->b != IR_NONE) {
            fputs("    if (", out);
            lo(c, op->b);
            fputs(") {\n", out);
        } else {
            fputs("    {\n", out);
        }
        if (own_arguments(c, op->a, ir_state_span_bytes(op->imm), &bit)) {
            for (uint32_t o = 0, all = ir_state_span_bytes(op->imm); o < all; o += 8) {
                own_argument_to(c, bit + o / 8, all - o < 8 ? all - o : 8);
                fprintf(out, "rc_load(st + %" PRIu32 ", %" PRIu32 ");\n", ir_state_span_offset(op->imm) + o, all - o < 8 ? all - o : 8);
            }
            fputs("    }\n", out);
            return;
        }
        access(c, k, ir_state_span_bytes(op->imm), 1, 1);
        fprintf(out, "    memcpy(p%" PRIu32 ", st + %" PRIu32 ", %" PRIu32 ");\n    }\n", vn(c, k), ir_state_span_offset(op->imm),
                ir_state_span_bytes(op->imm));
        return;
    default: break;
    }
    if (ty == IR_VOID) return; // a pure operation without a value computes nothing
    define(c, k);
    if (c->folded) {
        expression(c, k, 1);
        fputs(";\n", out);
        return;
    }
    // Whether the expression is an integer or a vector, it becomes the result's kind as the
    // interpreter's to_v128 makes it: an integer the low lane, a vector its low lane.
    if (ty == IR_V128) {
        fputs("rc_as_v128(", out);
        (void)pure(c, op);
        fputs(");\n", out);
    } else {
        fputs("rc_as_u64(", out);
        (void)pure(c, op);
        fprintf(out, ") & ir_mask(%s);\n", type_id(ty));
    }
}

static void terminator(const Ctx *c);
static int flags_deferred(const Ctx *c, uint32_t k);
static int vector_at(const RcStack *st, uint32_t offset);

// ---- The reading form's variables, held to the run (RC_LEVEL_NAMES) ----------------------------
//
// The reading form names a register's values by variables (webs_build): which writers are one
// variable, which variable only copies another and is that one, which is written nowhere but where
// its value is computed. The code that runs keeps a register a variable; beside it, it keeps what
// each of the reading form's variables would hold (`w[N]`, and `known[N]`: it was given a value in this
// run of the function), written exactly where the reading form's text writes the variable, and at
// each read of a register tests that the variable the reading form names there holds what the
// register does (rc_check). A wrong variable then counts, as a wrong callee does.

static uint32_t name_of(const Ctx *c, const Slot *s, RcValue w) {
    return s && web_register(s) && !hidden(c, s) && w != RC_NO_VALUE ? c->names[w] : 0;
}
// Before operation k: a read of a register.
static void names_read(const Ctx *c, uint32_t k) {
    const IrOp *op = &c->b->ops[k];
    const Slot *s = op->op == IR_GET ? slot_local(c, op) : NULL;
    uint32_t n = name_of(c, s, s ? c->values->ssa.reach[c->values->ssa.base[c->bi] + k] : RC_NO_VALUE);
    if (n) fprintf(c->out, "    RC_NAMED(%" PRIu32 ", %s, 0x%" PRIx64 ");\n", n, s->name, c->b->pc);
}
// Before statement k (the block's nops: its end): a read that is written where it is used is
// read there by the text, so the variable holds the register up to the last of those statements.
static void names_read_late(const Ctx *c, uint32_t k) {
    for (uint32_t j = 0; c->last_user && c->folded && j < k && j < c->b->nops; ++j) {
        const IrOp *op = &c->b->ops[j];
        if (op->op != IR_GET || !c->folded[j] || c->last_user[j] != k || !c->values->ssa.live[c->values->ssa.base[c->bi] + j]) continue;
        const Slot *s = slot_local(c, op);
        uint32_t n = name_of(c, s, s ? c->values->ssa.reach[c->values->ssa.base[c->bi] + j] : RC_NO_VALUE);
        if (n) fprintf(c->out, "    RC_NAMED(%" PRIu32 ", %s, 0x%" PRIx64 ");\n", n, s->name, c->b->pc);
    }
}
// What operation k (or, k the block's nops, what the block ends with) leaves in the registers it
// does not keep: the reading form writes a call's result into its variable and nothing else, so
// the result's variable (`result`: its register's offset, or UINT32_MAX for none) is given the
// register and every other is no longer known.
static void names_after(const Ctx *c, uint32_t k, uint32_t result) {
    const RcSsa *ssa = &c->values->ssa;
    RcValue nops = ssa->base[c->f->nblocks];
    for (size_t d = 0; d < ssa->ndefs; ++d) {
        const RcDef *def = &ssa->defs[d];
        if (def->kind != RC_DEF_AFTER || def->block != c->bi || def->op != k) continue;
        const Slot *s = NULL;
        for (size_t i = 0; i < c->nslots && !s; ++i)
            if (c->slots[i].offset == c->values->slots.slots[def->slot].offset && c->slots[i].bytes == c->values->slots.slots[def->slot].bytes) s = &c->slots[i];
        uint32_t n = name_of(c, s, nops + (RcValue)d);
        if (!n) continue;
        if (result != UINT32_MAX) {
            if (s->offset == result) fprintf(c->out, " RC_NAME(%" PRIu32 ", %s);", n, s->name);
            continue;
        }
        if (c->names_before[d] != RC_NO_VALUE && rc_stack_carried(c->stack, c->fi, def)) continue; // kept: the variable it was
        fprintf(c->out, "    known[%" PRIu32 "] = 0;\n", n);
    }
}
// The value of operation a is one the reading form gives its variable where it is computed, and
// this code has it a statement: the variable's number, or 0.
static uint32_t name_at_value(const Ctx *c, uint32_t a) {
    RcValue base = c->values->ssa.base[c->bi];
    uint32_t put = c->value_put[base + a];
    if (!put || c->web_copy[put - 1] != 2 || (c->folded && c->folded[a]) || c->b->ops[put - 1 - base].op != IR_PUT) return 0;
    return name_of(c, slot_local(c, &c->b->ops[put - 1 - base]), put - 1);
}
// After statement k (the block's nops: its end): the reading form reads such a value as its
// variable up to the last statement that uses it, so there the variable still holds it.
static void names_used(const Ctx *c, uint32_t k) {
    for (uint32_t a = 0; c->last_user && a < k && a < c->b->nops; ++a) {
        uint32_t n = c->last_user[a] == k ? name_at_value(c, a) : 0;
        if (!n) continue;
        fprintf(c->out, "    RC_NAMED(%" PRIu32 ", ", n);
        lo(c, a);
        fprintf(c->out, ", 0x%" PRIx64 ");\n", c->b->pc);
    }
}
// After operation k: a PUT the reading form writes, or what a helper leaves.
static void names_written(const Ctx *c, uint32_t k) {
    const IrOp *op = &c->b->ops[k];
    names_used(c, k);
    if (op->op == IR_CALL || op->op == IR_CALL_IF || op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE) names_after(c, k, UINT32_MAX);
    const Slot *s = op->op == IR_PUT ? slot_local(c, op) : NULL;
    RcValue w = c->values->ssa.base[c->bi] + k;
    uint32_t n = name_of(c, s, w);
    // A value the reading form gives its variable where it is computed: there, not at the PUT
    // (when this code has the value a statement of its own).
    IrValue a = op->op == IR_PUT ? written_as(c->b, op->a) : IR_NONE;
    int at_value = n && a != IR_NONE && c->value_put[c->values->ssa.base[c->bi] + a] == w + 1 && name_at_value(c, a);
    if (n && c->web_copy[w] != 1 && !at_value) fprintf(c->out, "    RC_NAME(%" PRIu32 ", %s);\n", n, s->name);
    uint32_t m = name_at_value(c, k);
    if (m) {
        fprintf(c->out, "    RC_NAME(%" PRIu32 ", ", m);
        lo(c, k);
        fputs(");\n", c->out);
    }
}
// The variables, declared: one the function is entered with holds its register when the function
// is entered at its entry.
static void names_declare(const Ctx *c) {
    uint32_t n = c->values->ssa.base[c->f->nblocks] + (uint32_t)c->values->ssa.ndefs;
    fprintf(c->out, "    uint64_t w[%" PRIu32 "] = {0};\n    unsigned char known[%" PRIu32 "] = {0};\n", c->nwebs + 1, c->nwebs + 1);
    for (uint32_t w = 1; w <= c->nwebs; ++w) {
        int used = 0;
        for (uint32_t x = 0; x < n && !used; ++x) used = c->names[x] == w;
        const Slot *s = &c->slots[c->web_slot[w]];
        if (used && !hidden(c, s) && c->web_entered[w]) fprintf(c->out, "    w[%" PRIu32 "] = %s; known[%" PRIu32 "] = whole;\n", w, s->name, w);
    }
}

// The block c->b: its operations. `folded` and `room` are the function's (c->most + 1 bytes, and
// three times as many words).
static void statements(Ctx *c, uint8_t *folded, uint32_t *room) {
    FILE *out = c->out;
    uint32_t insn = UINT32_MAX;
    if (folded) fold(c, folded, room, room + c->most + 1, room + 2 * (c->most + 1)), c->folded = folded, c->last_user = room + c->most + 1;
    for (uint32_t k = 0; k < c->b->nops; ++k) {
        c->at = k;
        if (c->values && !c->values->ssa.live[c->values->ssa.base[c->bi] + k]) continue; // nothing needs it
        if (c->names) names_read(c, k);
        if (c->names && !(folded && folded[k])) names_read_late(c, k);
        if (folded && folded[k]) continue;                                               // written where it is used
        if (c->unread && c->unread[c->values->ssa.base[c->bi] + k]) continue;            // nobody reads it
        if (!c->reading && c->b->ops[k].insn != insn && c->b->ops[k].op != IR_NOP) {
            insn = c->b->ops[k].insn;
            fprintf(out, "    // %" PRIx64 "\n", c->b->insn_pc[insn]);
        }
        if (!flags_deferred(c, k)) operation(c, k);
        if (c->names) names_written(c, k);
    }
    if (c->names) names_read_late(c, c->b->nops), names_used(c, c->b->nops), names_after(c, c->b->nops, UINT32_MAX);
    c->at = c->b->nops;
}

// And how it ends.
static void body(Ctx *c, uint8_t *folded, uint32_t *room) {
    statements(c, folded, room);
    terminator(c);
}

// A branch's side at pc is written by going on in the text (a conditional's body or else part,
// or what follows it): when the side is a block copied for going on elsewhere, its statements here.
static void through(const Ctx *c, uint64_t pc) {
    uint32_t i = rc_func_block_index(c->f, pc);
    if (!c->structure || i >= c->f->nblocks || c->structure->copied[i] != 2) return;
    Ctx d = *c;
    d.bi = i;
    d.b = c->f->blocks[i];
    d.fb = c->plan ? &c->plan->blocks[i] : NULL;
    statements(&d, c->spare, c->spare_room);
}

static void terminator(const Ctx *c) {
    const IrTerm *t = &c->b->term;
    FILE *out = c->out;
    fputs("    ", out);
    switch ((IrTermKind)t->kind) {
    case IR_TERM_BRANCH: {
        const RcScope *scope = c->structure ? rc_structure_if(c->structure, c->bi) : NULL;
        int folds = c->folded && t->cond != IR_NONE && c->folded[t->cond];
        fputs(scope && scope->negate ? "if (!(" : "if (", out);
        if (folds) expression(c, t->cond, c->structure ? 0 : 1);
        else lo(c, t->cond);
        if (scope) { // the conditional's body follows, inside this block's braces
            fputs(scope->negate ? ")) {\n" : ") {\n", out);
            through(c, scope->negate ? t->pc_false : t->pc);
            return;
        }
        if (c->structure && rc_func_block(c->f, t->pc) && rc_func_block(c->f, t->pc_false)) {
            // Only the side that does not go on is written.
            int yes = rc_structure_go(c->structure, c->bi, rc_func_block_index(c->f, t->pc), c->reading) == RC_GO_ON;
            int no = rc_structure_go(c->structure, c->bi, rc_func_block_index(c->f, t->pc_false), c->reading) == RC_GO_ON;
            if (yes != no) {
                fputs(yes ? " == 0) " : ") ", out);
                go(c, yes ? t->pc_false : t->pc, 0);
                break;
            }
        }
        fputs(") ", out);
        go(c, t->pc, 0);
        fputs(" else ", out);
        go(c, t->pc_false, 0);
        break;
    }
    case IR_TERM_JUMP_IND:
        // An indirect jump leaves the function, wherever it goes: a block of this function is
        // entered again from outside, with the state whole. So the function's edges are all direct
        // (what its values are computed over, ssa.h), and whoever runs it knows without the
        // function's blocks when it is left.
        if (c->reading) {
            if (t->hint == IR_HINT_RETURN) {
                reading_return(c);
            } else {
                if (t->hint == IR_HINT_CALL && c->own) {
                    // Then on to where it returns, which need not be what the text has next.
                    int never = reading_never(c, rc_block_end(c->b));
                    reading_call_by_address(c, t->target, never);
                    reading_on(c, rc_block_end(c->b), never);
                    break;
                }
                if (c->own && rc_stack_tail_by_address(c->stack, c->fi, c->bi)) {
                    reading_tail_by_address(c, t->target);
                    break;
                }
                if (c->own && rc_stack_goes_back(c->stack, c->fi, c->bi)) {
                    const Slot *s = slot_at(c, program_result(c));
                    fputs("rc_go_back(", out);
                    lo(c, t->target);
                    fputs(", ", out);
                    if (s) var_number(c, s, end_of(c, s));
                    else fputs("0", out);
                    fputs(");", out);
                    break;
                }
                // Where a run saw it go and the function's own code is: the cases of a switch
                // on the address (structure.h); anywhere else is the default.
                // Where a run saw it go and the function's own code is but the switch does not hold
                // (a block other ways lead to as well, or one written again where it is jumped to)
                // is a case that goes there.
                int cases = t->hint == IR_HINT_NONE && c->structure && rc_structure_switch(c->structure, c->bi);
                int others = 0;
                // The cases are all there are (switch.h), and each is here: nothing is left to jump to.
                const RcJump *by_table = t->hint == IR_HINT_NONE ? rc_func_jump(c->f, c->b->pc) : NULL;
                int whole = c->structure && by_table && by_table->all;
                for (size_t k = 0; whole && k < by_table->n; ++k) whole = rc_func_block(c->f, by_table->at[k]) != NULL;
                for (uint32_t e = c->f->out[c->bi]; t->hint == IR_HINT_NONE && c->structure && e < c->f->out[c->bi + 1]; ++e)
                    others += c->f->edges[e].kind == RC_EDGE_ADDRESS && !(cases && c->structure->is_case[c->f->edges[e].to]);
                if (cases || others) {
                    fputs("switch (", out);
                    lo(c, t->target);
                    fputs(") {\n    default: ", out);
                }
                if (whole && (cases || others)) {
                    fputs("rc_never();", out);
                } else {
                    fprintf(out, "%s%s(", t->hint == IR_HINT_CALL ? "rc_call" : reading_out(c)[0] ? (reading_out(c)[7] ? "return (void *)rc_jump" : "return rc_jump") : "rc_jump",
                            t->hint != IR_HINT_CALL && reading_vector(c) ? "_vector" : "");
                    lo(c, t->target);
                    fputs((cases || others) && !reading_out(c)[0] ? "); return;" : ");", out);
                }
                for (uint32_t e = c->f->out[c->bi]; others && e < c->f->out[c->bi + 1]; ++e) {
                    const RcEdge *g = &c->f->edges[e];
                    if (g->kind != RC_EDGE_ADDRESS || (cases && c->structure->is_case[g->to])) continue;
                    uint64_t pc = c->f->blocks[g->to]->pc;
                    RcGo how = rc_structure_go(c->structure, c->bi, g->to, c->reading);
                    fprintf(out, "\n    case UINT64_C(0x%" PRIx64 "): ", pc);
                    // Inside the switch's braces a `break` would be the switch's.
                    if (how == RC_GO_COPY || how == RC_GO_CONTINUE || how == RC_GO_NEVER) fputs("{ ", out), jump(c, pc, 0), fputs("}", out);
                    else fprintf(out, "goto L_%" PRIx64 ";", pc);
                }
                if (others && !cases) fputs("\n    }", out);
            }
            break;
        }
        if (c->own && t->hint == IR_HINT_RETURN) { // the function did what it is taken to do
            uint32_t sp = c->f->guest->stack_offsets[0];
            fputs("{ if (whole) {", out);
            for (size_t i = 0; i < c->nslots; ++i) {
                const Slot *s = &c->slots[i];
                if (!entry_kept(c, s)) continue;
                if (s->offset == sp) fprintf(out, " rc_check(env, %s == in_%s + UINT64_C(%" PRId64 "), UINT64_C(0x%" PRIx64 "));", s->name, s->name, c->own->returns.plus, c->b->pc);
                else fprintf(out, " rc_check(env, %s == in_%s, UINT64_C(0x%" PRIx64 "));", s->name, s->name, c->b->pc);
            }
            fputs(" } }\n    ", out);
        }
        fputs("{ ", out);
        leave_out(c);
        fprintf(out, "%senv->exit.hint = %u; rc_leave(env, IR_EXIT_JUMP, ",
                stale(c, t->hint == IR_HINT_CALL ? LEAVE_CALL : t->hint == IR_HINT_RETURN ? LEAVE_RETURN : LEAVE_OTHER),
                (unsigned)t->hint);
        lo(c, t->target);
        fputs("); goto leave; }", out);
        break;
    case IR_TERM_SYSCALL:
        if (c->reading) {
            reading_left(c, reading_syscall(c));
            fputs("\n    ", out);
            if (!rc_func_block(c->f, t->pc)) reading_call(c, t->pc, 1, 0);
            else if (c->structure) fputs("{ ", out), jump(c, t->pc, 1), fputs("}", out);
            else fprintf(out, "goto L_%" PRIx64 ";", t->pc);
            break;
        }
        leave_out(c);
        fprintf(out, "rc_leave(env, IR_EXIT_SYSCALL, UINT64_C(0x%" PRIx64 ")); goto leave;", t->pc);
        break;
    case IR_TERM_TRAP:
        if (c->reading) {
            fprintf(out, "rc_trap(%u, UINT64_C(0x%" PRIx64 "));", (unsigned)t->trap, t->pc);
            break;
        }
        leave_out(c);
        fprintf(out, "%src_leave_trap(env, %u, UINT64_C(0x%" PRIx64 "), UINT64_C(0x%" PRIx64 ")); goto leave;",
                stale(c, LEAVE_FAULT), (unsigned)t->trap, t->pc, t->info);
        break;
    default:
        if (t->hint == IR_HINT_CALL) call_direct(c, t->pc, rc_block_end(c->b)); // a call of itself too
        else go(c, t->pc, t->hint);
        break;
    }
    fputs("\n", out);
}

void rc_emit_c_begin(RcEmitC *e, FILE *out, RcLevel level) {
    memset(e, 0, sizeof *e);
    e->out = out;
    e->level = level;
    fprintf(out, "// Written by the recompiler (runtime/recompiler/emit_c.c): %s.\n",
            level == RC_LEVEL_STRUCTURE     ? "only what is needed, a value written where it is used, loops and conditionals"
            : level == RC_LEVEL_EXPRESSIONS ? "only what is needed, a value written where it is used"
            : level == RC_LEVEL_VALUES ? "registers in variables, only what is needed; the flags right where they are read"
            : level == RC_LEVEL_FLAGS  ? "registers in variables, flags where they are needed"
            : level == RC_LEVEL_LOCALS ? "registers in variables"
                                       : "registers in the state");
    fputs(
          "#include \"recompiler/emitted.h\"\n\n"
          "static inline int rc_v128_eq(IrV128 a, IrV128 b) { return a.lo == b.lo && a.hi == b.hi; }\n"
          "static inline IrV128 rc_v128_of_u64(uint64_t x) { return (IrV128){x, 0}; }\n"
          "static inline IrV128 rc_v128_of_v128(IrV128 x) { return x; }\n"
          "static inline uint64_t rc_u64_of_u64(uint64_t x) { return x; }\n"
          "static inline uint64_t rc_u64_of_v128(IrV128 x) { return x.lo; }\n"
          "#define rc_as_v128(...) _Generic((__VA_ARGS__), IrV128: rc_v128_of_v128, default: rc_v128_of_u64)((__VA_ARGS__))\n"
          "#define rc_as_u64(...) _Generic((__VA_ARGS__), IrV128: rc_u64_of_v128, default: rc_u64_of_u64)((__VA_ARGS__))\n"
          "#define u8(x) ((uint64_t)(uint8_t)(x))\n#define u16(x) ((uint64_t)(uint16_t)(x))\n"
          "#define u32(x) ((uint64_t)(uint32_t)(x))\n\n",
          out);
}

// The variables of the cells the function holds: a saved register's is what it was entered with.
static void cells_declare(const Ctx *c, unsigned nheld) {
    for (unsigned n = 0; n < nheld; ++n) {
        const RcCell *cell = variable(c, n);
        if (cell->kind == RC_CELL_LOCAL) fprintf(c->out, "    uint64_t local_%u = 0; // %u bytes at %" PRId64 "\n", n, (unsigned)cell->bytes, cell->at);
        else if (!c->reading || !c->named || c->named[c->nslots + n]) fprintf(c->out, "    const uint64_t saved_%u = %s;\n", n, saved_name(c, cell->saved));
    }
}

// ---- The reading form: what nobody reads -------------------------------------------------------
//
// The code that runs keeps every register as the guest has it wherever somebody else may look.
// The reading form is C: a register is a variable, and an assignment nothing reads is not
// written. Who reads: a later operation of the function that is itself written, and whoever the
// function hands the register to where it leaves (stack.h's leaves: what a callee takes, hands on
// or may use, what the function gives its callers; somebody unknown, all but what callees keep).
// So a register that is saved, used and restored is a plain variable, and one that is only saved
// and restored is not there. The same pass says which values are not written because all that
// used them is not, and which variables are read before the function assigns them.

static void used_by(uint8_t *used, IrValue v, uint32_t k) {
    if (v != IR_NONE && v < k) used[v] = 1;
}

// `bi`: the block that ends so, or UINT32_MAX for a leave that is no call of a function known.
static void reading_handed(const Ctx *c, const RcLeave *leave, uint32_t bi, uint8_t *live) {
    const RcFuncStack *to = leave->callee != RC_NO_FUNC ? &c->stack->funcs[leave->callee] : NULL;
    size_t passed = to && bi != UINT32_MAX ? rest_passed(c, bi, to) : 0;
    for (size_t at = 0; passed && at < c->stack->passing; ++at) { // the callee's arguments after its named ones
        if (!rc_stack_bit(to->rest, c->stack->order[at])) continue;
        if (slot_at(c, c->stack->order[at])) live[slot_at(c, c->stack->order[at]) - c->slots] = 1;
        passed--;
    }
    for (size_t k = to && bi != UINT32_MAX ? vectors_passed(c, bi, to) : 0; k-- > 0;) live[slot_at(c, to->rest_vectors[k]) - c->slots] = 1;
    for (size_t q = 0; q < c->nslots; ++q) {
        const Slot *s = &c->slots[q];
        if (!s->local || s->flag) continue;
        if (rc_stack_may_hand(c->stack, leave, s) || (c->reading && read_past(c, leave, s))) live[q] = 1;
    }
}

// One block, backwards from what is read after it (live, by slot); with `unread`, says what is not written.
static void reading_block(Ctx *c, size_t i, uint8_t *live, uint8_t *used, uint8_t *unread) {
    const RcFunc *f = c->f;
    const IrBlock *b = f->blocks[i];
    uint32_t sp = f->guest->stack_offsets[0];
    unsigned bit;
    int64_t at;
    c->b = b, c->bi = (uint32_t)i;
    const IrFlagsBlock *fb = c->plan ? &c->plan->blocks[i] : NULL;
    memset(used, 0, b->nops + 1);
    if (b->term.kind == IR_TERM_BRANCH && b->term.cond != IR_NONE) used[b->term.cond] = 1;
    if (b->term.kind == IR_TERM_JUMP_IND && b->term.target != IR_NONE) used[b->term.target] = 1;
    for (uint32_t k = b->nops; k-- > 0;) {
        const IrOp *op = &b->ops[k];
        RcValue v = c->values->ssa.base[i] + k;
        int gone = 0, marked = fb && fb->recipe && (fb->mark[k] & (IR_FLAGS_PUT | IR_FLAGS_ONLY));
        const Slot *slot = op->op == IR_GET || op->op == IR_PUT ? slot_local(c, op) : NULL;
        size_t q = slot ? (size_t)(slot - c->slots) : 0;
        if (!c->values->ssa.live[v]) {
            if (unread) unread[v] = 1;
            continue;
        }
        switch ((IrOpcode)op->op) {
        case IR_PUT:
            if (!slot || marked || slot->flag) used_by(used, op->a, k);
            else if (c->framed && (slot->offset == sp || (c->alias && c->alias[q]))) gone = 1;
            else if (!live[q]) gone = 1;
            else live[q] = 0, used_by(used, op->a, k);
            break;
        case IR_GET:
            if (!slot) break;
            if (marked || slot->flag) live[q] = 1;
            else if (!used[k]) gone = 1;
            else if (!frame_at(c, k, &at)) live[q] = 1;
            break;
        case IR_LOAD:
            if (!used[k] && !marked) gone = 1;
            else if (held(c, op, &bit) == 2) live[c->nslots + bit] = 1;
            else if (!held(c, op, &bit)) {
                IrValue index;
                if (!frame_named(c, op->a, ir_type_bytes((IrType)op->ty), &index)) used_by(used, op->a, k);
                else if (index != IR_NONE) used_by(used, index, k);
            }
            break;
        case IR_STORE:
            if (held(c, op, &bit) == 1) gone = 1;
            else if (held(c, op, &bit) == 2 && !live[c->nslots + bit]) gone = 1; // a local nobody loads after (a push to align)
            else if (held(c, op, &bit) == 2) live[c->nslots + bit] = 0, used_by(used, op->b, k);
            else if (frame_at(c, op->a, &at) && rc_frame_cell(c->frames, c->fi, at) && rc_frame_cell(c->frames, c->fi, at)->link) gone = 1;
            else {
                IrValue index;
                if (!held(c, op, &bit) && !frame_named(c, op->a, ir_type_bytes((IrType)op->sty), &index)) used_by(used, op->a, k);
                else if (!held(c, op, &bit) && index != IR_NONE) used_by(used, index, k);
                used_by(used, op->b, k);
            }
            break;
        case IR_CALL: case IR_CALL_IF: case IR_LOAD_STATE: case IR_STORE_STATE: // they see the state: what they may touch is written first
            for (size_t x = 0; x < c->nslots; ++x)
                live[x] |= c->slots[x].local && (rc_slot_read_by(&c->slots[x], c->b, op) || rc_slot_written_by(&c->slots[x], c->b, op));
            used_by(used, op->a, k), used_by(used, op->b, k), used_by(used, op->c, k);
            break;
        case IR_EXIT_IF: {
            int inside = 0;
            for (uint32_t e = f->out[i]; e < f->out[i + 1]; ++e)
                if (f->edges[e].op == k && f->edges[e].kind == RC_EDGE_EXIT_IF) {
                    inside = 1;
                    for (size_t x = 0; x < c->nslots + 64; ++x) live[x] |= c->reading_in[f->edges[e].to * (c->nslots + 64) + x];
                }
            if (!inside) reading_handed(c, &(RcLeave){.callee = RC_NO_FUNC, .unknown = 1}, UINT32_MAX, live);
            used_by(used, op->a, k), used_by(used, op->b, k), used_by(used, op->c, k);
            break;
        }
        case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_NOP:
            used_by(used, op->a, k), used_by(used, op->b, k), used_by(used, op->c, k);
            break;
        default: // a value of its operands
            if (!used[k] && !marked) gone = 1;
            else if (!frame_at(c, k, &at)) {
                IrValue operands[3];
                operands_written(c, k, operands);
                used_by(used, operands[0], k), used_by(used, operands[1], k), used_by(used, operands[2], k);
            }
        }
        if (gone && unread) unread[v] = 1;
    }
}

// unread[]: by value of the function (zeroed); entry_read[]: by slot. 0, or -1 without memory.
static int reading_live(const Ctx *c0, unsigned nheld, uint8_t *unread, uint8_t *entry_read, uint8_t *call_result) {
    Ctx c = *c0;
    const RcFunc *f = c.f;
    size_t n = c.nslots + 64, most = 0; // by slot, then the local variables (variable())
    for (size_t i = 0; i < f->nblocks; ++i) most = f->blocks[i]->nops > most ? f->blocks[i]->nops : most;
    uint8_t *in = calloc(f->nblocks + 1, n), *used = malloc(most + 1), *handed = calloc(f->nblocks + 1, n);
    if (!in || !used || !handed) return free(in), free(used), free(handed), -1;
    uint8_t *live = in + f->nblocks * n;
    c.whole = nheld != 0, c.reading_in = in;
    size_t site = 0;
    for (size_t i = 0; i < f->nblocks; ++i) { // what each block's end hands over
        RcLeave leave;
        if (!rc_stack_leave(c.stack, c.fi, i, &site, &leave)) continue;
        reading_handed(&c, &leave, (uint32_t)i, handed + i * n);
        const RcFuncStack *callee = leave.callee != RC_NO_FUNC ? &c.stack->funcs[leave.callee] : NULL;
        int64_t starts;
        c.bi = (uint32_t)i;
        for (unsigned k = 0; k < 64 && callee && callee->returns.kind == RC_SP_PLUS && callee_starts(&c, &starts); ++k) // its arguments on the stack
            if (callee->stack_takes >> k & 1 && local_word(&c, starts + callee->returns.plus + 8 * (int64_t)k) >= 0)
                handed[i * n + c.nslots + (size_t)local_word(&c, starts + callee->returns.plus + 8 * (int64_t)k)] = 1;
        const Slot *through = callee ? stack_through(&c, callee) : NULL;
        if (through) handed[i * n + (size_t)(through - c.slots)] = 1;
    }
    for (int more = 1, last = 0; more || !last;) { // to a fixed point, then once more to say what is not written
        last = !more;
        more = 0;
        for (size_t i = f->nblocks; i-- > 0;) {
            memcpy(live, handed + i * n, n);
            for (uint32_t e = f->out[i]; e < f->out[i + 1]; ++e)
                if (f->edges[e].op == f->blocks[i]->nops)
                    for (size_t x = 0; x < n; ++x) live[x] |= in[f->edges[e].to * n + x];
            reading_block(&c, i, live, used, last ? unread : NULL);
            if (!last && memcmp(in + i * n, live, n)) memcpy(in + i * n, live, n), more = 1;
        }
        if (last) break;
    }
    memcpy(entry_read, in + rc_func_block_index(f, f->entry) * n, c.nslots);
    uint32_t r = program_result(&c);
    const Slot *into = r == UINT32_MAX ? NULL : slot_at(&c, r);
    for (size_t i = 0; into && i < f->nblocks; ++i) { // a call by address whose result is read where it returns to
        const IrBlock *b = f->blocks[i];
        if (b->term.kind == IR_TERM_JUMP_IND && b->term.hint == IR_HINT_CALL && rc_func_block(f, rc_block_end(b)))
            call_result[i] = in[rc_func_block_index(f, rc_block_end(b)) * n + (size_t)(into - c.slots)];
    }
    free(in), free(used), free(handed);
    return 0;
}

// The reading form's head: the signature, the function's other registers as variables (one read
// as the function was entered with it says so), and the saved registers kept off the stack.
static int rest_vector(const RcFuncStack *st, uint32_t offset) {
    for (size_t k = 0; k < st->nrest_vectors; ++k)
        if (st->rest_vectors[k] == offset) return 1;
    return 0;
}

static void reading_head(const Ctx *c, unsigned nheld) {
    FILE *out = c->out;
    char last[64];
    signature(out, c->stack, c->types, c->records, c->fi, last);
    fputs(" {\n", out);
    if (c->plan) fputs("    unsigned fl = 0;\n    uint64_t fl0 = 0, fl1 = 0;\n", out);
    // A variable read before the C assigns it starts as the register was at entry (reading_live).
    for (size_t i = 0; i < c->nslots; ++i) {
        const Slot *s = &c->slots[i];
        if (!s->local || hidden(c, s)) continue;
        if (rc_stack_rest(c->stack, c->fi, s->offset) || rest_vector(c->own, s->offset)) continue; // one of the arguments after the named ones: below
        if ((s->bytes == 8 || s->v128) && rc_stack_bit(c->own->takes, s->offset)) { // a parameter
            if (param_narrowed(c->stack, c->types, c->fi, s->offset)) fprintf(out, "    uint64_t %s = a_%s;\n", s->name, register_name(c, s->offset));
            continue;
        }
        // A saved register's variable that the text names is the register as entered.
        int kept = 0;
        for (unsigned k = 0; k < nheld && s->bytes == 8 && !s->v128; ++k)
            kept |= variable(c, k)->kind != RC_CELL_LOCAL && variable(c, k)->saved == s->offset && (!c->named || c->named[c->nslots + k]);
        if (c->named && !c->named[i] && !kept) continue; // the text does not name it
        fprintf(out, "    %s %s", s->v128 ? "IrV128" : "uint64_t", s->name);
        if (!c->entry_read || c->entry_read[i] || kept) {
            if (s->offset == c->f->guest->stack_offsets[0] && s->bytes == 8) fprintf(out, " = rc_entry_stack(%s, %" PRIu32 ")", register_name(c, s->offset), s->offset);
            else if (s->bytes == 8 || s->v128) fprintf(out, " = rc_entry%s(%s, %" PRIu32 ")", s->v128 ? "_vector" : "", register_name(c, s->offset), s->offset);
            else fprintf(out, " = rc_load(st + %" PRIu32 ", %" PRIu32 ")", s->offset, s->bytes);
        }
        fputs(";\n", out);
    }
    // The arguments after the named ones, in the order they are passed: the function keeps them
    // all, however many the call wrote.
    if (c->own->rest) {
        size_t n = 0, read = 0;
        for (size_t at = 0; at < c->stack->passing; ++at) {
            const Slot *s = rc_stack_bit(c->own->rest, c->stack->order[at]) ? slot_at(c, c->stack->order[at]) : NULL;
            if (!s || (s->local && (!c->named || c->named[s - c->slots]) && (!c->entry_read || c->entry_read[s - c->slots]))) read = rc_stack_bit(c->own->rest, c->stack->order[at]) ? n + 1 : read;
            n += rc_stack_bit(c->own->rest, c->stack->order[at]);
        }
        if (read || c->own->nrest_vectors) fprintf(out, "    va_list rest;\n    va_start(rest, %s);\n", last);
        for (size_t k = 0; k < c->own->nrest_vectors; ++k) { // as many as the call said, and they come first
            const Slot *s = slot_at(c, c->own->rest_vectors[k]);
            int named = s && (!c->named || c->named[s - c->slots]);
            if (named) fprintf(out, "    IrV128 %s = vectors > %zu ? rc_of_double(va_arg(rest, double)) : rc_entry_vector(%s, %" PRIu32 ");\n", s->name, k, register_name(c, s->offset), s->offset);
            else fprintf(out, "    if (vectors > %zu) (void)va_arg(rest, double);\n", k);
        }
        n = 0;
        for (size_t at = 0; at < c->stack->passing; ++at) {
            uint32_t o = c->stack->order[at];
            if (!rc_stack_bit(c->own->rest, o)) continue;
            const Slot *s = slot_at(c, o);
            int named = s && s->local && (!c->named || c->named[s - c->slots]);
            if (!s) fprintf(out, "    uint64_t p_%s = va_arg(rest, uint64_t);\n", register_name(c, o)); // not the function's: handed on (rest_passed)
            else if (named && n < read && (!c->entry_read || c->entry_read[s - c->slots])) fprintf(out, "    uint64_t %s = va_arg(rest, uint64_t);\n", s->name);
            else {
                if (n < read) fputs("    (void)va_arg(rest, uint64_t);\n", out);
                if (named) fprintf(out, "    uint64_t %s;\n", s->name);
            }
            n++;
        }
        if (read || c->own->nrest_vectors) fputs("    va_end(rest);\n", out);
    }
    uint32_t unnamed = unnamed_result(c);
    if (unnamed != UINT32_MAX) {
        fprintf(out, "    uint64_t r_%s", register_name(c, unnamed));
        if (unnamed_from_entry(c, unnamed)) fprintf(out, " = rc_entry(%s, %" PRIu32 ")", register_name(c, unnamed), unnamed);
        fputs(";\n", out);
    }
    cells_declare(c, nheld);
    if (c->own->again) fputs("    const uint64_t back = rc_back();\n", out);
    for (size_t site = 0; site < c->f->ncalls; ++site) {
        uint32_t callee = c->f->calls[site].indirect ? RC_NO_FUNC : rc_program_func(c->stack->v->p, c->f->calls[site].target);
        if (callee != RC_NO_FUNC && c->stack->funcs[callee].again)
            fprintf(out, "    rc_mark here_%" PRIx64 ";\n", c->f->blocks[c->f->calls[site].block]->pc);
    }
    for (size_t i = 0; c->framed && i < c->frames->funcs[c->fi].nobjects; ++i) {
        const RcObject *o = &c->frames->funcs[c->fi].objects[i];
        if (o->scalar && o->bytes == 8 && local_word(c, o->at) >= 0 && c->body_text) { // held in a variable here (frame.h: `argument`)
            char name[32];
            int n = snprintf(name, sizeof name, "frame_%" PRId64, -o->at);
            const char *at = c->body_text;
            while ((at = strstr(at, name)) != NULL && at[n] >= '0' && at[n] <= '9') at += n;
            if (!at) continue; // and the text does not name where it is
        }
        if (o->scalar) fprintf(out, "    uint%u_t frame_%" PRId64 ";\n", 8 * o->bytes, -o->at);
        else if (o->element > 1) fprintf(out, "    uint%u_t frame_%" PRId64 "[%" PRIu32 "];\n", 8 * o->element, -o->at, o->bytes / o->element);
        else if (o->record) {
            const RcFrame *fr = &c->frames->funcs[c->fi];
            int64_t at = o->at;
            fputs("    struct {", out);
            for (size_t k = 0; k < fr->ncells; ++k) {
                const RcCell *cell = &fr->cells[k];
                if (cell->at < o->at || cell->at >= o->at + (int64_t)o->bytes) continue;
                if (cell->at > at) fprintf(out, " unsigned char pad_%" PRId64 "[%" PRId64 "];", at - o->at, cell->at - at);
                fprintf(out, " uint%u_t f_%" PRId64 ";", 8 * cell->bytes, cell->at - o->at);
                at = cell->at + (int64_t)cell->bytes;
            }
            if (at < o->at + (int64_t)o->bytes) fprintf(out, " unsigned char pad_%" PRId64 "[%" PRId64 "];", at - o->at, o->at + (int64_t)o->bytes - at);
            fprintf(out, " } __attribute__((packed)) frame_%" PRId64 ";\n", -o->at);
        } else fprintf(out, "    unsigned char frame_%" PRId64 "[%" PRIu32 "];\n", -o->at, o->bytes);
    }
    // A frame not known whole is memory below the stack pointer, and so are the function's arguments
    // on the stack to the text, which reads them where the caller's machine code put them.
    const Slot *sp = slot_at(c, c->f->guest->stack_offsets[0]);
    if (c->framed || c->own->returns.kind != RC_SP_PLUS || !sp || !sp->local || hidden(c, sp)) return;
    if ((c->named && !c->named[sp - c->slots]) || (c->entry_read && !c->entry_read[sp - c->slots])) return;
    for (unsigned k = 0; k < 64; ++k)
        if (c->own->stack_takes >> k & 1) fprintf(out, "    mem64((%s + %" PRId64 "ull)) = stack_%u;\n", sp->name, c->own->returns.plus + 8 * (int64_t)k, 8 * k);
}

static int function(RcEmitC *e, const RcFunc *f, const RcFuncValues *values, const RcStack *stack, const RcFrames *frames,
                    char *why, size_t why_size, uint8_t **alias, uint8_t **alias_room) {
    const char *no = refusal(f);
    if (no) {
        snprintf(why, why_size, "%s", no);
        return -1;
    }
    if (e->nentries == e->cap) {
        size_t cap = e->cap ? e->cap * 2 : 64;
        uint64_t *p = realloc(e->entries, cap * sizeof *p);
        if (!p) {
            e->failed = 1;
            snprintf(why, why_size, "out of memory");
            return -1;
        }
        e->entries = p;
        e->cap = cap;
    }
    FILE *out = e->out;
    Prelude pre = {NULL, NULL, 0};
    IrFlagsPlan plan;
    Ctx c = {.out = out, .f = f, .pre = &pre, .types = e->reading ? e->types : NULL, .records = e->reading ? e->records : NULL, .globals = e->reading ? e->globals : NULL,
             .helper_text = e->reading ? e->helper_text : NULL};
    RcSlots slots = {0};
    // The slots are the values' where there are values: the function's own and the ones carried through it.
    if (e->level >= RC_LEVEL_LOCALS && rc_slots_build(&slots, f, values ? &values->slots : NULL)) {
        e->failed = 1;
        snprintf(why, why_size, "out of memory");
        return -1;
    }
    c.slots = slots.slots, c.nslots = slots.n;
    // A word of state everybody shares (RcSlot.shared) stays there in the reading form: a variable
    // of this function's would be out of date after a call of one that changes it.
    for (size_t i = 0; e->reading && i < slots.n; ++i)
        if (slots.slots[i].shared) slots.slots[i].local = 0;
    // The plan wants the blocks in the order of their addresses, which is the function's. Without
    // one (no memory, or no block is entered pending) the function is as at RC_LEVEL_LOCALS.
    if (e->level >= RC_LEVEL_VALUES) c.values = values;
    if (e->level >= RC_LEVEL_CHECKED && stack) {
        uint32_t fi = rc_program_func(stack->v->p, f->entry);
        if (fi != RC_NO_FUNC) c.stack = stack, c.own = &stack->funcs[fi], c.fi = fi;
        c.signatures = e->level >= RC_LEVEL_SIGNATURES && c.own && !e->reading;
        c.cells = e->level >= RC_LEVEL_CELLS;
        // The reading form of a frame known whole has no stack pointer, if every value the function
        // gives it is a known place of the frame.
        c.framed = e->reading && e->level >= RC_LEVEL_FRAME && frames && frames->funcs[c.fi].whole && !frames->funcs[c.fi].left_lost && c.own && c.values;
        for (size_t i = 0; c.framed && i < f->nblocks; ++i)
            for (uint32_t k = 0; c.framed && k < f->blocks[i]->nops; ++k) {
                const IrOp *op = &f->blocks[i]->ops[k];
                if (op->op != IR_PUT || op->imm != f->guest->stack_offsets[0]) continue;
                c.framed = op->a != IR_NONE && rc_sp_frame_or_weak(stack, c.own->of[c.values->ssa.base[i] + op->a]);
            }
        e->framed += (size_t)c.framed;
        // A register is an alias of the frame when every value the function gives it is a known
        // place of the frame or what it was entered with, every read of it reads one of those, and
        // nobody is handed it while it is the former (stack.h's leaves; a callee is taken not to
        // read what callees keep, as there). Then it is written as the addresses it stands for.
        if (c.framed && (*alias = calloc(c.nslots ? c.nslots : 1, 1)) != NULL) {
            const RcSlots *vs = &values->slots;
            for (size_t q = 0; q < c.nslots; ++q) {
                const Slot *s = &c.slots[q];
                size_t vq = 0;
                while (vq < vs->n && vs->slots[vq].offset != s->offset) vq++;
                if (!s->local || s->bytes != 8 || s->v128 || s->flag || s->offset == f->guest->stack_offsets[0] || vq == vs->n) continue;
                int ok = 1, points = 0;
                size_t site = 0;
                for (size_t i = 0; ok && i < f->nblocks; ++i) {
                    const IrBlock *b = f->blocks[i];
                    for (uint32_t k = 0; ok && k < b->nops; ++k) {
                        const IrOp *op = &b->ops[k];
                        if ((op->op != IR_PUT && op->op != IR_GET) || rc_slots_of(vs, op) != &vs->slots[vq]) continue;
                        if (op->op == IR_PUT && op->a == IR_NONE) ok = 0;
                        if (!ok) break;
                        RcSp x = c.own->of[values->ssa.base[i] + (op->op == IR_PUT ? op->a : k)];
                        int frame = rc_sp_frame_or_weak(stack, x), entered = x.kind == RC_SP_PLUS && x.base == s->offset && !x.plus;
                        ok = frame || entered;
                        points |= op->op == IR_PUT && frame;
                    }
                    RcLeave leave;
                    if (!ok || !rc_stack_leave(stack, c.fi, i, &site, &leave)) continue;
                    RcValue w = c.own->pre[i * vs->n + vq];
                    RcSp x = w == RC_NO_VALUE ? (RcSp){RC_SP_NOT, 0, 0} : c.own->of[w];
                    if (!(x.kind == RC_SP_PLUS && x.base == s->offset && !x.plus) && rc_stack_hands(stack, &leave, &vs->slots[vq])) ok = 0;
                }
                (*alias)[q] = (uint8_t)(ok && points);
            }
            c.alias = *alias;
        }
    }

    RcStructure structure = {0};
    if (e->level >= RC_LEVEL_STRUCTURE) {
        uint8_t *copied = c.values ? calloc(f->nblocks + 1, 1) : NULL;
        for (size_t i = 0; copied && i < f->nblocks; ++i) { // short: few operations that are statements
            const IrBlock *b = f->blocks[i];
            uint32_t statements = 0;
            for (uint32_t k = 0; k < b->nops; ++k)
                statements += c.values->ssa.live[c.values->ssa.base[i] + k] && (b->ops[k].ty == IR_VOID || b->ops[k].op == IR_LOAD);
            copied[i] = (uint8_t)((statements <= RC_COPY_STATEMENTS) | (statements <= RC_COPY_THROUGH) << 1);
            // To be read: what only a call that does not return would get to if it returned is other
            // code, the next function's as a rule, and is not written (a reading: stack.h, RC_SP_WEAK).
            if (e->reading && c.own && c.own->in && c.own->in[i].kind == RC_SP_WEAK) copied[i] |= 4;
        }
        int failed = rc_structure_build(&structure, f, copied);
        free(copied);
        if (failed) {
            rc_slots_destroy(&slots);
            e->failed = 1;
            snprintf(why, why_size, "out of memory");
            return -1;
        }
        c.structure = &structure;
    }
    uint32_t most = 0;
    for (size_t i = 0; i < f->nblocks; ++i) most = f->blocks[i]->nops > most ? f->blocks[i]->nops : most;
    uint8_t *folded = e->level >= RC_LEVEL_EXPRESSIONS ? malloc(2 * (most + 1u)) : NULL;
    uint32_t *room = folded ? malloc(6 * (most + 1u) * sizeof *room) : NULL;
    c.most = most, c.spare = folded ? folded + most + 1 : NULL, c.spare_room = room ? room + 3 * (most + 1u) : NULL;
    if (e->level >= RC_LEVEL_EXPRESSIONS && (!folded || !room)) {
        free(folded);
        free(room);
        rc_structure_destroy(&structure);
        rc_slots_destroy(&slots);
        e->failed = 1;
        snprintf(why, why_size, "out of memory");
        return -1;
    }
    uint32_t *order = e->level == RC_LEVEL_FLAGS && f->guest->flags_size ? malloc(f->nblocks * sizeof *order) : NULL;
    for (size_t i = 0; order && i < f->nblocks; ++i) order[i] = (uint32_t)i;
    if (order && !ir_flags_plan(&plan, (const IrBlock *const *)f->blocks, order, f->nblocks)) {
        if (plan.any_pending) c.plan = &plan;
        else ir_flags_plan_destroy(&plan);
    }
    free(order);
    if (c.plan) flags_function(&c);
    c.reading = e->reading && c.own && c.values;
    if (e->reading && !c.reading) snprintf(why, why_size, "the reading form wants the stack's analysis");
    char *draft = NULL; // the reading form is written here first, then tidied
    char *text = NULL;
    size_t text_size = 0;
    FILE *head_out = NULL, *body_out = NULL;
    size_t draft_size = 0;
    if (c.reading && (out = open_memstream(&draft, &draft_size)) == NULL) c.reading = 0, out = e->out, e->failed = 1;
    c.out = out;
    if (!c.reading) {
        fprintf(out, "static const uint64_t rc_blocks_%" PRIx64 "[] = {", f->entry);
        for (size_t i = 0; i < f->nblocks; ++i) fprintf(out, "%sUINT64_C(0x%" PRIx64 ")", i ? ", " : "", f->blocks[i]->pc);
        fputs("};\n\n", out);
    }
    // The copy that is entered at the entry and holds cells of the frame in variables, if any; then
    // the function, which may be entered at any of its blocks.
    unsigned nheld = 0;
    const char *sp_name = NULL;
    if (e->level >= RC_LEVEL_FRAME && frames && c.own && c.values) {
        c.frames = frames, c.fi = rc_program_func(stack->v->p, f->entry);
        while (variable(&c, nheld)) nheld++;
        for (size_t i = 0; i < c.nslots; ++i)
            if (c.slots[i].local && c.slots[i].bytes == 8 && !c.slots[i].v128 && c.slots[i].offset == f->guest->stack_offsets[0])
                sp_name = c.slots[i].name;
        for (unsigned n = 0; n < nheld; ++n) nheld = variable(&c, n)->kind == RC_CELL_LOCAL || saved_name(&c, variable(&c, n)->saved) ? nheld : 0;
        if (!sp_name) nheld = 0;
    }
    if (!c.reading && e->level >= RC_LEVEL_NAMES && c.values && c.own && c.slots && !webs_build(&c)) {
        // The variables as the reading form has them (without the structures, which only keep it
        // from joining two): not this code's own, which keeps a register a variable.
        c.names_before = malloc((c.values->ssa.ndefs + 1) * sizeof *c.names_before);
        if (c.names_before) rc_ssa_before(&c.values->ssa, c.names_before), c.names = c.web, c.web = NULL;
        else webs_destroy(&c);
    }
    for (int copy = nheld ? 0 : 1; copy < 2; ++copy) {
        c.whole = copy == 0;
        if (c.reading && c.values && c.own && !c.unread) {
            size_t nvalues = 0;
            for (size_t i = 0; i < f->nblocks; ++i) nvalues = c.values->ssa.base[i] + f->blocks[i]->nops > nvalues ? c.values->ssa.base[i] + f->blocks[i]->nops : nvalues;
            if (!c.want && (c.want = calloc(c.values->ssa.base[f->nblocks] + c.values->ssa.ndefs + 1, sizeof *c.want)) != NULL) rc_stack_wants(c.stack, c.fi, c.want);
            if (!c.value_read) c.value_read = values_read(&c);
            uint8_t *room = calloc(nvalues + c.nslots + f->nblocks + 1, 1);
            if (room && !reading_live(&c, nheld, room, room + nvalues, room + nvalues + c.nslots))
                c.unread = room, c.entry_read = room + nvalues, c.call_result = room + nvalues + c.nslots;
            *alias_room = room;
        }
        if (c.reading) { // the head, then (in `body`) the text, which says which variables there are
            if (c.records && c.stack) webs_build(&c);
            if ((body_out = open_memstream(&text, &text_size)) != NULL) head_out = out, out = c.out = body_out, c.named = calloc(c.nslots + 64, 1);
            else reading_head(&c, nheld);
        }
        else
        fprintf(out, "static void rc_%s_%" PRIx64 "(RcEnv *env, uint64_t pc) {\n", c.whole ? "whole" : "fn", f->entry);
        if (!c.whole && nheld) fprintf(out, "    if (pc == UINT64_C(0x%" PRIx64 ")) { rc_whole_%" PRIx64 "(env, pc); return; }\n", f->entry, f->entry);

        if (!c.reading) {
            // An indirect jump goes through the switch: to a block of the function, or out with its hint.
            fputs("    unsigned char *const st = env->state;\n    unsigned hint = 0;\n"
                  "    memset(&env->exit, 0, sizeof env->exit);\n    env->flags_unspecified = 0;\n    (void)hint;\n", out);
            if (c.plan) fputs("    unsigned fl = 0;\n    uint64_t fl0 = 0, fl1 = 0;\n", out);
            if (c.slots) slots_declare(&c);
            if (c.own) {
                fprintf(out, "    const int whole = pc == UINT64_C(0x%" PRIx64 ");\n    (void)whole;\n", f->entry);
                for (size_t i = 0; i < c.nslots; ++i)
                    if (entry_kept(&c, &c.slots[i])) fprintf(out, "    const uint64_t in_%s = %s;\n", c.slots[i].name, c.slots[i].name);
                if (c.names) names_declare(&c);
            }
            if (c.whole) {
                fprintf(out, "    const uint64_t frame_sp = %s;\n    uint64_t held = 0;\n", sp_name);
                cells_declare(&c, nheld);
                for (unsigned n = 0; n < nheld; ++n) {
                    const RcCell *cell = variable(&c, n);
                    fprintf(out, "#define RC_CELL_OUT_%u() do { if (held & UINT64_C(0x%" PRIx64 ")) { unsigned char *const q = rc_mem(env, frame_sp + UINT64_C(0x%"
                                 PRIx64 "), %u); if (q) rc_store(q, %s_%u, %u); held &= ~UINT64_C(0x%" PRIx64 "); } } while (0)\n",
                            n, UINT64_C(1) << n, (uint64_t)cell->at, (unsigned)cell->bytes, cell->kind == RC_CELL_LOCAL ? "local" : "saved", n,
                            (unsigned)cell->bytes, UINT64_C(1) << n);
                }
                fputs("#define RC_FRAME_OUT() do {", out);
                for (unsigned n = 0; n < nheld; ++n) fprintf(out, " RC_CELL_OUT_%u();", n);
                fputs(" } while (0)\n", out);
            }
            // The copy that holds the frame's cells is entered by a call only; the other at any block.
            if (c.whole) {
                fprintf(out, "    goto L_%" PRIx64 ";\n", f->entry);
            } else {
                fputs("    switch (pc) {\n", out);
                for (size_t i = 0; i < f->nblocks; ++i)
                    fprintf(out, "    case UINT64_C(0x%" PRIx64 "): goto L_%" PRIx64 ";\n", f->blocks[i]->pc, f->blocks[i]->pc);
                fputs("    default: env->exit.hint = (uint8_t)hint; rc_leave(env, IR_EXIT_JUMP, pc); goto leave;\n    }\n", out);
            }
        }
        for (size_t at = 0; at < f->nblocks; ++at) { // in the structure's order (structure.h), else that of the addresses
            size_t i = c.structure ? structure.order[at] : at;
            c.b = f->blocks[i];
            c.fb = c.plan ? &c.plan->blocks[i] : NULL;
            c.bi = (uint32_t)i;
            if (c.reading && c.structure && structure.copied[i]) continue; // written where it is jumped from
            for (size_t k = 0; k < structure.n; ++k) // a loop is entered at its head's label, inside it
                if (structure.scopes[k].kind == RC_SCOPE_LOOP && structure.scopes[k].first == at) fputs("for (;;) {\n", out);
            if (c.reading && c.structure && structure.is_case[i]) fprintf(out, "case UINT64_C(0x%" PRIx64 "):;\n", c.b->pc);
            // The reading form: no braces of the block's own (its values have names of the
            // function's), and tidy_reading() drops the label nobody jumps to.
            fprintf(out, c.reading ? "L_%" PRIx64 ":;\n" : "L_%" PRIx64 ": {\n", c.b->pc);
            body(&c, folded, room);
            if (!c.reading && (!c.structure || !rc_structure_if(c.structure, c.bi))) fputs("}\n", out);
            for (size_t k = structure.n; k-- > 0;) { // what ends with this block, innermost first
                const RcScope *x = &structure.scopes[k];
                const IrTerm *branch = &f->blocks[structure.order[x->first]]->term; // RC_SCOPE_IF: its sides
                uint64_t other = x->kind != RC_SCOPE_IF ? 0 : x->negate ? branch->pc : branch->pc_false;
                if (x->kind == RC_SCOPE_IF && x->else_first <= x->last && x->else_first == at + 1) {
                    fputs("} else {\n", out);
                    through(&c, other);
                }
                if (x->last != at) continue;
                if (x->kind == RC_SCOPE_IF && x->else_first > x->last && structure.copied[rc_func_block_index(f, other)] == 2) {
                    fputs("} else {\n", out); // skipping the body is the other side, which is not empty
                    through(&c, other);
                }
                // The other side is a block that ends the function and is written where it is jumped
                // to: the reading form has it nowhere else, so skipping the body is that block, here.
                // (The running form has it at its place after all others, which the text goes on to.)
                if (c.reading && x->kind == RC_SCOPE_IF && x->else_first > x->last && structure.copied[rc_func_block_index(f, other)] == 1) {
                    fputs("} else {", out);
                    jump(&c, other, 0);
                    fputs("\n", out);
                }
                if (x->kind == RC_SCOPE_SWITCH) {
                    if (c.reading) fputs("}\n", out);
                } else if (x->kind == RC_SCOPE_LOOP) {
                    fputs("}\n", out);
                } else { // the conditional, then its first block's braces
                    fputs(c.reading ? "}\n" : "}\n}\n", out); // skipping it is going to the other side (structure.h)
                }
            }
        }
        if (c.reading) {
            fputs("}\n", out);
            if (head_out) {
                if (fclose(body_out) || !text) e->failed = 1;
                out = c.out = head_out;
                // A saved copy the text reads is of the register as entered: so is that named.
                for (unsigned n = 0; c.named && n < nheld; ++n)
                    if (c.named[c.nslots + n] && variable(&c, n)->kind != RC_CELL_LOCAL)
                        for (size_t i = 0; i < c.nslots; ++i)
                            if (c.slots[i].name == saved_name(&c, variable(&c, n)->saved)) c.named[i] = 1;
                c.body_text = text;
                reading_head(&c, nheld);
                c.body_text = NULL;
                free(c.named), c.named = NULL;
                webs_declare(&c);
                if (text) fputs(text, out);
                free(text);
            }
            webs_destroy(&c);
            if (fclose(out) || tidy_reading(draft, e->out)) e->failed = 1;
            free(draft);
            out = c.out = e->out;
            fputs("\n", out);
            break;
        }
        leave_here(&c);
        if (c.whole) {
            fputs("#undef RC_FRAME_OUT\n", out);
            for (unsigned n = 0; n < nheld; ++n) fprintf(out, "#undef RC_CELL_OUT_%u\n", n);
        }
        fputs(c.slots ? "#undef RC_IN\n#undef RC_OUT\n}\n\n" : "}\n\n", out);
    }
    if (c.names) {
        c.web = (uint32_t *)(uintptr_t)c.names, c.names = NULL;
        webs_destroy(&c);
        free(c.names_before);
    }
    if (c.plan) ir_flags_plan_destroy(&plan);
    free(pre.text);
    free(folded);
    free(room);
    free(c.want);
    free(c.value_read);
    rc_structure_destroy(&structure);
    rc_slots_destroy(&slots);
    e->entries[e->nentries++] = f->entry;
    if (ferror(out)) e->failed = 1;
    return 0;
}

// The reading form of a function as it was written, made to be read: lines indented by their
// braces; labels nobody jumps to, empty statements and the braces around a single statement left
// out; the values (and the pointers of accesses) numbered in the order they appear. Nothing else changes.
static int by_pc(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int word(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }

// The text with a brace that closes what an earlier line opened starting a line of its own
// (`a; }` and `a; } else {` are two lines each): the text is indented by its braces, a line at a
// time, and the pass after this one goes by that indentation (skips.h). NULL without memory.
static char *split_closers(const char *text) {
    size_t n = strlen(text), extra = 0;
    for (const char *p = text; *p; ++p) extra += *p == '}';
    char *out = malloc(n + extra + 1), *q = out;
    if (!out) return NULL;
    int level = 0, started = 0; // braces this line opened that are still open; whether it has anything yet
    for (const char *p = text; *p; ++p) {
        if (*p == '\n') level = 0, started = 0;
        else if (*p == '{') level++, started = 1;
        else if (*p == '}') {
            if (level) level--;
            else if (started) *q++ = '\n';
            started = level != 0; // more closers may follow it on its line
        } else if (*p != ' ') started = 1;
        *q++ = *p;
    }
    *q = 0;
    return out;
}

static int tidy_reading(const char *whole, FILE *out) {
    char *split = split_closers(whole);
    if (!split) return -1;
    const char *text = split;
    size_t ngoto = 0, most = 0;
    for (const char *p = text; (p = strstr(p, "goto L_")) != NULL; p += 7) ngoto++;
    for (const char *p = text; *p; ++p)
        if ((*p == 'v' || *p == 'p') && (p == text || !word(p[-1])) && isdigit((unsigned char)p[1])) {
            size_t id = strtoul(p + 1, NULL, 10);
            most = id > most ? id : most;
        }
    uint64_t *jumped = malloc((ngoto + 1) * sizeof *jumped);
    uint32_t *names = calloc(most + 2, sizeof *names);
    if (!jumped || !names) return free(jumped), free(names), free(split), -1;
    ngoto = 0;
    for (const char *p = text; (p = strstr(p, "goto L_")) != NULL; p += 7) jumped[ngoto++] = strtoull(p + 7, NULL, 16);
    qsort(jumped, ngoto, sizeof *jumped, by_pc);
    uint32_t next = 0;
    int depth = 0;
    for (const char *line = text; *line;) {
        const char *end = strchr(line, '\n'), *from = line, *to = end ? end : line + strlen(line);
        line = end ? end + 1 : to;
        while (from < to && *from == ' ') from++;
        while (to > from && to[-1] == ' ') to--;
        if (to - from >= 2 && from[0] == '{' && to[-1] == '}' && !memchr(from + 1, '{', (size_t)(to - from - 2)) &&
            !memchr(from + 1, '}', (size_t)(to - from - 2))) { // { one statement; }
            from++, to--;
            while (from < to && *from == ' ') from++;
            while (to > from && to[-1] == ' ') to--;
        }
        if (from == to) continue;
        int label = 0;
        if (from[0] == 'L' && from[1] == '_' && to - from > 4 && to[-1] == ';' && to[-2] == ':') {
            char *stop;
            uint64_t pc = strtoull(from + 2, &stop, 16);
            if (stop == to - 2) {
                if (!bsearch(&pc, jumped, ngoto, sizeof *jumped, by_pc)) continue;
                label = 1;
            }
        }
        label |= !strncmp(from, "case ", 5) || !strncmp(from, "default:", 8);
        if (*from == '}' && depth) depth--;
        if (*from != '#')
            for (int i = 0; i < 4 * (depth - (label && depth)); ++i) fputc(' ', out);
        // A value or a variable that is a structure's address is assigned `SN(...`: the bracket closes where the
        // statement ends.
        int close = 0;
        for (const char *p = from; p < to; ++p) close += (*p == '(') - (*p == ')');
        close = close == 1 && to[-1] == ';';
        for (const char *p = from; p < to; ++p) {
            if (close && p == to - 1) fputc(')', out);
            if ((*p == 'v' || *p == 'p') && (p == from || !word(p[-1])) && isdigit((unsigned char)p[1])) {
                char *stop;
                size_t id = strtoul(p + 1, &stop, 10);
                if (!word(*stop) && id <= most) {
                    if (!names[id]) names[id] = ++next;
                    fprintf(out, "%c%" PRIu32, *p, names[id]);
                    p = stop - 1;
                    continue;
                }
            }
            fputc(*p, out);
        }
        fputc('\n', out);
        if (to[-1] == '{') depth++;
    }
    free(jumped), free(names), free(split);
    return 0;
}

int rc_emit_c_function(RcEmitC *e, const RcFunc *f, const RcFuncValues *values, const RcStack *stack, const RcFrames *frames,
                       char *why, size_t why_size) {
    uint8_t *alias = NULL, *room = NULL;
    if (!e->reading) {
        int r = function(e, f, values, stack, frames, why, why_size, &alias, &room);
        free(alias), free(room);
        return r;
    }
    // The reading form: written aside, then without what it declares and never uses (tidy.h).
    FILE *out = e->out;
    char *text = NULL;
    size_t size = 0;
    if (!(e->out = open_memstream(&text, &size))) {
        e->out = out, e->failed = 1;
        snprintf(why, why_size, "out of memory");
        return -1;
    }
    int r = function(e, f, values, stack, frames, why, why_size, &alias, &room);
    free(alias), free(room);
    // Conditional jumps that only skip what follows as conditionals (skips.h), then without what is
    // declared and never used (tidy.h).
    char *skipped = NULL;
    size_t skipped_size = 0;
    FILE *mid = fclose(e->out) || !text ? NULL : open_memstream(&skipped, &skipped_size);
    char *tidied = NULL;
    size_t tidied_size = 0;
    FILE *last = NULL;
    e->names = 0;
    if (!mid) e->failed = 1;
    else if ((!r && rc_skips(text, mid)) | fclose(mid) || !skipped || !(last = open_memstream(&tidied, &tidied_size))) e->failed = 1;
    else if ((!r && rc_tidy(skipped, last)) | fclose(last) || !tidied) e->failed = 1;
    else if (!r) {
        // What the text as it stands names of the machine besides memory and its own variables.
        static const struct { const char *word; unsigned names; } of[] = {
            {"rc_entry", RC_NAMES_ENTRY}, {"rc_frame(", RC_NAMES_ENTRY}, {"rc_left", RC_NAMES_LEFT},   {"rc_call(", RC_NAMES_MACHINE},
            {"rc_jump", RC_NAMES_MACHINE}, {"rc_stack(", RC_NAMES_MACHINE}, {"rc_syscall(", RC_NAMES_MACHINE}, {"rc_helper(", RC_NAMES_MACHINE},
            {"rc_trap(", RC_NAMES_MACHINE}, {"st[", RC_NAMES_MACHINE}, {"(st + ", RC_NAMES_MACHINE},
        };
        for (size_t i = 0; i < sizeof of / sizeof *of; ++i)
            if (strstr(tidied, of[i].word)) e->names |= of[i].names;
        fputs(tidied, out);
    }
    free(skipped), free(tidied);
    e->out = out;
    free(text);
    return r;
}

int rc_emit_c_end(RcEmitC *e) {
    FILE *out = e->out;
    if (e->reading) {
        int failed = e->failed || ferror(out);
        if (e->held) { // the structures the text names, then the text
            const struct RcRecords *r = e->records;
            uint8_t *used = r && r->nlayouts ? calloc(r->nlayouts, 1) : NULL;
            failed |= fclose(out) != 0 || (r && r->nlayouts && !used);
            for (const char *t = e->text; used && t && *t; ++t) {
                // `struct sN` and `SN(`
                int cast = *t == 'S' && (t == e->text || !(isalnum((unsigned char)t[-1]) || t[-1] == '_'));
                if (!cast && strncmp(t, "struct s", 8)) continue;
                char *end;
                unsigned long l = strtoul(t + (cast ? 1 : 8), &end, 10);
                if (end != t + (cast ? 1 : 8) && l < r->nlayouts && (!cast || *end == '(')) used[l] = 1;
            }
            if (r && !failed) rc_records_declare(r, used, e->held);
            if (!failed && e->text) failed |= fwrite(e->text, 1, e->text_size, e->held) != e->text_size;
            failed |= ferror(e->held);
            free(used), free(e->text);
        }
        free(e->entries);
        memset(e, 0, sizeof *e);
        return failed ? -1 : 0;
    }
    fputs("const RcEmitted rc_emitted[] = {\n", out);
    for (size_t i = 0; i < e->nentries; ++i)
        fprintf(out,
                "    {UINT64_C(0x%" PRIx64 "), rc_fn_%" PRIx64 ", rc_blocks_%" PRIx64
                ", sizeof rc_blocks_%" PRIx64 " / sizeof(uint64_t)},\n",
                e->entries[i], e->entries[i], e->entries[i], e->entries[i]);
    if (!e->nentries) fputs("    {0, 0, 0, 0},\n", out);
    fprintf(out, "};\nconst size_t rc_emitted_count = %zu;\n", e->nentries);
    int failed = e->failed || ferror(out);
    free(e->entries);
    memset(e, 0, sizeof *e);
    return failed ? -1 : 0;
}
