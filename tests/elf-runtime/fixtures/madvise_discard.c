// madvise(2) and mincore(2) as Linux has them (core/mm/mm.h, MmHost.advise): after MADV_DONTNEED
// private anonymous memory reads as zero, a private file mapping's pages read the file again, and
// shared memory keeps what it holds; MADV_FREE takes private anonymous memory only, MADV_REMOVE no
// private memory; advice that only advises changes nothing; holes are ENOMEM. The same for a range
// across several mappings, and for one that a guest window (refactor/22-single-process.md) lays
// across host pieces that are not next to each other. Prints PASSED and exits 0.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_FREE
#define MADV_FREE 8
#endif
#ifndef MADV_REMOVE
#define MADV_REMOVE 9
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static int failures;

#define EXPECT(condition, ...)                                                                                       \
    do {                                                                                                             \
        if (!(condition)) {                                                                                          \
            ++failures;                                                                                              \
            printf("FAILED line %d: ", __LINE__);                                                                    \
            printf(__VA_ARGS__);                                                                                     \
            printf("\n");                                                                                            \
        }                                                                                                            \
    } while (0)

static int all(const unsigned char *bytes, size_t size, unsigned char value) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i] != value) return 0;
    return 1;
}

// A file of `pages` pages, page i filled with 'a' + i.
static int pattern_file(size_t page, int pages) {
    char path[] = "/tmp/madvise-discard-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    unsigned char *buffer = malloc(page);
    for (int i = 0; i < pages; ++i) {
        memset(buffer, 'a' + i, page);
        if (write(fd, buffer, page) != (ssize_t)page) return -1;
    }
    free(buffer);
    return fd;
}

