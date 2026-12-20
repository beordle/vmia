// Large inaccessible reservations (PROT_NONE), as V8's sandbox and pointer-compression cage, Go's
// and Java's heaps make them: address space with nothing in it until a piece is made accessible.
// Linux spends nothing on such a reservation; a host that keeps tables per piece of address space
// (refactor/34-wasm.md, section 4.0: the paged window's bands above 4 GiB) must not either, or 16 of
// them do not fit in WebAssembly's 4 GiB. Each line is what happened; the native run is the oracle.
// A call that fails says so, with its error, and what needed it is not done: no access is made to
// memory the test did not get, and a fault anywhere but in read_at is reported and ends the test
// (status 3), not taken for one of read_at's.

#define _GNU_SOURCE
#include <errno.h>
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
static volatile sig_atomic_t reading; // a read of read_at is under way: `caught` is its frame's
static const char *volatile step = "start"; // what the test is doing, for a fault it did not expect

static const char *code_name(int code) {
    return code == SEGV_ACCERR ? "SEGV_ACCERR" : code == SEGV_MAPERR ? "SEGV_MAPERR" : "SIGSEGV";
}

static void say(const char *text) {
    size_t length = strlen(text);
    while (length) {
        ssize_t done = write(1, text, length);
        if (done <= 0) return;
        text += done, length -= (size_t)done;
    }
}

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)context;
    if (!reading) {
        // Not read_at's: `caught` belongs to a frame that has returned, and jumping there is undefined.
        say("fault outside read_at: ");
        say(code_name(info->si_code));
        say(", in: ");
        say(step);
        say("\n");
        _exit(3);
    }
    reading = 0;
    fault_code = info->si_code;
    siglongjmp(caught, 1);
}

// What a read of `at` did: "ok", or the SIGSEGV's code.
static const char *read_at(volatile unsigned char *at) {
    fault_code = 0;
    if (!sigsetjmp(caught, 1)) {
        reading = 1;
        (void)*at;
        reading = 0;
        return "ok";
    }
    return code_name(fault_code);
}

// Each call: whether it did what was asked; when not, a line that says which call and its error.
static int failed(const char *call) {
    printf("  %s failed: %s (in: %s)\n", call, strerror(errno), step);
    return 0;
}

static int protect(void *at, size_t size, int protection) {
    return !mprotect(at, size, protection) || failed("mprotect");
}

static int unmap(void *at, size_t size) { return !munmap(at, size) || failed("munmap"); }

