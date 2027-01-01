#include "program.h"

#include "entries.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static size_t lower_bound(const RcProgram *p, uint64_t entry) {
    size_t lo = 0, hi = p->nfuncs;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (p->funcs[mid]->entry < entry) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

uint32_t rc_program_func(const RcProgram *p, uint64_t entry) {
    size_t i = lower_bound(p, entry);
    return i < p->nfuncs && p->funcs[i]->entry == entry ? (uint32_t)i : RC_NO_FUNC;
}

void rc_program_destroy(RcProgram *p) {
    for (size_t i = 0; i < p->nfuncs; ++i) {
        rc_func_destroy(p->funcs[i]);
        free(p->funcs[i]);
        if (p->summary) free(p->summary[i].reads);
    }
    free(p->funcs);
    free(p->calls);
    free(p->calls_of);
    free(p->jumps);
    free(p->jumps_of);
    free(p->into);
    free(p->into_of);
    free(p->scc);
    free(p->order);
    free(p->summary);
    free(p->image);
    memset(p, 0, sizeof *p);
}

// ---- The functions ------------------------------------------------------------------------------

typedef struct Work {
    uint64_t *pc;
    size_t n, cap;
} Work;

static int push(Work *w, uint64_t pc) {
    if (w->n == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 64;
        uint64_t *q = realloc(w->pc, cap * sizeof *q);
        if (!q) return -1;
        w->pc = q;
        w->cap = cap;
    }
    w->pc[w->n++] = pc;
    return 0;
}

static int functions(RcProgram *p, const uint64_t *entries, size_t nentries, const RcSource *source, size_t max_funcs,
                     size_t max_blocks) {
    Work w = {0};
    size_t cap = 0;
    int failed = 0;
    for (size_t i = nentries; i-- > 0 && !failed;) failed = push(&w, entries[i]);
    while (!failed && w.n) {
        uint64_t pc = w.pc[--w.n];
        size_t at = lower_bound(p, pc);
        if (at < p->nfuncs && p->funcs[at]->entry == pc) continue;
        if (p->nfuncs >= max_funcs) {
            p->truncated = 1;
            continue;
        }
        RcFunc *f = malloc(sizeof *f);
        if (!f) {
            failed = 1;
            break;
        }
        if (rc_func_build(f, p->guest, pc, source, NULL, 0, NULL, max_blocks)) {
            free(f);
            p->refused++;
            continue;
        }
        if (p->nfuncs == cap) {
            cap = cap ? cap * 2 : 64;
            RcFunc **q = realloc(p->funcs, cap * sizeof *q);
            if (!q) {
                rc_func_destroy(f);
                free(f);
                failed = 1;
                break;
            }
            p->funcs = q;
        }
        memmove(p->funcs + at + 1, p->funcs + at, (p->nfuncs - at) * sizeof *p->funcs);
        p->funcs[at] = f;
        p->nfuncs++;
        for (size_t i = 0; i < f->ncalls && !failed; ++i) {
            const RcCall *c = &f->calls[i];
            if (!c->indirect) failed = push(&w, c->target);
            for (size_t k = 0; k < c->nseen && !failed; ++k) failed = push(&w, c->seen[k]);
        }
    }
    free(w.pc);
    // Which addresses are entries is known now: the functions again, each left where it jumps to
    // another's entry. (What a function calls only gets less so, and whatever was only called from
    // code that is another function's now is still called from there.)
    uint64_t *all = malloc((p->nfuncs ? p->nfuncs : 1) * sizeof *all);
    if (!all) return -1;
    for (size_t i = 0; i < p->nfuncs; ++i) all[i] = p->funcs[i]->entry;
    for (size_t i = 0; i < p->nfuncs && !failed; ++i) {
        RcFunc again;
        if (rc_func_build(&again, p->guest, all[i], source, all, p->nfuncs, NULL, max_blocks)) failed = 1;
        else rc_func_destroy(p->funcs[i]), *p->funcs[i] = again;
    }
    free(all);
    return failed ? -1 : 0;
}

// ---- The call graph -----------------------------------------------------------------------------

