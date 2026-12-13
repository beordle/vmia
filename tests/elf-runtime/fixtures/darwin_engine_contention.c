// Exercise concurrent Shadow entries while a writer changes data protection.
// The timeout belongs to darwin_concurrent.py, not to the speed of this host.
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { READERS = 4, ROUNDS = 256, BATCHES = 10 };
static atomic_uint ready, done;
static volatile unsigned char *page;
static int fd;

static void *reader(void *unused) {
    (void)unused;
    struct stat st;
    if (fstat(fd, &st)) _exit(2);
    atomic_fetch_add(&ready, 1);
    do {
        // Cross the guest boundary repeatedly. Read access stays valid even
        // when the writer takes away write access.
        if (page[0] != 42 || fstat(fd, &st) || !S_ISREG(st.st_mode)) _exit(3);
    } while (!atomic_load(&done));
    return NULL;
}

static int compare_time(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    int bench = argc == 2 && !strcmp(argv[1], "--bench");
    if (argc != 1 && !bench) return 1;
    size_t size = (size_t)getpagesize();
    void *area = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (area == MAP_FAILED) return 1;
    page = area;
    page[0] = 42;
    fd = open(argv[0], O_RDONLY);
    if (fd < 0) return 1;
    pthread_t threads[READERS];
    for (int i = 0; i < READERS; ++i)
        if (pthread_create(&threads[i], NULL, reader, NULL)) return 1;
    while (atomic_load(&ready) != READERS) usleep(100);

    uint64_t elapsed[BATCHES], times[BATCHES][ROUNDS];
    // The correctness check times one batch as a whole. The
    // benchmark adds a warmup and timestamps each call, sorting after join.
    for (int batch = bench ? -1 : 0; batch < (bench ? BATCHES : 1); ++batch) {
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        for (int i = 0; i < ROUNDS; ++i) {
            int prot = i & 1 ? PROT_READ | PROT_WRITE : PROT_READ;
            uint64_t before = bench ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
            if (mprotect(area, size, prot) || page[0] != 42) return 4;
            if (bench && batch >= 0) times[batch][i] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - before;
        }
        if (batch >= 0) elapsed[batch] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    }
    atomic_store(&done, 1);
    for (int i = 0; i < READERS; ++i)
        if (pthread_join(threads[i], NULL)) return 5;
    page[0] = 43;
    if (page[0] != 43 || munmap(area, size) || close(fd)) return 6;
    if (!bench) {
        printf("%llu\n", (unsigned long long)elapsed[0]);
        return 0;
    }
    printf("mprotect.mean");
    for (int i = 0; i < BATCHES; ++i) printf(" %.3f", (double)elapsed[i] / ROUNDS);
    printf("\nmprotect.p99");
    for (int i = 0; i < BATCHES; ++i) {
        qsort(times[i], ROUNDS, sizeof(uint64_t), compare_time);
        printf(" %llu", (unsigned long long)times[i][(99 * ROUNDS - 1) / 100]);
    }
    printf("\n");
    return 0;
}
