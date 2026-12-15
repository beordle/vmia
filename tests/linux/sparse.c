// Sparse files: a file far larger than the bytes it holds, made by ftruncate and by a write far
// past its end, in the directories the arguments name (by default /dev/shm, tmpfs in core/). Linux
// costs such a file only the pages written; the worker zeroed every byte a tmpfs file grew by, which
// for a file of a TiB is a TiB of the host's memory, and so was a snapshot's file of that size
// (tests/fuzz/regressions.py, tmpfs_file_of_terabytes). Also that what a file no longer holds
// after it shrinks reads as zero when it grows again, by ftruncate and by a write past the end.
// A file's size is not what its tmpfs object holds (core/fs/tmpfs.c, resize): bytes written in the
// middle of a sparse file read back, and a MAP_SHARED mapping made before the file grew reaches
// what it grew by.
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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) sparse("/dev/shm"), middle("/dev/shm");
    for (int i = 1; i < argc; ++i) sparse(argv[i]), middle(argv[i]);
    return 0;
}
