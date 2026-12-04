#include <stdint.h>

enum {
    SYS_READ = 0, SYS_WRITE = 1, SYS_CLOSE = 3, SYS_MMAP = 9, SYS_RT_SIGACTION = 13, SYS_PIPE = 22,
    SYS_GETPID = 39, SYS_FORK = 57, SYS_EXIT = 60, SYS_WAIT4 = 61, SYS_GETTID = 186,
    SYS_TKILL = 200, SYS_FUTEX = 202, SYS_CLOCK_GETTIME = 228, SYS_EXIT_GROUP = 231, SYS_TGKILL = 234,
    REALTIME_SIGNAL = 34, SA_RESTORER = 0x04000000, FUTEX_WAIT_PRIVATE = 128, FUTEX_CMP_REQUEUE_PRIVATE = 132,
    ESRCH = 3, EINTR = 4, STACK_SIZE = 65536,
};

typedef struct {
    void (*handler)(int);
    uint64_t flags;
    void (*restorer)(void);
    uint64_t mask;
} SignalAction;

typedef struct {
    int ready;
    int handled_tid;
    int done;
} Thread;

static Thread spin_thread, wait_thread;
static int futex_word, requeued_word;

static long syscall6(long number, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}

#define PTR(value) ((uintptr_t)(value))
#define CHECK(condition, status) do { if (!(condition)) finish(status); } while (0)

static _Noreturn void finish(int status) {
    syscall6(SYS_EXIT_GROUP, status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

static uint64_t monotonic_ns(void) {
    uint64_t time[2];
    CHECK(syscall6(SYS_CLOCK_GETTIME, 1, PTR(time), 0, 0, 0, 0) == 0, 10);
    return time[0] * UINT64_C(1000000000) + time[1];
}

static void wait_for(int *word, int value, uint64_t deadline, int status) {
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) != value)
        CHECK(monotonic_ns() < deadline, status);
}

__attribute__((used)) static void signal_handler(int signal) {
    CHECK(signal == REALTIME_SIGNAL, 11);
    int tid = (int)syscall6(SYS_GETTID, 0, 0, 0, 0, 0, 0);
    Thread *thread = __atomic_load_n(&wait_thread.ready, __ATOMIC_RELAXED) == tid ? &wait_thread : &spin_thread;
    __atomic_store_n(&thread->handled_tid, tid, __ATOMIC_RELEASE);
}

extern long spawn(void *stack_top, Thread *thread);
extern void restore_signal(void);
__asm__(
    ".text\n"
    ".global _start\n"
    "_start: call run_tests\n"
    "ud2\n"
    ".global restore_signal\n"
    "restore_signal: mov $15, %eax\n"
    "syscall\n"
    "ud2\n"
    ".global spawn\n"
    "spawn: mov %rsi, %r9\n"
    "mov %rdi, %rsi\n"
    "mov $0x50f00, %edi\n"
    "xor %edx, %edx\n"
    "xor %r10d, %r10d\n"
    "mov $56, %eax\n"
    "syscall\n"
    "test %rax, %rax\n"
    "jz 1f\n"
    "ret\n"
    "1: mov %r9, %rdi\n"
    "call thread_main\n"
    "ud2\n"
);