// A reservation again over [start, start + size) but [piece, piece + piece_size): the piece and the rest
// one mapping, on every kernel. Linux 6.8 keeps a used piece of a reservation never used elsewhere a
// mapping of its own (it has an anon_vma, the rest none, and 6.8 does not join them; 6.18 does), and its
// mremap moves no range of more than one mapping: EFAULT, after unmapping the destination of
// MREMAP_FIXED. Reserved again, the rest takes the piece's anon_vma and joins it there too.
static int around(char *start, size_t size, char *piece, size_t piece_size) {
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED;
    char *after = piece + piece_size;
    return (mmap(start, (size_t)(piece - start), PROT_NONE, flags, -1, 0) == start || failed("mmap")) &&
           (mmap(after, (size_t)(start + size - after), PROT_NONE, flags, -1, 0) == after || failed("mmap"));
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
    step = "sixteen reservations of 1 TiB";
    enum { COUNT = 16 };
    char *big[COUNT];
    int reserved = 0;
    for (int i = 0; i < COUNT; ++i) {
        big[i] = reserve(TIB);
        if (big[i]) ++reserved;
    }
    printf("1 TiB reserved: %d of %d\n", reserved, COUNT);
    if (reserved < COUNT) printf("  mmap failed: %s (in: %s)\n", strerror(errno), step);
    int used = 0;
    for (int i = 0; i < COUNT; ++i) {
        if (!big[i]) continue;
        unsigned char *piece = (unsigned char *)big[i] + 512 * GIB + (size_t)i * MIB;
        if (!protect(piece, MIB, PROT_READ | PROT_WRITE)) continue;
        if (!all_zero(piece, MIB)) continue;
        fill(piece, MIB);
        used += has_pattern(piece, MIB);
    }
    printf("a piece of each used: %d\n", used);
    printf("read beside a used piece: %s\n", big[0] ? read_at((unsigned char *)big[0] + 512 * GIB - 1) : "-");
    printf("read far inside: %s\n", big[0] ? read_at((unsigned char *)big[0] + 3 * GIB) : "-");
    for (int i = 1; i < COUNT; ++i)
        if (big[i]) unmap(big[i], TIB);

    unsigned char *base = (unsigned char *)big[0];
    if (!base) return 1;
    unsigned char *a = base + 512 * GIB; // used above: 1 MiB of the pattern

    // Inaccessible again, then accessible: the bytes stay, as on Linux.
    step = "inaccessible again";
    if (protect(a, MIB, PROT_NONE)) printf("made inaccessible: %s\n", read_at(a));
    if (protect(a, MIB, PROT_READ)) printf("readable again keeps its bytes: %d\n", has_pattern(a, MIB));
    protect(a, MIB, PROT_NONE);

    // A part made accessible twice over, with the part next to it never touched.
    step = "one range, three protections";
    unsigned char *b = base + 700 * GIB;
    if (protect(b, 4 * MIB, PROT_READ | PROT_WRITE)) {
        memset(b, 0x5a, 2 * MIB);
        if (protect(b + MIB, 2 * MIB, PROT_READ))
            printf("one range, three protections: %d %d %d\n", b[0] == 0x5a, b[MIB + 5] == 0x5a, b[3 * MIB] == 0);
    }

    // MAP_FIXED over a used part: an inaccessible mapping over it is new memory, zero once made
    // accessible; an accessible one is zero at once.
    step = "MAP_FIXED over a used part";
    if ((mmap(b, MIB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == b || failed("mmap")) &&
        protect(b, MIB, PROT_READ))
        printf("PROT_NONE over written memory is new memory: %d\n", all_zero(b, MIB));
    unsigned char *c = base + 900 * GIB;
    char *fixed = mmap(c, 2 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (fixed == MAP_FAILED) {
        failed("mmap"); // c is what the fork and the end use
        return 1;
    }
    printf("MAP_FIXED readable inside: %d %d\n", (unsigned char *)fixed == c, all_zero(c, 2 * MIB));
    fill(c, 2 * MIB);

    // A fork: the child has the parent's bytes, accessible or not, and its own copy of what it writes;
    // what the parent never made accessible is zero in the child too.
    step = "a fork";
    unsigned char *d = base + 100 * GIB;
    pid_t pid = fork();
    if (pid == 0) {
        int status = 0;
        if (!has_pattern(c, 2 * MIB)) status |= 1;
        int a_ok = !mprotect(a, MIB, PROT_READ | PROT_WRITE), d_ok = !mprotect(d, MIB, PROT_READ | PROT_WRITE);
        if (!a_ok || !has_pattern(a, MIB)) status |= 2;
        if (!d_ok || !all_zero(d, MIB)) status |= 4;
        if (d_ok) memset(d, 1, MIB);
        if (a_ok) memset(a, 2, MIB);
        memset(c, 3, MIB);
        _exit(status);
    }
    if (pid < 0) {
        failed("fork");
    } else {
        printf("fork child: %d\n", child_status(pid));
        if (protect(a, MIB, PROT_READ) && protect(d, MIB, PROT_READ))
            printf("after the child wrote: %d %d %d\n", has_pattern(a, MIB), has_pattern(c, 2 * MIB), all_zero(d, MIB));
    }

    // mremap: an untouched part of the reservation moves without costing anything; a part with
    // bytes moves with them.
    step = "mremap of a part";
    char *moved = mremap(base + 200 * GIB, 64 * GIB, 64 * GIB, MREMAP_MAYMOVE | MREMAP_FIXED, base + 300 * GIB);
    printf("untouched part moved: %d\n", moved == (char *)base + 300 * GIB);
    if (moved == MAP_FAILED) failed("mremap");
    else if (protect(moved + 32 * GIB, MIB, PROT_READ))
        printf("  reads zero: %d\n", all_zero((unsigned char *)moved + 32 * GIB, MIB));
    protect(a, MIB, PROT_NONE);
    unsigned char *e = base + 400 * GIB + 4096 * 3;
    char *carried = mremap(a, MIB, MIB, MREMAP_MAYMOVE | MREMAP_FIXED, e);
    printf("part with bytes moved: %d\n", carried == (char *)e);
    if (carried == MAP_FAILED) {
        failed("mremap");
    } else {
        printf("  old place: %s\n", read_at(a));
        if (protect(e, MIB, PROT_READ)) printf("  keeps its bytes: %d\n", has_pattern(e, MIB));
    }

    // A reservation of terabytes with bytes in a piece of it moves whole: the piece with its bytes,
    // the rest still nothing at the new place (no copy of terabytes, nor tables for them).
    step = "4 TiB moved whole";
    char *whole = reserve(4 * TIB), *dest = reserve(4 * TIB);
    int moved_whole = 0;
    if (!whole || !dest) {
        failed("mmap");
    } else {
        unsigned char *piece = (unsigned char *)whole + 3 * TIB;
        if (protect(piece, MIB, PROT_READ | PROT_WRITE)) {
            fill(piece, MIB);
            if (protect(piece, MIB, PROT_NONE) && around(whole, 4 * TIB, (char *)piece, MIB)) {
                char *at = mremap(whole, 4 * TIB, 4 * TIB, MREMAP_MAYMOVE | MREMAP_FIXED, dest);
                printf("4 TiB with bytes moved: %d\n", at == dest);
                if (at == MAP_FAILED) failed("mremap"); // the destination is gone too: Linux unmaps it first
                moved_whole = at == dest;
            }
        }
    }
    if (moved_whole) {
        char *grown = mremap(dest, 4 * TIB, 5 * TIB, MREMAP_MAYMOVE);
        int grew = grown != MAP_FAILED;
        printf("  and grown: %d\n", grew);
        if (!grew) {
            failed("mremap");
            grown = dest;
        }
        unsigned char *now = (unsigned char *)grown + 3 * TIB;
        if (protect(now - MIB, 3 * MIB, PROT_READ))
            printf("  keeps its bytes: %d %d %d\n", has_pattern(now, MIB), all_zero(now - MIB, MIB), all_zero(now + MIB, MIB));
        printf("  old place: %s\n", read_at((unsigned char *)whole + 3 * TIB));
        unmap(grown, grew ? 5 * TIB : 4 * TIB);
    } else {
        // What is left of either (munmap of what is not mapped does nothing).
        if (whole) munmap(whole, 4 * TIB);
        if (dest) munmap(dest, 4 * TIB);
    }

    // MREMAP_DONTUNMAP: the bytes go, the old place stays, zero.
    step = "MREMAP_DONTUNMAP";
    char *kept = reserve(GIB);
    if (!kept) {
        failed("mmap");
    } else {
        unsigned char *piece = (unsigned char *)kept + GIB / 2;
        if (protect(piece, MIB, PROT_READ | PROT_WRITE)) {
            fill(piece, MIB);
            if (protect(piece, MIB, PROT_NONE) && around(kept, GIB, (char *)piece, MIB)) {
                char *to = mremap(kept, GIB, GIB, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
                printf("moved, the old place kept: %d\n", to != MAP_FAILED && to != kept);
                if (to == MAP_FAILED) {
                    failed("mremap");
                } else {
                    if (protect(to + GIB / 2, MIB, PROT_READ) && protect(piece, MIB, PROT_READ))
                        printf("  bytes at the new place, zero at the old: %d %d\n",
                               has_pattern((unsigned char *)to + GIB / 2, MIB), all_zero(piece, MIB));
                    unmap(to, GIB);
                }
            }
        }
        unmap(kept, GIB);
    }

    // An accessible mapping of more than 4 GiB moves with its bytes (the host copies it a piece at a
    // time, not through one buffer of its size, and not what was never written).
    step = "6 GiB moved";
    char *large = mmap(NULL, 6 * GIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char *there = reserve(6 * GIB);
    if (large == MAP_FAILED || !there) {
        failed("mmap");
        if (large != MAP_FAILED) unmap(large, 6 * GIB);
        if (there) unmap(there, 6 * GIB);
    } else {
        fill((unsigned char *)large + 5 * GIB, MIB);
        large[1] = 9;
        char *at = mremap(large, 6 * GIB, 6 * GIB, MREMAP_MAYMOVE | MREMAP_FIXED, there);
        printf("6 GiB moved: %d %d %d %d\n", at == there, at == there && has_pattern((unsigned char *)there + 5 * GIB, MIB),
               at == there && there[1] == 9, at == there && all_zero((unsigned char *)there + 2 * GIB, MIB));
        if (at == MAP_FAILED) {
            failed("mremap");
            unmap(large, 6 * GIB);
        }
        unmap(there, 6 * GIB);
    }

    // Reserve and give back many times, and the whole of it at the end.
    step = "4 TiB reserved and given back";
    int again = 0;
    for (int i = 0; i < 64; ++i) {
        char *r = reserve(4 * TIB);
        if (!r) {
            failed("mmap");
            break;
        }
        if (!protect(r + 2 * TIB, 4096, PROT_READ | PROT_WRITE)) {
            unmap(r, 4 * TIB);
            break;
        }
        r[2 * TIB] = 1;
        again += r[2 * TIB] == 1 && unmap(r, 4 * TIB);
    }
    printf("4 TiB reserved, used and unmapped: %d times\n", again);
    printf("unmapped whole: %d\n", munmap(base, TIB));
    printf("read after unmap: %s\n", read_at(c));
    return 0;
}
