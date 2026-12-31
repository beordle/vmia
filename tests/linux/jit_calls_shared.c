// Code a program made (its own, which no other process shares) that calls the program's own text (whose
// translations the instance shares) by direct calls, many times. The two are in different code banks:
// the calls must be linked, rather than each come back to the engine for its target, which
// --debug shadow-trap-sites counts while this sleeps (tests/linux/run.sh, shadow-share-reach).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

__attribute__((noinline)) static long add(long a, long b) { return a + b; }

int main(void) {
    enum { CALLS = 2000000 };
    // Within a direct call's reach of the text, as a JIT that calls so places its code.
    unsigned char *code = mmap((void *)(((uintptr_t)&main + (64u << 20)) & ~(uintptr_t)4095), 4096,
                               PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return 1;
    // long loop(long n): push rbx; push r12; push rax; mov rbx, rdi; xor eax, eax;
    // again: mov rdi, rax; nop; nop; push 1; pop rsi; call add; dec rbx; jnz again;
    // pop rcx; pop r12; pop rbx; ret
    static const unsigned char start[] = {0x53, 0x41, 0x54, 0x50, 0x48, 0x89, 0xfb, 0x31, 0xc0,
                                          0x48, 0x89, 0xc7, 0x90, 0x90, 0x6a, 0x01, 0x5e, 0xe8};
    static const unsigned char end[] = {0x48, 0xff, 0xcb, 0x75, 0xee, 0x59, 0x41, 0x5c, 0x5b, 0xc3};
    memcpy(code, start, sizeof(start));
    intptr_t distance = (intptr_t)&add - (intptr_t)(code + sizeof(start) + 4);
    int32_t rel = (int32_t)distance;
    if (rel != distance) return 2;
    memcpy(code + sizeof(start), &rel, 4);
    memcpy(code + sizeof(start) + 4, end, sizeof(end));
    long (*loop)(long);
    memcpy(&loop, &code, sizeof(loop));
    printf("sum %ld\n", loop(CALLS));
    fflush(stdout);
    sleep(3);
    return 0;
}
