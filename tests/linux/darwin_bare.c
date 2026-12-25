// A Darwin arm64 program that needs no file of macOS: it links nothing, makes Darwin's system calls
// itself, and tests/linux/macho_static.py puts it in a Mach-O file with its entry in LC_UNIXTHREAD. What it
// checks is what a Darwin program finds on the Linux worker beside core's calls (which
// tests/core/test_darwin_*.c check): registers and carry flag at a call, fork's second result, the
// top byte of a data address ignored, signed pointers, a thread's start, signal frames, a fault's
// signal, and the instructions a Linux AArch64 guest does not have.
#include <arm_neon.h>
#include <stdint.h>

typedef struct { uint64_t value, second; int failed; } Result;

static Result call(uint64_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
                      x4 __asm__("x4") = e, x5 __asm__("x5") = f, x16 __asm__("x16") = number;
    uint64_t failed;
    __asm__ volatile("svc #0x80\n cset %0, cs"
                     : "=r"(failed), "+r"(x0), "+r"(x1)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "cc", "memory", "x6", "x7", "x17");
    return (Result){x0, x1, (int)failed};
}

enum { SYS_exit = 1, SYS_fork = 2, SYS_write = 4, SYS_wait4 = 7, SYS_sigaction = 46, SYS_munmap = 73,
       SYS_mprotect = 74, SYS_sigreturn = 184, SYS_mmap = 197, SYS_execve = 59, SYS_bsdthread_create = 360,
       SYS_bsdthread_register = 366, REGISTRATION_BYTES = 56 };

static unsigned failures;

static void say(const char *text) {
    uint64_t n = 0;
    while (text[n]) ++n;
    (void)call(SYS_write, 1, (uint64_t)text, n, 0, 0, 0);
}

static void check(int ok, const char *what) {
    say(ok ? "ok " : "FAILED ");
    say(what);
    say("\n");
    failures += !ok;
}

// The address of a function as the code computes it: the image slides, and nothing relocates its data.
static uint64_t address(const void *p) {
    __asm__("" : "+r"(p));
    return (uint64_t)p;
}

static uint64_t tagged(const void *p, uint64_t tag) { return (uint64_t)p | tag << 56; }

static void *map(uint64_t size) {
    Result r = call(SYS_mmap, 0, size, 3, 0x1002, ~0ull, 0); // READ|WRITE, PRIVATE|ANON
    return r.failed ? 0 : (void *)r.value;
}

// ---- Signals ----

__asm__(".text\n .global sigtramp\n sigtramp:\n"
        " mov x19, x4\n mov x20, x1\n mov x8, x0\n mov w0, w2\n mov x1, x3\n mov x2, x4\n blr x8\n"
        " mov x0, x19\n mov x1, x20\n mov x16, #184\n svc #0x80\n brk #1\n"
        ".global threadstart\n threadstart:\n mov x0, x3\n blr x2\n"
        " mov x0, #0\n mov x1, #0\n mov x2, #0\n mov x3, #0\n mov x16, #361\n svc #0x80\n brk #1\n");
extern char sigtramp[], threadstart[];

static volatile int signals;
static uint64_t fault_page;
static void on_fault(int signo, void *info, void *context) {
    (void)info, (void)context;
    signals = signo;
    (void)call(SYS_mprotect, fault_page, 16384, 3, 0, 0, 0);
}

static void signal_test(void) {
    struct { uint64_t handler, trampoline; uint32_t mask, flags; } action = {address(on_fault), address(sigtramp), 0, 0x40};
    check(!call(SYS_sigaction, 10, (uint64_t)&action, 0, 0, 0, 0).failed &&
          !call(SYS_sigaction, 11, (uint64_t)&action, 0, 0, 0, 0).failed, "sigaction");
    volatile uint32_t *page = map(16384);
    fault_page = (uint64_t)page;
    page[0] = 1;
    // A tagged store reaches the page, its translation is kept, and the page's protection counts for
    // it afterwards as for the address without the tag.
    volatile uint32_t *alias = (void *)tagged((void *)page, 0x5a);
    alias[1] = 7;
    check(page[1] == 7, "tagged store");
    (void)call(SYS_mprotect, (uint64_t)page, 16384, 1, 0, 0, 0);
    signals = 0;
    alias[2] = 9;
    check(signals && page[2] == 9, "tagged store to a page protected since");
    check(__atomic_fetch_add(&alias[2], 1, __ATOMIC_SEQ_CST) == 9 && page[2] == 10, "tagged read-modify-write");
}

// ---- Threads ----

static volatile uint32_t thread_ran;
static void thread_main(uint64_t argument) { __atomic_store_n(&thread_ran, (uint32_t)argument, __ATOMIC_SEQ_CST); }

static void thread_test(void) {
    static uint64_t registration[16]; // struct _pthread_registration_data: its version is its size, no offsets
    registration[0] = REGISTRATION_BYTES;
    Result r = call(SYS_bsdthread_register, (uint64_t)threadstart, (uint64_t)threadstart, 16384,
                    (uint64_t)registration, REGISTRATION_BYTES, 0);
    check(!r.failed, "bsdthread_register");
    char *stack = map(1 << 20);
    r = call(SYS_bsdthread_create, (uint64_t)thread_main, 77, (uint64_t)stack + (1 << 19), (uint64_t)stack + (1 << 19),
             0x01000000, 0); // PTHREAD_START_CUSTOM
    if (!r.failed)
        for (uint64_t i = 0; i < 20000 && !thread_ran; ++i) (void)call(SYS_write, 1, 0, 0, 0, 0, 0);
    check(!r.failed && thread_ran == 77, "bsdthread_create");
}

