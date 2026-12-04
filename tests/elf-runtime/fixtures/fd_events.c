#include <stdint.h>

enum {
#if defined(__x86_64__)
    SYS_EVENTFD = 290, SYS_EPOLL_CREATE = 291, SYS_EPOLL_CTL = 233, SYS_EPOLL_WAIT = 232,
    SYS_DUP = 32, SYS_FCNTL = 72, SYS_CLOSE = 3, SYS_PIPE = 293, SYS_READ = 0, SYS_WRITE = 1,
    SYS_EXIT = 60, SYS_EXIT_GROUP = 231, SYS_CLOCK_GETTIME = 228, SYS_MMAP = 9,
#else
    SYS_EVENTFD = 19, SYS_EPOLL_CREATE = 20, SYS_EPOLL_CTL = 21, SYS_EPOLL_WAIT = 22,
    SYS_DUP = 23, SYS_FCNTL = 25, SYS_CLOSE = 57, SYS_PIPE = 59, SYS_READ = 63, SYS_WRITE = 64,
    SYS_EXIT = 93, SYS_EXIT_GROUP = 94, SYS_CLOCK_GETTIME = 113, SYS_MMAP = 222,
#endif
    ADD = 1, DEL = 2, MOD = 3, IN = 1, OUT = 4, HUP = 16, CLOEXEC = 02000000, NONBLOCK = 04000,
};

#if defined(__x86_64__)
typedef struct __attribute__((packed)) { uint32_t flags; uint64_t data; } Event;
_Static_assert(sizeof(Event) == 12, "x86-64 Linux epoll_event");
#else
typedef struct { uint32_t flags; uint64_t data; } Event;
_Static_assert(sizeof(Event) == 16, "AArch64 Linux epoll_event");
#endif

#define ADDRESS(ptr) ((uintptr_t)(ptr))

static long syscall6(long number, long a, long b, long c, long d, long e, long f) {
#if defined(__x86_64__)
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
#else
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
#endif
}

static long call(long number, long a, long b, long c) {
    return syscall6(number, a, b, c, 0, 0, 0);
}

static _Noreturn void finish(int status) {
    call(SYS_EXIT_GROUP, status, 0, 0);
    __builtin_trap();
}

#define CHECK(condition, status) do { if (!(condition)) finish(status); } while (0)

static long update(int queue, int op, int fd, uint32_t flags, uint64_t data) {
    Event event = {.flags = flags, .data = data};
    return syscall6(SYS_EPOLL_CTL, queue, op, fd, op == DEL ? 1 : ADDRESS(&event), 0, 0);
}

static long wait_events(int queue, Event *events, int count, int milliseconds) {
    return syscall6(SYS_EPOLL_WAIT, queue, ADDRESS(events), count, milliseconds, 0, 8);
}

static uint64_t monotonic_ns(void) {
    uint64_t value[2];
    CHECK(call(SYS_CLOCK_GETTIME, 1, ADDRESS(value), 0) == 0, 19);
    return value[0] * UINT64_C(1000000000) + value[1];
}

static long send_count(int fd, uint64_t value) {
    return call(SYS_WRITE, fd, ADDRESS(&value), sizeof(value));
}

static uint64_t read_count(int fd) {
    uint64_t value;
    CHECK(call(SYS_READ, fd, ADDRESS(&value), sizeof(value)) == sizeof(value), 20);
    return value;
}

static int start_waker;
enum { WRITE_COUNTER, WRITE_COUNTER_TWICE, WRITE_PIPE };
long spawn_waker(void *stack, int fd, int action);

