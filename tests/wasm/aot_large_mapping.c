// A restored executable mapping larger than the old 16 MiB profile limit.
// Only two small pieces execute, one in the last partial window.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv) {
    (void)argv;
    size_t n = (17u << 20);
    unsigned char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 1;
    unsigned char step[] = {0x8d, 0x47, 1, 0xc3}; // lea eax, [rdi+1]; ret
    memcpy(p, step, sizeof step);
    step[2] = argc == 1 ? 2 : 3;
    memcpy(p + n - 4096, step, sizeof step);
    if (mprotect(p, n, PROT_READ | PROT_EXEC)) return 2;
    printf("ready %llx\n", (unsigned long long)(uintptr_t)p);
    fflush(stdout);
    int (*volatile first)(int) = (void *)p;
    int (*volatile last)(int) = (void *)(p + n - 4096);
    int x = 0;
    for (int i = 0; i < 200000; ++i) x = last(first(x));
    printf("sum %d\n", x);
    return 0;
}
