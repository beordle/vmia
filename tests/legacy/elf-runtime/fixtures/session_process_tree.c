#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

enum { CHECKPOINT_MPX = 6, CHECKPOINT_PAGER };

static _Thread_local volatile unsigned tls_cookie;

struct Shared {
    atomic_uint parent_progress;
    atomic_uint child_progress;
    atomic_uint child_wake;
    atomic_uint timed_out;
    atomic_uint request;
    uintptr_t child_heap;
    uint64_t child_sum;
};

struct Heap {
    volatile unsigned char *base;
    size_t pages, hot, page;
    unsigned tag;
};

struct Worker {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    volatile unsigned *cookie_address;
    volatile struct Shared *shared;
    struct Heap heap;
    atomic_uint *cold_counter;
    atomic_uint pager_ready;
    unsigned progress;
    unsigned cookie;
    int go;
    int sequence;
    int payload;
    int checkpoint;
    pid_t tid;
    char expected;
};

static void check(int ok, const char *operation) {
    if (ok) return;
    int error = errno;
    fprintf(stderr, "session baseline pid=%ld: %s (errno=%d)\n", (long)getpid(), operation, error);
    _exit(1);
}

static void check_pthread(int error, const char *operation) {
    if (!error) return;
    errno = error;
    check(0, operation);
}

static void access_cold_counter(struct Worker *worker) {
    atomic_fetch_add(&worker->pager_ready, 1);
    while (atomic_load(&worker->pager_ready) != 2) sched_yield();
    unsigned previous = atomic_fetch_add(worker->cold_counter, 1);
    check(previous == 41 || previous == 42, "concurrent cold-page instruction runs once");
}

static void send_byte(int fd, char byte) {
    check(write(fd, &byte, 1) == 1, "write control byte");
}

static void expect_byte(int fd, char expected, const char *operation) {
    char byte;
    check(read(fd, &byte, 1) == 1, operation);
    if (byte == expected) return;
    fprintf(stderr, "session baseline pid=%ld: %s (expected 0x%02x, read 0x%02x)\n",
            (long)getpid(), operation, (unsigned char)expected, (unsigned char)byte);
    _exit(1);
}

static void expect_eof(int fd, const char *operation) {
    char unused;
    check(read(fd, &unused, 1) == 0, operation);
}

static void check_identity(pid_t pid, pid_t tid, pid_t parent, unsigned cookie) {
    check(getpid() == pid && gettid() == tid && getppid() == parent && tls_cookie == cookie,
          "session preserves guest PID, TID, parent and TLS");
}

static size_t positive_size(const char *text, size_t limit) {
    char *end;
    unsigned long value = strtoul(text, &end, 10);
    check(value && value <= limit && !*end, "parse benchmark heap or working set size");
    return value;
}

static uint64_t heap_value(size_t index, unsigned tag) {
    return (index + 1) * UINT64_C(257) + tag;
}

static struct Heap allocate_heap(size_t page, size_t mib, size_t hot, unsigned tag) {
    size_t length = mib * 1024 * 1024;
    struct Heap heap = {.pages = length / page, .hot = hot, .page = page, .tag = tag};
    heap.base = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(heap.base != MAP_FAILED, "allocate private heap");
    for (size_t i = 0; i < heap.pages; ++i)
        *(volatile uint64_t *)(heap.base + i * page) = heap_value(i, tag);
    return heap;
}

static uint64_t query_heap(struct Heap heap, unsigned request) {
    size_t stride = heap.pages / heap.hot, first = request % stride;
    uint64_t sum = 0;
    for (size_t i = 0; i < heap.hot; ++i) {
        size_t index = first + i * stride;
        uint64_t value = *(volatile uint64_t *)(heap.base + index * heap.page);
        check(value == heap_value(index, heap.tag), "read the original heap page");
        sum += value;
    }
    // Exercise a private write on a page already counted in the working set.
    volatile uint64_t *word = (volatile uint64_t *)(heap.base + first * heap.page);
    *word = heap_value(first, heap.tag) + request;
    check(*word == heap_value(first, heap.tag) + request, "write the restored private heap");
    return sum;
}

