// The IR as text (ir.h, ir_print), for tests and debugging:
//
//   block 0x401000 len 7 (2 insns)
//   insn 0 @0x401000
//     v0:i64 = GET rax
//     v1:i64 = CONST 0x1
//     ...
//   -> JUMP 0x401007

#include "ir.h"

#include <inttypes.h>
#include <stdio.h>

static const char *const trap_names[IR_TRAP_COUNT] = {"none", "illegal", "unimplemented", "divide",
                                                     "breakpoint", "general", "fetch", "float", "retry", "assumed", "changed"};

static void print_slot(const IrBlock *b, FILE *out, uint64_t offset) {
    const char *name = b->guest->slot_name ? b->guest->slot_name((uint32_t)offset) : NULL;
    if (name) fprintf(out, " %s", name);
    else fprintf(out, " [%" PRIu64 "]", offset);
}

void ir_print(const IrBlock *b, FILE *out) {
    fprintf(out, "block %#" PRIx64 " len %u (%u insns)\n", b->pc, b->len, b->ninsns);
    uint32_t insn = UINT32_MAX;
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *op = &b->ops[i];
        if (op->op == IR_NOP) continue;
        if (op->insn != insn) {
            insn = op->insn;
            fprintf(out, "insn %u @%#" PRIx64 "\n", insn, b->insn_pc[insn]);
        }
        fprintf(out, op->flags & IR_OP_COLD ? "  cold " : "  ");
        if (op->ty != IR_VOID) fprintf(out, "v%u:%s = ", i, ir_type_name((IrType)op->ty));
        fprintf(out, "%s", ir_opcode_name((IrOpcode)op->op));
        if (op->sty != IR_VOID && op->op != IR_PUT && op->op != IR_STORE) fprintf(out, ".%s", ir_type_name((IrType)op->sty));
        switch ((IrOpcode)op->op) {
        case IR_CONST: fprintf(out, " %#" PRIx64, op->imm); break;
        case IR_GET: print_slot(b, out, op->imm); break;
        case IR_PUT:
            print_slot(b, out, op->imm);
            fprintf(out, " v%u", op->a);
            break;
        case IR_CALL: case IR_CALL_IF: fprintf(out, " %s", ((const IrHelper *)(uintptr_t)op->imm)->name); break;
        case IR_LOAD_STATE: case IR_STORE_STATE:
            print_slot(b, out, ir_state_span_offset(op->imm));
            fprintf(out, "+%u", ir_state_span_bytes(op->imm));
            break;
        case IR_EXIT_IF:
            if (op->aux == IR_TRAP_NONE) fprintf(out, " -> %#" PRIx64, op->imm);
            else fprintf(out, " %s %#" PRIx64, trap_names[op->aux < IR_TRAP_COUNT ? op->aux : 0], op->imm);
            break;
        default: break;
        }
        if (op->op != IR_PUT) {
            const IrValue operands[3] = {op->a, op->b, op->c};
            for (int k = 0; k < 3; ++k)
                if (operands[k] != IR_NONE) fprintf(out, " v%u", operands[k]);
        }
        switch ((IrOpcode)op->op) {
        case IR_LOAD: case IR_STORE: case IR_ATOMIC_RMW: case IR_CMPXCHG: case IR_LOAD_STATE: case IR_STORE_STATE:
            if (op->op == IR_ATOMIC_RMW) fprintf(out, " rmw%u", (unsigned)op->imm);
            if (op->aux & IR_MEM_ALIGNED) fprintf(out, " aligned");
            if (op->aux & IR_MEM_STACK) fprintf(out, " stack");
            if (op->aux & IR_MEM_UPDATE) fprintf(out, " update");
            break;
        case IR_VADD: case IR_VSUB: case IR_VMUL: case IR_VCMPEQ: case IR_VCMPGT:
        case IR_VMINU: case IR_VMAXU: case IR_VMINS: case IR_VMAXS:
        case IR_VADDS: case IR_VSUBS: case IR_VADDUS: case IR_VSUBUS:
        case IR_VSHLV: case IR_VSHRV: case IR_VSARV:
        case IR_VPACKSS: case IR_VPACKUS:
        case IR_VSHLI: case IR_VSHRI:
        case IR_VSARI: case IR_VUNPCKL: case IR_VUNPCKH: fprintf(out, " x%u", 1u << op->aux); break;
        case IR_VBSHL: case IR_VBSHR: case IR_VSHUF32: fprintf(out, " %#" PRIx64, op->imm); break;
        default: break;
        }
        fprintf(out, "\n");
    }
    const IrTerm *t = &b->term;
    switch ((IrTermKind)t->kind) {
    case IR_TERM_JUMP: fprintf(out, "-> JUMP %#" PRIx64 "\n", t->pc); break;
    case IR_TERM_BRANCH:
        fprintf(out, "-> BRANCH v%u %#" PRIx64 " %#" PRIx64 "\n", t->cond, t->pc, t->pc_false);
        break;
    case IR_TERM_JUMP_IND:
        fprintf(out, "-> JUMP_IND v%u%s", t->target,
                t->hint == IR_HINT_CALL ? " call" : t->hint == IR_HINT_RETURN ? " return" : "");
        if (t->no_chain) fprintf(out, " mode v%u", t->cond);
        fputc('\n', out);
        break;
    case IR_TERM_SYSCALL: fprintf(out, "-> SYSCALL %#" PRIx64 "\n", t->pc); break;
    case IR_TERM_TRAP:
        fprintf(out, "-> TRAP %s %#" PRIx64 " info %#" PRIx64 "\n", trap_names[t->trap < IR_TRAP_COUNT ? t->trap : 0],
                t->pc, t->info);
        break;
    default: fprintf(out, "-> (none)\n"); break;
    }
}
