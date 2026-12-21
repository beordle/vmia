// mremap(2) growing a private file mapping: the new part maps the file on from where the old part
// ends, as Linux does, whether it grows in place or moves (MREMAP_MAYMOVE, MREMAP_FIXED), whatever
// it allows (PROT_NONE included: what it reads once it is made readable), and what the process wrote
// into the old part moves with it. Against a file it is given (FILE: in a root image, on
// WebAssembly) and one it writes itself in DIR.
//
//   remap_file FILE DIR    prints one line per case ("NAME: same" or where it differs) and "done";
//                          exits 0 when every case read what the file holds
//
// tests/linux/run.sh (check L) and tests/wasm/run.sh (check V) compare its output with the native run.

#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { PAGE = 4096, OLD = 2 * PAGE, NEW = 6 * PAGE, OFFSET = 3 * PAGE };

static unsigned char *want;
static int failures;

// A case that could not be made as it says, which counts as a failure.
static void fail(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    ++failures;
}

// Whether `got`, the mapping of `size` bytes from file offset `offset`, holds what the file does
// (and `written` at its first byte, where the process wrote one).
static void check(const char *name, const unsigned char *got, size_t size, int written) {
    for (size_t i = 0; i < size; ++i) {
        unsigned char expected = i == 0 && written ? 0xa5 : want[OFFSET + i];
        if (got[i] != expected) {
            printf("%s: byte %zu is %#x, the file's %#x\n", name, i, got[i], expected);
            ++failures;
            return;
        }
    }
    printf("%s: same\n", name);
}

// A private mapping of `fd` from OFFSET, of OLD bytes, with NEW - OLD bytes free after it (so that
// it can grow in place) unless `blocked`, where another mapping lies.
static unsigned char *map_old(int fd, int prot, int blocked) {
    unsigned char *area = mmap(NULL, NEW + PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) exit(3);
    unsigned char *at = mmap(area, OLD, prot, MAP_PRIVATE | MAP_FIXED, fd, OFFSET);
    if (at != area) exit(4);
    munmap(area + OLD, NEW + PAGE - OLD);
    if (blocked && mmap(area + OLD, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        exit(5);
    return at;
}

static void cases(const char *what, int fd) {
    char name[96];
    // In place, readable.
    unsigned char *old = map_old(fd, PROT_READ, 0);
    unsigned char *grown = mremap(old, OLD, NEW, 0);
    snprintf(name, sizeof(name), "%s: grown in place", what);
    if (grown != old) fail("%s: mremap %s\n", name, grown == MAP_FAILED ? strerror(errno) : "moved");
    else check(name, grown, NEW, 0);
    munmap(grown == MAP_FAILED ? old : grown, NEW);

    // Moved (MREMAP_MAYMOVE, the place after it taken), written before: the write moves with it.
    old = map_old(fd, PROT_READ | PROT_WRITE, 1);
    old[0] = 0xa5;
    grown = mremap(old, OLD, NEW, MREMAP_MAYMOVE);
    snprintf(name, sizeof(name), "%s: moved and grown", what);
    if (grown == MAP_FAILED || grown == old) fail("%s: mremap %s\n", name, grown == old ? "stayed" : strerror(errno));
    else check(name, grown, NEW, 1);
    munmap(grown == MAP_FAILED ? old : grown, NEW);
    munmap(old + OLD, PAGE);

    // Moved to a place it is given (MREMAP_FIXED).
    old = map_old(fd, PROT_READ, 0);
    unsigned char *target = mmap(NULL, NEW, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    grown = mremap(old, OLD, NEW, MREMAP_MAYMOVE | MREMAP_FIXED, target);
    snprintf(name, sizeof(name), "%s: moved to a place and grown", what);
    if (grown != target) fail("%s: mremap %s\n", name, grown == MAP_FAILED ? strerror(errno) : "elsewhere");
    else check(name, grown, NEW, 0);
    munmap(target, NEW);

    // PROT_NONE, grown in place and then moved, then made readable.
    old = map_old(fd, PROT_NONE, 0);
    grown = mremap(old, OLD, NEW - PAGE, 0);
    unsigned char *moved = grown == old ? mremap(grown, NEW - PAGE, NEW, MREMAP_MAYMOVE | MREMAP_FIXED,
                                                 mmap(NULL, NEW, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0))
                                        : MAP_FAILED;
    snprintf(name, sizeof(name), "%s: inaccessible, grown, moved, made readable", what);
    if (moved == MAP_FAILED || mprotect(moved, NEW, PROT_READ)) fail("%s: %s\n", name, strerror(errno));
    else check(name, moved, NEW, 0);
    if (moved != MAP_FAILED) munmap(moved, NEW);
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: remap_file FILE DIR\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    want = malloc(OFFSET + NEW);
    int given = open(argv[1], O_RDONLY);
    if (!want || given < 0 || pread(given, want, OFFSET + NEW, 0) != OFFSET + NEW) {
        printf("%s: cannot read %d bytes of it\n", argv[1], OFFSET + NEW);
        return 1;
    }
    cases("given", given);
    close(given);

    // A file of its own, whose bytes differ from the given one's.
    char path[4096];
    snprintf(path, sizeof(path), "%s/remap_file.%d", argv[2], (int)getpid());
    int own = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (own < 0) {
        printf("%s: %s\n", path, strerror(errno));
        return 1;
    }
    for (int i = 0; i < OFFSET + NEW; ++i) want[i] = (unsigned char)(i * 31 + i / PAGE + 7);
    if (write(own, want, OFFSET + NEW) != OFFSET + NEW) return 1;
    unlink(path);
    cases("written", own);
    close(own);
    printf("done\n");
    return failures != 0;
}
