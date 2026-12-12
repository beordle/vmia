// A native Linux 4 KiB fixture for a host whose backing mappings have larger alignment.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: ", __LINE__); perror(#expr); return 1; } } while (0)

enum { PAGE = 4096, CHILDREN = 8 };

// Resident HV guests have no guest reclaim stalls. Monitor ownership is
// per open file description, including across dup and epoll registration.
static int check_pressure(void) {
    const char path[] = "/proc/pressure/memory";
    const char trigger[] = "some 100000 2000000";
    const char bad[] = "full 3000000 2000000";
    int fd = open(path, O_RDWR | O_NONBLOCK);
    CHECK(fd >= 0);
    char report[160] = {0};
    CHECK(read(fd, report, sizeof(report) - 1) > 0);
    CHECK(strstr(report, "some avg10=") && strstr(report, "\nfull avg10="));
    CHECK(write(fd, bad, sizeof(bad)) < 0 && errno == EINVAL);
    CHECK(write(fd, trigger, sizeof(trigger)) == sizeof(trigger));
    int copy = dup(fd);
    CHECK(copy >= 0 && !close(fd));
    CHECK(write(copy, trigger, sizeof(trigger)) < 0 && errno == EBUSY);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLPRI};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, copy, &event));
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    int other = open(path, O_WRONLY);
    const char full[] = "full 200000 2000000";
    CHECK(other >= 0 && write(other, full, sizeof(full)) == sizeof(full));
    CHECK(!close(other) && !close(copy) && !close(ep));
    return 0;
}

static int check_start_stack(uintptr_t *base) {
    char line[1024];
    FILE *stat = fopen("/proc/self/stat", "r");
    CHECK(stat && fgets(line, sizeof(line), stat));
    CHECK(!fclose(stat));
    char *name_end = strrchr(line, ')'), *next;
    CHECK(name_end);
    char *field = strtok_r(name_end + 1, " ", &next);
    for (unsigned number = 3; field && number < 28; ++number) field = strtok_r(NULL, " ", &next);
    CHECK(field);
    uint64_t start = strtoull(field, NULL, 10);
    CHECK(start);
    FILE *maps = fopen("/proc/self/maps", "r");
    CHECK(maps);
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long low, high;
        if (sscanf(line, "%llx-%llx", &low, &high) == 2 && low <= start && start <= high &&
            strstr(line, "[stack]")) {
            if (base) *base = (uintptr_t)low;
            CHECK(!fclose(maps));
            return 0;
        }
    }
    fclose(maps);
    fprintf(stderr, "start stack %#llx is outside the stack mapping\n", (unsigned long long)start);
    return 1;
}

static void *exit_group(void *unused) {
    (void)unused;
    syscall(SYS_exit_group, 23);
    abort();
}

static volatile sig_atomic_t received;
static void on_signal(int signal) { received = signal; }

static int check_init_sigpipe(void) {
    int pipefd[2];
    CHECK(!pipe(pipefd) && !close(pipefd[0]));
    CHECK(write(pipefd[1], "x", 1) == -1 && errno == EPIPE);

    sigset_t mask, pending;
    CHECK(!sigemptyset(&mask) && !sigaddset(&mask, SIGPIPE));
    CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
    CHECK(write(pipefd[1], "x", 1) == -1 && errno == EPIPE);
    CHECK(!sigpending(&pending) && sigismember(&pending, SIGPIPE) == 1);
    CHECK(!sigprocmask(SIG_UNBLOCK, &mask, NULL));

    struct sigaction action = {.sa_handler = on_signal};
    struct sigaction previous;
    received = 0;
    CHECK(!sigaction(SIGPIPE, &action, &previous));
    CHECK(write(pipefd[1], "x", 1) == -1 && errno == EPIPE && received == SIGPIPE);
    CHECK(!sigaction(SIGPIPE, &previous, NULL));
    CHECK(!close(pipefd[1]));
    return 0;
}

static volatile sig_atomic_t ack_fd;

static void acknowledge_signal(int signal) {
    int saved = errno;
    received = signal;
    if (write(ack_fd, "a", 1) != 1) _exit(1);
    errno = saved;
}

// Waiting a fixed number of milliseconds can put the signal before the
// parent's read, or let data arrive before the signal handler runs.
static int await_blocked_read(pid_t parent) {
    char path[64], line[256];
    snprintf(path, sizeof(path), "/proc/%d/stat", parent);
    for (int i = 0; i < 1000; ++i) {
        FILE *stat = fopen(path, "r");
        if (!stat) return -1;
        char *end = fgets(line, sizeof(line), stat) ? strrchr(line, ')') : NULL;
        fclose(stat);
        if (!end) return -1;
        if (!strncmp(end, ") S ", 4)) return 0;
        usleep(1000);
    }
    return -1;
}

