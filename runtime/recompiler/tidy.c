#include "recompiler/tidy.h"

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct Line {
    const char *at;
    size_t n;
    const char *name; // a declaration of the head that may go: its variable
    size_t name_n;
    int macro, gone;
    char *own; // the line's text where it was written anew
} Line;

static int word(int ch) { return isalnum((unsigned char)ch) || ch == '_'; }

// Whether the name is a word of the line.
static int names(const Line *l, const char *name, size_t n) {
    for (size_t i = 0; i + n <= l->n; ++i)
        if (!memcmp(l->at + i, name, n) && (!i || !word(l->at[i - 1])) && (i + n == l->n || !word(l->at[i + n]))) return 1;
    return 0;
}

static int starts(const Line *l, const char *with) { return l->n >= strlen(with) && !memcmp(l->at, with, strlen(with)); }

// A declaration of one variable at the head: `    [const ]TYPE name[...]`, whose initializer (a
// register as entered, a constant, another variable) does nothing but give a value.
static void declaration(Line *l) {
    static const char *const types[] = {"uint64_t ", "IrV128 ", "unsigned char ", "uint8_t ", "uint16_t ", "uint32_t ", "unsigned ", NULL};
    Line rest = *l;
    if (!starts(&rest, "    ")) return;
    rest.at += 4, rest.n -= 4;
    if (starts(&rest, "const ")) rest.at += 6, rest.n -= 6;
    for (int i = 0; types[i]; ++i) {
        if (!starts(&rest, types[i])) continue;
        const char *name = rest.at + strlen(types[i]);
        size_t n = 0, left = rest.n - strlen(types[i]);
        while (n < left && word(name[n])) n++;
        if (!n || memchr(name + n, ',', left - n)) return; // several at once: left alone
        l->name = name, l->name_n = n;
        return;
    }
}

// ---- What is given a value nobody reads -----------------------------------------------------------
//
// A register's variable (r_...) or a value (vN) whose every appearance in the function is the left
// side of a statement that gives it a value, and whose right side does nothing but compute (no
// call, no helper, no jump: only the reading form's own words for a number, a load or an address),
// is not read by anybody: the statements go, and so does what only they read, and the variable's
// declaration. A statement whose right side does something stays as it is, with its variable.

typedef struct Name {
    const char *at;
    size_t n;
    size_t all, given; // appearances, and those that are the left side of a statement that can go
} Name;

static int by_name(const void *a, const void *b) {
    const Name *x = a, *y = b;
    int c = memcmp(x->at, y->at, x->n < y->n ? x->n : y->n);
    return c ? c : (x->n > y->n) - (x->n < y->n);
}

static Name *find(Name *names, size_t n, const char *at, size_t len) {
    Name key = {at, len, 0, 0};
    return bsearch(&key, names, n, sizeof *names, by_name);
}

// A word that may be tracked: r_... or v<digits>.
static size_t tracked(const char *p, const char *end) {
    size_t n = 0;
    if (p + 2 < end && p[0] == 'r' && p[1] == '_') {
        while (p + n < end && word(p[n])) n++;
        return n;
    }
    if (p + 1 < end && p[0] == 'v' && isdigit((unsigned char)p[1])) {
        while (p + n < end && word(p[n])) n++;
        for (size_t i = 1; i < n; ++i)
            if (!isdigit((unsigned char)p[i])) return 0;
        return n;
    }
    return 0;
}

// Whether the text only computes: every word before a bracket is one of the reading form's own
// for a number, a load or an address.
static int computes(const char *p, const char *end) {
    static const char *const pure[] = {"u8", "u16", "u32", "u8s", "u16s", "u32s", "u64s", "v128s", "mem8", "mem16", "mem32", "mem64", "mem128",
                                       "addr", "rc_frame", "rc_at", "rc_entry", "rc_entry_vector", "rc_stack", "rc_as_u64", "rc_as_v128", "sizeof", NULL};
    for (const char *q = p; q < end; ++q) {
        if (*q == ';' || *q == '{' || *q == '}') return 0;
        if (!word(*q) || (q > p && word(q[-1]))) continue;
        const char *w = q;
        while (q < end && word(*q)) q++;
        size_t n = (size_t)(q - w);
        if (q < end && *q == '(') {
            int ok = (n > 3 && !memcmp(w, "ir_", 3)) || (n > 1 && w[0] == 'S' && isdigit((unsigned char)w[1]));
            for (int i = 0; !ok && pure[i]; ++i) ok = strlen(pure[i]) == n && !memcmp(pure[i], w, n);
            if (!ok) return 0;
        }
        q--;
    }
    return 1;
}

