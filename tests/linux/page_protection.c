// What a page's protection does, as Linux has it, and what the kernel's copies do with memory of
// more than a page: a null pointer, a page made read-only or PROT_NONE, a guard page between two
// that are not, a page unmapped from the middle of a mapping, contents kept across mprotect, a
// fork's copy, and read(2) and getrandom(2) into buffers larger than a WebAssembly host's 64 KiB
// chunks (refactor/34-wasm.md, section 4.4). Each line is what happened; the native run is the
// oracle.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

static sigjmp_buf back;
static volatile int signal_code;
static volatile uintptr_t signal_address;

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)context;
    signal_code = info->si_code;
    signal_address = (uintptr_t)info->si_addr;
    siglongjmp(back, 1);
}

// Reads (or writes) a byte at `at`: what happened, on one line.
static void touch(const char *what, volatile unsigned char *at, int write) {
    if (sigsetjmp(back, 1) == 0) {
        if (write) *at = 7;
        else (void)*at;
        printf("%s: ok\n", what);
    } else {
        printf("%s: SIGSEGV %s, at the address %s\n", what,
               signal_code == SEGV_MAPERR ? "MAPERR" : signal_code == SEGV_ACCERR ? "ACCERR" : "other",
               signal_address == (uintptr_t)at ? "yes" : "no");
    }
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_NODEFER};
    sigaction(SIGSEGV, &action, NULL);
    long page = sysconf(_SC_PAGESIZE);

    touch("read of address 0", (volatile unsigned char *)(uintptr_t)0, 0);
    touch("write of address 16", (volatile unsigned char *)(uintptr_t)16, 1);

    unsigned char *pages = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return 1;
    memset(pages, 0x5a, 3 * page);
    mprotect(pages + page, page, PROT_READ);
    touch("read of a read-only page", pages + page + 8, 0);
    touch("write of a read-only page", pages + page + 8, 1);
    touch("write of the page before it", pages + 8, 1);
    mprotect(pages + page, page, PROT_NONE);
    touch("read of a PROT_NONE page", pages + page + 8, 0);
    touch("write of the page after it", pages + 2 * page + 8, 1);
    mprotect(pages + page, page, PROT_READ | PROT_WRITE);
    printf("contents kept: %s\n", pages[page + 9] == 0x5a ? "yes" : "no");
    munmap(pages + page, page);
    touch("read of a page unmapped", pages + page, 0);
    touch("read of the page before it", pages + page - 1, 0);

    // A thread's guard page as glibc makes it: the lowest page of the stack mapping.
    unsigned char *stack = mmap(NULL, 16 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(stack, page, PROT_NONE);
    touch("write of a guard page", stack + page - 8, 1);
    touch("write just above it", stack + page, 1);

    // A fork's copy is its own.
    unsigned char *shared_not = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    shared_not[0] = 1;
    pid_t child = fork();
    if (child == 0) {
        shared_not[0] = 2;
        _exit(shared_not[0] == 2 ? 0 : 1);
    }
    int status;
    waitpid(child, &status, 0);
    printf("fork: the child wrote its own copy: %s\n", WIFEXITED(status) && !WEXITSTATUS(status) && shared_not[0] == 1 ? "yes" : "no");

    // The kernel's copies across more than a chunk.
    enum { BIG = 300 * 1024 };
    unsigned char *out = malloc(BIG), *in = malloc(BIG);
    for (int i = 0; i < BIG; ++i) out[i] = (unsigned char)(i * 7 + (i >> 9));
    int pipes[2];
    if (pipe(pipes)) return 1;
    if ((child = fork()) == 0) { // the writer
        close(pipes[0]);
        for (size_t written = 0; written < BIG;) {
            ssize_t n = write(pipes[1], out + written, BIG - written);
            if (n <= 0) _exit(1);
            written += (size_t)n;
        }
        _exit(0);
    }
    close(pipes[1]);
    size_t got = 0;
    while (got < BIG) {
        ssize_t n = read(pipes[0], in + got, BIG - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(pipes[0]);
    waitpid(child, &status, 0);
    printf("read and write of %d bytes: %s\n", BIG, got == BIG && !memcmp(in, out, BIG) ? "same" : "differ");
    memset(in, 0, BIG);
    ssize_t random = getrandom(in, BIG, 0);
    size_t zero_tail = 0;
    for (size_t i = BIG - 4096; i < BIG; ++i) zero_tail += !in[i];
    printf("getrandom of %d bytes: %s\n", BIG, random == BIG && zero_tail < 64 ? "filled" : "not");
    return 0;
}