__attribute__((used)) static _Noreturn void thread_main(Thread *thread) {
    int tid = (int)syscall6(SYS_GETTID, 0, 0, 0, 0, 0, 0);
    __atomic_store_n(&thread->ready, tid, __ATOMIC_RELEASE);
    if (thread == &wait_thread) {
        CHECK(syscall6(SYS_FUTEX, PTR(&futex_word), FUTEX_WAIT_PRIVATE, 0, 0, 0, 0) == -EINTR, 12);
    } else {
        while (!__atomic_load_n(&thread->handled_tid, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    }
    CHECK(__atomic_load_n(&thread->handled_tid, __ATOMIC_ACQUIRE) == tid, 13);
    __atomic_store_n(&thread->done, 1, __ATOMIC_RELEASE);
    syscall6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_trap();
}

static int start_thread(Thread *thread) {
    long stack = syscall6(SYS_MMAP, 0, STACK_SIZE, 3, 0x22, -1, 0);
    CHECK(stack > 0, 14);
    long tid = spawn((void *)(uintptr_t)(stack + STACK_SIZE), thread);
    CHECK(tid > 0, 15);
    return (int)tid;
}

static void check_peer_thread(void) {
    int pipe[2];
    CHECK(syscall6(SYS_PIPE, PTR(pipe), 0, 0, 0, 0, 0) == 0, 30);
    long pid = syscall6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    CHECK(pid >= 0, 31);
    if (!pid) {
        syscall6(SYS_CLOSE, pipe[0], 0, 0, 0, 0, 0);
        spin_thread = (Thread){0};
        int tid = start_thread(&spin_thread);
        uint64_t deadline = monotonic_ns() + UINT64_C(5000000000);
        wait_for(&spin_thread.ready, tid, deadline, 32);
        CHECK(syscall6(SYS_WRITE, pipe[1], PTR(&tid), sizeof(tid), 0, 0, 0) == sizeof(tid), 33);
        wait_for(&spin_thread.done, 1, deadline, 34);
        finish(0);
    }
    syscall6(SYS_CLOSE, pipe[1], 0, 0, 0, 0, 0);
    int tid, status;
    CHECK(syscall6(SYS_READ, pipe[0], PTR(&tid), sizeof(tid), 0, 0, 0) == sizeof(tid), 35);
    syscall6(SYS_CLOSE, pipe[0], 0, 0, 0, 0, 0);
    CHECK(tid > 0 && tid != pid, 36);
    long self = syscall6(SYS_GETPID, 0, 0, 0, 0, 0, 0);
    CHECK(syscall6(SYS_TGKILL, self, tid, 0, 0, 0, 0) == -ESRCH, 37);
    CHECK(syscall6(SYS_TGKILL, pid, tid, 0, 0, 0, 0) == 0, 38);
    CHECK(syscall6(SYS_TGKILL, pid, tid, REALTIME_SIGNAL, 0, 0, 0) == 0, 39);
    CHECK(syscall6(SYS_WAIT4, pid, PTR(&status), 0, 0, 0, 0) == pid && !status, 40);
    CHECK(syscall6(SYS_TGKILL, pid, tid, 0, 0, 0, 0) == -ESRCH, 41);
}

__attribute__((used)) static _Noreturn void run_tests(void) {
    SignalAction action = {.flags = SA_RESTORER};
    // The freestanding PIE has no dynamic linker to relocate constant function pointers.
    __asm__("lea signal_handler(%%rip), %0\n\tlea restore_signal(%%rip), %1"
            : "=r"(action.handler), "=r"(action.restorer));
    CHECK(syscall6(SYS_RT_SIGACTION, REALTIME_SIGNAL, PTR(&action), 0, 8, 0, 0) == 0, 16);

    // Exercise a writable translated page across the first clone's code-cache reset.
    long mapping = syscall6(SYS_MMAP, 0, 4096, 7, 0x22, -1, 0);
    CHECK(mapping > 0, 17);
    volatile unsigned char *code = (void *)(uintptr_t)mapping;
    code[0] = 0xb8;
    code[1] = 1;
    code[5] = 0xc3; // mov $1, %eax; ret (the anonymous page starts at zero)
    int (*generated)(void) = (void *)(uintptr_t)mapping;
    CHECK(generated() == 1, 18);

    int spin_tid = start_thread(&spin_thread);
    int wait_tid = start_thread(&wait_thread);
    uint64_t deadline = monotonic_ns() + UINT64_C(3000000000);
    wait_for(&spin_thread.ready, spin_tid, deadline, 20);
    wait_for(&wait_thread.ready, wait_tid, deadline, 21);
    CHECK(syscall6(SYS_TKILL, spin_tid, REALTIME_SIGNAL, 0, 0, 0, 0) == 0, 22);
    // Requeueing one waiter proves the second thread has entered its futex wait.
    for (;;) {
        long moved = syscall6(SYS_FUTEX, PTR(&futex_word), FUTEX_CMP_REQUEUE_PRIVATE, 0, 1, PTR(&requeued_word), 0);
        if (moved == 1) break;
        CHECK(moved == 0 && monotonic_ns() < deadline, 27);
    }
    CHECK(syscall6(SYS_TKILL, wait_tid, REALTIME_SIGNAL, 0, 0, 0, 0) == 0, 23);
    wait_for(&spin_thread.done, 1, deadline, 24);
    wait_for(&wait_thread.done, 1, deadline, 25);
    code[1] = 2;
    CHECK(generated() == 2, 19);
    check_peer_thread();
    static const char message[] = "real-time signals reached local and peer guest threads\n";
    CHECK(syscall6(SYS_WRITE, 1, PTR(message), sizeof(message) - 1, 0, 0, 0) == sizeof(message) - 1, 26);
    finish(0);
}