// The name a line gives a value, when the line is such a statement and can go: `X = ...;`,
// `const TYPE X = ...;`, `struct sN *const X = ...;`. 0 when it is none.
static size_t gives(const Line *l, const char **name) {
    const char *p = l->at, *end = l->at + l->n;
    while (p < end && *p == ' ') p++;
    if (end - p < 6 || end[-1] != ';') return 0;
    if (end - p > 6 && !memcmp(p, "const ", 6)) {
        p += 6;
        while (p < end && word(*p)) p++;
        if (p == end || *p != ' ') return 0;
        p++;
    } else if (end - p > 8 && !memcmp(p, "struct s", 8)) {
        const char *q = p + 8;
        while (q < end && isdigit((unsigned char)*q)) q++;
        if (end - q < 8 || memcmp(q, " *const ", 8)) return 0;
        p = q + 8;
    }
    size_t n = tracked(p, end);
    if (!n || end - (p + n) < 4 || memcmp(p + n, " = ", 3)) return 0;
    if (!computes(p + n + 3, end - 1)) return 0;
    *name = p;
    return n;
}

// A declaration of registers' variables: `    uint64_t r_a, r_b;` or `    struct sN *r_a;`. The
// first name's place, or NULL.
static const char *declares(const Line *l) {
    const char *p = l->at, *end = l->at + l->n;
    if (l->n < 8 || end[-1] != ';' || memchr(p, '=', l->n) || memchr(p, '(', l->n)) return NULL;
    if (l->n > 13 && !memcmp(p, "    uint64_t ", 13)) p += 13;
    else if (l->n > 12 && !memcmp(p, "    struct s", 12)) {
        p += 12;
        while (p < end && isdigit((unsigned char)*p)) p++;
        if (end - p < 3 || memcmp(p, " *", 2)) return NULL;
        p += 2;
    } else return NULL;
    return tracked(p, end) && p[0] == 'r' ? p : NULL;
}

