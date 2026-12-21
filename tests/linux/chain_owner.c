// Two processes with different code at the same address, each calling its own over and over: what
// a fork leaves and two position-independent programs loaded at one base have (wineserver and the
// wine client). The interpreter of the WebAssembly worker keeps the blocks of all its processes in
// one cache by address, and chains a block to the next through links of the thread's own
// (arch/ir/ir_interp.h, IrInterpLink; refactor/37-ir.md, section 7): a link must never lead to the
// block another process made in its place, of its own code. Each process must only ever run its
// own code; the native run is the oracle.
//
//   chain_owner [CALLS]   CALLS calls in each process (default 3000000)

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { FUNCTIONS = 32, STRIDE = 32, PAGE = 4096 };

typedef int (*Function)(int);

// Function i at code + i*STRIDE of process `who`: returns its argument plus who*1000 + i, in
// a block whose length and form differ between the processes, so that the other's runs elsewhere.
static void write_functions(unsigned char *code, int who) {
    memset(code, 0xcc, PAGE);
    for (int i = 0; i < FUNCTIONS; ++i) {
        unsigned char *p = code + i * STRIDE;
        int32_t add = who * 1000 + i;
        if (who == 1) {
            *p++ = 0x8d; *p++ = 0x87; // lea eax, [rdi + add]
            memcpy(p, &add, 4), p += 4;
            *p++ = 0xc3; // ret
        } else {
            *p++ = 0x89; *p++ = 0xf8; // mov eax, edi
            *p++ = 0x90; *p++ = 0x90; // nop; nop
            *p++ = 0x05; // add eax, add
            memcpy(p, &add, 4), p += 4;
            *p++ = 0xc3; // ret
        }
    }
}

static long run(unsigned char *code, int who, long calls) {
    long wrong = 0;
    for (long n = 0; n < calls; ++n) {
        int i = (int)(n % FUNCTIONS);
        Function f = (Function)(void *)(code + i * STRIDE);
        int got = f((int)n & 0xffff);
        if (got != ((int)n & 0xffff) + who * 1000 + i) ++wrong;
    }
    return wrong;
}

int main(int argc, char **argv) {
    long calls = argc > 1 ? atol(argv[1]) : 3000000;
    unsigned char *code = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return perror("mmap"), 1;
    write_functions(code, 1);
    if (mprotect(code, PAGE, PROT_READ | PROT_EXEC)) return perror("mprotect"), 1;
    // The parent's code ran before the fork: its blocks are kept, and linked.
    long early = run(code, 1, FUNCTIONS * 4);
    fflush(stdout);
    pid_t child = fork();
    if (child < 0) return perror("fork"), 1;
    if (!child) {
        // The same address, other code: what the child runs is its own from here on.
        if (mprotect(code, PAGE, PROT_READ | PROT_WRITE)) _exit(2);
        write_functions(code, 2);
        if (mprotect(code, PAGE, PROT_READ | PROT_EXEC)) _exit(2);
        long wrong = run(code, 2, calls);
        printf("child: %ld calls, %ld returned another process's value\n", calls, wrong);
        fflush(stdout);
        _exit(wrong ? 1 : 0);
    }
    long wrong = early + run(code, 1, calls);
    int status = 0;
    if (waitpid(child, &status, 0) != child) return perror("waitpid"), 1;
    printf("parent: %ld calls, %ld returned another process's value\n", calls, wrong);
    int ok = !wrong && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("%s\n", ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}