#if defined(__x86_64__)
static unsigned mpx_offset(unsigned component, size_t length, size_t area_size) {
    unsigned size, offset, ecx, edx;
    check(__get_cpuid_count(0xd, component, &size, &offset, &ecx, &edx) &&
              size >= length && offset >= 576 && offset <= area_size && size <= area_size - offset,
          "locate MPX component in the standard XSAVE area");
    return offset;
}

static void check_mpx_register(int initialize) {
    enum { BNDREGS = 3, BNDCSR = 4, XSTATE_BV = 512 };
    const uint32_t mask = (UINT32_C(1) << BNDREGS) | (UINT32_C(1) << BNDCSR);
    const uint64_t bounds[4][2] = {{4, ~UINT64_C(63)}, {16, ~UINT64_C(127)},
                                   {128, ~UINT64_C(511)}, {4096, ~UINT64_C(65535)}};
    // Set BNDPRESERVE with bounds checking disabled, and a non-default BNDSTATUS.
    const uint64_t csr[2] = {2, 0x1001};
    _Alignas(64) unsigned char area[4096] = {0};
    unsigned eax, ebx, ecx, edx;
    check(__get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_OSXSAVE),
          "MPX test requires OSXSAVE");
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    check((eax & mask) == mask, "MPX test requires both register components enabled by the kernel");
    unsigned bounds_offset = mpx_offset(BNDREGS, sizeof(bounds), sizeof(area));
    unsigned csr_offset = mpx_offset(BNDCSR, sizeof(csr), sizeof(area));
    if (initialize) {
        uint64_t features = mask;
        memcpy(area + XSTATE_BV, &features, sizeof(features));
        memcpy(area + bounds_offset, bounds, sizeof(bounds));
        memcpy(area + csr_offset, csr, sizeof(csr));
        __asm__ volatile("xrstor64 (%0)" : : "r"(area), "a"(mask), "d"(0) : "memory");
        memset(area, 0, sizeof(area));
    }
    __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"(mask), "d"(0) : "memory");
    uint64_t features;
    memcpy(&features, area + XSTATE_BV, sizeof(features));
    check((features & mask) == mask, "child worker retains both MPX components");
    check(!memcmp(area + bounds_offset, bounds, sizeof(bounds)), "child worker retains all four bounds registers");
    check(!memcmp(area + csr_offset, csr, sizeof(csr)), "child worker retains BNDCFGU and BNDSTATUS");
}
#endif

static void *advance_worker(void *argument) {
    struct Worker *worker = argument;
    tls_cookie = worker->cookie;
    check_pthread(pthread_mutex_lock(&worker->mutex), "lock worker");
    worker->cookie_address = &tls_cookie;
    worker->tid = gettid();
    pid_t pid = getpid(), parent = getppid();
#if defined(__x86_64__)
    int mpx = worker->checkpoint == CHECKPOINT_MPX && worker->payload >= 0;
    if (mpx) check_mpx_register(1);
#endif
    worker->progress = 1;
    check_pthread(pthread_cond_signal(&worker->condition), "announce worker");
    if (worker->checkpoint && worker->payload >= 0) {
        check_pthread(pthread_mutex_unlock(&worker->mutex), "unlock before shared futex wait");
        struct timespec deadline;
        check(clock_gettime(CLOCK_MONOTONIC, &deadline) == 0, "read futex deadline");
        deadline.tv_sec += worker->checkpoint == 4 ? 3 : 60;
        const struct timespec *timeout = worker->checkpoint == 5 ? NULL : &deadline;
        long result = syscall(SYS_futex, &worker->shared->child_wake, FUTEX_WAIT_BITSET, 0, timeout, NULL, 0x2);
        if (worker->checkpoint == 4) {
            check(result == -1 && errno == ETIMEDOUT, "saved futex deadline expires while session is stopped");
            worker->shared->timed_out = 1;
            check_pthread(pthread_mutex_lock(&worker->mutex), "lock after futex timeout");
        } else {
            check(result == 0, "shared futex waiter resumes on its matching bit");
        }
#if defined(__x86_64__)
        if (mpx) check_mpx_register(0);
#endif
    }
    if (!worker->checkpoint || worker->checkpoint == 4 || worker->payload < 0) {
        while (!worker->go)
            check_pthread(pthread_cond_wait(&worker->condition, &worker->mutex), "wait to advance worker");
        check_pthread(pthread_mutex_unlock(&worker->mutex), "unlock worker");
    }

    check_identity(pid, worker->tid, parent, worker->cookie);
    check(worker->cookie_address == &tls_cookie && tls_cookie == worker->cookie, "worker TLS survives wait");
    expect_byte(worker->sequence, worker->expected, "worker reads next shared file byte");
    if (worker->payload >= 0) {
        check(worker->shared->parent_progress == 1, "child worker sees parent's shared page");
        expect_byte(worker->payload, 'M', "child worker consumes seeded pipe message");
        expect_eof(worker->payload, "child worker sees pipe EOF");
        if (worker->cold_counter) access_cold_counter(worker);
        if (worker->heap.base) worker->shared->child_sum = query_heap(worker->heap, worker->shared->request);
        worker->shared->child_progress = 2;
    } else {
        check(worker->shared->child_progress == 2, "parent worker sees child's shared page");
        worker->shared->parent_progress = 2;
    }
    tls_cookie++;
    worker->progress = tls_cookie - worker->cookie + 1;
    return NULL;
}

