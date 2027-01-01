#include "entries.h"

#include <stdlib.h>
#include <string.h>

// A function found: built by itself, every block its jumps reach.
typedef struct Found {
    uint64_t at;
    uint8_t how;
    uint8_t looked; // its calls, jumps and constants have been gone through
    RcFunc *f;      // NULL: nothing lifts there
    uint64_t end;   // of its bytes that follow on each other from `at`
} Found;

typedef struct Search {
    const IrGuest *guest;
    const RcSource *source;
    const RcWhere *where;
    size_t max_blocks;
    Found *found; // sorted by `at`
    size_t n, cap;
} Search;

static size_t place(const Search *s, uint64_t at) { // the first at or after it
    size_t lo = 0, hi = s->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->found[mid].at < at) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static const RcRange *in_ranges(const RcRange *r, size_t n, uint64_t at) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (r[mid].from <= at) lo = mid + 1;
        else hi = mid;
    }
    return lo && at < r[lo - 1].to ? &r[lo - 1] : NULL;
}

static int in_code(const Search *s, uint64_t at) { return in_ranges(s->where->code, s->where->ncode, at) != NULL; }
static const RcRange *extent(const Search *s, uint64_t at) { return in_ranges(s->where->extents, s->where->nextents, at); }
static int inside_extent(const Search *s, uint64_t at) {
    const RcRange *x = extent(s, at);
    return x && x->from != at;
}

static uint64_t block_end(const IrBlock *b) {
    uint64_t end = b->pc + b->len;
    for (uint32_t i = 0; i < b->nranges; ++i)
        if (b->ranges[i].pc + b->ranges[i].len > end) end = b->ranges[i].pc + b->ranges[i].len;
    return end;
}

// Every address the block goes to directly, one after another from *i = 0; 0 when there is no more.
static int goes_to(const IrBlock *b, uint32_t *i, uint64_t *to) {
    for (; *i < b->nops; ++*i)
        if (b->ops[*i].op == IR_EXIT_IF && b->ops[*i].aux == IR_TRAP_NONE) return *to = b->ops[(*i)++].imm, 1;
    const IrTerm *t = &b->term;
    uint32_t k = (*i)++ - b->nops;
    if (t->kind == IR_TERM_JUMP && t->hint != IR_HINT_CALL && k == 0) return *to = t->pc, 1;
    if (t->kind == IR_TERM_BRANCH && k < 2) return *to = k ? t->pc_false : t->pc, 1;
    return 0;
}

// Whether something says by itself that there is a function: not a guess, nor a jump alone.
static int sure(const Found *x) { return x->f && (x->how & (RC_FOUND_RUN | RC_FOUND_EXTENT | RC_FOUND_CALL)); }

// Whether `at` is in the middle of a function that is sure: inside its bytes or one of its blocks.
static int middle(const Search *s, uint64_t at) {
    if (inside_extent(s, at)) return 1;
    for (size_t i = place(s, at + 1); i-- > 0;) {
        if (!sure(&s->found[i])) continue;
        return s->found[i].at != at && (at < s->found[i].end || rc_func_block(s->found[i].f, at));
    }
    return 0;
}

// Whether code only guessed to be a function reads as one: whatever it goes to is code that lifts,
// and it goes into the middle of no function that is sure (a case of that one's switch does).
static int plausible(const Search *s, const RcFunc *f) {
    if (f->truncated) return 0;
    for (size_t k = 0; k < f->nblocks; ++k) {
        const IrBlock *b = f->blocks[k];
        uint64_t to;
        size_t at = place(s, b->pc);
        if (b->pc != f->entry && (middle(s, b->pc) || (at < s->n && s->found[at].at == b->pc && sure(&s->found[at]))))
            continue; // of another function, which this one ends with a jump to
        for (uint32_t i = 0; goes_to(b, &i, &to);)
            if (!rc_func_block(f, to) || middle(s, to)) return 0;
        if (b->term.kind == IR_TERM_TRAP && b->pc == f->entry) return 0;
    }
    for (size_t i = 0; i < f->ncalls; ++i)
        if (!f->calls[i].indirect && (!in_code(s, f->calls[i].target) || inside_extent(s, f->calls[i].target))) return 0;
    return 1;
}

