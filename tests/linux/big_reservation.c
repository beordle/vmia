// Large inaccessible reservations (PROT_NONE), as V8's sandbox and pointer-compression cage, Go's
// and Java's heaps make them: address space with nothing in it until a piece is made accessible.
// Linux spends nothing on such a reservation; a host that keeps tables per piece of address space
// (refactor/34-wasm.md, section 4.0: the paged window's bands above 4 GiB) must not either, or 16 of
// them do not fit in WebAssembly's 4 GiB. Each line is what happened; the native run is the oracle.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MIB = 1 << 20 };
#define GIB ((size_t)1 << 30)
#define TIB ((size_t)1 << 40)

static char *reserve(size_t size) {
    void *at = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return at == MAP_FAILED ? NULL : at;
}

static unsigned char pattern(size_t i) { return (unsigned char)(i * 7 + (i >> 12) + 1); }

static int has_pattern(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i] != pattern(i)) return 0;
    return 1;
}

static void fill(unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) bytes[i] = pattern(i);
}

static int all_zero(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i]) return 0;
    return 1;
}

static sigjmp_buf caught;
static volatile int fault_code;

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)context;
    fault_code = info->si_code;
    siglongjmp(caught, 1);
}

// What a read of `at` did: "ok", or the SIGSEGV's code.
static const char *read_at(volatile unsigned char *at) {
    fault_code = 0;
    if (!sigsetjmp(caught, 1)) {
        (void)*at;
        return "ok";
    }
    return fault_code == SEGV_ACCERR ? "SEGV_ACCERR" : fault_code == SEGV_MAPERR ? "SEGV_MAPERR" : "SIGSEGV";
}

