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
    for (size_t i = 0; i < n; ++i)
        if (!lines[i].gone) fprintf(out, "%.*s\n", (int)lines[i].n, lines[i].at);
    free(lines);
    return 0;
}