static int unread(Line *lines, size_t n) {
    size_t count = 0, cap = 0;
    Name *names = NULL;
    // The names: the variables declared, and the values given by a statement that can go.
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < n; ++i) {
            const char *p = declares(&lines[i]), *end = lines[i].at + lines[i].n, *given;
            size_t len = p ? 0 : gives(&lines[i], &given);
            if (!p && len && given[0] == 'v') p = given, end = given + len;
            for (; p && p < end; ++p) {
                size_t w = (p == lines[i].at || !word(p[-1])) ? tracked(p, end) : 0;
                if (!w) continue;
                if (pass) names[count] = (Name){p, w, 0, 0};
                count++, p += w - 1;
            }
        }
        if (pass) break;
        cap = count, count = 0;
        names = malloc((cap ? cap : 1) * sizeof *names);
        if (!names) return -1;
    }
    qsort(names, count, sizeof *names, by_name);
    size_t unique = 0;
    for (size_t i = 0; i < count; ++i)
        if (!unique || by_name(&names[unique - 1], &names[i])) names[unique++] = names[i];
    count = unique;
    // Appearances outside the declarations.
    for (size_t i = 0; i < n; ++i) {
        const char *given = NULL, *end = lines[i].at + lines[i].n;
        size_t len = lines[i].gone || declares(&lines[i]) ? 0 : gives(&lines[i], &given);
        if (lines[i].gone || declares(&lines[i])) continue;
        for (const char *p = lines[i].at; p < end; ++p) {
            size_t w = (p == lines[i].at || !word(p[-1])) ? tracked(p, end) : 0;
            Name *x = w ? find(names, count, p, w) : NULL;
            if (x) x->all++, x->given += len && p == given;
            if (w) p += w - 1;
        }
    }
    for (int more = 1; more;) {
        more = 0;
        for (size_t i = 0; i < n; ++i) {
            const char *given = NULL, *end = lines[i].at + lines[i].n;
            if (lines[i].gone || declares(&lines[i])) continue;
            size_t len = gives(&lines[i], &given);
            Name *x = len ? find(names, count, given, len) : NULL;
            if (!x || x->all != x->given) continue;
            lines[i].gone = 1, more = 1;
            for (const char *p = lines[i].at; p < end; ++p) {
                size_t w = (p == lines[i].at || !word(p[-1])) ? tracked(p, end) : 0;
                Name *y = w ? find(names, count, p, w) : NULL;
                if (y) y->all--, y->given -= p == given;
                if (w) p += w - 1;
            }
        }
    }
    // The declarations, without the variables nothing names any more.
    for (size_t i = 0; i < n; ++i) {
        const char *first = declares(&lines[i]), *end = lines[i].at + lines[i].n;
        if (!first || lines[i].gone) continue;
        char *text = malloc(lines[i].n + 1);
        if (!text) return free(names), -1;
        size_t at = (size_t)(first - lines[i].at), kept = 0;
        memcpy(text, lines[i].at, at);
        for (const char *p = first; p < end; ++p) {
            size_t w = (p == lines[i].at || !word(p[-1])) ? tracked(p, end) : 0;
            if (!w) continue;
            const Name *x = find(names, count, p, w);
            if (!x || x->all) {
                if (kept++) text[at++] = ',', text[at++] = ' ';
                memcpy(text + at, p, w), at += w;
            }
            p += w - 1;
        }
        text[at++] = ';';
        if (!kept) lines[i].gone = 1, free(text);
        else lines[i].own = text, lines[i].n = at;
    }
    free(names);
    return 0;
}

// ---- A variable given its one value where it is declared ------------------------------------------
//
// A register's variable that one statement of the text gives a value, before every other place that
// names it and with all of them inside the braces that statement is in, is declared there:
// `uint64_t r_rax_3 = ...;`. Nothing of what the text does changes.

typedef struct Late {
    const char *at;
    size_t n;
    size_t first, last, given, count; // lines: the first and last that name it, the one that gives it a value; and how many do
    size_t gives;                     // statements that give it a value
    size_t declared;                  // the line of its declaration
    const char *type;                 // "uint64_t " or "struct sN *"
    size_t type_n;
} Late;

static int by_late(const void *a, const void *b) {
    const Late *x = a, *y = b;
    int c = memcmp(x->at, y->at, x->n < y->n ? x->n : y->n);
    return c ? c : (x->n > y->n) - (x->n < y->n);
}

static const char *text_of(const Line *l) { return l->own ? l->own : l->at; }
static size_t indent_of(const Line *l) {
    size_t k = 0;
    while (k < l->n && text_of(l)[k] == ' ') k++;
    return k;
}
// A line that is no statement of its own depth: a label, a case, nothing, or the preprocessor's.
static int label_line(const Line *l) {
    const char *p = text_of(l) + indent_of(l);
    size_t n = l->n - indent_of(l);
    if (!n || *p == '#') return 1;
    if ((n > 5 && !memcmp(p, "case ", 5)) || (n >= 8 && !memcmp(p, "default:", 8))) return 2;
    return n > 4 && p[0] == 'L' && p[1] == '_' && p[n - 1] == ';' && p[n - 2] == ':';
}

