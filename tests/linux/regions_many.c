// mmap, mprotect and munmap in a process with tens of thousands of mappings cost about what they
// cost with a hundred: Linux finds the mappings a change touches in a tree (the maple tree), and
// so must the runtime, in core's region list and in the engine's hooks on every change. A Windows
// program under Wine has that many (VirtualAlloc commits and VirtualProtect calls split its
// reservations page by page), and each call that walked every mapping made Chromium's renderer
// spend most of its time there.
//
// The test times the same changes with few mappings and with many, and fails when they cost more
// than RATIO times as much with many: what a walk of every mapping per call costs, and not the
// logarithm a tree costs. Each batch is the best of a few, so that a busy machine does not fail it.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { FEW = 64, MANY = 32768, OPS = 2000, TRIES = 5, RATIO = 8 };

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static size_t page;

// `pages` pages, every other one readable and writable and the rest inaccessible: as many mappings.
static unsigned char *striped(size_t pages) {
    unsigned char *area = mmap(NULL, pages * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) return NULL;
    for (size_t i = 0; i < pages; i += 2)
        if (mprotect(area + i * page, page, PROT_READ | PROT_WRITE)) return NULL;
    return area;
}

// The best time of one change, over OPS changes in `area`: a readable page made inaccessible (it
// joins its neighbours) and readable again (it splits them), its contents dropped (MADV_DONTNEED),
// a private and a shared page mapped anywhere and unmapped, then a page mapped over it (MAP_FIXED).
// A try that takes longer than `limit` seconds ends there, with the cost of its changes so far.
static double change_cost(unsigned char *area, size_t pages, double limit) {
    double best = 1e9;
    for (int t = 0; t < TRIES; ++t) {
        double start = now();
        for (int i = 0; i < OPS; ++i) {
            unsigned char *p = area + ((size_t)(2 * i) % pages) * page;
            if (mprotect(p, page, PROT_NONE) || mprotect(p, page, PROT_READ | PROT_WRITE)) {
                printf("regions_many: mprotect: %s\n", strerror(errno));
                exit(1);
            }
            void *q = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            void *s = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
            if (q == MAP_FAILED || s == MAP_FAILED || munmap(q, page) || munmap(s, page)) {
                printf("regions_many: mmap or munmap: %s\n", strerror(errno));
                exit(1);
            }
            if (madvise(p, page, MADV_DONTNEED)) {
                printf("regions_many: madvise: %s\n", strerror(errno));
                exit(1);
            }
            if (mmap(p, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) {
                printf("regions_many: mmap(MAP_FIXED): %s\n", strerror(errno));
                exit(1);
            }
            p[0] = (unsigned char)i;
            if (now() - start > limit) return (now() - start) / (i + 1);
        }
        double each = (now() - start) / OPS;
        if (each < best) best = each;
    }
    return best;
}

static int count_maps(void) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return -1;
    int lines = 0, c;
    while ((c = fgetc(maps)) != EOF) lines += c == '\n';
    fclose(maps);
    return lines;
}

int main(void) {
    page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *few = striped(FEW);
    if (!few) {
        printf("regions_many: %d mappings: %s\n", FEW, strerror(errno));
        return 1;
    }
    int few_maps = count_maps();
    double cost_few = change_cost(few, FEW, 60);
    unsigned char *many = striped(MANY);
    if (!many) {
        printf("regions_many: %d mappings: %s\n", MANY, strerror(errno));
        return 1;
    }
    int many_maps = count_maps();
    if (many_maps < MANY) {
        printf("regions_many: %d lines in /proc/self/maps, fewer than the %d mappings made\n", many_maps, MANY);
        return 1;
    }
    double limit = 4.0 * RATIO * cost_few * OPS + 1;
    double cost_many = change_cost(many, MANY, limit);
    // The few again, among the many: the same changes, the same cost, wherever they are.
    double cost_few_among = change_cost(few, FEW, limit);
    double worst = cost_many > cost_few_among ? cost_many : cost_few_among;
    if (worst > RATIO * cost_few) {
        printf("regions_many: a change costs %.1f us with %d mappings, %.1f us (%.1f us among them) with %d: "
               "more than %d times as much\n",
               cost_few * 1e6, few_maps, cost_many * 1e6, cost_few_among * 1e6, many_maps, RATIO);
        return 1;
    }
    if (getenv("REGIONS_MANY_VERBOSE"))
        fprintf(stderr, "regions_many: %.2f us with %d mappings, %.2f us (%.2f us among them) with %d\n",
                cost_few * 1e6, few_maps, cost_many * 1e6, cost_few_among * 1e6, many_maps);
    printf("regions_many ok\n");
    return 0;
}