// There is a function at `at`, says `how`. -1 without memory.
static int add(Search *s, uint64_t at, uint8_t how) {
    size_t i = place(s, at);
    int known = i < s->n && s->found[i].at == at;
    if (known) {
        int was = !RC_FOUND_GUESS(s->found[i].how);
        s->found[i].how |= how;
        if (was || RC_FOUND_GUESS(how)) return 0;
        s->found[i].looked = 0; // no guess any more: nor is what it calls
        if (s->found[i].f) return 0;
    }
    if (!in_code(s, at)) return 0;
    Found x = {.at = at, .how = known ? s->found[i].how : how, .end = at};
    x.f = malloc(sizeof *x.f);
    if (!x.f) return -1;
    if (rc_func_build(x.f, s->guest, at, s->source, NULL, 0, s->max_blocks)) free(x.f), x.f = NULL;
    else if (RC_FOUND_GUESS(how) && !plausible(s, x.f)) rc_func_destroy(x.f), free(x.f), x.f = NULL;
    for (size_t k = x.f ? rc_func_block_index(x.f, at) : 0; x.f && k < x.f->nblocks && x.f->blocks[k]->pc <= x.end; ++k) {
        uint64_t end = block_end(x.f->blocks[k]);
        if (end > x.end) x.end = end;
    }
    if (known) return s->found[i] = x, 0;
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 256;
        Found *p = realloc(s->found, cap * sizeof *p);
        if (!p) {
            if (x.f) rc_func_destroy(x.f), free(x.f);
            return -1;
        }
        s->found = p, s->cap = cap;
    }
    memmove(s->found + i + 1, s->found + i, (s->n - i) * sizeof *s->found);
    s->found[i] = x;
    s->n++;
    return 0;
}

// Whether `at` may be one that nobody knows yet: code, not inside a function that is known.
static int unknown(const Search *s, uint64_t at) {
    if (!in_code(s, at) || inside_extent(s, at)) return 0;
    size_t i = place(s, at);
    if (i < s->n && s->found[i].at == at) return 1; // known: one more that says so
    while (i-- > 0)
        if (s->found[i].f) return at >= s->found[i].end && !rc_func_block(s->found[i].f, at);
    return 1;
}

// Whether the function goes out of itself when it jumps to `to`: out of its extent where the tables
// say it, else before its entry or past the next function's.
static int outside(const Search *s, const Found *x, uint64_t to) {
    if (inside_extent(s, to)) return 0; // another's middle: no entry, whoever jumps there
    const RcRange *own = extent(s, x->at);
    if (own) return to < own->from || to >= own->to;
    if (to < x->at) return 1;
    for (size_t i = place(s, x->at + 1); i < s->n && s->found[i].at <= to; ++i)
        if (sure(&s->found[i])) return 1;
    return 0;
}

// What the functions found so far call, and where they jump out of themselves.
static int follow(Search *s, int *more) {
    for (int again = 1; again;) {
        again = 0;
        for (size_t i = 0; i < s->n; ++i) {
            if (s->found[i].looked || !s->found[i].f) continue;
            s->found[i].looked = 1, again = *more = 1;
            const RcFunc *f = s->found[i].f;
            uint8_t how = RC_FOUND_GUESS(s->found[i].how) ? RC_FOUND_ASIDE : RC_FOUND_CALL;
            for (size_t k = 0; k < f->ncalls; ++k) { // (adding moves found[], not the function)
                const RcCall *c = &f->calls[k];
                if (!c->indirect && add(s, c->target, how)) return -1;
                for (size_t j = 0; j < c->nseen; ++j)
                    if (add(s, c->seen[j], RC_FOUND_RUN)) return -1;
            }
            i = (size_t)-1; // from the first again: some may be before it
        }
    }
    size_t before = s->n;
    for (size_t i = 0; i < s->n; ++i) {
        const Found x = s->found[i];
        for (size_t k = 0; sure(&x) && k < x.f->nblocks; ++k) { // (a guess is no reason for another function)
            uint64_t to, pc = x.f->blocks[k]->pc;
            if (pc != x.at && !inside_extent(s, pc) && outside(s, &x, pc)) continue; // another's code: it says itself
            for (uint32_t o = 0; goes_to(x.f->blocks[k], &o, &to);)
                if (outside(s, &x, to) && add(s, to, RC_FOUND_JUMP)) return -1;
        }
    }
    *more |= s->n != before;
    return 0;
}

static int word_at(const Search *s, uint64_t at, uint64_t *v) {
    unsigned char b[8];
    if (s->where->read(s->where->ctx, at, b, 8) != 8) return 0;
    *v = 0;
    for (unsigned i = 0; i < 8; ++i) *v |= (uint64_t)b[i] << (8 * i);
    return 1;
}

