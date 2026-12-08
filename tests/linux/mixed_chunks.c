// Shared and private memory in one 64 KiB chunk (refactor/34-wasm.md, section 4.0): what Linux does
// a page at a time, which the wasm worker's paged window does a chunk at a time but for these pages
// (core/mm/guest_paged_apart.c). Each case prints what each process saw; the native run is the oracle.
//
//   1. shared memory MAP_FIXED into a private chunk, then a fork: the shared pages are shared, the
//      private ones copied;
//   2. after a fork, a private page MAP_FIXED over part of shared memory the child holds;
//   3. shared memory another process holds moved (mremap) to another place in another chunk, between
//      private pages;
//   4. a write across the boundary of a private page and a shared one;
//   5. a fork of a fork, and munmap and mprotect of the pages around.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define CHUNK 65536

static char *base; // 64 KiB aligned, within a reservation of 2 MiB

static char *at(int chunk, int page) { return base + (size_t)chunk * CHUNK + (size_t)page * PAGE; }

static void *fixed(char *where, size_t pages, int shared) {
    void *p = mmap(where, pages * PAGE, PROT_READ | PROT_WRITE,
                   (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p != where) {
        perror("mmap");
        exit(1);
    }
    return p;
}

static void wait_child(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("child failed\n");
        exit(1);
    }
}

// A byte through a pipe: one process tells the other it may go on.
static void tell(int fd) {
    if (write(fd, "x", 1) != 1) exit(1);
}
static void hear(int fd) {
    char c;
    if (read(fd, &c, 1) != 1) exit(1);
}

static void case_shared_into_private(void) {
    fixed(at(0, 0), 16, 0);
    memset(at(0, 0), 'p', 16 * PAGE);
    fixed(at(0, 5), 3, 1); // shared pages 5, 6, 7 of a private chunk
    strcpy(at(0, 5), "shared 5");
    strcpy(at(0, 7) + 100, "shared 7");
    pid_t pid = fork();
    if (!pid) {
        printf("1 child: %s %s %c\n", at(0, 5), at(0, 7) + 100, at(0, 4)[0]);
        strcpy(at(0, 6), "child wrote 6");
        at(0, 4)[0] = 'c'; // private: the parent does not see it
        at(0, 8)[0] = 'c';
        exit(0);
    }
    wait_child(pid);
    printf("1 parent: %s %c %c %c\n", at(0, 6), at(0, 4)[0], at(0, 8)[0], at(0, 5)[0]);
    // And the parent's private pages are its own again: a write there is the parent's alone.
    at(0, 4)[0] = 'q';
    printf("1 parent after: %c\n", at(0, 4)[0]);
}

static void case_private_over_shared(void) {
    fixed(at(2, 0), 16, 1);
    for (int i = 0; i < 16; ++i) at(2, i)[0] = (char)('a' + i);
    int go[2], back[2];
    if (pipe(go) || pipe(back)) exit(1);
    pid_t pid = fork();
    if (!pid) {
        hear(go[0]); // the parent has its private page at 5 now; the child still has shared memory there
        at(2, 4)[0] = 'X';
        at(2, 5)[0] = 'Y';
        at(2, 6)[0] = 'Z';
        tell(back[1]);
        hear(go[0]);
        printf("2 child: %c %c %c %c\n", at(2, 4)[0], at(2, 5)[0], at(2, 6)[0], at(2, 15)[0]);
        exit(0);
    }
    fixed(at(2, 5), 1, 0);
    at(2, 5)[0] = 'P';
    tell(go[1]);
    hear(back[0]);
    printf("2 parent: %c %c %c\n", at(2, 4)[0], at(2, 5)[0], at(2, 6)[0]);
    at(2, 15)[0] = 'W';
    tell(go[1]);
    wait_child(pid);
}

