// Exercise the dynamically linked musl entries and their fallback paths.
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

static uint64_t hash;
static void add(uint64_t x) { hash = hash * 1000003 + x; }

static void scan(const char *s, const char *fmt) {
    char buf[5][24];
    memset(buf, '#', sizeof buf);
    errno = 17;
    add(sscanf(s, fmt, buf[0], buf[1], buf[2], buf[3], buf[4]));
    add(errno);
    for (size_t i = 0; i < sizeof buf; ++i) add(((unsigned char *)buf)[i]);
}

static void integer(const char *s, int base) {
    char *end;
    errno = 17;
    add(strtol(s, &end, base));
    add(end - s);
    add(errno);
    errno = 17;
    add(strtoul(s, &end, base));
    add(end - s);
    add(errno);
}

static void math_case(double (*fn)(double), double arg, unsigned mx) {
    errno = 17;
    __asm__ volatile("ldmxcsr %0" : : "m"(mx) : "memory");
    double value = fn(arg);
    __asm__ volatile("stmxcsr %0" : "=m"(mx) : : "memory");
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    add(bits);
    add(mx);
    add(errno);
}

// Copy into the last bytes before a guard page, including zero-length
// copies and both directions of overlap. Check all untouched bytes too.
static int short_copies(char *end) {
    char src[64];
    for (unsigned i = 0; i < sizeof src; ++i) src[i] = (char)(i + 1);
    for (unsigned n = 0; n <= sizeof src; ++n) {
        char *dst = end - (n ? n : 1);
        memset(end - 65, 0, 65);
        if (memcpy(dst, src, n) != dst) return 1;
        if (dst[-1] != 0) return 1;
        for (unsigned i = 0; i < n; ++i) if (dst[i] != src[i]) return 1;
        if (!n) continue;
        if (memmove(dst - 1, dst, n) != dst - 1 || memmove(dst, dst - 1, n) != dst) return 1;
        for (unsigned i = 0; i < n; ++i) if (dst[i] != src[i]) return 1;
    }
    return 0;
}

// Child writes must detach the destination pages even on an intrinsic hit.
static int copy_on_write(void) {
    char *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 1;
    memset(p, 'A', 16384);
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        for (int i = 0; i < 160; ++i) {
            memset(p + 4095, '0' + i % 10, 8192);
            memcpy(p + 1023, "12345", 6);
            memmove(p + 4096, p + 4095, 8192);
            if (strtol(p + 1023, NULL, 10) != 12345 || p[12287] != '0' + i % 10) _exit(1);
        }
        _exit(0);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || status) return 3;
    for (size_t i = 0; i < 16384; ++i) if (p[i] != 'A') return 4;
    return munmap(p, 16384) != 0;
}

