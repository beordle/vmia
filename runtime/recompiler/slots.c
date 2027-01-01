#include "slots.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static RcSlot *find(const RcSlots *s, uint32_t offset, uint32_t bytes) {
    for (size_t i = 0; i < s->n; ++i)
        if (s->slots[i].offset == offset && s->slots[i].bytes == bytes) return &s->slots[i];
    return NULL;
}

const RcSlot *rc_slots_of(const RcSlots *s, const IrOp *op) {
    IrType ty = (IrType)(op->op == IR_GET ? op->ty : op->sty);
    const RcSlot *slot = find(s, (uint32_t)op->imm, ir_type_bytes(ty));
    return slot && slot->local ? slot : NULL;
}

static int in_span(const RcSlot *slot, uint64_t span) {
    return slot->offset < ir_state_span_offset(span) + ir_state_span_bytes(span) && ir_state_span_offset(span) < slot->offset + slot->bytes;
}

int rc_slot_read_by(const RcSlot *slot, const IrBlock *b, const IrOp *op) {
    if (op->op == IR_STORE_STATE) return in_span(slot, op->imm);
    if (op->op == IR_LOAD_STATE) return 0;
    return ir_call_reads(b, op, slot->offset, slot->bytes);
}

int rc_slots_said(const IrOp *op) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    return op->op == IR_STORE_STATE || ((op->op == IR_CALL || op->op == IR_CALL_IF) && h && (h->effects & IR_HELPER_READS_STATE) && h->reads);
}

int rc_slot_written_by(const RcSlot *slot, const IrBlock *b, const IrOp *op) {
    if (op->op == IR_LOAD_STATE) return in_span(slot, op->imm);
    if (op->op == IR_STORE_STATE) return 0;
    return ir_call_writes(b, op, slot->offset, slot->bytes);
}

static int exact(const IrBlock *b, const IrOp *op, IrHelperTouch *t) {
    return (op->op == IR_CALL || op->op == IR_CALL_IF) && ir_call_touch(b, op, t) && t->exact;
}
// The bytes of a vector slot a span covers, a bit each.
static uint64_t bytes_of(const RcSlot *slot, uint64_t span) {
    uint64_t bytes = 0;
    for (uint32_t i = 0; span && i < slot->bytes && i < 64; ++i)
        bytes |= (uint64_t)(slot->offset + i - ir_state_span_offset(span) < ir_state_span_bytes(span)) << i;
    return bytes;
}

uint64_t rc_slot_needed_by(const RcSlot *slot, const IrBlock *b, const IrOp *op) {
    IrHelperTouch t;
    if (!slot->v128 || !exact(b, op, &t)) return rc_slot_read_by(slot, b, op) ? ~UINT64_C(0) : 0;
    uint64_t bytes = 0;
    for (const uint64_t *span = t.needs; *span; ++span) bytes |= bytes_of(slot, *span);
    return bytes;
}

uint64_t rc_slot_made_by(const RcSlot *slot, const IrBlock *b, const IrOp *op) {
    IrHelperTouch t;
    return slot->v128 && exact(b, op, &t) ? bytes_of(slot, t.makes) : 0;
}

static int is_identifier(const char *s) {
    if (!s || !*s || (*s >= '0' && *s <= '9')) return 0;
    for (; *s; ++s)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_')) return 0;
    return 1;
}

void rc_slots_destroy(RcSlots *s) {
    free(s->slots);
    memset(s, 0, sizeof *s);
}

static RcSlot *add(RcSlots *s, size_t *cap, uint32_t offset, uint32_t bytes, int v128) {
    if (s->n == *cap) {
        *cap = *cap ? *cap * 2 : 32;
        RcSlot *p = realloc(s->slots, *cap * sizeof *p);
        if (!p) return NULL;
        s->slots = p;
    }
    s->slots[s->n] = (RcSlot){.offset = offset, .bytes = bytes, .v128 = v128 != 0, .local = 1};
    return &s->slots[s->n++];
}

