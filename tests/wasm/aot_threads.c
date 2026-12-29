// aot_threads: threads on every worker run the same functions, which are translated and put in place
// meanwhile (aot_retire.mjs): each reads constants by their place in the program, calls through a table
// and returns into code another may have made. The program's file is mapped twice more, as a library is
// in each process where there is room: one translation runs at three places at once. Prints one sum,
// the same on any CPU.
#define _GNU_SOURCE
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

enum { THREADS = 6, PLACES = 3, ROUNDS = 6000, FUNCTIONS = 32 };

static const uint32_t words[FUNCTIONS][16] = {
#define ROW(n) {0x9e3779b9u * (n), (n), ~(n), 77 * (n), 5 + (n), (n) << 9, 3, (n) * (n), 8, 1 + (n), 2, 0x55555555u, (n) ^ 91, 4, (n), 6}
#define FOUR(n) ROW((n) + 1), ROW((n) + 2), ROW((n) + 3), ROW((n) + 4)
    FOUR(0u), FOUR(4u), FOUR(8u), FOUR(12u), FOUR(16u), FOUR(20u), FOUR(24u), FOUR(28u)};

typedef uint32_t Step(uint32_t);
#define STEP(n) \
    __attribute__((noinline)) static uint32_t step##n(uint32_t x) { \
        for (int i = 0; i < 24; ++i) { \
            x = (x << (n % 13 + 3) | x >> (29 - n % 13)) + words[n][(x + (uint32_t)i) & 15]; \
            if (x & 1u << (n % 31)) x ^= words[(n + i) % FUNCTIONS][n % 16]; \
        } \
        return x; \
    }
#define EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
EACH(STEP)

typedef struct {
    uint32_t x;
    const void *words; // where the words of the thread's copy of the program are
} Work;

__attribute__((noinline)) static const void *here(void) {
    __asm__ volatile("");
    return words;
}

static void *run(void *arg) {
    Work *work = arg;
    // From where this copy of the program is, not where the first is: no table of the file's has that.
    Step *volatile steps[FUNCTIONS];
#define NAME(n) steps[n] = step##n;
    EACH(NAME)
    const void *(*volatile where)(void) = here;
    uint32_t x = work->x;
    for (int r = 0; r < ROUNDS; ++r) {
        for (int f = 0; f <= r * FUNCTIONS / ROUNDS; ++f) x = steps[f](x); // a new one now and then
        if (where() != work->words) return work; // it ran as another copy does
    }
    work->x = x;
    return NULL;
}

extern const char __ehdr_start[];

// The parts of the program's file that are not written, `distance` further on than the program has them.
static int map_again(uintptr_t distance) {
    int fd = open("/proc/self/exe", O_RDONLY);
    const Elf64_Phdr *ph = (const Elf64_Phdr *)getauxval(AT_PHDR);
    int failed = fd < 0;
    for (unsigned long i = 0; !failed && i < getauxval(AT_PHNUM); ++i) {
        if (ph[i].p_type != PT_LOAD || ph[i].p_flags & PF_W) continue;
        uintptr_t skew = ph[i].p_vaddr & 4095, at = (uintptr_t)__ehdr_start + ph[i].p_vaddr - skew + distance;
        int prot = PROT_READ | (ph[i].p_flags & PF_X ? PROT_EXEC : 0);
        failed = mmap((void *)at, ph[i].p_filesz + skew, prot, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd,
                      (off_t)(ph[i].p_offset - skew)) != (void *)at;
    }
    if (fd >= 0) close(fd);
    return failed;
}

int main(void) {
    uint32_t sum = 0;
    enum { DISTANCE = 0x1230000 };
    for (int i = 1; i < PLACES; ++i)
        if (map_again((uintptr_t)i * DISTANCE)) return 3;
    for (int again = 0; again < 4; ++again) {
        pthread_t threads[THREADS];
        Work work[THREADS];
        for (uintptr_t i = 0; i < THREADS; ++i)
            {
            const uintptr_t distance = i % PLACES * DISTANCE;
            work[i] = (Work){(uint32_t)(i * 1000) + (uint32_t)again, (const char *)words + distance};
            void *(*there)(void *) = (void *(*)(void *))((uintptr_t)run + distance);
            if (pthread_create(&threads[i], NULL, there, &work[i])) return 1;
        }
        for (int i = 0; i < THREADS; ++i) {
            void *lost;
            if (pthread_join(threads[i], &lost)) return 2;
            if (lost) return printf("thread %d ran code of another place\n", i), 4;
            sum = sum * 31 + work[i].x;
        }
    }
    printf("sum %08x\n", sum);
    return 0;
}