static int late(Line *lines, size_t n) {
    size_t count = 0;
    Late *names = NULL;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < n; ++i) {
            Line l = lines[i];
            l.at = text_of(&lines[i]);
            const char *p = lines[i].gone ? NULL : declares(&l), *end = l.at + l.n, *type = l.at + 4;
            for (; p && p < end; ++p) {
                size_t w = !word(p[-1]) ? tracked(p, end) : 0;
                if (!w) continue;
                if (pass) {
                    size_t tn = !memcmp(type, "uint64_t ", 9) ? 9 : (size_t)(declares(&l) - type);
                    names[count] = (Late){.at = p, .n = w, .first = SIZE_MAX, .declared = i, .type = type, .type_n = tn};
                }
                count++, p += w - 1;
            }
        }
        if (pass) break;
        names = malloc((count ? count : 1) * sizeof *names);
        if (!names) return -1;
        count = 0;
    }
    qsort(names, count, sizeof *names, by_late);
    for (size_t i = 0; i < n; ++i) {
        Line l = lines[i];
        l.at = text_of(&lines[i]);
        if (l.gone || declares(&l)) continue;
        const char *end = l.at + l.n, *start = l.at + indent_of(&lines[i]);
        for (const char *p = l.at; p < end; ++p) {
            size_t w = (p == l.at || !word(p[-1])) ? tracked(p, end) : 0;
            if (!w) continue;
            Late key = {.at = p, .n = w}, *x = bsearch(&key, names, count, sizeof *names, by_late);
            if (x) {
                if (x->first == SIZE_MAX) x->first = i;
                if (x->last != i || !x->count) x->count++;
                x->last = i;
                if (p == start && end - (p + w) > 3 && !memcmp(p + w, " = ", 3)) x->gives++, x->given = i;
                else if (x->gives && x->given == i) x->gives = 2; // it reads itself
            }
            p += w - 1;
        }
    }
    for (size_t k = 0; k < count; ++k) {
        Late *x = &names[k];
        if (x->gives != 1 || x->first != x->given) continue;
        size_t depth = indent_of(&lines[x->given]), end = x->given + 1, before = x->given;
        for (; end < n; ++end)
            if (!lines[end].gone && !label_line(&lines[end]) && indent_of(&lines[end]) < depth) break;
        if (x->last >= end) continue;
        while (before > 0 && (lines[before - 1].gone || !lines[before - 1].n)) before--;
        if (before > 0 && label_line(&lines[before - 1]) == 2) continue; // a declaration is no statement a case can label
        Line *l = &lines[x->given];
        char *text = malloc(l->n + x->type_n + 1);
        if (!text) return free(names), -1;
        memcpy(text, text_of(l), depth);
        memcpy(text + depth, x->type, x->type_n);
        memcpy(text + depth + x->type_n, text_of(l) + depth, l->n - depth);
        free(l->own);
        l->own = text, l->n += x->type_n;
        x->gives = 0; // declared there
    }
    // The declarations at the head, without those.
    char **old = calloc(n ? n : 1, sizeof *old);
    if (!old) return free(names), -1;
    for (size_t i = 0; i < n; ++i) {
        Line l = lines[i];
        l.at = text_of(&lines[i]);
        const char *first = lines[i].gone ? NULL : declares(&l), *end = l.at + l.n;
        if (!first) continue;
        char *text = malloc(l.n + 1);
        if (!text) {
            for (size_t k = 0; k < n; ++k) free(old[k]);
            return free(names), free(old), -1;
        }
        size_t at = (size_t)(first - l.at), kept = 0;
        memcpy(text, l.at, at);
        for (const char *p = first; p < end; ++p) {
            size_t w = !word(p[-1]) ? tracked(p, end) : 0;
            if (!w) continue;
            Late key = {.at = p, .n = w}, *x = bsearch(&key, names, count, sizeof *names, by_late);
            if (!x || x->gives || x->first == SIZE_MAX || x->first != x->given || x->declared != i) {
                if (kept++) text[at++] = ',', text[at++] = ' ';
                memcpy(text + at, p, w), at += w;
            }
            p += w - 1;
        }
        text[at++] = ';';
        old[i] = lines[i].own; // the names are words of it: freed when they are done with
        lines[i].own = NULL;
        if (!kept) lines[i].gone = 1, free(text);
        else lines[i].own = text, lines[i].n = at;
    }
    for (size_t i = 0; i < n; ++i) free(old[i]);
    free(names), free(old);
    return 0;
}