int rc_slots_build(RcSlots *s, const RcFunc *f, const RcSlots *carried) {
    size_t cap = 0;
    memset(s, 0, sizeof *s);
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            if (op->op != IR_GET && op->op != IR_PUT) continue;
            IrType ty = (IrType)(op->op == IR_GET ? op->ty : op->sty);
            uint32_t offset = (uint32_t)op->imm, bytes = ir_type_bytes(ty);
            RcSlot *slot = find(s, offset, bytes);
            if (!slot && !(slot = add(s, &cap, offset, bytes, ty == IR_V128))) return rc_slots_destroy(s), -1;
            if (slot->v128 != (ty == IR_V128)) slot->local = 0;
            if (op->op == IR_PUT) slot->written = 1;
        }
    }
    // A register no GET or PUT names but a helper's call does (ir_call_touch): an operand of a
    // scalar floating-point instruction the front end leaves whole to its helper is one. Vectors
    // only, and not where a GET or PUT names some of its bytes in another way.
    for (size_t i = 0; i < f->nblocks; ++i) {
        const IrBlock *b = f->blocks[i];
        for (uint32_t k = 0; k < b->nops; ++k) {
            const IrOp *op = &b->ops[k];
            IrHelperTouch touch;
            if ((op->op != IR_CALL && op->op != IR_CALL_IF) || !ir_call_touch(b, op, &touch)) continue;
            for (int w = 0; w < 2; ++w)
                for (const uint64_t *x = w ? touch.writes : touch.reads; *x; ++x) {
                    uint32_t offset = ir_state_span_offset(*x), bytes = ir_state_span_bytes(*x);
                    RcSlot *slot = NULL;
                    int other = 0;
                    for (size_t t = 0; t < s->n; ++t) {
                        RcSlot *o = &s->slots[t];
                        o->shared |= !o->v128 && offset <= o->offset && o->offset + o->bytes <= offset + bytes && bytes > o->bytes;
                    }
                    if (bytes != ir_type_bytes(IR_V128)) continue;
                    for (size_t t = 0; t < s->n; ++t) {
                        RcSlot *o = &s->slots[t];
                        if (o->offset == offset && o->bytes == bytes) slot = o;
                        else other |= offset < o->offset + o->bytes && o->offset < offset + bytes;
                    }
                    if (!slot && other) continue;
                    if (!slot && !(slot = add(s, &cap, offset, bytes, 1))) return rc_slots_destroy(s), -1;
                    if (w) slot->written = 1;
                }
        }
    }
    // Every function has a stack pointer, also one that never names it (it only jumps to another
    // function): where it returns to is there.
    if (f->guest->stack_offset_count && !find(s, f->guest->stack_offsets[0], 8) && !add(s, &cap, f->guest->stack_offsets[0], 8, 0))
        return rc_slots_destroy(s), -1;
    for (size_t i = 0; carried && i < carried->n; ++i)
        if (!find(s, carried->slots[i].offset, carried->slots[i].bytes) &&
            !add(s, &cap, carried->slots[i].offset, carried->slots[i].bytes, carried->slots[i].v128))
            return rc_slots_destroy(s), -1;
    uint32_t pc = f->guest->pc_offset, flags = f->guest->flags_offset, flags_end = flags + f->guest->flags_size;
    for (size_t i = 0; i < s->n; ++i) {
        RcSlot *slot = &s->slots[i];
        if (slot->offset < pc + 8 && pc < slot->offset + slot->bytes) slot->local = 0;
        for (size_t k = 0; k < s->n; ++k) {
            const RcSlot *o = &s->slots[k];
            if (k != i && slot->offset < o->offset + o->bytes && o->offset < slot->offset + slot->bytes) slot->local = 0;
        }
        slot->flag = slot->offset >= flags && slot->offset + slot->bytes <= flags_end;
        slot->shared = !slot->flag && !slot->v128 && (slot->shared || slot->bytes != 8);
        // The guest's name for the slot where it has one for exactly this range's start; the same
        // start with another size cannot be local too (they overlap), so names are distinct.
        const char *name = f->guest->slot_name ? f->guest->slot_name(slot->offset) : NULL;
        if (is_identifier(name) && strlen(name) + 3 < sizeof slot->name) snprintf(slot->name, sizeof slot->name, "r_%s", name);
        else snprintf(slot->name, sizeof slot->name, "r_%" PRIu32, slot->offset);
    }
    return 0;
}
