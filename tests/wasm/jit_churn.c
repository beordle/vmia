// A program that keeps making new code hot, as a JIT does (refactor/39-aot.md, section 10.14): it
// writes many distinct small functions, makes them executable and calls each often enough for the
// live JIT of vmia.wasm to compile it. First all of them stay mapped at once ("resident"), then one
// page at a time is mapped, run and unmapped ("churn"). It prints what the calls computed, which
// the native run decides.
//
//   jit_churn [RESIDENT [ROUNDS [CALLS]]]
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { SIZE = 32 };

// f(n) = loop n times: x = x * b + n; starting at x = a, for n = 1..8.
static void write_function(unsigned char *at, uint32_t a, uint32_t b) {
    static const unsigned char code[SIZE] = {
        0xb8, 0, 0, 0, 0,             // mov eax, a
        0x85, 0xff,                   // test edi, edi
        0x74, 0x0c,                   // jz done
        0x69, 0xc0, 0, 0, 0, 0,       // loop: imul eax, eax, b
        0x01, 0xf8,                   // add eax, edi
        0xff, 0xcf,                   // dec edi
        0x75, 0xf4,                   // jnz loop
        0xc3,                         // done: ret
        0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
    };
    memcpy(at, code, SIZE);
    memcpy(at + 1, &a, 4);
    memcpy(at + 11, &b, 4);
}

static uint64_t call_often(unsigned char *at, unsigned calls) {
    uint32_t (*f)(uint32_t) = (uint32_t (*)(uint32_t))(uintptr_t)at;
    uint64_t sum = 0;
    for (unsigned j = 0; j < calls; ++j) sum += f((j & 7) + 1);
    return sum;
}

int main(int argc, char **argv) {
    unsigned resident = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 6000;
    unsigned rounds = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 1500;
    unsigned calls = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 400;
    uint64_t sum = 0;
    if (resident) {
        size_t bytes = ((size_t)resident * SIZE + 4095) & ~(size_t)4095;
        unsigned char *code = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (code == MAP_FAILED) return perror("mmap"), 1;
        for (unsigned i = 0; i < resident; ++i)
            write_function(code + (size_t)i * SIZE, i * 2654435761u, 2u * i + 3u);
        if (mprotect(code, bytes, PROT_READ | PROT_EXEC)) return perror("mprotect"), 1;
        for (unsigned i = 0; i < resident; ++i) sum += call_often(code + (size_t)i * SIZE, calls);
        // Again: what was compiled first may have been let go of since.
        for (unsigned i = 0; i < resident; i += 7) sum += call_often(code + (size_t)i * SIZE, calls);
        munmap(code, bytes);
    }
    printf("resident %u: %llu\n", resident, (unsigned long long)sum);

    sum = 0;
    for (unsigned r = 0; r < rounds; ++r) {
        unsigned char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) return perror("mmap"), 1;
        for (unsigned k = 0; k < 4; ++k)
            write_function(page + k * 1024, r * 40503u + k, 5u * r + 2u * k + 1u);
        if (mprotect(page, 4096, PROT_READ | PROT_EXEC)) return perror("mprotect"), 1;
        for (unsigned k = 0; k < 4; ++k) sum += call_often(page + k * 1024, calls);
        munmap(page, 4096);
    }
    printf("churn %u: %llu\n", rounds, (unsigned long long)sum);
    return 0;
}