#if defined(__x86_64__)
__asm__(
    ".text\n"
    ".global _start\n"
    "_start: call run_tests\n"
    "ud2\n"
    ".global spawn_waker\n"
    "spawn_waker:\n"
    "mov %rsi, %r8\n"
    "mov %rdx, %r9\n"
    "mov %rdi, %rsi\n"
    "mov $0x50f00, %edi\n"
    "xor %edx, %edx\n"
    "xor %r10d, %r10d\n"
    "mov $56, %eax\n"
    "syscall\n"
    "test %rax, %rax\n"
    "jz 1f\n"
    "ret\n"
    "1: mov %r8, %rdi\n"
    "mov %r9, %rsi\n"
    "call wake_thread\n"
    "ud2\n"
);
#else
__asm__(
    ".text\n"
    ".global _start\n"
    "_start: b run_tests\n"
    ".global spawn_waker\n"
    "spawn_waker:\n"
    "mov x6, x1\n"
    "mov x7, x2\n"
    "mov x1, x0\n"
    "mov x0, #0xf00\n"
    "movk x0, #5, lsl #16\n"
    "mov x2, xzr\n"
    "mov x3, xzr\n"
    "mov x4, xzr\n"
    "mov x8, #220\n"
    "svc #0\n"
    "cbz x0, 1f\n"
    "ret\n"
    "1: mov x0, x6\n"
    "mov x1, x7\n"
    "b wake_thread\n"
);
#endif