static pthread_t start_worker(struct Worker *worker) {
    pthread_t thread;
    check_pthread(pthread_create(&thread, NULL, advance_worker, worker), "create worker thread");
    check_pthread(pthread_mutex_lock(&worker->mutex), "lock start barrier");
    while (!worker->progress)
        check_pthread(pthread_cond_wait(&worker->condition, &worker->mutex), "wait for worker ready");
    check(worker->progress == 1 && worker->cookie_address != &tls_cookie, "worker has distinct TLS");
    check_pthread(pthread_mutex_unlock(&worker->mutex), "unlock start barrier");
    return thread;
}

static void finish_worker(struct Worker *worker, pthread_t thread, unsigned main_cookie) {
    check_pthread(pthread_mutex_lock(&worker->mutex), "lock worker release");
    worker->go = 1;
    check_pthread(pthread_cond_signal(&worker->condition), "release worker");
    check_pthread(pthread_mutex_unlock(&worker->mutex), "unlock worker release");
    check_pthread(pthread_join(thread, NULL), "join worker thread");
    check(worker->progress == 2 && tls_cookie == main_cookie, "worker progress and main TLS");
    check_pthread(pthread_cond_destroy(&worker->condition), "destroy worker condition");
    check_pthread(pthread_mutex_destroy(&worker->mutex), "destroy worker mutex");
}

static unsigned char read_host_input(const char *release_file) {
    if (release_file) {
        const struct timespec pause = {.tv_nsec = 10 * 1000 * 1000};
        while (access(release_file, F_OK) < 0) {
            check(errno == ENOENT || errno == EINTR, "wait for host release file");
            nanosleep(&pause, NULL);
        }
        return 'X';
    }
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    check(flags >= 0 && fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) == 0, "set control input nonblocking");
    for (;;) {
        unsigned char byte;
        ssize_t count = read(STDIN_FILENO, &byte, 1);
        if (count == 1) return byte;
        check(count < 0 && (errno == EAGAIN || errno == EINTR), "wait for host release");
        // Spend time in guest code as well as in the nonblocking read.
        for (volatile unsigned i = 0; i < 100000; ++i) {}
    }
}