int main(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);

    // Private anonymous memory.
    unsigned char *anonymous = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT(anonymous != MAP_FAILED, "mmap anonymous: %s", strerror(errno));
    memset(anonymous, 7, 4 * page);
    EXPECT(madvise(anonymous + page, 2 * page, MADV_DONTNEED) == 0, "MADV_DONTNEED: %s", strerror(errno));
    EXPECT(all(anonymous, page, 7) && all(anonymous + page, 2 * page, 0) && all(anonymous + 3 * page, page, 7),
           "private anonymous memory after MADV_DONTNEED");
    // MADV_FREE: Linux may keep the pages until it needs them, so only that it is taken.
    EXPECT(madvise(anonymous, 4 * page, MADV_FREE) == 0, "MADV_FREE: %s", strerror(errno));
    // Advice that only advises keeps the contents.
    memset(anonymous, 9, 4 * page);
    EXPECT(madvise(anonymous, 4 * page, MADV_WILLNEED) == 0, "MADV_WILLNEED: %s", strerror(errno));
    EXPECT(madvise(anonymous, 4 * page, MADV_SEQUENTIAL) == 0, "MADV_SEQUENTIAL: %s", strerror(errno));
    EXPECT(madvise(anonymous, 4 * page, MADV_DONTFORK) == 0 && madvise(anonymous, 4 * page, MADV_DOFORK) == 0,
           "MADV_DONTFORK, MADV_DOFORK: %s", strerror(errno));
    EXPECT(all(anonymous, 4 * page, 9), "contents after advice that only advises");
    EXPECT(madvise(anonymous, page, MADV_REMOVE) == -1 && errno == EINVAL, "MADV_REMOVE of private memory");
    // Read-only memory is discarded too, and stays read-only.
    EXPECT(mprotect(anonymous, page, PROT_READ) == 0, "mprotect: %s", strerror(errno));
    EXPECT(madvise(anonymous, page, MADV_DONTNEED) == 0 && all(anonymous, page, 0), "read-only MADV_DONTNEED");

    // mincore: every page of a mapping answers; a hole is ENOMEM.
    unsigned char vector[4];
    EXPECT(mincore(anonymous, 4 * page, vector) == 0, "mincore: %s", strerror(errno));
    EXPECT(munmap(anonymous + 3 * page, page) == 0, "munmap: %s", strerror(errno));
    EXPECT(mincore(anonymous, 4 * page, vector) == -1 && errno == ENOMEM, "mincore over a hole");
    EXPECT(madvise(anonymous, 4 * page, MADV_DONTNEED) == -1 && errno == ENOMEM, "MADV_DONTNEED over a hole");
    EXPECT(mincore(anonymous + 1, page, vector) == -1 && errno == EINVAL, "mincore of an unaligned address");

    // A private file mapping: what the guest wrote goes, the file's pages come back.
    int fd = pattern_file(page, 3);
    EXPECT(fd >= 0, "a file in /tmp: %s", strerror(errno));
    if (fd >= 0) {
        unsigned char *file = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        EXPECT(file != MAP_FAILED, "mmap file: %s", strerror(errno));
        memset(file, 'x', 3 * page);
        EXPECT(madvise(file + page, page, MADV_DONTNEED) == 0, "MADV_DONTNEED of a file: %s", strerror(errno));
        EXPECT(all(file, page, 'x') && all(file + page, page, 'b') && all(file + 2 * page, page, 'x'),
               "private file mapping after MADV_DONTNEED");
        EXPECT(madvise(file, page, MADV_FREE) == -1 && errno == EINVAL, "MADV_FREE of a file mapping");
        EXPECT(madvise(file, page, MADV_REMOVE) == -1 && errno == EACCES, "MADV_REMOVE of a private file mapping");
        EXPECT(all(file, page, 'x'), "contents after a refused MADV_FREE and MADV_REMOVE");
        // At an offset in the file.
        unsigned char *tail = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, (off_t)(2 * page));
        EXPECT(tail != MAP_FAILED, "mmap file at an offset: %s", strerror(errno));
        tail[0] = 'y';
        EXPECT(madvise(tail, page, MADV_DONTNEED) == 0 && all(tail, page, 'c'), "file mapping at an offset");

        // A shared file mapping keeps what it holds.
        unsigned char *shared = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        EXPECT(shared != MAP_FAILED, "mmap shared: %s", strerror(errno));
        memset(shared, 's', page);
        EXPECT(madvise(shared, 2 * page, MADV_DONTNEED) == 0, "MADV_DONTNEED shared: %s", strerror(errno));
        EXPECT(all(shared, page, 's') && all(shared + page, page, 'b'), "shared file mapping after MADV_DONTNEED");
        munmap(shared, 2 * page);
        munmap(tail, page);
        munmap(file, 3 * page);
        close(fd);
    }

    // Shared anonymous memory keeps what it holds.
    unsigned char *shared = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    EXPECT(shared != MAP_FAILED, "mmap shared anonymous: %s", strerror(errno));
    memset(shared, 5, page);
    EXPECT(madvise(shared, page, MADV_DONTNEED) == 0 && all(shared, page, 5), "shared anonymous after MADV_DONTNEED");
    EXPECT(madvise(shared, page, MADV_FREE) == -1 && errno == EINVAL, "MADV_FREE of shared memory");

    // One range across mappings of every kind next to each other: each as its kind says.
    unsigned char *mixed = mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT(mixed != MAP_FAILED, "mmap: %s", strerror(errno));
    fd = pattern_file(page, 1);
    if (mixed != MAP_FAILED && fd >= 0) {
        EXPECT(mmap(mixed, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == mixed,
               "mmap fixed anonymous: %s", strerror(errno));
        EXPECT(mmap(mixed + page, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == mixed + page,
               "mmap fixed file: %s", strerror(errno));
        EXPECT(mmap(mixed + 2 * page, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   mixed + 2 * page, "mmap fixed shared: %s", strerror(errno));
        memset(mixed, 'm', 3 * page);
        EXPECT(madvise(mixed, 3 * page, MADV_DONTNEED) == 0, "MADV_DONTNEED across mappings: %s", strerror(errno));
        EXPECT(all(mixed, page, 0) && all(mixed + page, page, 'a') && all(mixed + 2 * page, page, 'm'),
               "a range across mappings after MADV_DONTNEED");
        // A replaced file mapping is the new mapping's.
        EXPECT(mmap(mixed + page, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   mixed + page, "mmap over the file: %s", strerror(errno));
        memset(mixed + page, 'n', page);
        EXPECT(madvise(mixed + page, page, MADV_DONTNEED) == 0 && all(mixed + page, page, 0),
               "anonymous memory that replaced a file mapping");
        close(fd);
    }

    // A range across 1 GiB chunks that a chunked guest window (--debug window=chunked on Linux) gives host slots
    // that are not next to each other: a page at the start of one 4 GiB group of chunks first, then
    // the last chunk of the group before it, then one mapping across both. Where the address space
    // has no room there (a linear window, macOS's checkpoint reservation), the case is skipped.
    const unsigned long long group = 4ULL << 30, base = 0x300000000000ULL;
    unsigned char *after = mmap((void *)(base + group), page, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    unsigned char *before = mmap((void *)(base + group - (1ULL << 30)), page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (after == (void *)(base + group) && before == (void *)(base + group - (1ULL << 30))) {
        unsigned char *across = mmap((void *)(base + group - 2 * page), 4 * page, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        EXPECT(across == (void *)(base + group - 2 * page), "mmap across chunks: %s", strerror(errno));
        memset(across, 'c', 4 * page);
        EXPECT(madvise(across + page, 2 * page, MADV_DONTNEED) == 0, "MADV_DONTNEED across chunks: %s",
               strerror(errno));
        EXPECT(all(across, page, 'c') && all(across + page, 2 * page, 0) && all(across + 3 * page, page, 'c'),
               "a range across chunks after MADV_DONTNEED");
        EXPECT(mincore(across, 4 * page, vector) == 0, "mincore across chunks: %s", strerror(errno));
        munmap(across, 4 * page);
        munmap(before, page);
        printf("across chunks: done\n");
    } else {
        printf("across chunks: skipped (no room at 0x%llx)\n", base);
    }

    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}
