// Threads of a native wasm32 program that work on files beside each other while its memory grows
// (tests/wasm/native_wasm_thread_files.mjs): thread_files THREADS ROUNDS; or, with "through", that read
// and write ROUNDS buffers of 64 KiB each, no two in the same place; then "held", beside a thread asleep.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static int rounds;

#define CHECK(what)                                                                                   \
    do {                                                                                              \
        if (!(what)) {                                                                                \
            fprintf(stderr, "thread %d, round %d: %s (%s)\n", me, round, #what, strerror(errno));     \
            exit(1);                                                                                  \
        }                                                                                             \
    } while (0)

static void *work(void *argument) {
    int me = (int)(size_t)argument, round = -1;
    char dir[64], one[96], two[96], text[64], back[64];
    snprintf(dir, sizeof(dir), "/tmp/thread-%d", me);
    CHECK(mkdir(dir, 0755) == 0);
    for (round = 0; round < rounds; ++round) {
        // New memory each round: the kernel sees these pages for the first time in the calls below.
        size_t size = 200000 + 4096 * (size_t)(me * 7 + round % 5);
        char *data = malloc(size), *copy = calloc(1, size);
        CHECK(data && copy);
        memset(data, 'a' + (me + round) % 26, size);
        snprintf(one, sizeof(one), "%s/one-%d", dir, round);
        snprintf(two, sizeof(two), "%s/two-%d", dir, round);
        int fd = open(one, O_CREAT | O_EXCL | O_RDWR, 0644);
        CHECK(fd >= 0);
        CHECK(write(fd, data, size) == (ssize_t)size);
        struct iovec parts[2] = {{copy, 1000}, {copy + 1000, size - 1000}};
        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        CHECK(readv(fd, parts, 2) == (ssize_t)size);
        CHECK(!memcmp(data, copy, size));
        CHECK(close(fd) == 0);
        CHECK(rename(one, two) == 0);
        struct stat status;
        CHECK(stat(two, &status) == 0 && status.st_size == (off_t)size);
        CHECK(stat(one, &status) == -1 && errno == ENOENT);
        CHECK(symlink(two, one) == 0);
        int length = (int)readlink(one, back, sizeof(back));
        CHECK(length == (int)strlen(two) && !memcmp(back, two, (size_t)length));
        CHECK(unlink(one) == 0);
        DIR *listing = opendir(dir);
        CHECK(listing);
        int names = 0;
        for (struct dirent *entry; (entry = readdir(listing));) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            snprintf(text, sizeof(text), "two-%d", round);
            CHECK(!strcmp(entry->d_name, text));
            ++names;
        }
        CHECK(names == 1);
        CHECK(closedir(listing) == 0);
        CHECK(unlink(two) == 0);
        free(copy);
        if (round % 8) free(data);
    }
    CHECK(rmdir(dir) == 0);
    return NULL;
}

static void *through(void *argument) {
    int me = (int)(size_t)argument, round = -1;
    enum { SIZE = 65536 };
    char name[64];
    snprintf(name, sizeof(name), "/tmp/through-%d", me);
    unsigned char *all = malloc((size_t)rounds * SIZE);
    int in = open(name, O_CREAT | O_EXCL | O_RDWR, 0644), out = open("/dev/null", O_WRONLY);
    CHECK(all && in >= 0 && out >= 0);
    for (round = 0; round < rounds; ++round) {
        unsigned char *data = all + (size_t)round * SIZE, value = (unsigned char)(1 + (me * 31 + round) % 255);
        CHECK(pwrite(in, &value, 1, round % SIZE) == 1);
        CHECK(ftruncate(in, SIZE) == 0);
        CHECK(pread(in, data, SIZE, 0) == SIZE);
        CHECK(data[round % SIZE] == value);
        CHECK(write(out, data, SIZE) == SIZE);
    }
    for (round = 0; round < rounds; ++round)
        CHECK(all[(size_t)round * SIZE + (size_t)(round % SIZE)] == (unsigned char)(1 + (me * 31 + round) % 255));
    free(all);
    return NULL;
}

static void *asleep(void *argument) {
    char byte = 0;
    return read(*(int *)argument, &byte, 1) == 1 && byte == 'x' ? argument : NULL;
}

int main(int argc, char **argv) {
    void *(*job)(void *) = argc > 3 && !strcmp(argv[3], "through") ? through : work;
    int threads = argc > 2 ? atoi(argv[1]) : 0;
    if (threads < 1 || threads > 16) return 2;
    rounds = atoi(argv[2]);
    // "held": one more thread is asleep in the kernel, in a call that ends only after all the others.
    int held = argc > 4 && !strcmp(argv[4], "held"), ends[2];
    pthread_t thread[16], sleeper;
    if (held && (pipe(ends) || pthread_create(&sleeper, NULL, asleep, &ends[0]))) return 1;
    for (int i = 1; i < threads; ++i)
        if (pthread_create(&thread[i], NULL, job, (void *)(size_t)i)) return 1;
    job(NULL);
    for (int i = 1; i < threads; ++i) pthread_join(thread[i], NULL);
    if (held) {
        void *right = NULL;
        if (write(ends[1], "x", 1) != 1 || pthread_join(sleeper, &right) || !right) return 1;
    }
    puts("files right");
    return 0;
}
