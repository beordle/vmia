// Freestanding Linux seccomp probe. The same binary runs on Linux and inside VMIA.
#include <stdint.h>

#if defined(__aarch64__)
enum { WRITE = 64, EXIT = 94, PRCTL = 167, GETPID = 172, GETTID = 178, SECCOMP = 277,
       CLOCK = 113, CLONE = 220, WAIT = 260, SIGACTION = 134, GETUID = 174, YIELD = 124, THREAD_EXIT = 93,
       AUDIT_ARCH = 0xc00000b7u, TRAP_RETURN = 73 };
__asm__(".text\n .globl sigreturn\n .hidden sigreturn\n sigreturn:\n mov x8, #139\n svc #0\n");
__asm__(".text\n .globl start_sibling\n .hidden start_sibling\n start_sibling:\n"
        " mov x1, x0\n mov x0, #0xf00\n movk x0, #1, lsl #16\n"
        " mov x2, xzr\n mov x3, xzr\n mov x4, xzr\n mov x8, #220\n"
        " svc #0\n cbz x0, probe_sibling\n ret\n");
#elif defined(__x86_64__)
enum { WRITE = 1, EXIT = 231, PRCTL = 157, GETPID = 39, GETTID = 186, SECCOMP = 317,
       CLOCK = 228, CLONE = 56, WAIT = 61, SIGACTION = 13, GETUID = 102, YIELD = 24, THREAD_EXIT = 60,
       AUDIT_ARCH = 0xc000003eu, TRAP_RETURN = GETUID };
__asm__(".text\n .globl sigreturn\n .hidden sigreturn\n sigreturn:\n mov $15, %rax\n syscall\n");
__asm__(".text\n .globl start_sibling\n .hidden start_sibling\n start_sibling:\n"
        " mov %rdi, %rsi\n mov $0x10f00, %edi\n xor %edx, %edx\n xor %r10d, %r10d\n"
        " xor %r8d, %r8d\n mov $56, %eax\n syscall\n test %rax, %rax\n"
        " jnz 1f\n call probe_sibling\n 1: ret\n");
#endif

extern __attribute__((visibility("hidden"))) void sigreturn(void);
extern __attribute__((visibility("hidden"))) long start_sibling(void *stack);

static long call(long nr, long a, long b, long c, long d) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = 0;
    register long x5 __asm__("x5") = 0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
#else
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return nr;
#endif
}

static _Noreturn void finish(int status) {
    call(EXIT, status, 0, 0, 0);
    __builtin_trap();
}

#define CHECK(test, status) do { if (!(test)) finish(status); } while (0)
#define ptr(p) ((long)(uintptr_t)(p))

typedef struct {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
} Insn;

struct Program { uint16_t count; const Insn *insns; };
#define PROGRAM(insns) program(insns, sizeof(insns) / sizeof((insns)[0]))

static struct Program program(const Insn *insns, uint16_t count) {
    // Materialize the address in the running PIE. The probe has no dynamic loader.
    __asm__("" : "+r"(insns));
    return (struct Program){count, insns};
}
static const uint32_t allow = 0x7fff0000;
static volatile int trapped;
static _Alignas(16) unsigned char sibling_stack[65536];
static int sibling_state;

__attribute__((used, visibility("hidden"))) _Noreturn void probe_sibling(void) {
    CHECK(call(GETTID, 0, 0, 0, 0) > 0 && call(PRCTL, 39, 0, 0, 0) == 0, 22);
    __atomic_store_n(&sibling_state, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&sibling_state, __ATOMIC_ACQUIRE) != 2) call(YIELD, 0, 0, 0, 0);
    CHECK(call(GETTID, 0, 0, 0, 0) == -13 && call(PRCTL, 39, 0, 0, 0) == 1, 23);
    __atomic_store_n(&sibling_state, 3, __ATOMIC_RELEASE);
    call(THREAD_EXIT, 0, 0, 0, 0);
    __builtin_trap();
}

static void on_sigsys(int sig, const int32_t *info, void *context) {
    (void)context;
    CHECK(sig == 31 && info[0] == 31 && info[1] == 123 && info[2] == 1, 16);
    CHECK(((const uint64_t *)info)[2] != 0 && info[6] == GETUID && (uint32_t)info[7] == AUDIT_ARCH, 17);
    trapped = 1;
}