int main(void) {
    static const struct { const char *text; int base; } values[] = {
        {" -123!", 10}, {"0", 0}, {"  +0xFa2 ", 0}, {"-0XFF", 16}, {"0778", 0},
        {"0b10", 0}, {"0x", 0}, {"1012", 2}, {"zZ9", 36}, {"+", 0}, {"", 10}, {"123", 1},
        {"9223372036854775807", 10}, {"-9223372036854775808", 10}, {"9223372036854775808", 10},
        {"-9223372036854775809", 10}, {"18446744073709551615", 10}, {"18446744073709551616", 10},
        {"-18446744073709551615", 10}, {"ffffffffffffffff!", 16}, {"-0", 0}
    };
    char *page = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED || mprotect(page + 8192, 4096, PROT_NONE)) return 1;
    strcpy(page + 4094, "123456789");
    strcpy(page + 8188, "abc");
    const char *a = "abcdefg\xff", *b = "abcdefg\x80";
    // Warm short entries separately. An occasional call can stay interpreted.
    for (int i = 0; i < 512; ++i) {
        char x[32], y[32];
        memset(x, 'a', sizeof x);
        memcpy(y, x, sizeof x);
        memmove(y + 1, y, 20);
        add(memcmp(x, y, 30));
        add(memchr(y, 'a', 30) == y);
        add(sscanf("alpha beta", "%10s %10s", x, y));
        add(x[1]); add(y[3]);
        add(strlen(a)); add(wcslen(L"vmia"));
        add(strtol("1234", NULL, 10)); add(strtoul("4567", NULL, 10));
        add(snprintf(x, sizeof x, "%zu", (size_t)i));
        add(strcmp(a, b)); add(strncmp(a, b, 6));
        add(strchr(b, 'f') == b + 5);
        add(strtof("12.25", NULL) == 12.25f);
        add(strtod("100.125", NULL) == 100.125);
        math_case(sin, 0x1p-30, 0x1f80);
        math_case(cos, 0x1p-30, 0x1f80);
        math_case(sqrt, 3, 0x1f80);
    }
    for (int i = 0; i < 50; i++) {
        for (unsigned k = 0; k < sizeof values / sizeof *values; ++k) integer(values[k].text, values[k].base);
        integer(page + 4094, 10);
        scan("   1\t2  3\n", "%s %s %s %c");
        scan("1 2 3 4", "%s %s %s %c");
        scan("abc:def", "%3s:%2c");
        scan("abc def", "%*s %3s");
        scan("a \tZ", "%c%c %c");
        scan("b", "%2c");
        scan("only", "%s %s");
        scan("a b c d e", "%s %s %s %s %s");
        scan("a xyz", "%s %3[a-z]");
        scan("", "%s");
        scan("a XYZ", "%s %4c");
        scan("alpha:beta", "%5s/%4s");
        scan("!z", "%c%c");
        scan("word", "%*s");
        scan(page + 4094, "%3s%4s");
        scan(page + 8188, "%3s");
        add(strtol("42", NULL, 10));
        add(strtoul("-3", NULL, 10));
        add(memcmp(a, b, 8)); add(memcmp(b, a, 8));
        add(strcmp(a, b)); add(strcmp(b, a)); add(strcmp(a, a));
        add(strcmp(page + 8188, "abc")); add(strcmp(page + 4094, "123456789"));
        add(strncmp(a, b, i % 10)); add(strncmp(page + 8188, "abcx", 4));
        add(strncmp(page + 8189, "bcx", 2)); add(strncmp(page + 8188, a, 0));
        add(strchr(a, -1) == a + 7); add(strchr(a, 0) == a + 8);
        add(strchr(a, 0x162) == a + 1); add(strchr(page + 8188, 'x') == NULL);
        add(strchr(page + 4094, '7') == page + 4100);
        math_case(sin, -0.0, 0x1f80); math_case(cos, 0x1p-30, 0x1f80);
        math_case(sin, 0x1p-30, 0x1f80); math_case(cos, 0.75, 0x1f80);
        math_case(sqrt, 2, 0x1f80); math_case(sqrt, 25, 0x1f80);
        math_case(sqrt, -0.0, 0x1f80); math_case(sqrt, -1, 0x1f80);
        math_case(sqrt, 3, 0x3f80);
        unsigned mx = 0x1f80;
        __asm__ volatile("ldmxcsr %0" : : "m"(mx) : "memory");
        char buf[64];
        memset(buf, '#', sizeof buf);
        add(snprintf(buf, i % 24, "[%s] %d/%x%%", "cat", -321, 0xfabc));
        for (size_t k = 0; k < sizeof buf; k++) add((unsigned char)buf[k]);
        add(snprintf(NULL, 0, "%lld", LLONG_MIN));
        add(snprintf(buf, sizeof buf, "%08x/%zu/%c", 3, (size_t)4294967296ULL, 'Z'));
        add(strcmp(buf, "00000003/4294967296/Z"));
        add(snprintf(buf, sizeof buf, "%05d %4X", -42, 0xabc));
        add(strcmp(buf, "-0042  ABC"));
        add(snprintf(buf, sizeof buf, "%d%d%d%d", 1, 2, 3, 4));
        add(strcmp(buf, "1234"));
        add(snprintf(buf, sizeof buf, "val=%.2f", 2.5));
        add(strcmp(buf, "val=2.50"));
    }
    if (short_copies(page + 8192) || copy_on_write()) return 2;
    printf("%016llx\n", (unsigned long long)hash);
}