// ---- A conversion that says nothing -----------------------------------------------------------
//
// Where the whole of what is assigned, handed to a function or returned is a conversion between an
// address and a number (`SN(x)`, `(uint64_t)p`, `(uint64_t)&p->f_8`), the conversion is not
// written: what the two sides are is in their declarations. (The text is then C that a compiler
// takes with its warning of such conversions off.) A conversion inside an expression stays: there
// it says which arithmetic is meant, or lets a field be reached.

// Whether [p, end) is nothing but a conversion: where what it converts starts and ends.
static int conversion(const char *p, const char *end, const char **from, const char **to) {
    if (end - p > 3 && p[0] == 'S' && p[1] >= '0' && p[1] <= '9' && end[-1] == ')') {
        const char *q = p + 1;
        while (q < end && *q >= '0' && *q <= '9') q++;
        if (q >= end || *q != '(') return 0;
        int depth = 0;
        for (const char *c = q; c < end; ++c) {
            depth += *c == '(', depth -= *c == ')';
            if (!depth && c != end - 1) return 0;
        }
        return *from = q + 1, *to = end - 1, 1;
    }
    if (end - p > 10 && !memcmp(p, "(uint64_t)", 10)) {
        const char *q = p + 10;
        if (q < end && *q == '&') q++;
        if (q >= end || !(word(*q) && !(*q >= '0' && *q <= '9'))) return 0;
        while (q < end && word(*q)) q++;
        while (end - q > 4 && !memcmp(q, "->f_", 4)) {
            q += 4;
            while (q < end && word(*q)) q++;
        }
        return q == end ? (*from = p + 10, *to = end, 1) : 0;
    }
    return 0;
}

// Takes the conversions off [at, end) of the text, which gets shorter: the new end.
static char *unconvert(char *at, char *end, char *text_end) {
    const char *from, *to;
    while (conversion(at, end, &from, &to)) {
        size_t n = (size_t)(to - from);
        memmove(at, from, n);
        memmove(at + n, end, (size_t)(text_end - end) + 1);
        text_end -= (end - at) - (ptrdiff_t)n;
        end = at + n;
    }
    return end;
}

// The end of the expression that starts at p: the `,` or `;` at its own depth, or the `)` that closes what it is in.
static char *expression_end(char *p) {
    int depth = 0;
    for (; *p; ++p) {
        if (*p == '"') { // a name handed to rc_helper
            for (++p; *p && *p != '"'; ++p) {}
            if (!*p) break;
        } else if (*p == '(' || *p == '{') depth++;
        else if (*p == ')' || *p == '}') { if (!depth--) return p; }
        else if (!depth && (*p == ',' || *p == ';')) return p;
    }
    return p;
}

static int plain(Line *lines, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        Line *l = &lines[i];
        if (l->gone || l->n < 8) continue;
        const char *is = l->own ? l->own : l->at;
        if (is[0] != ' ') continue; // not a function's statement
        char *text = malloc(l->n + 1);
        if (!text) return -1;
        memcpy(text, is, l->n);
        text[l->n] = 0;
        size_t was = l->n;
        for (char *p = text; *p; ++p) {
            char *start = NULL;
            if (p[0] == ' ' && p[1] == '=' && p[2] == ' ') start = p + 3;
            else if (!strncmp(p, "return ", 7) && (p == text || !word(p[-1]))) start = p + 7;
            else if ((p == text || !word(p[-1])) && ((p[0] == 'f' && p[1] == '_') || !strncmp(p, "rc_call(", 8))) {
                char *q = p;
                while (word(*q)) q++;
                if (*q != '(' || q[1] == ')') continue;
                // Each of what it is handed; a declaration's parameters have no conversion to take off.
                for (start = q + 1;;) {
                    char *end = expression_end(start);
                    if (!*end) break;
                    end = unconvert(start, end, text + strlen(text));
                    if (*end != ',') break;
                    start = end + 1;
                    while (*start == ' ') start++;
                }
                continue;
            }
            if (!start) continue;
            char *end = expression_end(start);
            if (*end == ';') unconvert(start, end, text + strlen(text));
        }
        size_t now = strlen(text);
        if (now == was) { free(text); continue; }
        free(l->own);
        l->own = text, l->n = now;
    }
    return 0;
}

