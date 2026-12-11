// A native Linux 4 KiB fixture for a host whose backing mappings have larger alignment.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: ", __LINE__); perror(#expr); return 1; } } while (0)

enum { PAGE = 4096, CHILDREN = 8 };

int main(int argc, char **argv) {
    if (argc == 2) return (uintptr_t)&argc == strtoull(argv[1], NULL, 16);
    CHECK(sysconf(_SC_PAGESIZE) == PAGE);
    volatile unsigned char *pages =
        mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED);
    pages[0] = 0x11;
    pages[PAGE] = 0x22;
    pages[2 * PAGE] = 0x33;
    pages[3 * PAGE] = 0x44;

    CHECK(!mprotect((void *)(pages + PAGE), PAGE, PROT_READ));
    pages[0] = 0x51;
    pages[2 * PAGE] = 0x53;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pages[PAGE] = 0x99;
        _exit(2);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    CHECK(pages[0] == 0x51 && pages[PAGE] == 0x22 && pages[2 * PAGE] == 0x53);

    CHECK(!munmap((void *)(pages + 2 * PAGE), PAGE));
    void *middle = mmap((void *)(pages + 2 * PAGE), PAGE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(middle == pages + 2 * PAGE);
    CHECK(pages[2 * PAGE] == 0 && pages[PAGE] == 0x22 && pages[3 * PAGE] == 0x44);
    pages[3 * PAGE] = 0x77;
    CHECK(!madvise((void *)(pages + 3 * PAGE), PAGE, MADV_DONTNEED));
    CHECK(!pages[3 * PAGE] && pages[PAGE] == 0x22);
    CHECK(!munmap((void *)pages, 4 * PAGE));

    int fd = memfd_create("subpage", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, 4 * PAGE));
    volatile unsigned char *first = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, PAGE);
    volatile unsigned char *alias = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(first != MAP_FAILED && alias != MAP_FAILED && !close(fd));
    first[7] = 0x90;
    CHECK(alias[PAGE + 7] == 0x90);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        alias[PAGE + 7] = 0xcd;
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(first[7] == 0xcd);

    int pipefd[2];
    pid_t children[CHILDREN];
    CHECK(!pipe(pipefd));
    for (unsigned i = 0; i < CHILDREN; ++i) {
        children[i] = fork();
        CHECK(children[i] >= 0);
        if (!children[i]) {
            close(pipefd[1]);
            char byte;
            _exit(read(pipefd[0], &byte, 1) != 1);
        }
    }
    CHECK(write(pipefd[1], "continue", CHILDREN) == CHILDREN);
    CHECK(!close(pipefd[1]) && !close(pipefd[0]));
    for (unsigned i = 0; i < CHILDREN; ++i)
        CHECK(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) && !WEXITSTATUS(status));

    char address[32];
    snprintf(address, sizeof(address), "%llx", (unsigned long long)(uintptr_t)&argc);
    puts("4 KiB pages: permissions, replacement, discard, shared aliases, and concurrent processes passed");
    CHECK(!fflush(stdout));
    execl(argv[0], argv[0], address, (char *)NULL);
    perror("exec");
    return 1;
}
