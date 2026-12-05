#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int check_root(void) {
    const char message[] = "rosetta root\n";
    int fd = open("/input.txt", O_RDONLY);
    if (fd < 0) return 11;
    char *view = mmap(NULL, sizeof(message) - 1, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (view == MAP_FAILED) return 12;
    int matches = memcmp(view, message, sizeof(message) - 1) == 0;
    if (munmap(view, sizeof(message) - 1) || !matches) return 13;
    fd = open("/input.txt", O_WRONLY);
    if (fd >= 0) {
        close(fd);
        return 14;
    }
    return errno == EROFS ? 0 : 15;
}

static int check_private_file_view(void) {
    char path[] = "/tmp/rosetta-map.XXXXXX";
    int fd = mkstemp(path);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (fd < 0 || unlink(path) || ftruncate(fd, (off_t)(2 * page))) return 20;
    volatile unsigned char *shared = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile unsigned char *view = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    close(fd);
    if (shared == MAP_FAILED || view == MAP_FAILED) return 21;
    if (mprotect((void *)view, 2 * page, PROT_READ) || view[0] || view[page]) return 22;

    pid_t child = fork();
    if (child < 0) return 23;
    if (!child) {
        shared[0] = 41;
        shared[page] = 42;
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status || view[0] != 41 || view[page] != 42) return 24;
    if (mprotect((void *)view, page, PROT_READ | PROT_WRITE)) return 25;
    shared[0] = 43;
    if (view[0] != 43) return 26;
    view[0] = 71;
    shared[0] = 44;
    shared[page] = 45;
    if (view[0] != 71 || view[page] != 45 || shared[0] != 44) return 27;

    child = fork();
    if (child < 0) return 28;
    if (!child) {
        view[0] = 72;
        _exit(view[0] == 72 ? 0 : 1);
    }
    if (waitpid(child, &status, 0) != child || status || view[0] != 71 || shared[0] != 44) return 29;
    if (munmap((void *)view, 2 * page) || munmap((void *)shared, 2 * page)) return 30;
    return 0;
}

int main(void) {
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != (ssize_t)sizeof(random)) return 1;
    struct timespec clock;
    if (clock_gettime(CLOCK_MONOTONIC, &clock)) return 2;
    unsigned char *heap = malloc(200000);
    if (!heap) return 3;
    memset(heap, random[0], 200000);
    volatile const unsigned char *contents = heap;
    int valid = contents[100000] == random[0];
    free(heap);
    if (!valid || getpid() <= 0) return 4;
    int root = check_root();
    if (root) return root;
    int file_view = check_private_file_view();
    if (file_view) return file_view;
    puts("libc and read-only root ok");
    return 0;
}
