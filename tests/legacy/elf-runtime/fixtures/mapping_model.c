#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static void require(int success, const char *check) {
    if (success) return;
    fprintf(stderr, "mapping model: %s\n", check);
    exit(1);
}

static unsigned long long check_mapping(const volatile void *address, const char *expected, size_t offset) {
    int fd = open("/proc/self/maps", O_RDONLY);
    require(fd >= 0, "open maps");
    char maps[32768];
    size_t used = 0;
    while (used < sizeof(maps) - 1) {
        ssize_t bytes = read(fd, maps + used, sizeof(maps) - used - 1);
        require(bytes >= 0, "read maps");
        if (!bytes) break;
        used += (size_t)bytes;
    }
    require(close(fd) == 0, "close maps");
    maps[used] = 0;
    for (char *line = maps; line && *line;) {
        unsigned long long start, end, found_offset, inode;
        char permissions[5];
        if (sscanf(line, "%llx-%llx %4s %llx %*s %llu", &start, &end, permissions, &found_offset, &inode) == 5 &&
            (uintptr_t)address >= start && (uintptr_t)address < end) {
            require(!strcmp(permissions, expected), "mapping permissions or sharing");
            require((offset ? found_offset + ((uintptr_t)address - start) : found_offset) == offset,
                    "mapping offset after split");
            return inode;
        }
        line = strchr(line, '\n');
        if (line) ++line;
    }
    require(0, "mapping present");
    return 0;
}

int main(void) {
    size_t page = (size_t)getpagesize();
    unsigned char *anon = mmap(NULL, 5 * page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(anon != MAP_FAILED, "map five anonymous pages");
    anon[0] = 'L';
    anon[page] = 'M';
    anon[2 * page] = 'R';
    anon[3 * page] = 'X';
    anon[4 * page] = 'Y';
    require(syscall(SYS_mprotect, anon, 0, 0x100000) == 0, "zero-length protection change is a no-op");
    errno = 0;
    require(syscall(SYS_mprotect, anon, page, 0x100000) == -1 && errno == EINVAL, "reject unknown protection bits");
    errno = 0;
    require(syscall(SYS_mprotect, anon + 1, page, PROT_READ) == -1 && errno == EINVAL,
            "reject unaligned protection address");
    errno = 0;
    require(munmap(anon, 0) == -1 && errno == EINVAL, "reject empty unmap");
    require(anon[0] == 'L' && anon[page] == 'M', "failed range changes preserve data");
    require(mprotect(anon + page, page, PROT_READ) == 0, "protect middle anonymous page");
    check_mapping(anon, "rw-p", 0);
    check_mapping(anon + page, "r--p", 0);
    check_mapping(anon + 2 * page, "rw-p", 0);
    require(mmap(anon + page, page, PROT_READ | PROT_WRITE,
                 MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == anon + page,
            "replace protected page at its exact address");
    require(anon[0] == 'L' && anon[page] == 0 && anon[2 * page] == 'R', "replacement bytes");
    anon[page] = 'N';
    require(anon[page] == 'N', "replacement is writable");
    check_mapping(anon + page, "rw-p", 0);
    require(mmap(anon + 3 * page, page, PROT_READ,
                 MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == anon + 3 * page,
            "replace the middle of an unsplit mapping");
    check_mapping(anon + 2 * page, "rw-p", 0);
    check_mapping(anon + 3 * page, "r--p", 0);
    check_mapping(anon + 4 * page, "rw-p", 0);
    require(anon[2 * page] == 'R' && anon[3 * page] == 0 && anon[4 * page] == 'Y',
            "replacement preserves both fragments");
    require(munmap(anon, 5 * page) == 0, "unmap anonymous pages");

    int fd = memfd_create("mapping-model", MFD_ALLOW_SEALING);
    require(fd >= 0 && ftruncate(fd, (off_t)(4 * page)) == 0, "create shared backing");
    volatile unsigned char *shared = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)page);
    volatile unsigned char *alias = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(2 * page));
    require(shared != MAP_FAILED && alias != MAP_FAILED && shared + page != alias, "map two aliases");
    require(close(fd) == 0, "close mapped file");
    shared[page] = 'A';
    require(alias[0] == 'A', "initial alias write");
    require(mprotect((void *)(shared + page), page, PROT_READ) == 0, "protect middle shared page");
    unsigned long long backing = check_mapping(shared, "rw-s", page);
    require(backing && check_mapping(shared + page, "r--s", 2 * page) == backing &&
            check_mapping(shared + 2 * page, "rw-s", 3 * page) == backing &&
            check_mapping(alias, "rw-s", 2 * page) == backing, "same backing across fragments and aliases");
    alias[0] = 'B';
    require(shared[page] == 'B', "read-only view still sees alias writes");
    require(mprotect((void *)(shared + page), page, PROT_READ | PROT_WRITE) == 0, "restore shared write permission");
    shared[page] = 'C';
    require(alias[0] == 'C', "shared write after restoring protection");
    require(munmap((void *)shared, 3 * page) == 0, "unmap first view");
    require(alias[0] == 'C' && munmap((void *)alias, page) == 0, "alias survives unmapping its peer");
    puts("mapping model: split, fixed replacement and shared aliases passed");
    return 0;
}
