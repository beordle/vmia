// Memory that is mapped but not written, and what a fork shares: what a WebAssembly host makes as
// late as it can (refactor/34-wasm.md, section 4.0: the chunk of zeroes, copy on write, a file's
// bytes read in place until written, mremap moving memory rather than copying it, shared anonymous
// memory), and Linux makes the same way. Each line is what happened; the native run is the oracle.

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MIB = 1 << 20 };

static int all_zero(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i]) return 0;
    return 1;
}

static unsigned char pattern(size_t i) { return (unsigned char)(i * 131 + (i >> 12)); }

static int has_pattern(const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (bytes[i] != pattern(i)) return 0;
    return 1;
}

// Runs `child` in a child process: its exit status.
static int in_child(int (*child)(void *), void *argument) {
    pid_t pid = fork();
    if (pid == 0) _exit(child(argument));
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

static int child_reads_then_writes(void *argument) {
    unsigned char *bytes = argument;
    if (!has_pattern(bytes, 4 * MIB)) return 1;
    memset(bytes + MIB, 0xee, MIB); // its own copy
    if (bytes[MIB] != 0xee || bytes[0] != pattern(0)) return 2;
    pid_t pid = fork(); // a fork of a fork: three hold the same memory
    if (pid == 0) _exit(bytes[MIB] == 0xee && bytes[2 * MIB] == pattern(2 * MIB) ? 0 : 1);
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : 3;
}

// Shared anonymous memory (MAP_SHARED | MAP_ANONYMOUS): what a child, and its child, write there.
typedef struct {
    unsigned char *bytes;
    size_t size;
} Shared;

static int child_writes_shared(void *argument) {
    Shared *shared = argument;
    unsigned char *bytes = shared->bytes;
    if (bytes[0] != 1 || bytes[shared->size - 1] != 2) return 1;
    bytes[MIB] = 3;
    bytes[shared->size - 1] = 4;
    pid_t pid = fork();
    if (pid == 0) {
        bytes[2 * MIB] = 5;
        _exit(bytes[MIB] == 3 ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : 2;
}

static int child_writes_moved(void *argument) {
    unsigned char *bytes = argument;
    if (bytes[7] != 9) return 1;
    bytes[8] = 10;
    return 0;
}

// A private mapping of a file: the file's bytes, the parent's writes, and its own writes its own.
typedef struct {
    unsigned char *mapped;
    const unsigned char *file;
    size_t size;
} FileMapping;

static int child_reads_file_mapping(void *argument) {
    FileMapping *m = argument;
    if (m->mapped[0] != (unsigned char)~m->file[0] || m->mapped[m->size / 2] != (unsigned char)~m->file[m->size / 2])
        return 1;
    for (size_t i = 1; i < m->size / 2; i += 4093)
        if (m->mapped[i] != m->file[i]) return 2;
    m->mapped[m->size / 3] ^= 0xff; // its own
    return 0;
}

static int child_writes_little(void *argument) {
    unsigned char *bytes = argument;
    bytes[5] = 1;
    return 0;
}

int main(int argc, char **argv) {
    (void)argc;
    setvbuf(stdout, NULL, _IOLBF, 0); // each line as it happens, up to where it stops
    long page = sysconf(_SC_PAGESIZE);

    // A big mapping, mostly never written: reads as zeroes, the pages written keep what they got.
    size_t big = 1024 * (size_t)MIB;
    unsigned char *wide = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (wide == MAP_FAILED) return 1;
    for (size_t at = 0; at < big; at += 128 * (size_t)MIB) wide[at + 17] = (unsigned char)(at >> 27) + 1;
    int right = 1;
    for (size_t at = 0; at < big; at += 128 * (size_t)MIB)
        right &= wide[at + 17] == (unsigned char)(at >> 27) + 1 && wide[at + 16] == 0 && wide[at + 4096] == 0;
    printf("1 GiB mapped, a byte written each 128 MiB: %s\n", right ? "as written, zeroes elsewhere" : "wrong");
    printf("a page never written reads as zeroes: %s\n", all_zero(wide + 300 * (size_t)MIB, (size_t)page) ? "yes" : "no");
    munmap(wide, big);

    // A reservation without access, a part of it made writable and used.
    unsigned char *reserve = mmap(NULL, 2048 * (size_t)MIB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserve == MAP_FAILED) return 1;
    mprotect(reserve + 512 * (size_t)MIB, 4 * MIB, PROT_READ | PROT_WRITE);
    memset(reserve + 512 * (size_t)MIB, 3, 4 * MIB);
    printf("2 GiB reserved, 4 MiB of it used: %s\n", reserve[514 * (size_t)MIB] == 3 ? "yes" : "no");
    munmap(reserve, 2048 * (size_t)MIB);

    // A fork shares; each one's writes are its own, through a fork of a fork too.
    unsigned char *shared = mmap(NULL, 4 * MIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (size_t i = 0; i < 4 * (size_t)MIB; ++i) shared[i] = pattern(i);
    printf("fork: the child sees the parent's 4 MiB and writes its own: %s\n",
           in_child(child_reads_then_writes, shared) == 0 ? "yes" : "no");
    printf("fork: the parent's bytes after the child wrote: %s\n", has_pattern(shared, 4 * MIB) ? "its own" : "changed");
    memset(shared, 0x11, (size_t)page); // the parent writes, the child gone
    printf("fork: the parent writes afterwards: %s\n", shared[0] == 0x11 && shared[page] == pattern((size_t)page) ? "ok" : "wrong");
    in_child(child_writes_little, shared);
    printf("fork: a child's one byte does not reach the parent: %s\n", shared[5] == 0x11 ? "yes" : "no");

    // Discarded memory reads as zeroes again; written again, it holds what it got.
    madvise(shared, 2 * MIB, MADV_DONTNEED);
    printf("MADV_DONTNEED: %s\n", all_zero(shared, 2 * MIB) && shared[2 * MIB] == pattern(2 * MIB) ? "zeroes, the rest kept" : "wrong");
    shared[MIB + 1] = 9;
    printf("written after: %s\n", shared[MIB + 1] == 9 && shared[MIB] == 0 ? "yes" : "no");

    // mremap that moves keeps the bytes; the new part reads as zeroes.
    unsigned char *moved = mremap(shared, 4 * MIB, 8 * MIB, MREMAP_MAYMOVE);
    printf("mremap: %s\n", moved != MAP_FAILED && moved[MIB + 1] == 9 && moved[3 * MIB] == pattern(3 * MIB) &&
                                   all_zero(moved + 4 * MIB, 4 * MIB) ? "kept, zeroes after" : "wrong");

    // A private file mapping: the file's bytes; written, the process's own, the file as it was.
    char path[] = "/tmp/lazy-XXXXXX";
    int fd = mkstemp(path);
    unsigned char block[8192];
    for (size_t i = 0; i < sizeof block; ++i) block[i] = pattern(i);
    if (fd < 0 || write(fd, block, sizeof block) != (ssize_t)sizeof block) return 1;
    unsigned char *file = mmap(NULL, 3 * (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    printf("file mapping: %s\n", file != MAP_FAILED && has_pattern(file, sizeof block) ? "the file's bytes" : "wrong");
    file[10] = 0;
    unsigned char again[16];
    if (pread(fd, again, sizeof again, 0) != (ssize_t)sizeof again) return 1;
    printf("file mapping written: the file %s\n", again[10] == pattern(10) ? "as it was" : "changed");
    pid_t pid = fork();
    if (pid == 0) _exit(file[10] == 0 && file[11] == pattern(11) ? 0 : 1);
    int status;
    waitpid(pid, &status, 0);
    printf("file mapping in a fork: %s\n", WIFEXITED(status) && !WEXITSTATUS(status) ? "the parent's" : "wrong");
    unlink(path);
    close(fd);

    // mremap: moved to an address with another place in its 64 KiB than before, its bytes kept; the
    // same memory twice (MREMAP_DONTUNMAP): the old range reads as zeroes; grown in place.
    size_t moved_size = 3 * MIB + 3 * (size_t)page;
    unsigned char *before = mmap(NULL, moved_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (size_t i = 0; i < moved_size; ++i) before[i] = pattern(i);
    unsigned char *room = mmap(NULL, 8 * MIB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *after = mremap(before, moved_size, moved_size, MREMAP_MAYMOVE | MREMAP_FIXED, room + 3 * page);
    printf("mremap to another place in a chunk: %s\n", after == room + 3 * page && has_pattern(after, moved_size) ? "kept" : "wrong");
    unsigned char *twice = mremap(after, moved_size, moved_size, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
    printf("mremap, the old range kept: %s\n", twice != MAP_FAILED && has_pattern(twice, moved_size) &&
                                                    all_zero(after, moved_size) ? "zeroes there, the bytes moved" : "wrong");
    after[5] = 6;
    printf("mremap, the old range written: %s\n", after[5] == 6 && twice[5] == pattern(5) ? "its own" : "wrong");
    munmap(room, 8 * MIB);
    munmap(twice, moved_size);

    // Shared anonymous memory: the parent's, its child's and their child's writes, the same memory;
    // moved by mremap, still shared with a child forked afterwards.
    Shared both = {.size = 3 * MIB + 5 * (size_t)page};
    both.bytes = mmap(NULL, both.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    both.bytes[0] = 1;
    both.bytes[both.size - 1] = 2;
    int writes = in_child(child_writes_shared, &both);
    printf("MAP_SHARED anonymous: the children's writes: %s\n",
           !writes && both.bytes[MIB] == 3 && both.bytes[both.size - 1] == 4 && both.bytes[2 * MIB] == 5 ? "seen" : "not seen");
    madvise(both.bytes, both.size, MADV_DONTNEED);
    printf("MAP_SHARED anonymous after MADV_DONTNEED: %s\n", both.bytes[MIB] == 3 ? "kept" : "gone");
    // To where nothing is mapped (a range unmapped first), a few pages from where it was in its 64 KiB.
    unsigned char *far = mmap(NULL, 2 * both.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(far, 2 * both.size);
    far += 3 * page;
    unsigned char *there = mremap(both.bytes, both.size, both.size, MREMAP_MAYMOVE | MREMAP_FIXED, far);
    there[7] = 9;
    printf("MAP_SHARED anonymous moved: %s\n",
           there == far && there[MIB] == 3 && !in_child(child_writes_moved, there) && there[8] == 10 ? "still shared" : "wrong");
    munmap(there, both.size);

    // A private mapping of a big file (`big` beside the program: tests/wasm/run.sh writes it): the
    // file's bytes, written its own, a fork's the parent's.
    char big_path[4096];
    const char *slash = strrchr(argv[0], '/');
    snprintf(big_path, sizeof big_path, "%.*sbig", slash ? (int)(slash - argv[0] + 1) : 0, argv[0]);
    int big_file = open(big_path, O_RDONLY);
    struct stat file_status;
    if (big_file >= 0 && !fstat(big_file, &file_status) && file_status.st_size > 4 * page) {
        size_t size = (size_t)file_status.st_size;
        unsigned char *bytes = malloc(size);
        size_t got = 0;
        while (got < size) {
            ssize_t n = pread(big_file, bytes + got, size - got, (off_t)got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        unsigned char *mapped = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, big_file, 0);
        printf("big file mapped: %s\n", mapped != MAP_FAILED && got == size && !memcmp(mapped, bytes, size) ? "the file's bytes" : "wrong");
        mapped[0] ^= 0xff;
        mapped[size / 2] ^= 0xff;
        FileMapping m = {mapped, bytes, size};
        unsigned char first;
        if (pread(big_file, &first, 1, 0) != 1) return 1;
        printf("big file mapping written: %s, the file %s\n", mapped[0] == (unsigned char)~bytes[0] ? "its own" : "wrong",
               first == bytes[0] ? "as it was" : "changed");
        printf("big file mapping in a fork: %s\n", !in_child(child_reads_file_mapping, &m) &&
                                                       mapped[size / 3] == bytes[size / 3] ? "the parent's, its writes its own" : "wrong");
        // At an offset a page into the file, read only: the same bytes.
        unsigned char *later = mmap(NULL, size - (size_t)page, PROT_READ, MAP_PRIVATE, big_file, page);
        printf("big file mapped from a page in: %s\n",
               later != MAP_FAILED && !memcmp(later, bytes + page, size - (size_t)page) ? "the file's bytes" : "wrong");
        munmap(later, size - (size_t)page);
        munmap(mapped, size);
        free(bytes);
        close(big_file);
    }

    // Read-before-write on untouched 64 KiB zero chunks (read TLB must not stay on the zero chunk
    // after COW promotion on either the written page or sibling 4 KiB pages in the same chunk).
    size_t rmw_size = 256 * 1024;
    volatile unsigned char *rmw = mmap(NULL, rmw_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (rmw == MAP_FAILED) return 1;
    int rmw_ok = 1;
    for (size_t off = 0; off < rmw_size; off += 65536) {
        unsigned char z0 = rmw[off];
        unsigned char z1 = rmw[off + 4096];
        rmw[off] = (unsigned char)((z0 & 0xf0) | 0x06);
        rmw[off] = (unsigned char)((rmw[off] & 0x0f) | 0xd0);
        rmw[off + 4096] = (unsigned char)(z1 ^ 0x5a);
        if (rmw[off] != 0xd6 || rmw[off + 4096] != 0x5a) rmw_ok = 0;
    }
    printf("read-modify-write on fresh zero chunks: %s\n", rmw_ok ? "ok" : "wrong");
    munmap((void *)rmw, rmw_size);

    return 0;
}