static void check_fork_tid(void) {
    const unsigned long flags = SIGCHLD | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    for (int null_tid = 0; null_tid <= 1; ++null_tid) {
        volatile pid_t tid = -1;
        volatile pid_t *child_tid = null_tid ? NULL : &tid;
#if defined(__aarch64__)
        long child = syscall(SYS_clone, flags, 0, 0, 0, child_tid);
#else
        long child = syscall(SYS_clone, flags, 0, 0, child_tid, 0);
#endif
        check(child >= 0, "fork using child TID flags");
        if (!child) {
            check(null_tid || tid == syscall(SYS_gettid), "child sees its TID before returning from clone");
            _exit(0);
        }
        int status;
        check(waitpid((pid_t)child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "reap child using child TID flags");
        check(tid == -1, "clone leaves the parent's private TID slot unchanged");
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--fork-tid")) {
        check_fork_tid();
        return 0;
    }
    check(argc == 2 || argc == 3 || (argc == 5 && !strcmp(argv[2], "benchmark")),
          "expected path to five-byte ABCDE input and optional checkpoint mode");
    int checkpoint = 0;
    if (argc == 5) {
        checkpoint = 5;
    } else if (argc == 3) {
        if (!strcmp(argv[2], "checkpoint")) checkpoint = 1;
        else if (!strcmp(argv[2], "save-fails")) checkpoint = 2;
        else if (!strcmp(argv[2], "unsupported")) checkpoint = 3;
        else if (!strcmp(argv[2], "timeout")) checkpoint = 4;
        else if (!strcmp(argv[2], "pager")) checkpoint = CHECKPOINT_PAGER;
#if defined(__x86_64__)
        else if (!strcmp(argv[2], "mpx")) checkpoint = CHECKPOINT_MPX;
#endif
        else check(0, "unknown session fixture mode");
    }
    if (checkpoint == 3) check(socket(AF_INET, SOCK_STREAM, 0) >= 0, "create an unsupported open descriptor");
    int sequence = open(argv[1], O_RDONLY);
    check(sequence >= 0, "open sequence file");
    int alias = dup(sequence);
    check(alias >= 0 && fcntl(alias, F_SETFD, FD_CLOEXEC) == 0, "create CLOEXEC alias");
    expect_byte(sequence, 'A', "read shared file before fork");
    int to_child[2], to_parent[2], payload[2];
    check(pipe(to_child) == 0 && pipe(to_parent) == 0 && pipe(payload) == 0, "create session pipes");
    send_byte(payload[1], 'M');
    check(close(payload[1]) == 0, "close seeded pipe writer");

    const char *child_file = checkpoint == 1 ? getenv("VMIA_TEST_SESSION_CHILD_FILE") : NULL;
    int shared_description = -1;
    if (child_file) {
        shared_description = memfd_create("vmia-session-description", MFD_CLOEXEC);
        check(shared_description >= 0 && write(shared_description, "XY", 2) == 2 &&
              lseek(shared_description, 0, SEEK_SET) == 0, "open shared tmpfs description");
    }

    size_t page = (size_t)getpagesize();
    int backing = memfd_create("vmia-session-baseline", MFD_CLOEXEC);
    check(backing >= 0 && ftruncate(backing, (off_t)page) == 0, "create shared page backing");
    volatile struct Shared *shared = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
    check(shared != MAP_FAILED, "map shared page");
    pid_t parent = getpid();
    pid_t child = fork();
    check(child >= 0, "fork before creating threads");
    if (child == 0) {
        check(getppid() == parent, "child parent PID");
        check(lseek(alias, 0, SEEK_CUR) == 1, "child inherits the open file position");
        volatile struct Shared *remapped = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
        check(remapped != MAP_FAILED && remapped != shared, "map backing at child-specific address");
        check(munmap((void *)shared, page) == 0, "unmap child's inherited alias");
        shared = remapped;
        shared->child_progress = 1;
    }
    check(close(backing) == 0, "close shared backing FD");
    check(fcntl(sequence, F_GETFD) == 0 && fcntl(alias, F_GETFD) == FD_CLOEXEC, "preserve per-slot CLOEXEC");

    struct Heap heap = {0};
    if (checkpoint == 5) {
        size_t mib = positive_size(argv[3], 1500);
        size_t hot = positive_size(argv[4], mib * 1024 * 1024 / page / 2);
        heap = allocate_heap(page, mib, hot, child == 0 ? 0xc1 : 0xa1);
        if (child == 0) shared->child_heap = (uintptr_t)heap.base;
    }
    const unsigned main_cookie = child == 0 ? 0x100 : 0x200;
    tls_cookie = main_cookie;
    pid_t main_pid = getpid(), main_tid = gettid(), main_parent = getppid();
    struct Worker worker = {
        .mutex = PTHREAD_MUTEX_INITIALIZER,
        .condition = PTHREAD_COND_INITIALIZER,
        .shared = shared,
        .heap = heap,
        .cookie = main_cookie | 1,
        .sequence = alias,
        .payload = child == 0 ? payload[0] : -1,
        .expected = child == 0 ? 'B' : 'C',
        .checkpoint = checkpoint,
    };
    if (child == 0) {
        int child_description = -1;
        volatile unsigned char *child_page = NULL;
        if (child_file) {
            child_description = open(child_file, O_RDONLY);
            check(child_description >= 0, "open child-only checkpoint file");
            int child_backing = memfd_create("vmia-session-child", MFD_CLOEXEC);
            check(child_backing >= 0 && ftruncate(child_backing, (off_t)page) == 0, "create child-only backing");
            child_page = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, child_backing, 0);
            check(child_page != MAP_FAILED && close(child_backing) == 0, "map child-only backing");
            *child_page = 0x6a;
        }
        unsigned char *replacement = NULL;
        if (checkpoint == CHECKPOINT_PAGER) {
            void *mapping = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            check(mapping != MAP_FAILED, "allocate private checkpoint pages");
            worker.cold_counter = mapping;
            atomic_init(worker.cold_counter, 41);
            shared->child_heap = (uintptr_t)mapping;
            replacement = (unsigned char *)mapping + page;
            *replacement = 0x73;
        }
        check(close(to_child[1]) == 0 && close(to_parent[0]) == 0, "close unused child control ends");
        pthread_t thread = start_worker(&worker);
        send_byte(to_parent[1], 'R');
        if (checkpoint)
            check(write(to_parent[1], &worker.tid, sizeof(worker.tid)) == sizeof(worker.tid), "send child worker tid");
        expect_byte(to_child[0], 'G', "child waits for start");
        check_identity(main_pid, main_tid, main_parent, main_cookie);
        check(fcntl(alias, F_GETFD) == FD_CLOEXEC, "child keeps FD slot flags");
        if (child_description >= 0) expect_byte(child_description, 'F', "child-only file resumes at its offset");
        if (child_page) check(*child_page == 0x6a, "child-only unnamed mapping survives the restore");
        if (shared_description >= 0) expect_byte(shared_description, 'X', "child advances shared tmpfs offset");
        if (worker.cold_counter) {
            check(mmap(replacement, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                       -1, 0) == replacement, "replace a cold checkpoint page");
            check(!*(volatile unsigned char *)replacement, "MAP_FIXED discards cold snapshot bytes");
            access_cold_counter(&worker);
        }
        finish_worker(&worker, thread, main_cookie);
        if (worker.cold_counter)
            check(atomic_load(worker.cold_counter) == 43, "both resumed instructions updated the same page");
        send_byte(to_parent[1], 'B');
        expect_byte(to_child[0], 'C', "child waits for parent worker");
        check(shared->parent_progress == 2, "child sees parent worker's shared write");
        expect_byte(sequence, 'D', "child main continues shared file");
        send_byte(to_parent[1], 'D');
        _exit(37);
    }

    check(close(to_child[0]) == 0 && close(to_parent[1]) == 0, "close unused parent control ends");
    pthread_t thread = start_worker(&worker);
    expect_byte(to_parent[0], 'R', "parent waits for all four threads");
    pid_t child_tid = 0;
    if (checkpoint)
        check(read(to_parent[0], &child_tid, sizeof(child_tid)) == sizeof(child_tid), "read child worker tid");
    check(shared->child_progress == 1, "parent sees child's shared write");
    printf("session baseline ready parent=%ld child=%ld threads=4\n", (long)parent, (long)child);
    check(fflush(stdout) == 0, "publish baseline ready");
    if (checkpoint) {
        printf("session checkpoint before parent=%ld child=%ld ptid=%ld ctid=%ld\n",
               (long)parent, (long)child, (long)worker.tid, (long)child_tid);
        if (heap.base)
            printf("session heaps parent=%" PRIxPTR " child=%" PRIxPTR " pages=%zu hot=%zu\n",
                   (uintptr_t)heap.base, shared->child_heap, heap.pages, heap.hot);
        if (checkpoint == CHECKPOINT_PAGER)
            printf("session cold pages %" PRIxPTR " %" PRIxPTR "\n", shared->child_heap, shared->child_heap + page);
        check(fflush(stdout) == 0, "publish checkpoint identities");
        const char *release_file = checkpoint == 1 ? getenv("VMIA_TEST_SESSION_RELEASE_FILE") : NULL;
        unsigned char request = read_host_input(release_file);
        if (heap.base) {
            check(request >= 'a' && request <= 'z', "receive benchmark request");
            shared->request = request;
        } else {
            check(request == 'X', "receive host release");
        }
        check_identity(main_pid, main_tid, main_parent, main_cookie);
        check(fcntl(alias, F_GETFD) == FD_CLOEXEC, "parent keeps FD slot flags");
    }
    shared->parent_progress = 1;
    if (checkpoint && checkpoint != 4) {
        check(syscall(SYS_futex, &shared->child_wake, FUTEX_WAKE_BITSET, 1, NULL, NULL, 0x1) == 0,
              "wrong futex wake bit cannot release the child");
        atomic_store(&shared->child_wake, 1);
        check(syscall(SYS_futex, &shared->child_wake, FUTEX_WAKE_BITSET, 1, NULL, NULL, 0x2) == 1,
              "wake the saved waiter through a different shared address");
        check(syscall(SYS_futex, &shared->child_wake, FUTEX_WAKE_BITSET, 1, NULL, NULL, 0x2) == 0,
              "one futex wake is delivered once");
    }
    send_byte(to_child[1], 'G');
    expect_byte(to_parent[0], 'B', "parent waits for child worker");
    if (shared_description >= 0) expect_byte(shared_description, 'Y', "parent sees the tmpfs offset advance");
    if (checkpoint == 4) check(shared->timed_out == 1, "parent observes restored futex timeout");
    check(lseek(sequence, 0, SEEK_CUR) == 2, "parent observes child advance the open file position");
    char reread;
    check(pread(alias, &reread, 1, 0) == 1 && reread == 'A' && lseek(alias, 0, SEEK_CUR) == 2,
          "positioned read leaves the shared file position intact");
    expect_eof(payload[0], "parent cannot consume pipe message again");
    if (heap.base) {
        uint64_t sum = query_heap(heap, shared->request) + shared->child_sum;
        printf("session reply %c %" PRIu64 "\n", shared->request, sum);
        check(fflush(stdout) == 0, "send first interactive response");
        check(read_host_input(NULL) == 'Z', "wait for the host to sample page residency");
        volatile unsigned char *untouched = heap.base + (heap.pages - 1) * heap.page + sizeof(uint64_t);
        check(pread(alias, (void *)untouched, 1, 0) == 1 && *untouched == 'A',
              "native I/O can fill a cold restored guest page");
    }
    finish_worker(&worker, thread, main_cookie);
    send_byte(to_child[1], 'C');
    expect_byte(to_parent[0], 'D', "parent waits for child main");
    expect_byte(alias, 'E', "parent main completes shared file");
    expect_eof(sequence, "shared file sequence consumed once");
    int independent = open(argv[1], O_RDONLY);
    check(independent >= 0, "open independent file description");
    expect_byte(independent, 'A', "independent open has independent offset");
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 37,
          "recover child guest PID and wait status");
    check(waitpid(child, &status, WNOHANG) == -1 && errno == ECHILD, "child can only be reaped once");
    puts("session baseline: TLS, shared offset, pipe, memory and wait passed");
    return 0;
}