typedef struct Words {
    uint64_t *at;
    size_t n, cap;
} Words;
static int keep(Words *w, uint64_t at) {
    if (w->n == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 256;
        uint64_t *p = realloc(w->at, cap * sizeof *p);
        if (!p) return -1;
        w->at = p, w->cap = cap;
    }
    w->at[w->n++] = at;
    return 0;
}
static int by_address(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static int among(const Words *w, uint64_t at) { return w->n && bsearch(&at, w->at, w->n, sizeof at, by_address) != NULL; }

// The guesses: addresses of code among the constants of the functions found, and among the data.
// A function that jumps by address and holds the address of a table of places in its own code has
// a switch there: those are its blocks (`cases`: the words of such tables).
static int guess(Search *s, int *more) {
    Words constants = {0}, cases = {0};
    int failed = 0;
    size_t before = s->n;
    for (size_t i = 0; i < s->n && !failed; ++i) {
        const Found x = s->found[i];
        for (size_t k = 0; x.f && k < x.f->nblocks && !failed; ++k)
            for (uint32_t o = 0; o < x.f->blocks[k]->nops && !failed; ++o)
                if (x.f->blocks[k]->ops[o].op == IR_CONST) failed = keep(&constants, x.f->blocks[k]->ops[o].imm);
    }
    if (!failed) qsort(constants.at, constants.n, sizeof *constants.at, by_address);
    for (size_t i = 0; i < s->n && !failed; ++i) {
        const Found x = s->found[i];
        if (!x.f || !x.f->open) continue;
        const RcRange *own = extent(s, x.at);
        size_t next = i + 1;
        while (next < s->n && !sure(&s->found[next])) ++next;
        uint64_t end = own ? own->to : next < s->n ? s->found[next].at : UINT64_MAX;
        for (size_t k = 0; k < x.f->nblocks && !failed; ++k)
            for (uint32_t o = 0; o < x.f->blocks[k]->nops && !failed; ++o) {
                const IrOp *op = &x.f->blocks[k]->ops[o];
                if (op->op != IR_CONST || !in_ranges(s->where->data, s->where->ndata, op->imm)) continue;
                uint64_t to;
                for (uint64_t at = op->imm; !failed && word_at(s, at, &to) && to > x.at && to < end; at += 8) failed = keep(&cases, at);
            }
    }
    if (!failed) qsort(cases.at, cases.n, sizeof *cases.at, by_address);
    for (size_t i = 0; i < constants.n && !failed; ++i)
        if ((!i || constants.at[i] != constants.at[i - 1]) && unknown(s, constants.at[i])) failed = add(s, constants.at[i], RC_FOUND_CODE);
    for (size_t d = 0; d < s->where->ndata && !failed; ++d)
        for (uint64_t at = (s->where->data[d].from + 7) & ~UINT64_C(7), to; at + 8 <= s->where->data[d].to && !failed; at += 8)
            if (word_at(s, at, &to) && in_code(s, to) && !among(&cases, at) && unknown(s, to)) failed = add(s, to, RC_FOUND_DATA);
    *more |= s->n != before;
    free(constants.at), free(cases.at);
    return failed ? -1 : 0;
}

int rc_entries_find(RcEntries *e, const IrGuest *guest, const RcSource *source, const RcWhere *where, const uint64_t *given, size_t ngiven,
                    size_t max_blocks) {
    Search s = {.guest = guest, .source = source, .where = where, .max_blocks = max_blocks};
    int failed = 0, more = 1;
    memset(e, 0, sizeof *e);
    for (size_t i = 0; i < ngiven && !failed; ++i) failed = add(&s, given[i], RC_FOUND_RUN);
    for (size_t i = 0; i < where->nextents && !failed; ++i) failed = add(&s, where->extents[i].from, RC_FOUND_EXTENT);
    // What is known first, as far as it goes, and then what is guessed: a guess that lies inside a
    // function found later would be one too many.
    while (!failed && more) {
        more = 0;
        e->rounds++;
        failed = follow(&s, &more);
        if (!failed && !more) failed = guess(&s, &more);
    }
    if (!failed && !(e->at = malloc((s.n + 1) * sizeof *e->at))) failed = 1;
    for (size_t i = 0; i < s.n; ++i) {
        if (!s.found[i].f) continue;
        if (!failed) e->at[e->n++] = (RcEntry){s.found[i].at, s.found[i].how};
        rc_func_destroy(s.found[i].f);
        free(s.found[i].f);
    }
    free(s.found);
    if (failed) rc_entries_destroy(e);
    return failed ? -1 : 0;
}

void rc_entries_destroy(RcEntries *e) {
    free(e->at);
    memset(e, 0, sizeof *e);
}

uint8_t rc_entries_how(const RcEntries *e, uint64_t pc) {
    size_t lo = 0, hi = e->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (e->at[mid].at < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < e->n && e->at[lo].at == pc ? e->at[lo].how : 0;
}
