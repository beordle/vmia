#include "recompiler/tidy.h"

#include <ctype.h>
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
    if (unread(lines, n)) return free(lines), -1;
    for (size_t i = 0; i < n; ++i)
        if (!lines[i].gone) fprintf(out, "%.*s\n", (int)lines[i].n, lines[i].own ? lines[i].own : lines[i].at);
    for (size_t i = 0; i < n; ++i) free(lines[i].own);
    free(lines);
    return 0;
}