static int call_graph(RcProgram *p) {
    size_t n = 0;
    for (size_t i = 0; i < p->nfuncs; ++i)
        for (size_t k = 0; k < p->funcs[i]->ncalls; ++k) n += p->funcs[i]->calls[k].indirect ? p->funcs[i]->calls[k].nseen : 1;
    p->calls = malloc((n ? n : 1) * sizeof *p->calls);
    p->calls_of = calloc(p->nfuncs + 1, sizeof *p->calls_of);
    if (!p->calls || !p->calls_of) return -1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        p->calls_of[i] = (uint32_t)p->ncalls;
        for (size_t k = 0; k < f->ncalls; ++k) {
            const RcCall *c = &f->calls[k];
            if (!c->indirect) {
                uint32_t callee = rc_program_func(p, c->target);
                if (callee != RC_NO_FUNC) p->calls[p->ncalls++] = (RcCallEdge){(uint32_t)i, (uint32_t)k, callee, 0};
            }
            for (size_t s = 0; s < c->nseen; ++s) {
                uint32_t callee = rc_program_func(p, c->seen[s]);
                if (callee != RC_NO_FUNC) p->calls[p->ncalls++] = (RcCallEdge){(uint32_t)i, (uint32_t)k, callee, 1};
            }
        }
    }
    p->calls_of[p->nfuncs] = (uint32_t)p->ncalls;
    // The jumps to other functions (func.h: such a jump is no edge of the function).
    size_t cap = 0;
    p->jumps_of = calloc(p->nfuncs + 1, sizeof *p->jumps_of);
    if (!p->jumps_of) return -1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        p->jumps_of[i] = (uint32_t)p->njumps;
        for (size_t k = 0; k < f->nblocks; ++k) {
            const IrTerm *t = &f->blocks[k]->term;
            const uint64_t *targets = NULL;
            size_t ntargets = 0;
            if (t->hint == IR_HINT_CALL || t->hint == IR_HINT_RETURN) continue;
            if (t->kind == IR_TERM_JUMP) targets = &t->pc, ntargets = 1;
            const RcJump *by_address = t->kind == IR_TERM_JUMP_IND ? rc_func_jump(f, f->blocks[k]->pc) : NULL;
            if (by_address) targets = by_address->at, ntargets = by_address->n;
            for (size_t x = 0; x < ntargets; ++x) {
                uint32_t callee = rc_func_block(f, targets[x]) ? RC_NO_FUNC : rc_program_func(p, targets[x]);
                if (callee == RC_NO_FUNC) continue;
                if (p->njumps == cap) {
                    cap = cap ? 2 * cap : 64;
                    RcJumpEdge *q = realloc(p->jumps, cap * sizeof *q);
                    if (!q) return -1;
                    p->jumps = q;
                }
                p->jumps[p->njumps++] = (RcJumpEdge){(uint32_t)i, (uint32_t)k, callee, t->kind == IR_TERM_JUMP_IND};
            }
        }
    }
    p->jumps_of[p->nfuncs] = (uint32_t)p->njumps;
    // Whom each function goes into, either way: what the components and the summaries follow.
    p->into = malloc((p->ncalls + p->njumps + 1) * sizeof *p->into);
    p->into_of = calloc(p->nfuncs + 1, sizeof *p->into_of);
    if (!p->into || !p->into_of) return -1;
    uint32_t n_into = 0;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        p->into_of[i] = n_into;
        for (uint32_t e = p->calls_of[i]; e < p->calls_of[i + 1]; ++e) p->into[n_into++] = p->calls[e].callee;
        for (uint32_t e = p->jumps_of[i]; e < p->jumps_of[i + 1]; ++e) p->into[n_into++] = p->jumps[e].callee;
    }
    p->into_of[p->nfuncs] = n_into;
    return 0;
}