static void case_moved_between_private(void) {
    fixed(at(4, 0), 2, 1);
    strcpy(at(4, 0), "moved 0");
    strcpy(at(4, 1), "moved 1");
    fixed(at(5, 0), 16, 0);
    memset(at(5, 0), 'r', 16 * PAGE);
    int go[2], back[2];
    if (pipe(go) || pipe(back)) exit(1);
    pid_t pid = fork();
    if (!pid) {
        hear(go[0]);
        strcpy(at(4, 1), "child wrote 1"); // its mapping is where it was
        tell(back[1]);
        hear(go[0]);
        printf("3 child: %s %s\n", at(4, 0), at(4, 1));
        exit(0);
    }
    char *to = mremap(at(4, 0), 2 * PAGE, 2 * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, at(5, 3));
    if (to != at(5, 3)) {
        perror("mremap");
        exit(1);
    }
    tell(go[1]);
    hear(back[0]);
    printf("3 parent: %s %s %c %c\n", at(5, 3), at(5, 4), at(5, 2)[0], at(5, 5)[0]);
    strcpy(at(5, 3), "parent wrote 0");
    tell(go[1]);
    wait_child(pid);
    printf("3 parent after: %s\n", at(5, 4));
}

static void case_across_the_boundary(void) {
    fixed(at(7, 0), 16, 0);
    memset(at(7, 0), '.', 16 * PAGE);
    fixed(at(7, 9), 1, 1);
    memset(at(7, 9), '-', PAGE);
    pid_t pid = fork();
    if (!pid) {
        // Eight bytes, four in private page 8 and four in shared page 9; and the other way, at 10.
        volatile uint64_t *one = (volatile uint64_t *)(at(7, 9) - 4);
        volatile uint64_t *two = (volatile uint64_t *)(at(7, 10) - 4);
        *one = 0x4847464544434241ull; // "ABCDEFGH"
        *two = 0x6867666564636261ull; // "abcdefgh"
        memcpy(at(7, 9) + PAGE - 3, "123456", 6);
        printf("4 child: %.8s %.8s\n", at(7, 9) - 4, at(7, 10) - 4);
        exit(0);
    }
    wait_child(pid);
    printf("4 parent: %.8s %.8s %.6s\n", at(7, 9) - 4, at(7, 10) - 4, at(7, 9) + PAGE - 3);
}

static void case_fork_of_fork(void) {
    fixed(at(9, 0), 16, 0);
    memset(at(9, 0), 'o', 16 * PAGE);
    fixed(at(9, 2), 2, 1);
    strcpy(at(9, 2), "top");
    pid_t pid = fork();
    if (!pid) {
        pid_t grand = fork();
        if (!grand) {
            strcpy(at(9, 3), "grandchild");
            at(9, 1)[0] = 'g';
            exit(0);
        }
        wait_child(grand);
        printf("5 child: %s %c\n", at(9, 3), at(9, 1)[0]);
        if (munmap(at(9, 0), 2 * PAGE)) exit(1); // the private pages before the shared ones
        if (mprotect(at(9, 4), PAGE, PROT_READ)) exit(1);
        printf("5 child after: %s %c\n", at(9, 2), at(9, 4)[0]);
        strcpy(at(9, 2), "child");
        exit(0);
    }
    wait_child(pid);
    printf("5 parent: %s %s %c\n", at(9, 2), at(9, 3), at(9, 1)[0]);
    if (munmap(at(9, 2), 2 * PAGE)) exit(1); // the shared pages: the private ones stay
    printf("5 parent after: %c %c\n", at(9, 1)[0], at(9, 4)[0]);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char *reserve = mmap(NULL, 2u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserve == MAP_FAILED) return 1;
    base = (char *)(((uintptr_t)reserve + CHUNK - 1) & ~(uintptr_t)(CHUNK - 1));
    case_shared_into_private();
    case_private_over_shared();
    case_moved_between_private();
    case_across_the_boundary();
    case_fork_of_fork();
    printf("done\n");
    return 0;
}
