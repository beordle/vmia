// Link dynamically so both runs use the same musl as the guest image.
#define _GNU_SOURCE
#include <errno.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static uint64_t digest;
static locale_t locale;

static void convert(const char *s, unsigned mode) {
    char *end = NULL;
    uint64_t u = 0;
    unsigned short cw = 0x37f | ((mode & 4) << 8), sw;
    unsigned mx = 0x1f80 | ((mode & 4) << 11);
    errno = 23;
    __asm__ volatile("fninit; fldcw %0; ldmxcsr %1" : : "m"(cw), "m"(mx) : "memory");
    if (mode & 1) {
        double x = mode & 2 ? strtod_l(s, &end, locale) : strtod(s, &end);
        memcpy(&u, &x, sizeof x);
    } else {
        float x = mode & 2 ? strtof_l(s, &end, locale) : strtof(s, &end);
        memcpy(&u, &x, sizeof x);
    }
    __asm__ volatile("fnstsw %0; stmxcsr %1" : "=m"(sw), "=m"(mx) : : "memory");
    digest = digest * 31 + u;
    digest = digest * 31 + (end - s);
    digest = digest * 31 + errno;
    digest = digest * 31 + (sw & 63) + ((uint64_t)mx << 8);
}

int main(void) {
    static const char *const inputs[] = {
        "1.25", "-0", " \t+.5x", "0.0051861 0", "123.e-2!", "3E+12", "0.0000002",
        "16777217", "16777219", "9007199254740993", "9007199254740995", "999999999999999999",
        "-1.2e", "1e+z", "0x1.1p2", "-inf", "nan(abc)", ".", "", "1e-500", "1e999", "1.e-38",
        "0.50000000000000000000000000001", "1.2345e-12", "-0000.10", "2e3.4", "1e-18"
    };
    locale = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (!locale) return 1;
    char *p = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + 8192, 4096, PROT_NONE)) return 1;
    memcpy(p + 4092, "2.12345", 8); // crosses a page
    memcpy(p + 8188, "2.1", 4); // NUL immediately before PROT_NONE
    for (int j = 0; j < 40; ++j) {
        for (unsigned k = 0; k < sizeof inputs / sizeof *inputs; ++k)
            for (unsigned mode = 0; mode < 4; ++mode) convert(inputs[k], mode);
        convert(p + 4092, 0);
        convert(p + 8188, 1);
        convert("1.9", 4);
        convert("1.9", 5);
        if (strtod("-3.5", NULL) != -3.5 || strtof("0.125", NULL) != 0.125f) return 2;
    }
    freelocale(locale);
    printf("%016llx\n", (unsigned long long)digest);
}
