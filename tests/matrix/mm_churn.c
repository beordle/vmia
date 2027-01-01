// Threads that map, write, protect and unmap memory while another computes (vmia-mt.wasm: the
// process's threads on several workers, refactor/34-wasm.md section 4.0.1). Each one only uses what
// it mapped itself, so on Linux every access succeeds: the output is "MM_CHURN_OK THREADS", status 0.
// With PROTECT 2 the threads read one page of a mapping of 256 whose every other page is read-only
// (so the process has some hundreds of regions), while the main thread turns another page of it
// read-only and back 20000 times (90-known-defects.md: the false SIGSEGV of such readers). With
// PROTECT 3 the threads map, write, protect and unmap until the main thread has forked FORKS
// children, each of which writes memory it allocates and exits, and waited for each: their stacks
// are memory each fork gives the child while they write it (34-wasm.md 4.0.1: a call's return
// address the parent lost). With PROTECT 4 memory changes hands: the main thread gives it back
// (madvise) and hands it over by a flag, and a thread, which makes no system call, must find zeroes
// there and the main thread later what the thread wrote. With PROTECT 5 it changes hands within one loop: the main thread gives back
// and writes the slots of a ring one after another, each only once its reader has read it, and says
// how far it got; the reader polls that, and reads the next slot, in a loop without a call (whose
// translated code keeps what it knows of the ring from round to round, refactor/39-aot.md 10.24).
// With PROTECT 6 the threads read a page over and over that nobody has written since it was given
// back, and a flag before it each time; the main thread writes the page, for the first time, and then
// the flag: who saw the flag must see what was written.
// With PROTECT 7 the threads copy a buffer again and again, right after a fork, while the main thread
// writes a byte of each 64 KiB of it (what was there) and the child, right behind it, writes other
// bytes over all of its own: no copy may have a byte of the child's.
//
//   mm_churn [THREADS [PROTECT]]   (default 3 1; PROTECT 0: no mprotect; 2: readers and a flipper;
//                                   3: churn beside forks; 4: handed over; 5: a ring handed over;
//                                   6: a first write beside readers; 7: beside a fork's child)
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAX_THREADS = 16, ROUNDS = 20000, SIZE = 65536, FORKS = 600 };

static int protect = 1;
static volatile int stop;
static char before_mapped;
static volatile char *volatile shared_page = &before_mapped;

static void *reader(void *arg) {
    (void)arg;
    unsigned long sum = 0;
    while (!stop) sum += (unsigned char)shared_page[0];
    return (void *)sum;
}

