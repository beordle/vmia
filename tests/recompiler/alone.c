// A program with a C library, for the reading form compiled as a program of its own (rc_alone.c):
// what it prints is what the program prints natively. Each part is something the text has to say
// for that and that running one function by itself beside the interpreter does not show, where the
// machine's own stack and registers are still there.
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NI __attribute__((noinline))

// Numbers in vector registers: to a function of a variable number of arguments, of the program and
// of the library; through a call by address, and its result back.
NI static double sum(int n, ...) {
    va_list rest;
    double s = 0;
    va_start(rest, n);
    for (int i = 0; i < n; ++i) s += va_arg(rest, double) * va_arg(rest, int);
    va_end(rest);
    return s;
}
static double half(double x) { return x / 2; }
static double less(double x, double y) { return x - y; }
static double (*volatile const one[])(double) = {half, sqrt, floor, ceil};
static double (*volatile const two[])(double, double) = {less, fmod, pow};
// A number nobody in between names the register of: from one callee to the next.
NI static double third(int x) { return x / 3.0; }
NI static void shown(double x) { printf("%.4f\n", x + 1); }
NI static void between(int x) {
    printf("%.4f\n", third(x));
    shown(third(x + 1));
}
NI static void numbers(double x) {
    printf("%.3f %g %d %e %s\n", x, x / 3, (int)x, x * 1e10, "end");
    for (size_t i = 0; i < sizeof one / sizeof *one; ++i) printf("%.6g ", one[i](x));
    for (size_t i = 0; i < sizeof two / sizeof *two; ++i) printf("%.6g ", two[i](x, i + 1.5));
    printf("%g %Lg %a\n", sum(3, 1.5, 2, 2.5, 4, x, 1), (long double)x / 7, x);
    printf("%g %g\n", strtod("-12.5e-1x", NULL), atof("0x1.8p3"));
}

// A buffer a structure in the same frame points at: the callee that is handed the structure moves
// the text elsewhere, and the address is what the structure then says.
typedef struct Text {
    char *at;
    size_t used, room;
    char *first;
} Text;
NI static void add(Text *t, const char *s) {
    size_t n = strlen(s);
    if (t->used + n + 1 > t->room) {
        char *grown = malloc(t->room = (t->used + n + 1) * 2);
        memcpy(grown, t->at, t->used);
        if (t->at != t->first) free(t->at);
        t->at = grown;
    }
    memcpy(t->at + t->used, s, n + 1);
    t->used += n;
}
NI static char *joined(const char *s, int times) {
    char first[24];
    Text t = {.at = first, .used = 0, .room = sizeof first, .first = first};
    for (int i = 0; i < times; ++i) add(&t, s);
    if (t.at == first) return strcpy(malloc(t.used + 1), t.at);
    return t.at;
}

// Arrays of the frame, one of them counted with an index the compiler adds the array's place to.
NI static void put(unsigned **at, unsigned *what, unsigned by) { *at = what, *what += by; }
NI static unsigned places(unsigned n) {
    unsigned words[6] = {1, 2, 3, 4, 5, 6}, *to[6] = {0}, s = 0;
    for (unsigned i = n; i-- > 0;) {
        put(&to[i], &words[(i * 5) % 6], i);
        if (*to[i] & 1) s += *to[i] * (i + 1);
    }
    for (unsigned i = 0; i < n; ++i) s = s * 3 + *to[i];
    return s;
}

// Back to a call that returned before, from below it.
static jmp_buf again;
NI static void deeper(int n) {
    if (n == 0) longjmp(again, 7);
    deeper(n - 1);
    printf("not here\n");
}
NI static int caught(int n) {
    volatile int tries = 0;
    int code = setjmp(again);
    tries++;
    if (tries < n) deeper(tries);
    return code * 10 + tries;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(int argc, char **argv) {
    char *names[] = {"pear", "fig", "apple", "plum", "cherry"};
    numbers(10.75), numbers(-0.3 * argc), between(argc);
    for (int i = 1; i < 9; i += 3) {
        char *s = joined("twelve bytes", i);
        printf("%zu %s\n", strlen(s), s);
        free(s);
    }
    printf("%u %u %d\n", places(6), places(3), caught(4));
    qsort(names, sizeof names / sizeof *names, sizeof *names, by_name);
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i) printf("%s%s", names[i], i + 1 < sizeof names / sizeof *names ? " " : "\n");
    for (int i = 1; i < argc; ++i) printf("argument %d: %s\n", i, argv[i]);
    return 3;
}
