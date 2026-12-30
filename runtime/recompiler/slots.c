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

int rc_slots_build(RcSlots *s, const RcFunc *f) {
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
            if (!slot) {
                if (s->n == cap) {
                    cap = cap ? cap * 2 : 32;
                    RcSlot *p = realloc(s->slots, cap * sizeof *p);
                    if (!p) return rc_slots_destroy(s), -1;
                    s->slots = p;
                }
                slot = &s->slots[s->n++];
                *slot = (RcSlot){.offset = offset, .bytes = bytes, .v128 = ty == IR_V128, .local = 1};
            }
            if (slot->v128 != (ty == IR_V128)) slot->local = 0;
            if (op->op == IR_PUT) slot->written = 1;
        }
    }
    uint32_t pc = f->guest->pc_offset, flags = f->guest->flags_offset, flags_end = flags + f->guest->flags_size;
    for (size_t i = 0; i < s->n; ++i) {
        RcSlot *slot = &s->slots[i];
        if (slot->offset < pc + 8 && pc < slot->offset + slot->bytes) slot->local = 0;
        for (size_t k = 0; k < s->n; ++k) {
            const RcSlot *o = &s->slots[k];
            if (k != i && slot->offset < o->offset + o->bytes && o->offset < slot->offset + slot->bytes) slot->local = 0;
        }
        slot->flag = slot->offset >= flags && slot->offset + slot->bytes <= flags_end;
        // The guest's name for the slot where it has one for exactly this range's start; the same
        // start with another size cannot be local too (they overlap), so names are distinct.
        const char *name = f->guest->slot_name ? f->guest->slot_name(slot->offset) : NULL;
        if (is_identifier(name) && strlen(name) + 3 < sizeof slot->name) snprintf(slot->name, sizeof slot->name, "r_%s", name);
        else snprintf(slot->name, sizeof slot->name, "r_%" PRIu32, slot->offset);
    }
    return 0;
}
