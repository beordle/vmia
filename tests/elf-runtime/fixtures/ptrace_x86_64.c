#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

enum { NT_PRSTATUS_VALUE = 1, TRACE_STOP = 128 };

typedef struct {
    _Atomic unsigned ticks;
    _Atomic int quit;
    pid_t leader, sibling;
} Target;

static pid_t children[3];
static Target *targets;
static volatile uint64_t marker;
static int sleeping;
static int pipe_fds[2];

static void cleanup(void) {
    for (size_t i = 0; i < sizeof(children) / sizeof(children[0]); ++i) {
        if (children[i] <= 0) continue;
        kill(children[i], SIGKILL);
        waitpid(children[i], NULL, 0);
    }
}

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "ptrace fixture:%d: %s (errno %d)\n", __LINE__, #expr, errno); \
        exit(1); \
    } \
} while (0)

static long request(long operation, pid_t tid, unsigned long address, unsigned long data) {
    return syscall(SYS_ptrace, operation, tid, address, data);
}

static void *blocked_sibling(void *argument) {
    Target *target = argument;
    target->sibling = (pid_t)syscall(SYS_gettid);
    atomic_store_explicit(&target->ticks, 1, memory_order_release);
    if (target == &targets[0]) {
        while (!atomic_load_explicit(&target->quit, memory_order_acquire))
            syscall(SYS_futex, &sleeping, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    } else {
        char byte;
        if (read(pipe_fds[0], &byte, 1) != 1) _exit(91);
    }
    return NULL;
}

static void spawn(size_t index, uint64_t value) {
    Target *target = &targets[index];
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        target->leader = getpid();
        marker = value;
        if (index == 1 && pipe(pipe_fds)) _exit(92);
        pthread_t sibling;
        if (pthread_create(&sibling, NULL, blocked_sibling, target)) _exit(90);
        // The sibling publishes the first tick. Once it does, the leader has no
        // syscall or call in its loop at which the debugger could stop it.
        while (!atomic_load_explicit(&target->ticks, memory_order_acquire)) __asm__ volatile("pause");
        while (!atomic_load_explicit(&target->quit, memory_order_acquire))
            atomic_fetch_add_explicit(&target->ticks, 1, memory_order_relaxed);
        if (index == 0) {
            __atomic_store_n(&sleeping, 1, __ATOMIC_RELAXED);
            syscall(SYS_futex, &sleeping, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        } else if (write(pipe_fds[1], "x", 1) != 1) _exit(93);
        pthread_join(sibling, NULL);
        _exit(0);
    }
    children[index] = child;
    while (atomic_load_explicit(&target->ticks, memory_order_acquire) < 100) usleep(1000);
    CHECK(target->leader == child && target->sibling > 0 && target->sibling != child);
}

static void wait_for_stop(pid_t tid) {
    int status;
    CHECK(waitpid(tid, &status, __WALL) == tid);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP && (status >> 16) == TRACE_STOP);
    CHECK(waitpid(tid, &status, __WALL | WNOHANG) == 0);
}

static void check_registers(pid_t tid, int busy) {
    struct user_regs_struct registers = {0};
    struct iovec iov = {&registers, sizeof(registers)};
    CHECK(request(PTRACE_GETREGSET, tid, NT_PRSTATUS_VALUE, (unsigned long)&iov) == 0);
    CHECK(iov.iov_len == sizeof(registers) && registers.rip && registers.rsp && registers.cs == 0x33);
    if (busy) CHECK(registers.orig_rax == UINT64_MAX);
    unsigned long first = 0;
    iov = (struct iovec){&first, sizeof(first)};
    CHECK(request(PTRACE_GETREGSET, tid, NT_PRSTATUS_VALUE, (unsigned long)&iov) == 0);
    CHECK(iov.iov_len == sizeof(first) && first == registers.r15);
}

static void check_memory(pid_t tid, uint64_t expected) {
    uint64_t word = 0;
    CHECK(request(PTRACE_PEEKDATA, tid, (unsigned long)&marker, (unsigned long)&word) == 0);
    CHECK(word == expected);
    CHECK(request(PTRACE_PEEKDATA, tid, 1, (unsigned long)&word) == -1 && errno == EIO);
}

