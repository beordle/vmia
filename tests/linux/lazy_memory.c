// Memory that is mapped but not written, and what a fork shares: what a WebAssembly host makes as
// late as it can (refactor/34-wasm.md, section 4.0: the chunk of zeroes, copy on write), and Linux
// makes the same way. Each line is what happened; the native run is the oracle.

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

static int child_writes_little(void *argument) {
    unsigned char *bytes = argument;
    bytes[5] = 1;
    return 0;
}

int main(void) {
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
    pread(fd, again, sizeof again, 0);
    printf("file mapping written: the file %s\n", again[10] == pattern(10) ? "as it was" : "changed");
    pid_t pid = fork();
    if (pid == 0) _exit(file[10] == 0 && file[11] == pattern(11) ? 0 : 1);
    int status;
    waitpid(pid, &status, 0);
    printf("file mapping in a fork: %s\n", WIFEXITED(status) && !WEXITSTATUS(status) ? "the parent's" : "wrong");
    unlink(path);
    close(fd);
    return 0;
}