static int check_interrupted_read(int flags) {
    struct sigaction action = {.sa_handler = acknowledge_signal, .sa_flags = flags};
    int ready[2], data[2];
    received = 0;
    CHECK(!sigaction(SIGUSR1, &action, NULL) && !pipe(ready) && !pipe(data));
    ack_fd = ready[1];
    pid_t parent = getpid();
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char byte;
        if (read(ready[0], &byte, 1) != 1 || await_blocked_read(parent) || kill(parent, SIGUSR1) ||
            read(ready[0], &byte, 1) != 1 || byte != 'a' || write(data[1], "d", 1) != 1) _exit(1);
        _exit(0);
    }
    CHECK(!close(data[1]));
    CHECK(write(ready[1], "r", 1) == 1);
    char byte;
    ssize_t result = read(data[0], &byte, 1);
    if (flags & SA_RESTART) {
        CHECK(result == 1 && byte == 'd');
    } else {
        CHECK(result == -1 && errno == EINTR);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(received == SIGUSR1);
    CHECK(!close(ready[0]) && !close(ready[1]) && !close(data[0]));
    return 0;
}

static int check_syscall_preemption(void) {
    _Atomic int *ready = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(ready != MAP_FAILED);
    atomic_init(ready, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        atomic_store_explicit(ready, 1, memory_order_release);
        _exit(0);
    }
    struct timespec start, now;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &start));
    while (!atomic_load_explicit(ready, memory_order_acquire)) {
        CHECK(syscall(SYS_gettid) > 0 && !clock_gettime(CLOCK_MONOTONIC, &now));
        int64_t elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000000000 + now.tv_nsec - start.tv_nsec;
        if (elapsed >= 1000000000) {
            fputs("runnable child received no time slice\n", stderr);
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
            return 1;
        }
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!munmap(ready, PAGE));
    return 0;
}

static int check_sleep_preemption(void) {
    _Atomic int *ready = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(ready != MAP_FAILED);
    atomic_init(ready, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (usleep(120000)) _exit(1);
        atomic_store_explicit(ready, 1, memory_order_release);
        _exit(0);
    }
    CHECK(!usleep(20000));
    // An EL0 counter lets the parent check the deadline without entering the kernel.
    uint64_t frequency, ticks;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    uint64_t deadline = ticks + frequency;
    while (!atomic_load_explicit(ready, memory_order_acquire) && ticks < deadline)
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    int woke = atomic_load_explicit(ready, memory_order_acquire);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!munmap(ready, PAGE));
    if (!woke) fputs("sleeping child did not wake while the parent was running\n", stderr);
    return !woke;
}

static int check_fault_registers(void) {
    // This register value is significant to the host's firmware call dispatcher.
    const uint64_t value = UINT64_C(0x695c16be720);
    void *page = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    register uint64_t x0 __asm__("x0") = value;
    uint64_t loaded;
    // Touch the new page while x0 holds guest data, as an ELF linker does on entry.
    __asm__ volatile("ldr %1, [%2]" : "+r"(x0), "=&r"(loaded) : "r"(page) : "memory");
    CHECK(x0 == value && loaded == 0);
    CHECK(!munmap(page, PAGE));
    return 0;
}

static int check_jit_alias(void) {
    int fd = memfd_create("jit", 0);
    CHECK(fd >= 0 && !ftruncate(fd, 2 * PAGE));
    uint32_t *rw = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, PAGE);
    unsigned char *rx = mmap((void *)(uintptr_t)0x20000000, PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, PAGE);
    CHECK(rw != MAP_FAILED && rx != MAP_FAILED && !close(fd));
    rw[0] = 0x52800540; // mov w0, #42
    rw[1] = 0xd65f03c0; // ret
    __builtin___clear_cache((char *)rw, (char *)(rw + 2));
    __builtin___clear_cache((char *)rx, (char *)rx + 2 * sizeof(*rw));
    CHECK(!mprotect(rw, PAGE, PROT_READ));
    int (*run_code)(void) = (int (*)(void))rx;
    CHECK(run_code() == 42);
    CHECK(!munmap(rw, PAGE) && !munmap(rx, PAGE));
    return 0;
}

static int check_sparse_ranges(void) {
    const uintptr_t base = UINT64_C(0x3ffffff000);
    const uintptr_t far = UINT64_C(0x4800000000);
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    volatile unsigned char *low = mmap((void *)base, 3 * PAGE, PROT_READ | PROT_WRITE, flags, -1, 0);
    volatile unsigned char *high = mmap((void *)far, PAGE, PROT_READ | PROT_WRITE, flags, -1, 0);
    CHECK(low == (void *)base && high == (void *)far);
    low[0] = 1;
    low[2 * PAGE] = 2;
    high[0] = 3;
    CHECK(!mprotect((void *)(base + PAGE), PAGE, PROT_NONE));

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (low[0] != 1 || low[2 * PAGE] != 2 || high[0] != 3) _exit(1);
        high[0] = 4;
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(high[0] == 3);

    // Unmapping a sparse span removes its actual translations without walking the hole page by page.
    CHECK(!munmap((void *)base, far + PAGE - base));
    high = mmap((void *)far, PAGE, PROT_READ | PROT_WRITE, flags, -1, 0);
    CHECK(high == (void *)far && high[0] == 0);
    CHECK(!munmap((void *)far, PAGE));
    return 0;
}

