// A libc function whose code the program changes while it is hot: the C library's entries that vmia
// runs itself (refactor/39-aot.md) are run so only while the library's bytes are those it knows.
// Between the changes other memory comes and goes, which changes nothing about them.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

static int (*volatile compare)(const char *, const char *) = strcmp;

static long calls(int rounds) {
    long sum = 0;
    for (int i = 0; i < rounds; ++i) sum += compare(i & 1 ? "abc" : "abd", "abc") > 0;
    return sum;
}

static int churn(void) {
    for (int i = 0; i < 50; ++i) {
        unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED || page[0]) return 1;
        page[0] = 1;
        if (calls(20) < 0 || munmap(page, 4096)) return 1;
    }
    return 0;
}

int main(void) {
    static const unsigned char other[] = {0xb8, 42, 0, 0, 0, 0xc3}; // mov $42, %eax; ret
    unsigned char *code = (unsigned char *)(uintptr_t)strcmp, was[sizeof other];
    void *page = (void *)((uintptr_t)code & ~(uintptr_t)4095);
    memcpy(was, code, sizeof was);
    for (int round = 0; round < 3; ++round) {
        printf("as it was: %ld\n", calls(20000));
        if (churn()) return 1;
        if (mprotect(page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC)) return 2;
        for (size_t i = 0; i < sizeof other; ++i) ((volatile unsigned char *)code)[i] = other[i];
        if (mprotect(page, 8192, PROT_READ | PROT_EXEC)) return 2;
        printf("changed: %d %ld\n", compare("abc", "abc"), calls(20000));
        if (churn()) return 1;
        printf("changed: %d\n", compare("abc", "abc"));
        if (mprotect(page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC)) return 2;
        for (size_t i = 0; i < sizeof was; ++i) ((volatile unsigned char *)code)[i] = was[i];
        if (mprotect(page, 8192, PROT_READ | PROT_EXEC)) return 2;
        printf("back: %d\n", compare("abc", "abc"));
    }
    return 0;
}
