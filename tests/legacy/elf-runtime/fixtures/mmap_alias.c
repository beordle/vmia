#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    char name[] = "elf-mmap-alias.XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) { perror("mkstemp"); return 2; }
    if (unlink(name) || ftruncate(fd, 4096)) { perror("prepare file"); return 2; }
    volatile unsigned char *first = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile unsigned char *second = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile unsigned char *private = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (first == MAP_FAILED || second == MAP_FAILED || private == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    if (close(fd)) { perror("close"); return 1; }
    private[17] = 99;
    first[17] = 41;
    if (second[17] != 41) {
        fputs("shared write was not visible through another mapping\n", stderr);
        return 1;
    }
    second[17] = 42;
    if (first[17] != 42 || private[17] != 99) {
        fputs("private copy and shared aliases did not stay independent\n", stderr);
        return 1;
    }
    if (munmap((void *)first, 4096) || munmap((void *)second, 4096) || munmap((void *)private, 4096)) {
        perror("munmap");
        return 1;
    }
    puts("mmap: shared=42 private=99");
    return 0;
}