// Tarjan's components, without recursion (a call chain may be as long as the program): a component
// is numbered when it is complete, which is after every component it calls into.
static int components(RcProgram *p) {
    size_t n = p->nfuncs;
    uint32_t *index = malloc((n ? n : 1) * sizeof *index), *low = malloc((n ? n : 1) * sizeof *low);
    uint32_t *stack = malloc((n ? n : 1) * sizeof *stack), *frame = malloc((n ? n : 1) * sizeof *frame);
    uint32_t *edge = malloc((n ? n : 1) * sizeof *edge);
    uint8_t *on = calloc(n ? n : 1, 1);
    p->scc = malloc((n ? n : 1) * sizeof *p->scc);
    p->order = malloc((n ? n : 1) * sizeof *p->order);
    int ok = index && low && stack && frame && edge && on && p->scc && p->order;
    uint32_t next = 0, sp = 0, placed = 0;
    for (size_t i = 0; ok && i < n; ++i) index[i] = UINT32_MAX;
    for (uint32_t root = 0; ok && root < n; ++root) {
        if (index[root] != UINT32_MAX) continue;
        uint32_t depth = 0;
        frame[depth] = root;
        edge[root] = p->into_of[root];
        index[root] = low[root] = next++;
        stack[sp++] = root, on[root] = 1;
        for (;;) {
            uint32_t v = frame[depth];
            if (edge[v] < p->into_of[v + 1]) {
                uint32_t to = p->into[edge[v]++];
                if (index[to] == UINT32_MAX) {
                    index[to] = low[to] = next++;
                    stack[sp++] = to, on[to] = 1;
                    edge[to] = p->into_of[to];
                    frame[++depth] = to;
                } else if (on[to] && index[to] < low[v]) {
                    low[v] = index[to];
                }
                continue;
            }
            if (low[v] == index[v]) {
                uint32_t member;
                do {
                    member = stack[--sp];
                    on[member] = 0;
                    p->scc[member] = p->nsccs;
                    p->order[placed++] = member;
                } while (member != v);
                p->nsccs++;
            }
            if (!depth) break;
            uint32_t parent = frame[--depth];
            if (low[v] < low[parent]) low[parent] = low[v];
        }
    }
    free(index), free(low), free(stack), free(frame), free(edge), free(on);
    return ok ? 0 : -1;
}

// ---- What a function does to the state ----------------------------------------------------------

static void mark(uint64_t *bits, uint64_t offset, unsigned bytes) {
    for (uint64_t unit = offset / 8; unit <= (offset + bytes - 1) / 8; ++unit) bits[unit / 64] |= UINT64_C(1) << (unit % 64);
}

// The function's own part: what its blocks do, without its callees.
static void own_summary(const RcProgram *p, uint32_t i) {
    const RcFunc *f = p->funcs[i];
    RcSummary *s = &p->summary[i];
    if (f->open || f->truncated) s->whole |= RC_WHOLE_OPEN;
    for (size_t k = 0; k < f->nblocks; ++k) {
        const IrBlock *b = f->blocks[k];
        for (uint32_t o = 0; o < b->nops; ++o) {
            const IrOp *op = &b->ops[o];
            switch ((IrOpcode)op->op) {
            case IR_GET: mark(s->reads, op->imm, ir_type_bytes((IrType)op->ty)); break;
            case IR_PUT: mark(s->writes, op->imm, ir_type_bytes((IrType)op->sty)); break;
            case IR_CALL: case IR_CALL_IF: { // a helper: what it says it touches (of this call, or of any), or any of the state
                const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
                unsigned reads = h ? h->effects & IR_HELPER_READS_STATE : 1, writes = h ? h->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH) : 1;
                IrHelperTouch touch;
                int said = ir_call_touch(b, op, &touch);
                const uint64_t *r = said ? touch.reads : h ? h->reads : NULL, *w = said ? touch.writes : h ? h->writes : NULL;
                if ((reads && !r) || (writes && !w)) s->whole |= RC_WHOLE_HELPER;
                for (const uint64_t *x = reads ? r : NULL; x && *x; ++x) mark(s->reads, ir_state_span_offset(*x), ir_state_span_bytes(*x));
                for (const uint64_t *x = writes ? w : NULL; x && *x; ++x) mark(s->writes, ir_state_span_offset(*x), ir_state_span_bytes(*x));
                break;
            }
            case IR_LOAD_STATE: mark(s->writes, ir_state_span_offset(op->imm), ir_state_span_bytes(op->imm)); break;
            case IR_STORE_STATE: mark(s->reads, ir_state_span_offset(op->imm), ir_state_span_bytes(op->imm)); break;
            default: break;
            }
        }
        if (b->term.kind == IR_TERM_SYSCALL) s->whole |= RC_WHOLE_SYSCALL;
    }
    for (size_t k = 0; k < f->nblocks; ++k) { // a jump out of the function to code that is no function of the program
        const IrTerm *t = &f->blocks[k]->term;
        if (t->kind == IR_TERM_JUMP && t->hint == IR_HINT_NONE && !rc_func_block(f, t->pc) && rc_program_func(p, t->pc) == RC_NO_FUNC)
            s->whole |= RC_WHOLE_UNKNOWN;
    }
    for (size_t k = 0; k < f->ncalls; ++k) {
        const RcCall *c = &f->calls[k];
        if (c->indirect) s->whole |= RC_WHOLE_INDIRECT;
        else if (rc_program_func(p, c->target) == RC_NO_FUNC) s->whole |= RC_WHOLE_UNKNOWN;
    }
}