// ---- One name for one value ------------------------------------------------------------------
//
// `T x = y;`, where x is given no other value, y none after this one, and the two are declared the
// same (both numbers of 64 bits, or both addresses of one structure), says only that the value was
// moved to another register: x is y from there on, and the statement goes. Which register held a
// value is nothing the function's callers or callees see.

// The type a declaration starts with at p: 1 a number of 64 bits, 2 + N an address of struct sN, 0
// neither; *after is where the name starts.
static unsigned type_at(const char *p, const char *end, const char **after) {
    if (end - p > 6 && !memcmp(p, "const ", 6)) p += 6;
    if ((end - p >= 9 && !memcmp(p, "uint64_t ", 9)) || (end - p >= 6 && !memcmp(p, "ptr_t ", 6))) return *after = p + (*p == 'u' ? 9 : 6), 1;
    if (end - p > 8 && !memcmp(p, "struct s", 8)) {
        unsigned n = 0;
        const char *q = p + 8;
        if (q >= end || !isdigit((unsigned char)*q)) return 0;
        for (; q < end && isdigit((unsigned char)*q); ++q) n = n * 10 + (unsigned)(*q - '0');
        if (end - q < 2 || q[0] != ' ' || q[1] != '*') return 0;
        q += 2;
        if (end - q > 6 && !memcmp(q, "const ", 6)) q += 6;
        return *after = q, 2 + n;
    }
    return 0;
}

static size_t name_at(const char *p, const char *end) {
    size_t n = 0;
    while (p + n < end && word(p[n])) n++;
    return n;
}

// Whether the line is `TYPE name = ...;`: the name, its type, and where what it is given starts.
static unsigned given_once(const Line *l, const char **name, size_t *name_n, const char **value) {
    const char *t = text_of(l), *end = t + l->n, *p = t + indent_of(l), *q;
    if (end - p < 8) return 0;
    unsigned type = type_at(p, end, &q);
    size_t n = type ? name_at(q, end) : 0;
    if (!n || end - (q + n) < 4 || memcmp(q + n, " = ", 3)) return 0;
    return *name = q, *name_n = n, *value = q + n + 3, type;
}

// The type the name is declared with, when it is given a value once at most (it is a parameter no
// statement gives a value, or declared where it is given its one), else 0.
static unsigned one_value(const Line *lines, size_t n, const char *name, size_t len) {
    unsigned type = 0;
    for (size_t i = 0; i < n; ++i) {
        const Line *l = &lines[i];
        if (l->gone) continue;
        const char *t = text_of(l), *end = t + l->n, *x, *value, *q;
        size_t x_n;
        unsigned its = i ? given_once(l, &x, &x_n, &value) : 0;
        if (its && x_n == len && !memcmp(x, name, len)) {
            if (type) return 0;
            type = its;
            continue;
        }
        for (const char *p = t; end - p >= (ptrdiff_t)len; ++p) {
            if (memcmp(p, name, len) || (p > t && word(p[-1])) || (p + len < end && word(p[len]))) continue;
            if (!i) { // the signature: its type is what stands before it
                const char *from = p;
                while (from > t && from[-1] != '(' && !(from[-1] == ' ' && from - 2 >= t && from[-2] == ',')) from--;
                if (type || !(type = type_at(from, p, &q)) || q != p) return 0;
            } else if (end - (p + len) >= 3 && !memcmp(p + len, " = ", 3)) {
                return 0; // given a value by a statement
            } else if (declares(&(Line){.at = t, .n = l->n})) {
                return 0; // declared at the head: given values elsewhere
            }
        }
    }
    return type;
}

// Whether the name is a word at p.
static int word_at(const char *t, const char *p, const char *end, const char *name, size_t len) {
    return end - p >= (ptrdiff_t)len && !memcmp(p, name, len) && (p == t || !word(p[-1])) && (p + len == end || !word(p[len]));
}