static void *peer_waiter(void *argument) {
    pid_t tid = *(const pid_t *)argument;
    CHECK(request(PTRACE_SEIZE, tid, 0, 0) == -1 && errno == EPERM);
    struct user_regs_struct regs;
    CHECK(request(PTRACE_GETREGS, tid, 0, (unsigned long)&regs) == -1 && errno == ESRCH);
    wait_for_stop(tid);
    return NULL;
}

static void wait_for_progress(Target *target, unsigned stopped_at) {
    while (atomic_load_explicit(&target->ticks, memory_order_relaxed) == stopped_at) usleep(1000);
}

int main(void) {
    alarm(25);
    CHECK(atexit(cleanup) == 0);
    targets = mmap(NULL, 2 * sizeof(*targets), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(targets != MAP_FAILED);
    const uint64_t first = UINT64_C(0x0123456789abcdef);
    const uint64_t second = UINT64_C(0xfedcba9876543210);
    spawn(0, first);
    spawn(1, second);
    pid_t leader = targets[0].leader;
    pid_t sibling = targets[0].sibling;
    pid_t other = targets[1].leader;
    pid_t pipe_reader = targets[1].sibling;

    CHECK(request(PTRACE_SEIZE, getpid(), 0, 0) == -1 && errno == EPERM);
    CHECK(request(PTRACE_SEIZE, leader, 0, 0) == 0);
    CHECK(request(PTRACE_SEIZE, sibling, 0, 0) == 0);
    CHECK(request(PTRACE_SEIZE, other, 0, 0) == 0);
    CHECK(request(PTRACE_SEIZE, pipe_reader, 0, 0) == 0);

    CHECK(request(PTRACE_INTERRUPT, leader, 0, 0) == 0);
    CHECK(request(PTRACE_INTERRUPT, sibling, 0, 0) == 0);
    CHECK(request(PTRACE_INTERRUPT, other, 0, 0) == 0);
    CHECK(request(PTRACE_INTERRUPT, pipe_reader, 0, 0) == 0);
    wait_for_stop(sibling);
    wait_for_stop(pipe_reader);

    pthread_t peer;
    CHECK(pthread_create(&peer, NULL, peer_waiter, &other) == 0);
    wait_for_stop(leader);
    CHECK(pthread_join(peer, NULL) == 0);

    unsigned stopped = atomic_load_explicit(&targets[0].ticks, memory_order_relaxed);
    check_registers(leader, 1);
    check_registers(sibling, 0);
    check_registers(other, 1);
    check_registers(pipe_reader, 0);
    check_memory(sibling, first);
    check_memory(other, second);
    CHECK(atomic_load_explicit(&targets[0].ticks, memory_order_relaxed) == stopped);

    CHECK(request(PTRACE_CONT, leader, 0, 0) == 0);
    wait_for_progress(&targets[0], stopped);
    CHECK(request(PTRACE_INTERRUPT, leader, 0, 0) == 0);
    wait_for_stop(leader);
    CHECK(request(PTRACE_DETACH, leader, 0, 0) == 0);
    CHECK(request(PTRACE_CONT, sibling, 0, 0) == 0);
    CHECK(request(PTRACE_DETACH, other, 0, 0) == 0);
    CHECK(request(PTRACE_DETACH, pipe_reader, 0, 0) == 0);

    // An unrelated guest worker can attach. Its exit releases the stop in the
    // target worker even though the tracer never called CONT or DETACH.
    pid_t tracer = fork();
    CHECK(tracer >= 0);
    if (!tracer) {
        CHECK(request(PTRACE_SEIZE, other, 0, 0) == 0);
        CHECK(request(PTRACE_INTERRUPT, other, 0, 0) == 0);
        wait_for_stop(other);
        _exit(0);
    }
    children[2] = tracer;
    int status;
    CHECK(waitpid(tracer, &status, 0) == tracer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    children[2] = 0;
    wait_for_progress(&targets[1], atomic_load_explicit(&targets[1].ticks, memory_order_relaxed));
    atomic_store_explicit(&targets[0].quit, 1, memory_order_release);
    atomic_store_explicit(&targets[1].quit, 1, memory_order_release);
    CHECK(waitpid(sibling, &status, __WALL) == sibling && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(waitpid(leader, &status, 0) == leader && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    children[0] = 0;
    CHECK(waitpid(other, &status, 0) == other && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    children[1] = 0;
    puts("ptrace stopped and inspected threads across guest processes");
}