// A function's summary takes in its callees': to a fixed point, components bottom-up (so one pass
// but for the functions of a component, which are gone over until nothing changes).
static int summaries(RcProgram *p) {
    size_t words = (p->guest->state_size / 8 + 64) / 64;
    p->state_words = words;
    p->summary = calloc(p->nfuncs ? p->nfuncs : 1, sizeof *p->summary);
    if (!p->summary) return -1;
    for (size_t i = 0; i < p->nfuncs; ++i) {
        p->summary[i].reads = calloc(2 * words, sizeof(uint64_t));
        if (!p->summary[i].reads) return -1;
        p->summary[i].writes = p->summary[i].reads + words;
        own_summary(p, (uint32_t)i);
    }
    for (size_t at = 0; at < p->nfuncs;) {
        size_t end = at;
        while (end < p->nfuncs && p->scc[p->order[end]] == p->scc[p->order[at]]) ++end;
        for (int changed = 1; changed;) {
            changed = 0;
            for (size_t k = at; k < end; ++k) {
                uint32_t i = p->order[k];
                RcSummary *s = &p->summary[i];
                for (uint32_t e = p->into_of[i]; e < p->into_of[i + 1]; ++e) {
                    const RcSummary *c = &p->summary[p->into[e]];
                    if (c->whole && !(s->whole & RC_WHOLE_CALLEE)) s->whole |= RC_WHOLE_CALLEE, changed = 1;
                    for (size_t w = 0; w < 2 * words; ++w) {
                        uint64_t all = s->reads[w] | c->reads[w];
                        if (all != s->reads[w]) s->reads[w] = all, changed = 1;
                    }
                }
            }
        }
        at = end;
    }
    return 0;
}

int rc_program_build(RcProgram *p, const IrGuest *guest, const uint64_t *entries, size_t nentries, const RcSource *source,
                     size_t max_funcs, size_t max_blocks) {
    memset(p, 0, sizeof *p);
    p->guest = guest;
    if (source->images) {
        p->image = malloc(source->images * sizeof *p->image);
        if (!p->image) return -1;
        memcpy(p->image, source->image, source->images * sizeof *p->image);
        p->images = source->images;
    }
    if (functions(p, entries, nentries, source, max_funcs, max_blocks) || call_graph(p) || components(p) || summaries(p)) {
        rc_program_destroy(p);
        return -1;
    }
    return 0;
}

// ---- As text ------------------------------------------------------------------------------------

static void print_units(const RcProgram *p, const uint64_t *bits, FILE *out) {
    int any = 0;
    for (size_t unit = 0; unit < p->state_words * 64; ++unit) {
        if (!(bits[unit / 64] >> (unit % 64) & 1)) continue;
        const char *name = p->guest->slot_name ? p->guest->slot_name((uint32_t)unit * 8) : NULL;
        if (name) fprintf(out, " %s", name);
        else fprintf(out, " +%zu", unit * 8);
        any = 1;
    }
    if (!any) fputs(" nothing", out);
}

// The text a constant of the function points at: at least 4 printable characters and their NUL.
static void print_strings(const RcFunc *f, const RcFacts *facts, FILE *out) {
    enum { MOST = 16, LONGEST = 60 };
    uint64_t seen[MOST];
    size_t nseen = 0;
    for (size_t k = 0; k < f->nblocks && nseen < MOST; ++k) {
        const IrBlock *b = f->blocks[k];
        for (uint32_t o = 0; o < b->nops && nseen < MOST; ++o) {
            const IrOp *op = &b->ops[o];
            unsigned char text[LONGEST + 1];
            if (op->op != IR_CONST || op->imm < 4096) continue;
            size_t n = facts->read(facts->ctx, op->imm, text, sizeof text), len = 0, dup = 0;
            while (len < n && text[len] >= 0x20 && text[len] < 0x7f) ++len;
            if (len < 4 || (len < n && text[len] != 0 && text[len] != '\n') || (len == n && n < sizeof text)) continue;
            for (size_t i = 0; i < nseen; ++i) dup |= seen[i] == op->imm;
            if (dup) continue;
            seen[nseen++] = op->imm;
            fprintf(out, "%s \"", nseen == 1 ? "\n  text:" : "");
            for (size_t i = 0; i < len; ++i) {
                if (text[i] == '"' || text[i] == '\\') fputc('\\', out);
                fputc(text[i], out);
            }
            fputs(len == LONGEST + 1 ? "...\"" : "\"", out);
        }
    }
}