// What the line does with the name: 1 names it, 2 gives it a value (`name = `, declared there or not).
static int does(const Line *l, const char *name, size_t len) {
    const char *t = text_of(l), *end = t + l->n;
    int r = 0;
    for (const char *p = t; end - p >= (ptrdiff_t)len; ++p) {
        if (!word_at(t, p, end, name, len)) continue;
        r |= 1;
        if (end - (p + len) >= 3 && !memcmp(p + len, " = ", 3)) r |= 2;
    }
    return r;
}

// The type the name is declared with, wherever that is: the signature, the head, or where it is
// given a value. 0 when it is none of the two kinds, or declared twice differently.
static unsigned type_of(const Line *lines, size_t n, const char *name, size_t len) {
    unsigned type = 0;
    for (size_t i = 0; i < n; ++i) {
        const Line *l = &lines[i];
        if (l->gone) continue;
        const char *t = text_of(l), *end = t + l->n, *q;
        unsigned its = 0;
        if (!i) {
            for (const char *p = t; p < end && !its; ++p) {
                if (!word_at(t, p, end, name, len)) continue;
                const char *from = p;
                while (from > t && from[-1] != '(' && !(from[-1] == ' ' && from - 2 >= t && from[-2] == ',')) from--;
                if (!(its = type_at(from, p, &q)) || q != p) return 0;
            }
        } else {
            const char *p = t + indent_of(l);
            if (!(its = type_at(p, end, &q))) continue;
            if (word_at(t, q, end, name, len) && end - (q + len) >= 3 && !memcmp(q + len, " = ", 3)) {
                // declared where it is given a value
            } else if (declares(&(Line){.at = t, .n = l->n})) { // a list at the head
                int found = 0;
                for (const char *c = q; c < end && !found; ++c) found = word_at(t, c, end, name, len);
                if (!found) continue;
            } else continue;
        }
        if (!its) continue;
        if (type && type != its) return 0;
        type = its;
    }
    return type;
}

// How many braces each line is inside (a line that starts by closing one is outside it): the text's
// indentation does not say, where a call's line opens braces of its own.
static size_t *levels(const Line *lines, size_t n) {
    size_t *level = malloc((n ? n : 1) * sizeof *level), open = 0;
    if (!level) return NULL;
    for (size_t i = 0; i < n; ++i) {
        const Line *l = &lines[i];
        level[i] = open;
        if (l->gone) continue;
        const char *t = text_of(l), *end = t + l->n, *p = t + indent_of(l);
        if (p < end && *p == '}') level[i] = open ? open - 1 : 0;
        for (; p < end; ++p) {
            if (*p == '"') {
                for (++p; p < end && *p != '"'; ++p) {}
            } else if (*p == '{') open++;
            else if (*p == '}' && open) open--;
        }
    }
    return level;
}

