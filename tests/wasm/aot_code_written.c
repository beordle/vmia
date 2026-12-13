// Code that a program writes over after it ran (refactor/39-aot.md, section 6): a function of the
// program's own file runs, then the program makes its page writable, writes other code over it and
// runs it again. Under code made ahead of time the second run must be the new code's, as natively.
// tests/wasm/run.sh runs it with and without the image made of a profile of its first part.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

// In a page of its own so making it writable makes no other function so.
// Build a second executable with a different immediate for the live JIT reuse test.
#ifndef STEP_DELTA
#define STEP_DELTA 1
#endif
__attribute__((noinline, aligned(4096))) int step(int x) { return x + STEP_DELTA; }

static long sum(int (*volatile f)(int)) {
    long s = 0;
    for (int i = 0; i < 100000; ++i) s += f(i);
    return s;
}

int main(void) {
    printf("%ld\n", sum(step));
    uintptr_t page = (uintptr_t)step & ~(uintptr_t)4095;
    if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        perror("mprotect");
        return 1;
    }
    static const unsigned char plus_two[] = {0x8d, 0x47, 0x02, 0xc3}; // lea eax, [rdi + 2]; ret
    memcpy((void *)(uintptr_t)step, plus_two, sizeof(plus_two));
    printf("%ld\n", sum(step));
    if (mprotect((void *)page, 4096, PROT_READ | PROT_EXEC)) {
        perror("mprotect");
        return 1;
    }
    printf("%ld\n", sum(step));
    return 0;
}