static void print_syscalls(const RcFunc *f, const RcFacts *facts, FILE *out) {
    int any = 0;
    for (size_t k = 0; k < f->nblocks; ++k) {
        const uint64_t *numbers = NULL;
        size_t n = f->blocks[k]->term.kind == IR_TERM_SYSCALL ? facts->syscalls(facts->ctx, f->blocks[k]->pc, &numbers) : 0;
        for (size_t i = 0; i < n; ++i) fprintf(out, "%s %" PRIu64, any++ ? "" : "\n  system calls seen:", numbers[i]);
    }
}

void rc_program_print(const RcProgram *p, const RcFacts *facts, FILE *out) {
    // The calls by callee, for each function's callers.
    uint32_t *callers_of = calloc(p->nfuncs + 2, sizeof *callers_of), *callers = malloc((p->ncalls + 1) * sizeof *callers);
    if (callers_of && callers) {
        for (size_t e = 0; e < p->ncalls; ++e) callers_of[p->calls[e].callee + 2]++;
        for (size_t i = 0; i < p->nfuncs; ++i) callers_of[i + 2] += callers_of[i + 1];
        for (size_t e = 0; e < p->ncalls; ++e) callers[callers_of[p->calls[e].callee + 1]++] = p->calls[e].caller;
    }
    static const char *const why[] = {"helper", "syscall", "indirect-call", "open", "unknown-callee", "callee"};
    for (size_t k = 0; k < p->nfuncs; ++k) {
        uint32_t i = p->order[k];
        const RcFunc *f = p->funcs[i];
        const RcSummary *s = &p->summary[i];
        fprintf(out, "function %" PRIx64 ": component %" PRIu32 ", %zu blocks, %zu edges, %zu calls%s\n", f->entry, p->scc[i],
                f->nblocks, f->nedges, f->ncalls, f->open ? ", open" : "");
        for (size_t j = 0; j < f->njumps; ++j) {
            fprintf(out, "  by address at %" PRIx64 "%s:", f->jumps[j].pc, f->jumps[j].all ? ", nowhere else" : "");
            for (size_t k = 0; k < f->jumps[j].n; ++k) fprintf(out, " %" PRIx64, f->jumps[j].at[k]);
            fputc('\n', out);
        }
        if (facts && facts->found) fprintf(out, "  found by: %s\n", rc_found_by(facts->found(facts->ctx, f->entry)));
        if (facts && facts->times_called) fprintf(out, "  called in the runs: %" PRIu64 " times\n", facts->times_called(facts->ctx, f->entry));
        if (callers_of && callers) {
            fputs("  called by:", out);
            uint32_t last = RC_NO_FUNC;
            for (uint32_t e = callers_of[i]; e < callers_of[i + 1]; ++e) {
                if (callers[e] != last) fprintf(out, " %" PRIx64, p->funcs[callers[e]]->entry);
                last = callers[e];
            }
            if (callers_of[i] == callers_of[i + 1]) fputs(" nobody seen", out);
            fputs("\n", out);
        }
        fputs("  calls:", out);
        for (uint32_t e = p->calls_of[i]; e < p->calls_of[i + 1]; ++e)
            fprintf(out, " %" PRIx64 "%s", p->funcs[p->calls[e].callee]->entry, p->calls[e].seen ? "(seen)" : "");
        if (p->calls_of[i] == p->calls_of[i + 1]) fputs(" none", out);
        if (p->jumps_of[i] != p->jumps_of[i + 1]) fputs("\n  jumps to:", out);
        for (uint32_t e = p->jumps_of[i]; e < p->jumps_of[i + 1]; ++e)
            fprintf(out, " %" PRIx64 "%s", p->funcs[p->jumps[e].callee]->entry, p->jumps[e].seen ? "(seen)" : "");
        fputs("\n  reads:", out);
        print_units(p, s->reads, out);
        fputs("\n  writes:", out);
        print_units(p, s->writes, out);
        if (s->whole) {
            fputs("\n  and the whole state:", out);
            for (unsigned bit = 0; bit < 6; ++bit)
                if (s->whole >> bit & 1) fprintf(out, " %s", why[bit]);
        }
        if (facts && facts->read) print_strings(f, facts, out);
        if (facts && facts->syscalls) print_syscalls(f, facts, out);
        fputs("\n", out);
    }
    free(callers_of);
    free(callers);
}