// ---- Instructions ----

static int answer(void) { return 42; }

static void pointer_test(void) {
    uint64_t function = (uint64_t)answer, key = (uint64_t)&function, x;
    __asm__ volatile("mov x16, %1\n .inst 0xdac123f0\n mov %0, x16" : "=r"(x) : "r"(function) : "x16"); // paciza x16
    __asm__ volatile("mov x16, %1\n .inst 0xdac133f0\n mov %0, x16" : "=r"(x) : "r"(x) : "x16");        // autiza x16
    check(x == function, "paciza, autiza");
    // As dyld leaves a pointer it did not authenticate: signature bits above the address.
    __asm__ volatile("mov x16, %1\n mov x17, %2\n .inst 0xd73f0a11\n mov %0, x0" // blraa x16, x17
                     : "=r"(x) : "r"(function | 0x0012000000000000ull), "r"(key)
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "x18", "x30", "cc", "memory");
    check(x == 42, "blraa");
}

static void half_test(void) {
    float16x4_t a = vreinterpret_f16_u16(vdup_n_u16(0x3e00)), sum; // 1.5
    __asm__(".arch_extension fp16\n fadd %0.4h, %1.4h, %1.4h" : "=w"(sum) : "w"(a));
    uint16x8_t two_and_half;
    __asm__(".arch_extension fp16\n fmov %0.8h, #2.5" : "=w"(two_and_half));
    int32x4_t dot = vdupq_n_s32(1);
    int8x16_t two = vdupq_n_s8(2);
    __asm__(".arch_extension dotprod\n sdot %0.4s, %1.16b, %1.16b" : "+w"(dot) : "w"(two));
    uint8x16_t t = vdupq_n_u8(3), u;
    __asm__(".arch_extension sha3\n eor3 %0.16b, %1.16b, %1.16b, %1.16b" : "=w"(u) : "w"(t));
    check(vget_lane_u16(vreinterpret_u16_f16(sum), 3) == 0x4200 && vgetq_lane_u16(two_and_half, 7) == 0x4100, "half precision");
    check(vgetq_lane_s32(dot, 2) == 17, "dot product");
    check(vgetq_lane_u8(u, 9) == 3, "eor3");
}

#define AMX(op, r) __asm__ volatile("mov x0, %0\n .inst " #op : : "r"(r) : "x0", "memory")

static void matrix_test(void) {
    static _Alignas(128) float x[16], y[16], z[16];
    for (int i = 0; i < 16; ++i) x[i] = (float)(i + 1), y[i] = 2, z[i] = 0;
    __asm__ volatile("nop\n nop\n nop\n .inst 0x00201220" : : : "memory"); // set
    AMX(0x00201000, (uint64_t)x);                                     // ldx x0
    AMX(0x00201020, (uint64_t)y);                                     // ldy x0
    AMX(0x00201180, 0ull);                                            // fma32 x0: z[j][i] += x[i] * y[j]
    AMX(0x002010a0, (uint64_t)z);                                     // stz x0: row 0
    __asm__ volatile("nop\n nop\n nop\n .inst 0x00201221" : : : "memory"); // clr
    int ok = 1;
    for (int i = 0; i < 16; ++i) ok &= z[i] == 2 * (float)(i + 1);
    check(ok, "matrix coprocessor");
}

__attribute__((used, noinline)) static void start(uint64_t *sp) {
    uint64_t argc = sp[0];
    const char *const *argv = (const char *const *)(sp + 1);
    if (argc > 1 && argv[1][0] == 'c') { // run again by execve
        say("ok execve\n");
        call(SYS_exit, 5, 0, 0, 0, 0, 0);
    }
    if (argc > 2 && argv[1][0] == 'l') { // a Linux program, which this instance does not run
        const char *const next[] = {argv[2], 0};
        Result refused = call(SYS_execve, (uint64_t)argv[2], (uint64_t)next, (uint64_t)(next + 1), 0, 0, 0);
        check(refused.failed && refused.value == 8, "a Linux program is ENOEXEC");
        call(SYS_exit, failures ? 1 : 0, 0, 0, 0, 0, 0);
    }
    Result r = call(SYS_write, 99, 0, 0, 0, 0, 0);
    check(r.failed && r.value == 9, "a failed call: EBADF and the carry flag");
    pointer_test();
    half_test();
    matrix_test();
    signal_test();
    thread_test();
    r = call(SYS_fork, 0, 0, 0, 0, 0, 0);
    if (r.second) {
        const char *const next[] = {argv[0], "child", 0};
        call(SYS_execve, (uint64_t)argv[0], (uint64_t)next, (uint64_t)(next + 2), 0, 0, 0);
        call(SYS_exit, 6, 0, 0, 0, 0, 0);
    }
    uint32_t status = 0;
    Result w = call(SYS_wait4, r.value, (uint64_t)&status, 0, 0, 0, 0);
    check(!r.failed && w.value == r.value && status == 5 << 8, "fork, execve and wait4");
    call(SYS_exit, failures ? 1 : 0, 0, 0, 0, 0, 0);
}

__asm__(".text\n .global _start\n _start:\n mov x0, sp\n and sp, x0, #-16\n b start\n");
