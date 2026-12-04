#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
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
    puts("libc and read-only root ok");
    return 0;
}