static int check_large_reservation(void) {
    const size_t span = UINT64_C(1) << 38;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char *range = mmap(NULL, span, PROT_NONE, flags | MAP_NORESERVE, -1, 0);
    CHECK(range != MAP_FAILED);
    CHECK(!mprotect(range, PAGE, PROT_READ | PROT_WRITE));
    CHECK(mmap(range + span - PAGE, PAGE, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) ==
          range + span - PAGE);
    range[0] = 19;
    range[span - 1] = 23;
    CHECK(!madvise(range, PAGE, MADV_DONTNEED));
    CHECK(range[0] == 0 && range[span - 1] == 23);
    CHECK(!munmap(range, span));
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) {
        // Use the ABI without SA_RESTORER so the handler returns via this image's vDSO.
        struct {
            void (*handler)(int);
            unsigned long flags, restorer, mask;
        } action = {.handler = on_signal};
        CHECK(!syscall(SYS_rt_sigaction, SIGUSR1, &action, NULL, sizeof(action.mask)));
        CHECK(!kill(getpid(), SIGUSR1) && received == SIGUSR1);
        return (uintptr_t)&argc == strtoull(argv[1], NULL, 16);
    }
    CHECK(sysconf(_SC_PAGESIZE) == PAGE);
    CHECK(!check_pressure());
    if (getpid() == 1) CHECK(!check_init_sigpipe());
    CHECK(!check_interrupted_read(0) && !check_interrupted_read(SA_RESTART));
    CHECK(!check_syscall_preemption() && !check_sleep_preemption());
    CHECK(!check_fault_registers() && !check_jit_alias() && !check_sparse_ranges() && !check_large_reservation());
    CHECK(getauxval(AT_CLKTCK) == 100 && sysconf(_SC_CLK_TCK) == 100);
    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_STACK, &limit) && limit.rlim_cur);
    uintptr_t stack_base;
    CHECK(!check_start_stack(&stack_base));
    CHECK(!mprotect((void *)stack_base, PAGE, PROT_NONE));
    CHECK(!check_start_stack(NULL));
    CHECK(!mprotect((void *)stack_base, PAGE, PROT_READ | PROT_WRITE));
    void *low_hint = (void *)(uintptr_t)0x18000000;
    volatile unsigned char *low = mmap(low_hint, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(low == low_hint);
    *low = 0xbc;
    CHECK(!msync((void *)low, PAGE, 0));
    int image = open(argv[0], O_RDONLY | O_CLOEXEC);
    CHECK(image >= 0);
    const volatile unsigned char *read_only = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, image, 0);
    CHECK(read_only != MAP_FAILED && !close(image));
    CHECK(read_only[0] == 0x7f && read_only[1] == 'E');
    CHECK(!munmap((void *)read_only, PAGE));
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
        if (*low != 0xbc || check_start_stack(NULL)) _exit(3);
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
    pages[2 * PAGE] = 0x66;
    CHECK(!mprotect((void *)(pages + PAGE), PAGE, PROT_READ | PROT_WRITE));
    pages[PAGE] = 0x55;
    CHECK(pages[0] == 0x51 && pages[2 * PAGE] == 0x66 && pages[3 * PAGE] == 0x44);
    pages[3 * PAGE] = 0x77;
    CHECK(!madvise((void *)(pages + 3 * PAGE), PAGE, MADV_DONTNEED));
    CHECK(!pages[3 * PAGE] && pages[PAGE] == 0x55 && pages[2 * PAGE] == 0x66);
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
    CHECK(*low == 0xbc && !munmap((void *)low, PAGE));

    // A scheduled child can be active at the same virtual stack address as its parked parent.
    int from_child[2], from_parent[2];
    CHECK(!pipe(from_child) && !pipe(from_parent));
    volatile unsigned char private_stack = 0x5c;
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        char received;
        private_stack = 0xc5;
        CHECK(write(from_child[1], "c", 1) == 1);
        CHECK(read(from_parent[0], &received, 1) == 1 && received == 'p' && private_stack == 0xc5);
        _exit(0);
    }
    char ready;
    CHECK(read(from_child[0], &ready, 1) == 1 && ready == 'c' && private_stack == 0x5c);
    CHECK(write(from_parent[1], "p", 1) == 1);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(from_child[0]) && !close(from_child[1]) && !close(from_parent[0]) && !close(from_parent[1]));

    child = fork();
    CHECK(child >= 0);
    if (!child) {
        pthread_t worker;
        CHECK(!pthread_create(&worker, NULL, exit_group, NULL));
        pause();
        _exit(1);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 23);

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
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl(argv[0], argv[0], address, (char *)NULL);
        perror("exec");
        _exit(1);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    return 0;
}
