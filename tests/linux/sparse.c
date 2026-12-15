// Sparse files: a file far larger than the bytes it holds, made by ftruncate and by a write far
// past its end, in the directories the arguments name (by default /dev/shm, tmpfs in core/). Linux
// costs such a file only the pages written; the worker zeroed every byte a tmpfs file grew by, which
// for a file of a TiB is a TiB of the host's memory, and so was a snapshot's file of that size
// (tests/fuzz/regressions.py, tmpfs_file_of_terabytes). Also that what a file no longer holds
// after it shrinks reads as zero when it grows again, by ftruncate and by a write past the end.
// A file's size is not what its tmpfs object holds (core/fs/tmpfs.c, resize): bytes written in the
// middle of a sparse file read back, and a MAP_SHARED mapping made before the file grew reaches
// what it grew by.
// Where a sparse file's holes are (SEEK_DATA, SEEK_HOLE, st_blocks): tmpfs asks the host what the
// file's object holds, page by page (core/host_memory.h, host_memory_extent).
// The host kernel runs it natively, which gives the expected lines (tests/linux/run.sh compares
// them with the worker's).

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define TIB (1LL << 40)

static unsigned char buffer[65536];

// Whether [offset, offset + length) of the file reads as zero, all of it.
static const char *zeros(int fd, off_t offset, size_t length) {
    memset(buffer, 0xEE, length);
    ssize_t got = pread(fd, buffer, length, offset);
    if (got != (ssize_t)length) return "short read";
    for (size_t i = 0; i < length; ++i)
        if (buffer[i]) return "not zero";
    return "zero";
}

static long long size_of(int fd) {
    struct stat status;
    return fstat(fd, &status) ? -1 : (long long)status.st_size;
}

static void sparse(const char *directory) {
    char path[256];
    snprintf(path, sizeof(path), "%s/vmia-sparse-%d", directory, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("%s: open failed\n", directory);
        return;
    }
    unlink(path);
    printf("%s: write head %zd\n", directory, pwrite(fd, "head", 4, 0));
    printf("%s: ftruncate 1 TiB %d, size %lld\n", directory, ftruncate(fd, TIB), size_of(fd));
    printf("%s: at 512 GiB %s\n", directory, zeros(fd, TIB / 2, sizeof(buffer)));
    printf("%s: write at 2 TiB %zd, size %lld\n", directory, pwrite(fd, "tail", 4, 2 * TIB - 4), size_of(fd));
    printf("%s: at 3/2 TiB %s, the last page %s\n", directory, zeros(fd, 3 * TIB / 2, sizeof(buffer)),
           zeros(fd, 2 * TIB - 4096, 4092));
    char word[5] = {0};
    printf("%s: read %zd \"%s\"", directory, pread(fd, word, 4, 0), word);
    printf(" %zd \"%s\"\n", pread(fd, word, 4, 2 * TIB - 4), word);

    // What a shrink took reads as zero when the file grows again.
    memset(buffer, 0xAA, sizeof(buffer));
    pwrite(fd, buffer, sizeof(buffer), 0);
    printf("%s: shrink %d, grow %d: %s\n", directory, ftruncate(fd, 100), ftruncate(fd, sizeof(buffer)),
           zeros(fd, 100, sizeof(buffer) - 100));
    memset(buffer, 0xAA, sizeof(buffer));
    pwrite(fd, buffer, sizeof(buffer), 0);
    printf("%s: shrink %d, write past the end %zd: %s, size %lld\n", directory, ftruncate(fd, 50),
           pwrite(fd, "x", 1, 40000), zeros(fd, 50, 40000 - 50), size_of(fd));
    close(fd);
}