static int same(Line *lines, size_t n) {
    size_t *level = levels(lines, n);
    if (!level) return -1;
    for (size_t i = 1; i < n; ++i) {
        const char *x, *value;
        size_t x_n;
        unsigned type = lines[i].gone ? 0 : given_once(&lines[i], &x, &x_n, &value);
        if (!type || !tracked(x, x + x_n)) continue;
        const char *end = text_of(&lines[i]) + lines[i].n - 1; // the `;`
        if (*end != ';') continue;
        size_t y_n = name_at(value, end);
        if (!y_n || value + y_n != end || isdigit((unsigned char)*value)) continue;
        if (y_n == x_n && !memcmp(x, value, x_n)) continue;
        // Where x is known: to the end of the braces it is declared in.
        size_t depth = level[i], scope = i + 1, last = i;
        int again = 0; // x is given another value
        for (; scope < n; ++scope) {
            const Line *l = &lines[scope];
            if (l->gone || label_line(l)) continue;
            if (level[scope] < depth) break;
            int d = does(l, x, x_n);
            if (d) last = scope;
            again |= d & 2;
        }
        if (again) continue;
        if (one_value(lines, n, value, y_n) != type) {
            // y is given values elsewhere: x is y while none of them can come between this
            // statement and where x is read. That is so when no statement from here to the last
            // of them, and on to where its braces close, gives y a value, and nothing jumps in.
            if (!tracked(value, value + y_n) || type_of(lines, n, value, y_n) != type) continue;
            size_t stop = last;
            while (stop + 1 < scope && (lines[stop + 1].gone || label_line(&lines[stop + 1]) || level[stop + 1] > depth)) stop++;
            int blocked = 0;
            for (size_t k = i + 1; k <= stop && !blocked; ++k) {
                const Line *l = &lines[k];
                if (l->gone) continue;
                const char *p = text_of(l) + indent_of(l);
                size_t left = l->n - indent_of(l);
                blocked = (left && *p != '#' && label_line(l)) || (does(l, value, y_n) & 2);
            }
            if (blocked) continue;
        }
        // x is y in every line it is known in.
        char *y = malloc(y_n + 1), *was = malloc(x_n + 1);
        if (!y || !was) return free(y), free(was), free(level), -1;
        memcpy(y, value, y_n), y[y_n] = 0;
        memcpy(was, x, x_n), was[x_n] = 0;
        lines[i].gone = 1;
        for (size_t k = i + 1; k < scope; ++k) {
            Line *l = &lines[k];
            if (l->gone) continue;
            const char *t = text_of(l), *e = t + l->n;
            size_t hits = 0;
            for (const char *p = t; e - p >= (ptrdiff_t)x_n; ++p) hits += word_at(t, p, e, was, x_n);
            if (!hits) continue;
            char *text = malloc(l->n + hits * y_n + 1), *o = text;
            if (!text) return free(y), free(was), free(level), -1;
            for (const char *p = t; p < e;) {
                if (word_at(t, p, e, was, x_n)) memcpy(o, y, y_n), o += y_n, p += x_n;
                else *o++ = *p++;
            }
            free(l->own);
            l->own = text, l->n = (size_t)(o - text);
        }
        free(y), free(was);
    }
    free(level);
    return 0;
}

int rc_tidy(const char *text, FILE *out) {
    size_t n = 0, cap = 0;
    Line *lines = NULL;
    for (const char *p = text; *p;) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (n == cap) {
            Line *more = realloc(lines, (cap = cap ? 2 * cap : 256) * sizeof *more);
            if (!more) return free(lines), -1;
            lines = more;
        }
        lines[n++] = (Line){.at = p, .n = len};
        p += len + (end != NULL);
    }
    // The head: after the signature, declarations and the two macros.
    size_t head = n ? 1 : 0;
    for (; head < n; ++head) {
        Line *l = &lines[head];
        if (starts(l, "#define RC_IN()") || starts(l, "#define RC_OUT()")) {
            l->macro = 1;
            continue;
        }
        declaration(l);
        if (!l->name && l->n && !starts(l, "    unsigned fl") && !starts(l, "    uint64_t fl0")) break;
    }
    int macros = 0; // RC_IN or RC_OUT is called
    for (size_t i = head; i < n; ++i) macros |= !starts(&lines[i], "#undef") && (names(&lines[i], "RC_IN", 5) || names(&lines[i], "RC_OUT", 6));
    for (size_t i = 0; i < n && !macros; ++i)
        if (lines[i].macro || starts(&lines[i], "#undef RC_IN") || starts(&lines[i], "#undef RC_OUT")) lines[i].gone = 1;
    for (int more = 1; more;) {
        more = 0;
        for (size_t d = 1; d < head; ++d) {
            Line *l = &lines[d];
            if (!l->name || l->gone) continue;
            int used = 0;
            for (size_t i = 0; i < n && !used; ++i) used = i != d && !lines[i].gone && names(&lines[i], l->name, l->name_n);
            if (!used) l->gone = 1, more = 1;
        }
    }
    if (unread(lines, n) || late(lines, n) || plain(lines, n) || same(lines, n)) {
        for (size_t i = 0; i < n; ++i) free(lines[i].own);
        return free(lines), -1;
    }
    for (size_t i = 0; i < n; ++i)
        if (!lines[i].gone) fprintf(out, "%.*s\n", (int)lines[i].n, lines[i].own ? lines[i].own : lines[i].at);
    for (size_t i = 0; i < n; ++i) free(lines[i].own);
    free(lines);
    return 0;
}
