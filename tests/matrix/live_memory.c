/* Fill every page. A deterministic generator lets each host check the whole
 * mapping without keeping a second copy. Change one page per MiB on Windows. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { PAGE = 4096, PER_MIB = 256 };

static void generate(uint64_t *out, size_t page, int dense, int changed) {
    uint64_t x = (page + 1) * UINT64_C(0x9e3779b97f4a7c15);
    if (changed && page % PER_MIB == 17) x = ~x;
    for (size_t i = 0; i < PAGE / sizeof(*out); ++i) {
        if (dense) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        out[i] = x;
    }
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    int dense = strcmp(argv[1], "1024") != 0;
    int mib;
    if (!strcmp(argv[1], "32")) mib = 32;
    else if (!strcmp(argv[1], "128")) mib = 128;
    else if (!dense || !strcmp(argv[1], "1024-dense")) mib = 1024;
    else return 2;
    size_t pages = (size_t)mib * PER_MIB;
    unsigned char *data = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED) return 3;
    setvbuf(stdout, NULL, _IONBF, 0);
    unsigned tick = 0;
    for (int phase = 0; phase < 3; ++phase) {
        if (phase) {
            const char *path = phase == 1 ? "stage-1" : "stage-2";
            for (int tries = 0; access(path, F_OK); ++tries) {
                if (errno != ENOENT || tries >= 1800) return 4;
                printf("tick %u\n", ++tick);
                usleep(50000);
            }
        }
        for (size_t p = 0; p < pages; ++p) {
            uint64_t page[PAGE / sizeof(uint64_t)];
            generate(page, p, dense, phase == 2);
            unsigned char *at = data + p * PAGE;
            if (phase && memcmp(at, page, PAGE)) {
                fprintf(stderr, "phase %d mismatch at page %zu\n", phase, p);
                return 5;
            }
            if (phase == 1 && p % PER_MIB == 17) generate(page, p, dense, 1);
            if (!phase || (phase == 1 && p % PER_MIB == 17)) memcpy(at, page, PAGE);
        }
        printf("phase %d %d MiB %zu pages %s\n", phase, mib, pages, dense ? "dense" : "repeated");
    }
    return munmap(data, pages * PAGE) != 0;
}