// A byte in the middle of a TiB; a shared mapping that outlived a grow.
static void middle(const char *directory) {
    char path[256];
    snprintf(path, sizeof(path), "%s/vmia-middle-%d", directory, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("%s: open failed\n", directory);
        return;
    }
    unlink(path);
    printf("%s: ftruncate 1 TiB %d: start %s", directory, ftruncate(fd, TIB), zeros(fd, 0, 4096));
    printf(", middle %s, end %s\n", zeros(fd, TIB / 2 - 2048, 4096), zeros(fd, TIB - 4096, 4096));
    char byte = 0;
    printf("%s: write in the middle %zd", directory, pwrite(fd, "m", 1, TIB / 2 + 7));
    printf(", read %zd '%c', around it %s, size %lld\n", pread(fd, &byte, 1, TIB / 2 + 7), byte,
           zeros(fd, TIB / 2 + 8, 4096), size_of(fd));
    printf("%s: shrink %d, grow %d: middle %s, size %lld\n", directory, ftruncate(fd, 4096), ftruncate(fd, TIB),
           zeros(fd, TIB / 2, 4096), size_of(fd));

    // A mapping of two pages of a one-page file reaches the second once the file grows.
    // A mapped file's object holds its size where growing an object commits memory (Windows,
    // WebAssembly), so this one is small.
    ftruncate(fd, 4096);
    unsigned char *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (page == MAP_FAILED) {
        printf("%s: mmap of two pages failed\n", directory);
    } else {
        printf("%s: grow under a mapping %d, it reads %d", directory, ftruncate(fd, 8192), page[5000]);
        page[5000] = 'g';
        printf(", pread %zd '%c'\n", pread(fd, &byte, 1, 5000), byte);
        munmap(page, 8192);
    }
    close(fd);
}

// Where the holes are: one byte a MiB before the end of a TiB, in a memfd or a file of `fd`.
// tmpfs keeps a page for it, and lseek's SEEK_DATA and SEEK_HOLE and st_blocks say so.
static void holes(const char *name, int fd) {
    off_t at = TIB - (1 << 20) + 100, page = at & ~(off_t)4095;
    printf("%s: ftruncate 1 TiB %d, write a byte %zd", name, ftruncate(fd, TIB), pwrite(fd, "h", 1, at));
    struct stat status;
    fstat(fd, &status);
    printf(", size %lld, blocks %lld\n", (long long)status.st_size, (long long)status.st_blocks);
    printf("%s: from 0 data %lld hole %lld", name, (long long)lseek(fd, 0, SEEK_DATA), (long long)lseek(fd, 0, SEEK_HOLE));
    printf("; in the page data %lld hole %lld", (long long)(lseek(fd, at, SEEK_DATA) - page),
           (long long)(lseek(fd, at, SEEK_HOLE) - page));
    printf("; after it data %lld hole %lld\n", (long long)lseek(fd, page + 4096, SEEK_DATA),
           (long long)(lseek(fd, page + 4096, SEEK_HOLE) - page));
    char byte = 0;
    printf("%s: read %zd '%c', before it %s, after it %s, the page before %s\n", name, pread(fd, &byte, 1, at), byte,
           zeros(fd, page, (size_t)(at - page)), zeros(fd, at + 1, (size_t)(page + 4096 - at - 1)),
           zeros(fd, page - 4096, 4096));
    // A read across the hole and the page gives the byte where it is.
    memset(buffer, 0xEE, sizeof(buffer));
    ssize_t got = pread(fd, buffer, sizeof(buffer), page - 32768);
    int right = got == (ssize_t)sizeof(buffer) && buffer[at - (page - 32768)] == 'h';
    buffer[at - (page - 32768)] = 0;
    for (size_t i = 0; i < sizeof(buffer); ++i) right = right && !buffer[i];
    printf("%s: across the hole %s\n", name, right ? "right" : "wrong");
    close(fd);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) sparse("/dev/shm"), middle("/dev/shm");
    for (int i = 1; i < argc; ++i) sparse(argv[i]), middle(argv[i]);
    holes("memfd", memfd_create("vmia-holes", 0));
    const char *directory = argc < 2 ? "/dev/shm" : argv[1];
    char path[256];
    snprintf(path, sizeof(path), "%s/vmia-holes-%d", directory, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    unlink(path);
    holes(directory, fd);
    return 0;
}
