// What a system call writes into memory that a fork shares is what the program reads next. The
// program reads the memory first, in the parent and in the child, so that an engine that keeps
// where a page is (a TLB) has it from before the call, which gives the process a copy of its own;
// then again and again, so that translated code reads it as well as an interpreter.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 32, ROUNDS = 40 };

static unsigned char memory[PAGES * PAGE] __attribute__((aligned(65536)));

__attribute__((noinline)) static unsigned sum(const volatile unsigned char *p, unsigned n) {
    unsigned total = 0;
    for (unsigned i = 0; i < n; ++i) total += p[i];
    return total;
}

// Counts in one place through two pointers, which a compiler, or a translator, cannot tell are one:
// the first write is what gives the process its own copy, between two reads through the other.
__attribute__((noinline)) static unsigned count(const volatile unsigned *from, volatile unsigned *to, unsigned n) {
    for (unsigned i = 0; i < n; ++i) *to = *from + 1;
    return *from;
}

// Reads all of the memory, has the kernel write 64 bytes of one page, and reads them back; then
// writes beside them itself, and has the kernel read that.
static int check(const int fds[2], unsigned round, unsigned char fill) {
    unsigned char *at = memory + (round * 7 % PAGES) * PAGE + 128, out[64], back[8];
    unsigned before = 0;
    for (unsigned i = 0; i < 4; ++i) before += sum(memory, sizeof memory);
    memset(out, fill, sizeof out);
    if (write(fds[1], out, sizeof out) != sizeof out || read(fds[0], at, sizeof out) != sizeof out) return 1;
    for (unsigned i = 0; i < 50; ++i)
        if (sum(at, sizeof out) != 64u * fill) return 2;
    memset(at + 64, fill ^ 0x55, 8);
    if (write(fds[1], at + 64, 8) != 8 || read(fds[0], back, 8) != 8) return 3;
    for (unsigned i = 0; i < 8; ++i)
        if (back[i] != (fill ^ 0x55)) return 4;
    return before == 0xffffffffu ? 5 : 0; // (the reads before are not to be left out)
}

// As check, with nothing but the program itself writing.
static int check_alias(unsigned round) {
    unsigned *at = (unsigned *)(memory + (round * 5 % PAGES) * PAGE + 1024), was = *at;
    return count(at, at, 1000) == was + 1000 ? 0 : 6;
}

int main(void) {
    int parent[2], child[2], status, wrong = 0;
    if (pipe(parent) || pipe(child)) return 1;
    memset(memory, 1, sizeof memory);
    for (unsigned round = 0; round < ROUNDS && !wrong; ++round) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        // By turns: which of the two ways writes the shared memory first.
        if (!pid) _exit(round & 1 && check_alias(round) ? 6 : check(child, round, (unsigned char)(round + 100)));
        if (round & 2) wrong = check_alias(round);
        if (!wrong) wrong = check(parent, round, (unsigned char)(round + 2));
        if (wrong) printf("parent, round %u: %d\n", round, wrong);
        if (waitpid(pid, &status, 0) != pid || status) wrong = printf("child, round %u: %#x\n", round, status);
    }
    puts(wrong ? "FAIL" : "ok");
    return wrong != 0;
}