static int child_status(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    setvbuf(stdout, NULL, _IONBF, 0);

    // Sixteen reservations of 1 TiB held at once, then a piece of each made accessible and used.
    enum { COUNT = 16 };
    char *big[COUNT];
    int reserved = 0;
    for (int i = 0; i < COUNT; ++i) {
        big[i] = reserve(TIB);
        if (big[i]) ++reserved;
    }
    printf("1 TiB reserved: %d of %d\n", reserved, COUNT);
    int used = 0;
    for (int i = 0; i < COUNT; ++i) {
        if (!big[i]) continue;
        unsigned char *piece = (unsigned char *)big[i] + 512 * GIB + (size_t)i * MIB;
        if (mprotect(piece, MIB, PROT_READ | PROT_WRITE)) continue;
        if (!all_zero(piece, MIB)) continue;
        fill(piece, MIB);
        used += has_pattern(piece, MIB);
    }
    printf("a piece of each used: %d\n", used);
    printf("read beside a used piece: %s\n", big[0] ? read_at((unsigned char *)big[0] + 512 * GIB - 1) : "-");
    printf("read far inside: %s\n", big[0] ? read_at((unsigned char *)big[0] + 3 * GIB) : "-");
    for (int i = 1; i < COUNT; ++i)
        if (big[i]) munmap(big[i], TIB);

    unsigned char *base = (unsigned char *)big[0];
    if (!base) return 1;
    unsigned char *a = base + 512 * GIB; // used above: 1 MiB of the pattern

    // Inaccessible again, then accessible: the bytes stay, as on Linux.
    mprotect(a, MIB, PROT_NONE);
    printf("made inaccessible: %s\n", read_at(a));
    mprotect(a, MIB, PROT_READ);
    printf("readable again keeps its bytes: %d\n", has_pattern(a, MIB));
    mprotect(a, MIB, PROT_NONE);

    // A part made accessible twice over, with the part next to it never touched.
    unsigned char *b = base + 700 * GIB;
    mprotect(b, 4 * MIB, PROT_READ | PROT_WRITE);
    memset(b, 0x5a, 2 * MIB);
    mprotect(b + MIB, 2 * MIB, PROT_READ);
    printf("one range, three protections: %d %d %d\n", b[0] == 0x5a, b[MIB + 5] == 0x5a, b[3 * MIB] == 0);

    // MAP_FIXED over a used part: an inaccessible mapping over it is new memory, zero once made
    // accessible; an accessible one is zero at once.
    mmap(b, MIB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    mprotect(b, MIB, PROT_READ);
    printf("PROT_NONE over written memory is new memory: %d\n", all_zero(b, MIB));
    unsigned char *c = base + 900 * GIB;
    char *fixed = mmap(c, 2 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    printf("MAP_FIXED readable inside: %d %d\n", (unsigned char *)fixed == c, all_zero(c, 2 * MIB));
    fill(c, 2 * MIB);

    // A fork: the child has the parent's bytes, accessible or not, and its own copy of what it writes;
    // what the parent never made accessible is zero in the child too.
    pid_t pid = fork();
    if (pid == 0) {
        int status = 0;
        if (!has_pattern(c, 2 * MIB)) status |= 1;
        if (mprotect(a, MIB, PROT_READ | PROT_WRITE) || !has_pattern(a, MIB)) status |= 2;
        unsigned char *d = base + 100 * GIB;
        if (mprotect(d, MIB, PROT_READ | PROT_WRITE) || !all_zero(d, MIB)) status |= 4;
        memset(d, 1, MIB);
        memset(a, 2, MIB);
        memset(c, 3, MIB);
        _exit(status);
    }
    printf("fork child: %d\n", child_status(pid));
    mprotect(a, MIB, PROT_READ);
    unsigned char *d = base + 100 * GIB;
    mprotect(d, MIB, PROT_READ);
    printf("after the child wrote: %d %d %d\n", has_pattern(a, MIB), has_pattern(c, 2 * MIB), all_zero(d, MIB));

    // mremap: an untouched part of the reservation moves without costing anything; a part with
    // bytes moves with them.
    char *moved = mremap(base + 200 * GIB, 64 * GIB, 64 * GIB, MREMAP_MAYMOVE | MREMAP_FIXED, base + 300 * GIB);
    printf("untouched part moved: %d\n", moved == (char *)base + 300 * GIB);
    if (moved != MAP_FAILED) {
        mprotect(moved + 32 * GIB, MIB, PROT_READ);
        printf("  reads zero: %d\n", all_zero((unsigned char *)moved + 32 * GIB, MIB));
    }
    mprotect(a, MIB, PROT_NONE);
    unsigned char *e = base + 400 * GIB + 4096 * 3;
    char *carried = mremap(a, MIB, MIB, MREMAP_MAYMOVE | MREMAP_FIXED, e);
    printf("part with bytes moved: %d\n", carried == (char *)e);
    if (carried != MAP_FAILED) {
        printf("  old place: %s\n", read_at(a));
        mprotect(e, MIB, PROT_READ);
        printf("  keeps its bytes: %d\n", has_pattern(e, MIB));
    }

    // A reservation of terabytes with bytes in a piece of it moves whole: the piece with its bytes,
    // the rest still nothing at the new place (no copy of terabytes, nor tables for them).
    char *whole = reserve(4 * TIB), *dest = reserve(4 * TIB);
    if (whole && dest) {
        unsigned char *piece = (unsigned char *)whole + 3 * TIB;
        mprotect(piece, MIB, PROT_READ | PROT_WRITE);
        fill(piece, MIB);
        mprotect(piece, MIB, PROT_NONE);
        char *at = mremap(whole, 4 * TIB, 4 * TIB, MREMAP_MAYMOVE | MREMAP_FIXED, dest);
        printf("4 TiB with bytes moved: %d\n", at == dest);
        char *grown = at == dest ? mremap(dest, 4 * TIB, 5 * TIB, MREMAP_MAYMOVE) : MAP_FAILED;
        printf("  and grown: %d\n", grown != MAP_FAILED);
        if (grown == MAP_FAILED) grown = dest;
        unsigned char *now = (unsigned char *)grown + 3 * TIB;
        mprotect(now - MIB, 3 * MIB, PROT_READ);
        printf("  keeps its bytes: %d %d %d\n", has_pattern(now, MIB), all_zero(now - MIB, MIB), all_zero(now + MIB, MIB));
        printf("  old place: %s\n", read_at((unsigned char *)whole + 3 * TIB));
        munmap(grown, grown == dest ? 4 * TIB : 5 * TIB);
    }
    // MREMAP_DONTUNMAP: the bytes go, the old place stays, zero.
    char *kept = reserve(GIB);
    if (kept) {
        unsigned char *piece = (unsigned char *)kept + GIB / 2;
        mprotect(piece, MIB, PROT_READ | PROT_WRITE);
        fill(piece, MIB);
        mprotect(piece, MIB, PROT_NONE);
        char *to = mremap(kept, GIB, GIB, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
        printf("moved, the old place kept: %d\n", to != MAP_FAILED && to != kept);
        if (to != MAP_FAILED) {
            mprotect(to + GIB / 2, MIB, PROT_READ);
            mprotect(piece, MIB, PROT_READ);
            printf("  bytes at the new place, zero at the old: %d %d\n", has_pattern((unsigned char *)to + GIB / 2, MIB),
                   all_zero(piece, MIB));
            munmap(to, GIB);
        }
        munmap(kept, GIB);
    }

    // An accessible mapping of more than 4 GiB moves with its bytes (the host copies it a piece at a
    // time, not through one buffer of its size, and not what was never written).
    char *large = mmap(NULL, 6 * GIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char *there = reserve(6 * GIB);
    if (large != MAP_FAILED && there) {
        fill((unsigned char *)large + 5 * GIB, MIB);
        large[1] = 9;
        char *at = mremap(large, 6 * GIB, 6 * GIB, MREMAP_MAYMOVE | MREMAP_FIXED, there);
        printf("6 GiB moved: %d %d %d %d\n", at == there, at == there && has_pattern((unsigned char *)there + 5 * GIB, MIB),
               at == there && there[1] == 9, at == there && all_zero((unsigned char *)there + 2 * GIB, MIB));
        munmap(there, 6 * GIB);
    }

    // Reserve and give back many times, and the whole of it at the end.
    int again = 0;
    for (int i = 0; i < 64; ++i) {
        char *r = reserve(4 * TIB);
        if (!r) break;
        mprotect(r + 2 * TIB, 4096, PROT_READ | PROT_WRITE);
        r[2 * TIB] = 1;
        again += r[2 * TIB] == 1 && !munmap(r, 4 * TIB);
    }
    printf("4 TiB reserved, used and unmapped: %d times\n", again);
    printf("unmapped whole: %d\n", munmap(base, TIB));
    printf("read after unmap: %s\n", read_at(c));
    return 0;
}