static int flip(void) {
    char *m = mmap(NULL, 256 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return 3;
    for (int i = 0; i < 256; i += 2)
        if (mprotect(m + i * 4096, 4096, PROT_READ)) return 4;
    shared_page = m + 101 * 4096;
    for (int i = 0; i < ROUNDS; ++i)
        if (mprotect(m + 129 * 4096, 4096, PROT_READ) || mprotect(m + 129 * 4096, 4096, PROT_READ | PROT_WRITE)) return 4;
    return 0;
}

// `size` bytes of chunks of their own, with nothing mapped on either side.
static char *apart_from_all(size_t size) {
    enum { AROUND = 4 * SIZE };
    char *m = mmap(NULL, 2 * AROUND + size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) return NULL;
    m = (char *)(((unsigned long)m + AROUND + SIZE - 1) & ~(SIZE - 1ul));
    return mprotect(m, size, PROT_READ | PROT_WRITE) ? NULL : m;
}

static struct { volatile char *memory; int turn, wrong; } hand[MAX_THREADS];
static volatile unsigned long elsewhere[MAX_THREADS][512];

// Whether both places are zero, and writes there: no loop, whose code looks at memory in its own way.
__attribute__((noinline)) static int take(volatile char *m, char mark) {
    int clean = !m[8] && !m[SIZE / 2 + 5000];
    m[8] = mark, m[SIZE / 2 + 5000] = mark;
    return clean;
}
__attribute__((noinline)) static int left(volatile char *m, char mark) { return m[8] == mark && m[SIZE / 2 + 5000] == mark; }

static void *handed(void *arg) {
    int me = (int)(long)arg;
    for (int i = 1; i <= ROUNDS; ++i) {
        for (unsigned long k = 0; __atomic_load_n(&hand[me].turn, __ATOMIC_ACQUIRE) != 2 * i - 1; ++k) ++elsewhere[me][k % 512];
        if (!take(hand[me].memory, (char)(i | 1))) hand[me].wrong = i;
        for (int k = 0; k < 60; ++k) // so that translated code knows where the memory is now
            if (!left(hand[me].memory, (char)(i | 1))) hand[me].wrong = i;
        __atomic_store_n(&hand[me].turn, 2 * i, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int hand_over(int threads) {
    pthread_t t[MAX_THREADS];
    for (int i = 0; i < threads; ++i) {
        if (!(hand[i].memory = apart_from_all(SIZE))) return 3;
        if (pthread_create(&t[i], NULL, handed, (void *)(long)i)) return 7;
    }
    int status = 0;
    for (int i = 1; i <= ROUNDS; ++i)
        for (int k = 0; k < threads; ++k) {
            while (__atomic_load_n(&hand[k].turn, __ATOMIC_ACQUIRE) != 2 * i - 2) ;
            if (i > 1 && !left(hand[k].memory, (char)((i - 1) | 1))) status = 11;
            if (madvise((void *)hand[k].memory, SIZE, MADV_DONTNEED)) status = 12;
            __atomic_store_n(&hand[k].turn, 2 * i - 1, __ATOMIC_RELEASE);
        }
    for (int i = 0; i < threads; ++i) {
        pthread_join(t[i], NULL);
        if (hand[i].wrong) {
            fprintf(stderr, "thread %d found old bytes in round %d\n", i, hand[i].wrong);
            status = 13;
        }
    }
    return status;
}

enum { SLOTS = 4, SLOT = SIZE, WORDS = SLOT / 8 }; // a slot is a chunk, given back as a whole
static struct { unsigned long *ring; unsigned long written, read, wrong; char pad[4096]; } rings[MAX_THREADS];

// Reads slot after slot as they are written: the word the slot's number says must be that number.
__attribute__((noinline)) static unsigned long walk(const unsigned long *ring, unsigned long *written, unsigned long *read) {
    unsigned long wrong = 0;
    for (unsigned long next = 1; next <= ROUNDS;) {
        if (__atomic_load_n(written, __ATOMIC_ACQUIRE) < next) continue;
        if (__atomic_load_n(&ring[next % SLOTS * WORDS + next % WORDS], __ATOMIC_RELAXED) != next) wrong = next;
        __atomic_store_n(read, next, __ATOMIC_RELEASE);
        ++next;
    }
    return wrong;
}

static void *ring_reader(void *arg) {
    int me = (int)(long)arg;
    rings[me].wrong = walk(rings[me].ring, &rings[me].written, &rings[me].read);
    return NULL;
}

static int ring_over(int threads) {
    pthread_t t[MAX_THREADS];
    for (int i = 0; i < threads; ++i) {
        if (!(rings[i].ring = (unsigned long *)apart_from_all(SLOTS * SLOT))) return 3;
        if (pthread_create(&t[i], NULL, ring_reader, (void *)(long)i)) return 7;
    }
    // Given back after the slot and written after it: it takes the slot's memory, and the slot its.
    unsigned long *spare = (unsigned long *)apart_from_all(SLOT);
    if (!spare) return 3;
    int status = 0;
    for (unsigned long i = 1; i <= ROUNDS; ++i)
        for (int k = 0; k < threads; ++k) {
            while (i - __atomic_load_n(&rings[k].read, __ATOMIC_ACQUIRE) >= SLOTS) ; // its slot is not read yet
            unsigned long *slot = &rings[k].ring[i % SLOTS * WORDS];
            if (madvise(slot, SLOT, MADV_DONTNEED) || madvise(spare, SLOT, MADV_DONTNEED)) return 12;
            __atomic_store_n(&slot[i % WORDS], i, __ATOMIC_RELAXED);
            *(volatile unsigned long *)&spare[i % WORDS] = 0;
            __atomic_store_n(&rings[k].written, i, __ATOMIC_RELEASE);
        }
    for (int i = 0; i < threads; ++i) {
        pthread_join(t[i], NULL);
        if (rings[i].wrong) {
            fprintf(stderr, "thread %d read an old slot in round %lu\n", i, rings[i].wrong);
            status = 13;
        }
    }
    return status;
}

enum { FIRSTS = 5000 };
static struct { volatile char *page; int turn; char pad[4096]; int seen[MAX_THREADS], wrong[MAX_THREADS]; } first;

static void *first_reader(void *arg) {
    int me = (int)(long)arg;
    for (int i = 1; i <= FIRSTS; ++i) {
        while (__atomic_load_n(&first.turn, __ATOMIC_ACQUIRE) < 2 * i - 1) ;
        int turn, wrong = 0;
        do { // one path, whether the flag is seen or not
            turn = __atomic_load_n(&first.turn, __ATOMIC_ACQUIRE);
            wrong |= (turn == 2 * i) & (first.page[100] != 7);
        } while (turn != 2 * i);
        if (wrong) first.wrong[me] = i;
        __atomic_store_n(&first.seen[me], i, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int write_first(int threads) {
    pthread_t t[MAX_THREADS];
    if (!(first.page = apart_from_all(SIZE))) return 3;
    for (int i = 0; i < threads; ++i)
        if (pthread_create(&t[i], NULL, first_reader, (void *)(long)i)) return 7;
    int status = 0;
    for (int i = 1; i <= FIRSTS; ++i) {
        if (madvise((void *)first.page, SIZE, MADV_DONTNEED)) return 12;
        __atomic_store_n(&first.turn, 2 * i - 1, __ATOMIC_RELEASE);
        for (volatile int wait = 0; wait < 500; ++wait) ; // so that they read it
        first.page[100] = 7;
        __atomic_store_n(&first.turn, 2 * i, __ATOMIC_RELEASE);
        for (int k = 0; k < threads; ++k)
            while (__atomic_load_n(&first.seen[k], __ATOMIC_ACQUIRE) != i) ;
    }
    for (int i = 0; i < threads; ++i) {
        pthread_join(t[i], NULL);
        if (first.wrong[i]) {
            fprintf(stderr, "thread %d missed the first write of round %d\n", i, first.wrong[i]);
            status = 13;
        }
    }
    return status;
}

enum { FORK_ROUNDS = 100, PIECES = 64 };
static struct { char *bytes; int *written, round, done; } forked;
struct copier { pthread_t thread; char *copy; int file, wrong; }; // `file`: by way of it, in calls; or -1

static void *copy_forked(void *arg) {
    struct copier *me = arg;
    for (int i = 1; i <= FORK_ROUNDS; ++i) {
        while (__atomic_load_n(&forked.round, __ATOMIC_ACQUIRE) < i) sched_yield();
        for (int written = 0; written < PIECES;) { // until one that began after the last piece was written
            written = __atomic_load_n(forked.written, __ATOMIC_ACQUIRE);
            if (me->file < 0) memcpy(me->copy, forked.bytes, PIECES * SIZE);
            else if (pwrite(me->file, forked.bytes, PIECES * SIZE, 0) != PIECES * SIZE ||
                     pread(me->file, me->copy, PIECES * SIZE, 0) != PIECES * SIZE) exit(15);
            for (int k = 0; k < PIECES * SIZE; k += 64)
                if (me->copy[k] != 'p') me->wrong = i;
        }
        __atomic_fetch_add(&forked.done, 1, __ATOMIC_ACQ_REL);
    }
    return NULL;
}

static int write_beside_child(int threads) {
    static struct copier copiers[MAX_THREADS];
    int *written = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); // pieces
    if (written == MAP_FAILED || !(forked.bytes = apart_from_all(PIECES * SIZE))) return 3;
    forked.written = written;
    for (int i = 0; i < threads; ++i)
        if ((copiers[i].file = i % 2 ? -1 : memfd_create("copy", 0)) < 0 && !(i % 2)) return 15;
    for (int i = 0; i < threads; ++i)
        if (!(copiers[i].copy = apart_from_all(PIECES * SIZE)) ||
            pthread_create(&copiers[i].thread, NULL, copy_forked, &copiers[i])) return 7;
    int status = 0;
    for (int i = 1; i <= FORK_ROUNDS; ++i) {
        memset(forked.bytes, 'p', PIECES * SIZE); // the process's own
        __atomic_store_n(written, 0, __ATOMIC_RELEASE);
        pid_t child = fork();
        if (child < 0) return 9;
        if (!child) {
            for (int k = 0; k < PIECES; ++k) {
                while (__atomic_load_n(written, __ATOMIC_ACQUIRE) <= k) ;
                memset(forked.bytes + k * SIZE, 'c', SIZE);
            }
            _exit(0);
        }
        __atomic_store_n(&forked.round, i, __ATOMIC_RELEASE);
        for (int k = 0; k < PIECES; ++k) {
            ((volatile char *)forked.bytes)[k * SIZE + 100] = 'p';
            __atomic_store_n(written, k + 1, __ATOMIC_RELEASE);
        }
        int wstatus;
        if (waitpid(child, &wstatus, 0) != child || wstatus) status = 10;
        while (__atomic_load_n(&forked.done, __ATOMIC_ACQUIRE) != i * threads) sched_yield();
    }
    for (int i = 0; i < threads; ++i) {
        pthread_join(copiers[i].thread, NULL);
        if (copiers[i].wrong) {
            fprintf(stderr, "thread %d copied the child's bytes in round %d\n", i, copiers[i].wrong);
            status = 14;
        }
    }
    return status;
}

static void *churn(void *arg) {
    if (protect == 3) { // a mapping of its own while the next thread's stack is made below it
        char *first = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (first == MAP_FAILED) exit(3);
        __atomic_store_n((int *)arg, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n((int *)arg, __ATOMIC_ACQUIRE) != 2) sched_yield();
        munmap(first, SIZE);
    }
    for (int i = 0; protect == 3 ? !stop : i < ROUNDS; ++i) {
        char *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            perror("mmap");
            exit(3);
        }
        if (!p) { // mprotect's return address lost: its ret came back here (34-wasm.md 4.0.1)
            char maps[4096]; // a frame of more than a page
            int fd = open("/proc/self/maps", O_RDONLY), n;
            while (fd >= 0 && (n = (int)read(fd, maps, sizeof maps)) > 0) (void)!write(2, maps, (size_t)n);
            exit(8);
        }
        p[0] = 1;
        p[SIZE - 1] = 2;
        if (protect && mprotect(p, 4096, PROT_READ)) {
            perror("mprotect");
            exit(4);
        }
        if (p[0] != 1 || p[SIZE - 1] != 2) exit(5);
        if (munmap(p, SIZE)) {
            perror("munmap");
            exit(6);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int threads = argc > 1 ? atoi(argv[1]) : 3;
    if (argc > 2) protect = atoi(argv[2]);
    if (threads < 0 || threads > MAX_THREADS) return 2;
    if (protect >= 4 && protect <= 7) {
        int status = protect == 4 ? hand_over(threads) : protect == 5 ? ring_over(threads)
                   : protect == 6 ? write_first(threads) : write_beside_child(threads);
        if (!status) printf("MM_CHURN_OK %d\n", threads);
        return status;
    }
    pthread_t t[MAX_THREADS];
    if (protect == 2) {
        for (int i = 0; i < threads; ++i)
            if (pthread_create(&t[i], NULL, reader, NULL)) return 7;
        int status = flip();
        stop = 1;
        for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
        if (status) return status;
        printf("MM_CHURN_OK %d\n", threads);
        return 0;
    }
    // PROTECT 3: each thread has mapped memory before the next one's stack is made, then lets it go:
    // a hole above each stack's top, in its chunk, that the threads map and unmap.
    int started[MAX_THREADS] = {0};
    for (int i = 0; i < threads; ++i) {
        if (pthread_create(&t[i], NULL, churn, &started[i])) return 7;
        while (protect == 3 && !__atomic_load_n(&started[i], __ATOMIC_ACQUIRE)) sched_yield();
    }
    for (int i = 0; protect == 3 && i < threads; ++i) __atomic_store_n(&started[i], 2, __ATOMIC_RELEASE);
    if (protect == 3) {
        int status = 0;
        for (int i = 0; i < FORKS && !status; ++i) {
            pid_t child = fork();
            if (child < 0) status = 9;
            if (!child) {
                char *bytes = malloc(1000);
                if (!bytes) _exit(1);
                memset(bytes, 1, 1000);
                _exit(bytes[999] != 1);
            }
            int wstatus;
            if (!status && (waitpid(child, &wstatus, 0) != child || !WIFEXITED(wstatus) || WEXITSTATUS(wstatus)))
                status = 10;
        }
        stop = 1;
        for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
        if (status) return status;
        printf("MM_CHURN_OK %d\n", threads);
        return 0;
    }
    volatile unsigned long x = 0;
    for (unsigned long i = 0; i < 100000000ul; ++i) x += i ^ (x >> 3);
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    printf("MM_CHURN_OK %d\n", threads);
    return 0;
}