__attribute__((used)) static _Noreturn void wake_thread(int fd, int action) {
#if defined(__x86_64__)
    while (!__atomic_load_n(&start_waker, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    uint64_t start = monotonic_ns();
    while (monotonic_ns() - start < 20000000) __asm__ volatile("pause");
#else
    while (!__atomic_load_n(&start_waker, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    uint64_t start, frequency, now;
    __asm__ volatile("mrs %0, cntfrq_el0; isb; mrs %1, cntvct_el0" : "=r"(frequency), "=r"(start));
    do {
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    } while (now - start < frequency / 50);
#endif
    if (action == WRITE_PIPE) {
        const unsigned char byte = 'b';
        CHECK(call(SYS_WRITE, fd, ADDRESS(&byte), 1) == 1, 56);
    } else {
        CHECK(send_count(fd, 3) == 8 && (action != WRITE_COUNTER_TWICE || send_count(fd, 4) == 8), 31);
    }
    call(SYS_EXIT, 0, 0, 0);
    __builtin_trap();
}

__attribute__((used)) static _Noreturn void run_tests(void) {
    Event output[2];
    int queue = (int)call(SYS_EPOLL_CREATE, CLOEXEC, 0, 0);
    int counter = (int)call(SYS_EVENTFD, 0, NONBLOCK | CLOEXEC, 0);
    CHECK(queue >= 0 && counter >= 0, 21);
    CHECK(call(SYS_FCNTL, queue, 1, 0) == 1 && call(SYS_FCNTL, counter, 1, 0) == 1, 22);
    CHECK(update(queue, ADD, counter, IN, 0x123456789) == 0, 23);
    CHECK(update(queue, ADD, counter, IN, 9) == -17 && update(queue, MOD, counter, IN, 0x123456789) == 0, 24);
    uint64_t start = monotonic_ns();
    CHECK(wait_events(queue, output, 2, 25) == 0 && monotonic_ns() - start >= 20000000, 25);
    uint64_t value;
    CHECK(call(SYS_READ, counter, ADDRESS(&value), sizeof(value)) == -11, 26);
    CHECK(call(SYS_READ, counter, ADDRESS(&value), 0) == -22 &&
          call(SYS_WRITE, counter, ADDRESS(&value), 0) == -22 &&
          send_count(counter, UINT64_MAX) == -22, 27);

    long stack = syscall6(SYS_MMAP, 0, 65536, 3, 0x22, -1, 0);
    CHECK(stack > 0, 28);
    CHECK(spawn_waker((void *)(uintptr_t)(stack + 65536), counter, WRITE_COUNTER_TWICE) > 0, 29);
    __atomic_store_n(&start_waker, 1, __ATOMIC_RELEASE);
    CHECK(wait_events(queue, output, 2, 1500) == 1 && output[0].flags == IN &&
          output[0].data == UINT64_C(0x123456789), 30);
    CHECK(wait_events(queue, output, 2, 0) == 1, 32);
    // The waiter may have been scheduled between the two writes.
    value = read_count(counter);
    if (value == 3) {
        CHECK(wait_events(queue, output, 2, 1500) == 1, 33);
        value += read_count(counter);
    }
    CHECK(value == 7 && wait_events(queue, output, 2, 0) == 0, 34);

    int alias = (int)call(SYS_DUP, counter, 0, 0);
    CHECK(alias >= 0 && call(SYS_CLOSE, counter, 0, 0) == 0, 35);
    int reused = (int)call(SYS_EVENTFD, 0, NONBLOCK, 0);
    CHECK(reused == counter && update(queue, ADD, reused, IN, 0x55) == 0, 36);
    CHECK(send_count(alias, 5) == 8 && wait_events(queue, output, 2, 0) == 1 &&
          output[0].data == UINT64_C(0x123456789) && read_count(alias) == 5, 37);
    CHECK(send_count(alias, 9) == 8 && call(SYS_CLOSE, alias, 0, 0) == 0 &&
          wait_events(queue, output, 2, 0) == 0, 38);

    int pipe_fds[2];
    CHECK(call(SYS_PIPE, ADDRESS(pipe_fds), CLOEXEC | NONBLOCK, 0) == 0 &&
          update(queue, ADD, pipe_fds[0], IN, 0x77) == 0, 39);
    const unsigned char byte = 'p';
    CHECK(call(SYS_WRITE, pipe_fds[1], ADDRESS(&byte), 1) == 1 && send_count(reused, 6) == 8, 40);
    CHECK(wait_events(queue, output, 2, 0) == 2 && output[0].flags == IN && output[1].flags == IN &&
          ((output[0].data == 0x77 && output[1].data == 0x55) ||
           (output[0].data == 0x55 && output[1].data == 0x77)), 41);
    unsigned char received;
    CHECK(call(SYS_READ, pipe_fds[0], ADDRESS(&received), 1) == 1 && received == byte && read_count(reused) == 6, 42);
    CHECK(call(SYS_CLOSE, pipe_fds[1], 0, 0) == 0 && wait_events(queue, output, 2, 100) == 1 &&
          output[0].flags == HUP && output[0].data == 0x77, 43);
    CHECK(call(SYS_CLOSE, pipe_fds[0], 0, 0) == 0, 44);

    CHECK(update(queue, MOD, reused, OUT, 0x88) == 0 && wait_events(queue, output, 2, 0) == 1 &&
          output[0].flags == OUT && output[0].data == 0x88, 45);
    CHECK(send_count(reused, UINT64_MAX - 1) == 8 && send_count(reused, 1) == -11 &&
          wait_events(queue, output, 2, 0) == 0, 46);
    CHECK(read_count(reused) == UINT64_MAX - 1 && wait_events(queue, output, 2, 0) == 1 &&
          output[0].flags == OUT && update(queue, DEL, reused, 0, 0) == 0, 47);
    CHECK(update(queue, DEL, reused, 0, 0) == -2 && wait_events(queue, output, 2, 0) == 0, 48);
#if defined(__aarch64__)
    uint64_t temporary_mask = UINT64_C(1) << 9;
    CHECK(syscall6(SYS_EPOLL_WAIT, queue, ADDRESS(output), 2, 0, ADDRESS(&temporary_mask), 8) == 0 &&
          syscall6(SYS_EPOLL_WAIT, queue, ADDRESS(output), 2, 0, ADDRESS(&temporary_mask), 4) == -22, 65);
    const uint32_t edge = UINT32_C(0x80000000);
    CHECK(update(queue, ADD, reused, IN, 0x111) == 0 &&
          update(queue, MOD, reused, IN | edge, 0x112) == 0, 61);
    CHECK(wait_events(queue, output, 2, 0) == 0 && send_count(reused, 1) == 8 &&
          wait_events(queue, output, 2, 0) == 1 && output[0].flags == IN && output[0].data == 0x112, 62);
    CHECK(wait_events(queue, output, 2, 0) == 0 && send_count(reused, 2) == 8 &&
          wait_events(queue, output, 2, 0) == 1 && output[0].flags == IN && output[0].data == 0x112, 63);
    CHECK(read_count(reused) == 3 && wait_events(queue, output, 2, 0) == 0 &&
          update(queue, DEL, reused, 0, 0) == 0, 64);
#endif
    int semaphore = (int)call(SYS_EVENTFD, 2, NONBLOCK | 1, 0);
    CHECK(semaphore >= 0 && read_count(semaphore) == 1 && read_count(semaphore) == 1, 49);

    CHECK(update(queue, ADD, reused, IN | OUT, 0x99) == 0 && send_count(reused, 1) == 8 &&
          wait_events(queue, output, 1, 0) == 1 && output[0].flags == (IN | OUT) &&
          output[0].data == 0x99 && read_count(reused) == 1, 51);

    int blocking = (int)call(SYS_EVENTFD, 0, 0, 0);
    long other_stack = syscall6(SYS_MMAP, 0, 65536, 3, 0x22, -1, 0);
    CHECK(blocking >= 0 && other_stack > 0, 52);
    __atomic_store_n(&start_waker, 0, __ATOMIC_RELEASE);
    CHECK(spawn_waker((void *)(uintptr_t)(other_stack + 65536), blocking, WRITE_COUNTER) > 0, 53);
    __atomic_store_n(&start_waker, 1, __ATOMIC_RELEASE);
    CHECK(read_count(blocking) == 3, 54);

    CHECK(call(SYS_PIPE, ADDRESS(pipe_fds), CLOEXEC, 0) == 0, 57);
    long pipe_stack = syscall6(SYS_MMAP, 0, 65536, 3, 0x22, -1, 0);
    CHECK(pipe_stack > 0, 58);
    __atomic_store_n(&start_waker, 0, __ATOMIC_RELEASE);
    CHECK(spawn_waker((void *)(uintptr_t)(pipe_stack + 65536), pipe_fds[1], WRITE_PIPE) > 0, 59);
    __atomic_store_n(&start_waker, 1, __ATOMIC_RELEASE);
    CHECK(call(SYS_READ, pipe_fds[0], ADDRESS(&received), 1) == 1 && received == 'b', 60);

#if defined(__aarch64__)
    int timer = (int)call(85, 1, NONBLOCK | CLOEXEC, 0);
    int timer_queue = (int)call(SYS_EPOLL_CREATE, CLOEXEC, 0, 0);
    CHECK(timer >= 0 && timer_queue >= 0 && update(timer_queue, ADD, timer, IN, 0x54494d45) == 0, 66);
    uint64_t expirations = 0;
    CHECK(call(SYS_READ, timer, ADDRESS(&expirations), 8) == -11, 67);
    int64_t armed[4] = {0, 0, 0, 20000000}, previous[4];
    CHECK(syscall6(86, timer, 0, ADDRESS(armed), ADDRESS(previous), 0, 0) == 0 &&
          previous[0] == 0 && previous[1] == 0 && previous[2] == 0 && previous[3] == 0, 68);
    CHECK(wait_events(timer_queue, output, 2, 1500) == 1 && output[0].flags == IN &&
          output[0].data == 0x54494d45 && read_count(timer) == 1, 69);
    CHECK(call(87, timer, ADDRESS(previous), 0) == 0 && previous[2] == 0 && previous[3] == 0 &&
          wait_events(timer_queue, output, 2, 0) == 0, 70);
    armed[1] = 10000000;
    CHECK(call(86, timer, 0, ADDRESS(armed)) == 0 && wait_events(timer_queue, output, 2, 1500) == 1 &&
          read_count(timer) >= 1 && wait_events(timer_queue, output, 2, 1500) == 1 && read_count(timer) >= 1, 71);
    armed[1] = armed[3] = 0;
    CHECK(call(86, timer, 0, ADDRESS(armed)) == 0 && wait_events(timer_queue, output, 2, 0) == 0 &&
          call(SYS_CLOSE, timer, 0, 0) == 0 && call(SYS_CLOSE, timer_queue, 0, 0) == 0, 72);
#endif

    const char ok[] = "epoll/eventfd: wake, timeout, pipes and FD reuse OK\n";
    CHECK(call(SYS_FCNTL, 1, 4, NONBLOCK) == 0 && (call(SYS_FCNTL, 1, 3, 0) & NONBLOCK), 55);
    CHECK(call(SYS_WRITE, 1, ADDRESS(ok), sizeof(ok) - 1) == sizeof(ok) - 1, 50);
    finish(0);
}