void _start(void) {
    long handler = ptr(on_sigsys), restorer = ptr(sigreturn);
    __asm__("" : "+r"(handler), "+r"(restorer));
    struct { long handler, flags, restorer, mask; } action = {handler, 0x04000004, restorer, 0};
    CHECK(call(SIGACTION, 31, ptr(&action), 0, 8) == 0, 1);
    CHECK(call(PRCTL, 21, 0, 0, 0) == 0, 2);
    CHECK(start_sibling(sibling_stack + sizeof(sibling_stack)) > 0, 24);
    while (__atomic_load_n(&sibling_state, __ATOMIC_ACQUIRE) != 1) call(YIELD, 0, 0, 0, 0);
    CHECK(call(PRCTL, 38, 1, 0, 0) == 0, 3);
    CHECK(call(PRCTL, 22, 2, 0, 0) == -14 && call(SECCOMP, 1, 1, 0, 0) == -14, 4);

    static const Insn invalid[] = {{0x05, 0, 0, 1}, {0x06, 0, 0, allow}};
    const struct Program rejected = PROGRAM(invalid);
    CHECK(call(SECCOMP, 1, 0, ptr(&rejected), 0) == -22, 5);
    CHECK(call(PRCTL, 21, 0, 0, 0) == 0, 6);

    static const Insn first[] = {
        {0x20, 0, 0, 4},                   // audit architecture
        {0x15, 1, 0, AUDIT_ARCH},
        {0x06, 0, 0, 0x80000000},          // kill process
        {0x20, 0, 0, 0},                   // syscall number
        {0x15, 0, 1, GETTID},
        {0x06, 0, 0, 0x5000d},             // EACCES
        {0x15, 0, 3, CLOCK},
        {0x20, 0, 0, 16},                  // first argument, clockid
        {0x15, 0, 1, 1},
        {0x06, 0, 0, 0x50001},             // EPERM for CLOCK_MONOTONIC
        {0x06, 0, 0, allow},
    };
    const struct Program one = PROGRAM(first);
    CHECK(call(SECCOMP, 1, 1, ptr(&one), 0) == 0, 7);
    __atomic_store_n(&sibling_state, 2, __ATOMIC_RELEASE);
    while (__atomic_load_n(&sibling_state, __ATOMIC_ACQUIRE) != 3) call(YIELD, 0, 0, 0, 0);
    CHECK(call(PRCTL, 21, 0, 0, 0) == 2, 8);
    CHECK(call(GETPID, 0, 0, 0, 0) > 0, 9);
    CHECK(call(GETTID, 0, 0, 0, 0) == -13, 10);
    uint64_t timestamp[2] = {0};
    CHECK(call(CLOCK, 0, ptr(timestamp), 0, 0) == 0 && timestamp[0], 11);
    CHECK(call(CLOCK, 1, ptr(timestamp), 0, 0) == -1, 12);

    static const Insn second[] = {
        {0x20, 0, 0, 0},
        {0x15, 0, 1, GETUID},
        {0x06, 0, 0, 0x3007b},             // TRAP with data 123
        {0x06, 0, 0, allow},
    };
    const struct Program two = PROGRAM(second);
    CHECK(call(PRCTL, 22, 2, ptr(&two), 0) == 0, 13);
    CHECK(call(GETUID, 73, 0, 0, 0) == TRAP_RETURN, 15);
    CHECK(trapped && call(GETTID, 0, 0, 0, 0) == -13, 14);

    long child = call(CLONE, 17, 0, 0, 0);
    CHECK(child >= 0, 18);
    if (!child) finish(call(GETTID, 0, 0, 0, 0) == -13 ? 0 : 19);
    int status = -1;
    CHECK(call(WAIT, child, ptr(&status), 0, 0) == child && status == 0, 20);
    static const char ok[] = "seccomp: allow, errno, SIGSYS, TSYNC, stacking and fork inheritance OK\n";
    CHECK(call(WRITE, 1, ptr(ok), sizeof(ok) - 1, 0) == sizeof(ok) - 1, 21);
    finish(0);
}
