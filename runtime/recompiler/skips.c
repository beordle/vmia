#include "skips.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct Lines {
    char **line;
    size_t n, cap;
} Lines;

static int push(Lines *l, size_t at, char *s) {
    if (!s) return -1;
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        char **p = realloc(l->line, cap * sizeof *p);
        if (!p) return free(s), -1;
        l->line = p, l->cap = cap;
    }
    memmove(l->line + at + 1, l->line + at, (l->n - at) * sizeof *l->line);
    l->line[at] = s;
    l->n++;
    return 0;
}

static void drop(Lines *l, size_t at) {
    free(l->line[at]);
    memmove(l->line + at, l->line + at + 1, (l->n - at - 1) * sizeof *l->line);
    l->n--;
}

static char *copy(const char *from, size_t n, size_t more) {
    char *s = malloc(more + n + 1);
    if (!s) return NULL;
    memset(s, ' ', more);
    memcpy(s + more, from, n);
    s[more + n] = 0;
    return s;
}

static size_t indent(const char *s) {
    size_t n = 0;
    while (s[n] == ' ') n++;
    return n;
}

static int ends_with(const char *s, const char *tail) {
    size_t n = strlen(s), m = strlen(tail);
    return n >= m && !strcmp(s + n - m, tail);
}

// `L_<hex>:;` exactly: the label's name (to the colon), or NULL.
static const char *label(const char *s, size_t *n) {
    s += indent(s);
    if (s[0] != 'L' || s[1] != '_') return NULL;
    size_t k = 2;
    while (isxdigit((unsigned char)s[k])) k++;
    if (k == 2 || strcmp(s + k, ":;")) return NULL;
    *n = k;
    return s;
}

// `if (<c>) { goto L_<hex>; }` exactly: the condition's and the label's extents.
static int skip(const char *s, const char **cond, size_t *ncond, const char **to, size_t *nto) {
    s += indent(s);
    if (strncmp(s, "if (", 4) || !ends_with(s, "; }") || strstr(s, " else ")) return 0;
    const char *jump = NULL;
    for (const char *p = s; (p = strstr(p, ") { goto L_")) != NULL; ++p) jump = p;
    if (!jump) return 0;
    const char *name = jump + 9;
    size_t k = 2;
    while (isxdigit((unsigned char)name[k])) k++;
    if (strcmp(name + k, "; }")) return 0;
    *cond = s + 4, *ncond = (size_t)(jump - (s + 4)), *to = name, *nto = k;
    return 1;
}

static int is_word(char ch) { return isalnum((unsigned char)ch) || ch == '_'; }

// Whether the line names `name` as a word.
static int names(const char *s, const char *name) {
    size_t n = strlen(name);
    for (const char *p = s; (p = strstr(p, name)) != NULL; ++p)
        if ((p == s || !is_word(p[-1])) && !is_word(p[n])) return 1;
    return 0;
}

// The name a line at this indent declares (`const uint64_t v7 = `, `const IrV128 v7 = `,
// `unsigned char *const p7 = `), copied to buf, or 0.
static int declares(const char *s, size_t at, char *buf, size_t size) {
    static const char *const heads[] = {"const uint64_t ", "const IrV128 ", "unsigned char *const "};
    if (indent(s) != at) return 0;
    s += at;
    for (size_t h = 0; h < sizeof heads / sizeof *heads; ++h) {
        size_t n = strlen(heads[h]), k = 0;
        if (strncmp(s, heads[h], n)) continue;
        while (is_word(s[n + k])) k++;
        if (!k || k + 1 > size || strncmp(s + n + k, " = ", 3)) return 0;
        memcpy(buf, s + n, k);
        buf[k] = 0;
        return 1;
    }
    return 0;
}

// One conditional jump made a conditional: 1, 0 when there is none to make, -1 without memory.
static int once(Lines *l) {
    for (size_t i = 0; i < l->n; ++i) {
        const char *cond, *to;
        size_t ncond, nto, at = indent(l->line[i]);
        if (at < 4 || !skip(l->line[i], &cond, &ncond, &to, &nto)) continue;
        // To the label in this block, or to the block's end.
        size_t j = i + 1, n;
        int found = 0;
        for (; j < l->n; ++j) {
            const char *s = l->line[j], *name = label(s, &n);
            if (name && indent(s) == at - 4 && n == nto && !strncmp(name, to, n)) {
                found = 1;
                break;
            }
            if (indent(s) >= at || (name && indent(s) == at - 4)) continue;
            break;
        }
        if (!found) { // the block ends: through the ends of conditionals to the label, and nothing between
            size_t k = j;
            int through = 1;
            for (; through && k < l->n && !strcmp(l->line[k] + indent(l->line[k]), "}"); ++k) {
                size_t open = k, in = indent(l->line[k]);
                while (open-- > 0)
                    if (indent(l->line[open]) == in && ends_with(l->line[open], "{")) break;
                const char *head = open < k ? l->line[open] + in : "for (";
                through = strncmp(head, "for (", 5) && strncmp(head, "switch (", 8);
            }
            const char *name = k < l->n ? label(l->line[k], &n) : NULL;
            if (!through || k == j || !name || n != nto || strncmp(name, to, n)) continue;
        }
        // What the skipped statements declare may not be named after them.
        int kept = 0;
        char name[32];
        for (size_t b = i + 1; b < j && !kept; ++b)
            if (declares(l->line[b], at, name, sizeof name))
                for (size_t r = j; r < l->n && !kept; ++r) kept = names(l->line[r], name);
        if (kept) continue;
        if (j == i + 1) { // nothing is skipped
            drop(l, i);
            return 1;
        }
        size_t size = at + 9 + ncond + 5;
        char *head = malloc(size), *tail = copy("}", 1, at);
        if (!head || !tail) return free(head), free(tail), -1;
        memset(head, ' ', at);
        memcpy(head + at, "if (!(", 6);
        memcpy(head + at + 6, cond, ncond);
        memcpy(head + at + 6 + ncond, ")) {", 5);
        free(l->line[i]);
        l->line[i] = head;
        for (size_t b = i + 1; b < j; ++b) {
            char *s = copy(l->line[b], strlen(l->line[b]), 4);
            if (!s) return free(tail), -1;
            free(l->line[b]);
            l->line[b] = s;
        }
        if (push(l, j, tail)) return -1;
        return 1;
    }
    return 0;
}

int rc_skips(const char *text, FILE *out) {
    Lines l = {0};
    int r = 0;
    for (const char *line = text; *line && !r;) {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line) : strlen(line);
        r = push(&l, l.n, copy(line, n, 0));
        line += n + (end != NULL);
    }
    while (!r && (r = once(&l)) > 0) r = 0;
    for (size_t i = 0; !r && i < l.n; ++i) {
        size_t n;
        const char *name = label(l.line[i], &n);
        int jumped = !name;
        for (size_t k = 0; name && !jumped && k < l.n; ++k)
            for (const char *p = l.line[k]; !jumped && (p = strstr(p, "goto L_")) != NULL; p += 5)
                jumped = !strncmp(p + 5, name, n) && p[5 + n] == ';';
        if (jumped) fputs(l.line[i], out), fputc('\n', out);
    }
    for (size_t i = 0; i < l.n; ++i) free(l.line[i]);
    free(l.line);
    return r;
}
