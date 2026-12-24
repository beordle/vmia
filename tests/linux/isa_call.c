// AArch64 code on the threads of an x86-64 process, through /dev/vmia-isa (vmia run --isa aarch64;
// runtime/core/fs/isa_abi.h, runtime/refactor/60-native-bridge.md). The device is VMIA's alone, so
// no native run says what is right: the expected values are stated here, and what the functions
// that only compute return is printed ("mix ...", "collatz ...") for run.sh to compare with the
// same functions run as an AArch64 program under qemu-aarch64 (isa_arm.c, isa_values.h).
//
// Without --isa the device is not there: the program says so ("isa_call: no /dev/vmia-isa") and
// exits 0. `isa_call --bench N` times N calls of an empty AArch64 function instead.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "isa_abi.h"
#include "isa_arm.h"
#include "isa_values.h"

// The blob run.sh made of isa_arm.c (ISA_BLOB names the file).
__asm__(".section .rodata\n"
        ".balign 16\n"
        ".globl isa_blob\nisa_blob:\n"
        ".incbin \"" ISA_BLOB "\"\n"
        ".globl isa_blob_end\nisa_blob_end:\n"
        ".text\n");
extern const unsigned char isa_blob[], isa_blob_end[];

#define CHECK(condition)                                                                 \
    do {                                                                                 \
        if (!(condition)) {                                                              \
            fprintf(stderr, "isa_call: %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

static int device = -1;
static unsigned char *code; // the blob, mapped from a file, readable and executable
static uint64_t function(unsigned which) {
    uint64_t offset;
    memcpy(&offset, code + 8 * which, sizeof(offset));
    return (uint64_t)(uintptr_t)code + offset;
}

// A thread's AArch64 side: a stack, and the state of the call it is in.
enum { ARM_STACK = 256 * 1024 };
typedef struct {
    unsigned char *stack;
    uint64_t sp; // where the next call's stack starts (lower inside a nested call)
    unsigned signals; // VMIA_ISA_EXIT_SIGNAL returns seen
} Arm;
static __thread Arm arm;

static void arm_init(void) {
    if (arm.stack) return;
    arm.stack = mmap(NULL, ARM_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(arm.stack != MAP_FAILED);
    arm.sp = (uint64_t)(uintptr_t)arm.stack + ARM_STACK;
}

static void arm_prepare(struct vmia_isa_run *run, unsigned which) {
    arm_init();
    memset(run, 0, sizeof(*run));
    run->size = sizeof(*run);
    run->pc = function(which);
    run->sp = arm.sp;
    run->x[30] = function(ARM_RETURN);
}

// Runs until the code leaves for a reason of its own: a signal's return runs the same state again.
static uint32_t arm_run(struct vmia_isa_run *run) {
    for (;;) {
        CHECK(ioctl(device, VMIA_ISA_RUN, run) == 0);
        if (run->exit_reason != VMIA_ISA_EXIT_SIGNAL) return run->exit_reason;
        ++arm.signals;
    }
}

// Runs a function to its return, where the stack pointer is `sp` again, the one it was called with: x0.
static uint64_t arm_finish_at(struct vmia_isa_run *run, uint64_t sp) {
    CHECK(arm_run(run) == VMIA_ISA_EXIT_HVC);
    if (run->exit_info || run->pc != function(ARM_RETURN) + 4 || run->sp != sp) {
        fprintf(stderr, "isa_call: left with hvc #%u at %#llx (sp %#llx, expected %#llx)\n", run->exit_info,
                (unsigned long long)run->pc, (unsigned long long)run->sp, (unsigned long long)sp);
        exit(1);
    }
    return run->x[0];
}

static uint64_t arm_finish(struct vmia_isa_run *run) { return arm_finish_at(run, run->sp); }

static uint64_t arm_call(unsigned which, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f,
                         uint64_t g, uint64_t h) {
    struct vmia_isa_run run;
    arm_prepare(&run, which);
    uint64_t args[8] = {a, b, c, d, e, f, g, h};
    memcpy(run.x, args, sizeof(args));
    return arm_finish(&run);
}

static void put_double(struct vmia_isa_run *run, unsigned v, double value) { memcpy(run->v[v], &value, sizeof(value)); }
static void put_float(struct vmia_isa_run *run, unsigned v, float value) { memcpy(run->v[v], &value, sizeof(value)); }

// The functions that only compute, with their own types (isa_values.h).
static uint64_t mix(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
    return arm_call(ARM_MIX, a, b, c, d, e, f, g, h);
}
static uint64_t collatz(uint64_t n) { return arm_call(ARM_COLLATZ, n, 0, 0, 0, 0, 0, 0, 0); }
static double poly(double x, double y, float z, int n) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_POLY);
    put_double(&run, 0, x);
    put_double(&run, 1, y);
    put_float(&run, 2, z);
    run.x[0] = (uint32_t)n;
    arm_finish(&run);
    double value;
    memcpy(&value, run.v[0], sizeof(value));
    return value;
}
static float fsum(float a, float b, float c, float d, float e, float f, float g, float h) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_FSUM);
    float args[8] = {a, b, c, d, e, f, g, h};
    for (unsigned i = 0; i < 8; ++i) put_float(&run, i, args[i]);
    arm_finish(&run);
    float value;
    memcpy(&value, run.v[0], sizeof(value));
    return value;
}
static uint64_t bytes(const uint8_t *data, size_t count) {
    return arm_call(ARM_BYTES, (uint64_t)(uintptr_t)data, count, 0, 0, 0, 0, 0, 0);
}

static void test_info(void) {
    struct vmia_isa_info info;
    memset(&info, 0xff, sizeof(info));
    CHECK(ioctl(device, VMIA_ISA_INFO, &info) == 0);
    CHECK(info.version == VMIA_ISA_VERSION && info.isas == VMIA_ISA_AARCH64);
    CHECK(info.hwcap & 1 /* HWCAP_FP */ && info.hwcap & 2 /* HWCAP_ASIMD */);
    CHECK(info.page_size == (uint32_t)sysconf(_SC_PAGESIZE) && info.min_signal_stack >= 4096);
    for (unsigned i = 0; i < 4; ++i) CHECK(info.reserved[i] == 0);
    struct stat st;
    CHECK(fstat(device, &st) == 0 && S_ISCHR(st.st_mode));
    char byte = 0;
    CHECK(read(device, &byte, 1) < 0 && errno == EINVAL);
    CHECK(write(device, &byte, 1) < 0 && errno == EINVAL);
    CHECK(ioctl(device, 0xB7FF, &info) < 0 && errno == ENOTTY);
    CHECK(ioctl(device, VMIA_ISA_INFO, (void *)8) < 0 && errno == EFAULT);
}

// Every refusal of VMIA_ISA_RUN and VMIA_ISA_SETUP.
static void test_refusals(void) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_EMPTY);
    run.size = sizeof(run) - 8;
    CHECK(ioctl(device, VMIA_ISA_RUN, &run) < 0 && errno == EINVAL);
    arm_prepare(&run, ARM_EMPTY);
    run.flags = 1;
    CHECK(ioctl(device, VMIA_ISA_RUN, &run) < 0 && errno == EINVAL);
    arm_prepare(&run, ARM_EMPTY);
    run.reserved = 1;
    CHECK(ioctl(device, VMIA_ISA_RUN, &run) < 0 && errno == EINVAL);
    arm_prepare(&run, ARM_EMPTY);
    run.pstate = 0x3c5; // EL1h, masks set: nothing but NZCV is the caller's
    CHECK(ioctl(device, VMIA_ISA_RUN, &run) < 0 && errno == EINVAL);
    CHECK(ioctl(device, VMIA_ISA_RUN, (void *)16) < 0 && errno == EFAULT);
    // A structure the kernel can read and not write.
    long page = sysconf(_SC_PAGESIZE);
    struct vmia_isa_run *fixed = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(fixed != MAP_FAILED);
    arm_prepare(fixed, ARM_EMPTY);
    CHECK(mprotect(fixed, (size_t)page, PROT_READ) == 0);
    CHECK(ioctl(device, VMIA_ISA_RUN, fixed) < 0 && errno == EFAULT);
    CHECK(munmap(fixed, (size_t)page) == 0);
    struct vmia_isa_setup setup = {.size = sizeof(setup) + 8};
    CHECK(ioctl(device, VMIA_ISA_SETUP, &setup) < 0 && errno == EINVAL);
    setup = (struct vmia_isa_setup){.size = sizeof(setup), .flags = 2};
    CHECK(ioctl(device, VMIA_ISA_SETUP, &setup) < 0 && errno == EINVAL);
    CHECK(ioctl(device, VMIA_ISA_SETUP, NULL) < 0 && errno == EFAULT);
    // AArch64 code cannot ask for AArch64 code: the request from inside a run is refused, and the
    // run goes on.
    arm_prepare(&run, ARM_EMPTY);
    struct vmia_isa_run inner = run;
    CHECK((int64_t)arm_call(ARM_SVC, 29 /* ioctl */, (uint64_t)device, VMIA_ISA_RUN, (uint64_t)(uintptr_t)&inner, 0, 0,
                            0, 0) == -EBUSY);
    // pc and sp are not looked at: a pc that is no code is a fault of the run (test_fault).
}

// The registers a function must keep, the stack pointer, TPIDR_EL0 and FPCR, in and out.
static void test_state(void) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_MIX);
    for (unsigned i = 0; i < 8; ++i) run.x[i] = i + 1;
    for (unsigned i = 19; i < 30; ++i) run.x[i] = 0x1900000000000000ull + i;
    for (unsigned i = 8; i < 16; ++i) put_double(&run, i, 1000.5 + i);
    run.tpidr_el0 = 0x7654321000ull;
    struct vmia_isa_run before = run;
    arm_finish(&run);
    for (unsigned i = 19; i < 30; ++i) CHECK(run.x[i] == before.x[i]);
    for (unsigned i = 8; i < 16; ++i) CHECK(!memcmp(run.v[i], before.v[i], 8));
    CHECK(run.tpidr_el0 == before.tpidr_el0 && run.sp == before.sp);
    // TPIDR_EL0 and FPCR as the code reads them.
    arm_prepare(&run, ARM_TLS);
    run.tpidr_el0 = 0x1000000000ull;
    run.fpcr = 1u << 22; // RMode: toward plus infinity
    CHECK(arm_finish(&run) == 0x1000000000ull + (1u << 22));
    CHECK(run.fpcr == 1u << 22);
    // The flags leave with an exit and come back as the caller left them.
    arm_prepare(&run, ARM_FLAGS);
    run.x[0] = 5;
    run.x[1] = 9; // 5 - 9: N set, C clear
    CHECK(arm_run(&run) == VMIA_ISA_EXIT_HVC && run.exit_info == 2);
    CHECK(run.pstate == 0x80000000ull);
    run.pstate = 0x60000000ull; // Z and C
    CHECK(arm_finish(&run) == 6);
}

// The caller's own registers across the request: the vector registers and MXCSR are the x86-64
// thread's, which the AArch64 code's run does not touch.
static void test_caller_state(void) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_POLY);
    put_double(&run, 0, 1.5);
    put_double(&run, 1, 2.5);
    put_float(&run, 2, 3.5f);
    run.x[0] = 9;
    uint64_t in[2] = {0x1122334455667788ull, 0x99aabbccddeeff00ull}, out[2] = {0, 0};
    uint32_t mxcsr = 0x1f80 | 3u << 13, mxcsr_out = 0, saved = 0; // round toward zero
    long result = SYS_ioctl;
    register void *argument __asm__("rdx") = &run;
    __asm__ volatile("stmxcsr %[saved]\n"
                     "ldmxcsr %[mxcsr]\n"
                     "movdqu %[in], %%xmm15\n"
                     "movdqu %[in], %%xmm0\n"
                     "syscall\n"
                     "pxor %%xmm0, %%xmm15\n"
                     "movdqu %%xmm15, %[out]\n"
                     "stmxcsr %[mxcsr_out]\n"
                     "ldmxcsr %[saved]\n"
                     : "+a"(result), [out] "=m"(out), [mxcsr_out] "=m"(mxcsr_out), [saved] "+m"(saved)
                     : "D"((long)device), "S"((long)VMIA_ISA_RUN), "r"(argument), [in] "m"(in), [mxcsr] "m"(mxcsr)
                     : "rcx", "r11", "xmm0", "xmm15", "memory", "cc");
    CHECK(result == 0 && run.exit_reason == VMIA_ISA_EXIT_HVC && run.exit_info == 0);
    CHECK(out[0] == 0 && out[1] == 0);
    CHECK((mxcsr_out & 0xffc0) == mxcsr);
}

// System calls made in AArch64 code are AArch64's: its numbers, its structures.
static void test_system(void) {
    int out[2];
    CHECK(pipe(out) == 0);
    static const char text[] = "written by AArch64 code\n";
    long pid = 0, tid = 0;
    enum { WORDS = 3 * 4096 / 4 };
    long expected = 0;
    for (long i = 0; i < WORDS; ++i) expected += (uint32_t)(i * 7 + 1);
    long sum = (long)arm_call(ARM_SYSTEM, (uint64_t)out[1], (uint64_t)(uintptr_t)text, sizeof(text) - 1,
                              (uint64_t)(uintptr_t)&pid, (uint64_t)(uintptr_t)&tid, 0, 0, 0);
    CHECK(sum == expected);
    CHECK(pid == getpid() && tid == syscall(SYS_gettid));
    char got[64];
    CHECK(read(out[0], got, sizeof(got)) == (ssize_t)sizeof(text) - 1 && !memcmp(got, text, sizeof(text) - 1));
    close(out[0]);
    close(out[1]);
    // fstat: AArch64's struct stat has st_mode at 16 and a 32-bit st_nlink at 20, x86-64's a 64-bit
    // st_nlink at 16 and st_mode at 24.
    int file = open("/proc/self/exe", O_RDONLY);
    CHECK(file >= 0);
    struct stat st;
    CHECK(fstat(file, &st) == 0);
    struct {
        uint64_t dev, ino;
        uint32_t mode, nlink, uid, gid;
        uint64_t rdev, pad1;
        int64_t size;
        int32_t blksize, pad2;
        int64_t blocks;
        int64_t times[6];
        uint32_t unused[2];
    } a64;
    _Static_assert(sizeof(a64) == 128, "AArch64's struct stat");
    memset(&a64, 0x5a, sizeof(a64));
    CHECK(arm_call(ARM_FSTAT, (uint64_t)file, (uint64_t)(uintptr_t)&a64, 0, 0, 0, 0, 0, 0) == 0);
    CHECK(a64.dev == st.st_dev && a64.ino == st.st_ino && a64.mode == st.st_mode && a64.nlink == st.st_nlink);
    CHECK(a64.uid == st.st_uid && a64.gid == st.st_gid && a64.size == st.st_size && a64.blksize == st.st_blksize);
    CHECK(a64.blocks == st.st_blocks && a64.times[2] == st.st_mtim.tv_sec && a64.times[3] == st.st_mtim.tv_nsec);
    CHECK(S_ISREG(a64.mode));
    close(file);
    // A number that is one call on x86-64 and another on AArch64: 39 is getpid there, umount2 here.
    CHECK((int64_t)arm_call(ARM_SVC, 172 /* getpid */, 0, 0, 0, 0, 0, 0, 0) == getpid());
    CHECK((int64_t)arm_call(ARM_SVC, 39 /* umount2 */, 0, 0, 0, 0, 0, 0, 0) != getpid());
    CHECK((int64_t)arm_call(ARM_SVC, 9999, 0, 0, 0, 0, 0, 0, 0) == -ENOSYS);
    // What goes on from the caller's registers has no AArch64 form here: clone, execve.
    CHECK((int64_t)arm_call(ARM_SVC, 220 /* clone */, SIGCHLD, 0, 0, 0, 0, 0, 0) == -ENOSYS);
    CHECK((int64_t)arm_call(ARM_SVC, 221 /* execve */, 0, 0, 0, 0, 0, 0, 0) == -ENOSYS);
}

// Calls the caller answers (VMIA_ISA_SETUP).
static void test_forward(void) {
    struct vmia_isa_setup setup = {.size = sizeof(setup)};
    setup.forward[174 / 64] |= 1ull << (174 % 64); // getuid
    setup.forward[500 / 64] |= 1ull << (500 % 64); // no call at all
    CHECK(ioctl(device, VMIA_ISA_SETUP, &setup) == 0);
    struct vmia_isa_run run;
    for (int which = 0; which < 2; ++which) {
        uint64_t number = which ? 500 : 174;
        arm_prepare(&run, ARM_SVC);
        run.x[0] = number;
        run.x[1] = 11;
        run.x[2] = 22;
        CHECK(arm_run(&run) == VMIA_ISA_EXIT_SYSCALL && run.exit_addr == number);
        CHECK(run.x[8] == number && run.x[0] == 11 && run.x[1] == 22);
        run.x[0] = 4242 + number; // the caller's answer
        CHECK(arm_finish(&run) == 4242 + number);
    }
    CHECK((int64_t)arm_call(ARM_SVC, 172, 0, 0, 0, 0, 0, 0, 0) == getpid()); // not forwarded
    setup = (struct vmia_isa_setup){.size = sizeof(setup)};
    CHECK(ioctl(device, VMIA_ISA_SETUP, &setup) == 0);
    CHECK((int64_t)arm_call(ARM_SVC, 174, 0, 0, 0, 0, 0, 0, 0) == getuid());
}

// x86 -> AArch64 -> hvc -> x86 -> AArch64 -> ... -> return -> x86 -> AArch64 -> return: each level's
// run waits in its own structure while the level below runs on the stack under it.
static uint64_t nest(unsigned depth, uint64_t value) {
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_NEST);
    run.x[0] = value;
    CHECK(arm_run(&run) == VMIA_ISA_EXIT_HVC);
    CHECK(run.exit_info == 1 && run.x[0] == value && run.x[19] == value);
    CHECK(run.pc == function(ARM_NEST_AFTER) && run.sp == arm.sp - 32);
    uint64_t outer = arm.sp;
    arm.sp = run.sp - 64;
    uint64_t answer = depth ? nest(depth - 1, value + 1) : collatz(27);
    arm.sp = outer;
    run.x[0] = answer;
    uint64_t result = arm_finish_at(&run, outer);
    CHECK(result == 3 * answer + value);
    return result;
}

static void test_nest(void) {
    CHECK(nest(0, 1000) == 3 * 111 + 1000);
    CHECK(nest(3, 7) == 3 * (3 * (3 * (3 * 111 + 10) + 9) + 8) + 7);
}

// A fault of the AArch64 code: the run returns with what faulted, and the signal is the thread's,
// raised as Linux raises it, to the x86-64 handler, before the request returns.
static volatile sig_atomic_t faults;
static void *volatile fault_address;
static volatile int fault_signal, fault_code;
static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)context;
    ++faults;
    fault_signal = signal;
    fault_code = info->si_code;
    fault_address = info->si_addr;
}

static void expect_fault(struct vmia_isa_run *run, int signal, int code, uint64_t address, uint64_t pc) {
    int before = faults;
    CHECK(ioctl(device, VMIA_ISA_RUN, run) == 0);
    if (run->exit_reason != VMIA_ISA_EXIT_FAULT || run->exit_info != ((uint32_t)signal | (uint32_t)code << 16) ||
        run->exit_addr != address || run->pc != pc)
        fprintf(stderr, "isa_call: left for %u with %#x at %#llx, pc %#llx; expected signal %d code %d at %#llx, pc %#llx\n",
                run->exit_reason, run->exit_info, (unsigned long long)run->exit_addr, (unsigned long long)run->pc, signal,
                code, (unsigned long long)address, (unsigned long long)pc);
    CHECK(run->exit_reason == VMIA_ISA_EXIT_FAULT);
    CHECK(run->exit_info == ((uint32_t)signal | (uint32_t)code << 16));
    CHECK(run->exit_addr == address && run->pc == pc);
    CHECK(faults == before + 1 && fault_signal == signal && fault_code == code);
    CHECK((uint64_t)(uintptr_t)fault_address == address);
}

static void test_fault(void) {
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO}, old[3];
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGSEGV, &action, &old[0]) == 0 && sigaction(SIGILL, &action, &old[1]) == 0 &&
          sigaction(SIGTRAP, &action, &old[2]) == 0);
    struct vmia_isa_run run;
    // A load from an address with nothing mapped.
    arm_prepare(&run, ARM_LOAD);
    run.x[0] = 0x10;
    expect_fault(&run, SIGSEGV, SEGV_MAPERR, 0x10, function(ARM_LOAD));
    // The process goes on, and so can the run: with an address that is there.
    uint64_t word = 0x0123456789abcdefull;
    run.x[0] = (uint64_t)(uintptr_t)&word;
    CHECK(arm_finish(&run) == word);
    // A load from a page with no access.
    long page = sysconf(_SC_PAGESIZE);
    uint32_t *words = mmap(NULL, 2 * (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(words != MAP_FAILED);
    words[0] = 0x00000000u; // udf #0
    words[1] = 0xd4200020u; // brk #1
    CHECK(mprotect(words, (size_t)page, PROT_READ | PROT_EXEC) == 0);
    CHECK(mprotect((char *)words + page, (size_t)page, PROT_NONE) == 0);
    arm_prepare(&run, ARM_LOAD);
    run.x[0] = (uint64_t)(uintptr_t)words + (uint64_t)page + 24;
    expect_fault(&run, SIGSEGV, SEGV_ACCERR, run.x[0], function(ARM_LOAD));
    // A pc with nothing mapped, an instruction that is none, a breakpoint.
    arm_prepare(&run, ARM_EMPTY);
    run.pc = 0x2000;
    expect_fault(&run, SIGSEGV, SEGV_MAPERR, 0x2000, 0x2000);
    arm_prepare(&run, ARM_EMPTY);
    run.pc = (uint64_t)(uintptr_t)words;
    expect_fault(&run, SIGILL, ILL_ILLOPC, run.pc, run.pc);
    arm_prepare(&run, ARM_EMPTY);
    run.pc = (uint64_t)(uintptr_t)words + 4;
    expect_fault(&run, SIGTRAP, TRAP_BRKPT, run.pc, run.pc);
    CHECK(munmap(words, 2 * (size_t)page) == 0);
    CHECK(collatz(97) == 118);
    CHECK(sigaction(SIGSEGV, &old[0], NULL) == 0 && sigaction(SIGILL, &old[1], NULL) == 0 &&
          sigaction(SIGTRAP, &old[2], NULL) == 0);
}

// AArch64 code changes x86-64 code that has run, in a page both may write: the x86-64 engine watches
// the writes to a writable page it translated from, whoever makes them, so the next call runs the new
// code.
static void test_write_code(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *x86 = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(x86 != MAP_FAILED);
    static const unsigned char body[] = {0xb8, 0, 0, 0, 0, 0xc3}; // mov eax, imm32; ret
    memcpy(x86 + 3, body, sizeof(body)); // the immediate is a word of its own, at 4
    int (*returns)(void);
    void *entry = x86 + 3;
    memcpy(&returns, &entry, sizeof(returns));
    for (uint32_t value = 1; value <= 20; ++value) {
        arm_call(ARM_STORE, (uint64_t)(uintptr_t)(x86 + 4), value, 0, 0, 0, 0, 0, 0);
        for (int i = 0; i < 200; ++i) CHECK(returns() == (int)value);
    }
    CHECK(munmap(x86, page) == 0);
}

// A signal that arrives while the thread runs AArch64 code is the x86-64 handler's: the run returns
// (VMIA_ISA_EXIT_SIGNAL), the handler runs on the thread's x86-64 state, and the same structure
// run again goes on where the code was.
static volatile uint32_t stop;
static volatile sig_atomic_t alarms;
static int alarm_pipe = -1;
static void on_alarm(int signal) {
    (void)signal;
    ++alarms;
    stop = 1;
    // A handler may run AArch64 code of its own, while the run it interrupted waits in its structure.
    uint64_t sp = arm.sp;
    arm.sp -= ARM_STACK / 2;
    CHECK(collatz(27) == 111);
    arm.sp = sp;
    if (alarm_pipe >= 0) CHECK(write(alarm_pipe, "r", 1) == 1);
}

static void alarm_in(int milliseconds, int flags) {
    struct sigaction action = {.sa_handler = on_alarm, .sa_flags = flags};
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGALRM, &action, NULL) == 0);
    struct itimerval timer = {.it_value = {.tv_usec = milliseconds * 1000}};
    CHECK(setitimer(ITIMER_REAL, &timer, NULL) == 0);
}

static void test_signal(void) {
    // In code that spins.
    unsigned before = arm.signals;
    int ran = alarms;
    stop = 0;
    alarm_in(50, 0);
    CHECK(arm_call(ARM_SPIN, (uint64_t)(uintptr_t)&stop, (uint64_t)-1, 0, 0, 0, 0, 0, 0) == 0);
    CHECK(alarms == ran + 1 && arm.signals > before);
    // In a system call that blocks: a handler without SA_RESTART makes it return EINTR to the code.
    int ends[2];
    CHECK(pipe(ends) == 0);
    char byte = 0;
    before = arm.signals;
    alarm_in(50, 0);
    CHECK((int64_t)arm_call(ARM_SPIN, (uint64_t)(uintptr_t)&stop, (uint64_t)ends[0], (uint64_t)(uintptr_t)&byte, 0, 0, 0,
                            0, 0) == -EINTR);
    CHECK(alarms == ran + 2 && arm.signals > before);
    // With SA_RESTART the call starts again, and returns what the handler wrote.
    alarm_pipe = ends[1];
    before = arm.signals;
    alarm_in(50, SA_RESTART);
    CHECK(arm_call(ARM_SPIN, (uint64_t)(uintptr_t)&stop, (uint64_t)ends[0], (uint64_t)(uintptr_t)&byte, 0, 0, 0, 0, 0) ==
          1);
    CHECK(byte == 'r' && alarms == ran + 3 && arm.signals > before);
    alarm_pipe = -1;
    close(ends[0]);
    close(ends[1]);
    signal(SIGALRM, SIG_DFL);
}

// Code that changes between runs: what was translated of the old does not run.
static void test_code_change(void) {
    long page = sysconf(_SC_PAGESIZE);
    uint32_t *words = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(words != MAP_FAILED);
    for (uint32_t value = 1; value <= 3; ++value) {
        CHECK(mprotect(words, (size_t)page, PROT_READ | PROT_WRITE) == 0);
        words[0] = 0x52800000u | value << 5; // mov w0, #value
        words[1] = 0xd65f03c0u;              // ret
        CHECK(mprotect(words, (size_t)page, PROT_READ | PROT_EXEC) == 0);
        struct vmia_isa_run run;
        arm_prepare(&run, ARM_EMPTY);
        run.pc = (uint64_t)(uintptr_t)words;
        CHECK(arm_finish(&run) == value);
    }
    // Unmapped, and another mapping at the same address with other code.
    CHECK(munmap(words, (size_t)page) == 0);
    uint32_t *again = mmap(words, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(again == words);
    again[0] = 0x52800000u | 77u << 5;
    again[1] = 0xd65f03c0u;
    CHECK(mprotect(again, (size_t)page, PROT_READ | PROT_EXEC) == 0);
    struct vmia_isa_run run;
    arm_prepare(&run, ARM_EMPTY);
    run.pc = (uint64_t)(uintptr_t)again;
    CHECK(arm_finish(&run) == 77);
    CHECK(munmap(again, (size_t)page) == 0);
}

// Two threads in AArch64 code at once, each with its own state.
static pthread_barrier_t barrier;
static void *thread_main(void *argument) {
    uint64_t seed = (uint64_t)(uintptr_t)argument;
    pthread_barrier_wait(&barrier);
    for (unsigned round = 0; round < 300; ++round) {
        CHECK(collatz(837799) == 524);
        CHECK((pid_t)arm_call(ARM_SVC, 178 /* gettid */, 0, 0, 0, 0, 0, 0, 0) == (pid_t)syscall(SYS_gettid));
        struct vmia_isa_run run;
        arm_prepare(&run, ARM_TLS);
        run.tpidr_el0 = seed << 32 | round;
        CHECK(arm_finish(&run) == (seed << 32 | round));
        CHECK(nest(1, seed + round) == 3 * (3 * 111 + seed + round + 1) + seed + round);
    }
    return NULL;
}

static void test_threads(void) {
    pthread_t threads[2];
    CHECK(pthread_barrier_init(&barrier, NULL, 3) == 0);
    for (uintptr_t i = 0; i < 2; ++i) CHECK(pthread_create(&threads[i], NULL, thread_main, (void *)(i + 1)) == 0);
    thread_main((void *)3);
    for (unsigned i = 0; i < 2; ++i) CHECK(pthread_join(threads[i], NULL) == 0);
    pthread_barrier_destroy(&barrier);
}

// fork with the device open: the child runs AArch64 code through the descriptor it inherited, as
// itself; so does the parent afterwards.
static void test_fork(void) {
    uint64_t expected = mix(1, 2, 3, 4, 5, 6, 7, 8);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(mix(1, 2, 3, 4, 5, 6, 7, 8) == expected && collatz(97) == 118);
        CHECK((pid_t)arm_call(ARM_SVC, 172 /* getpid */, 0, 0, 0, 0, 0, 0, 0) == getpid());
        CHECK(nest(2, 40) == 3 * (3 * (3 * 111 + 42) + 41) + 40);
        _exit(0);
    }
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(mix(1, 2, 3, 4, 5, 6, 7, 8) == expected);
    CHECK((pid_t)arm_call(ARM_SVC, 172, 0, 0, 0, 0, 0, 0, 0) == getpid());
}

// execve after AArch64 code ran: the new program starts with none of it, and runs its own.
static void test_exec(void) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(collatz(97) == 118);
        execl("/proc/self/exe", "isa_call", "--after-exec", (char *)NULL);
        _exit(9);
    }
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static double seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

// What one x86-64 -> AArch64 -> x86-64 round trip costs: an empty function, and beside it the
// device's cheapest request (VMIA_ISA_INFO) and a getppid.
static void bench(long count) {
    struct vmia_isa_run run;
    struct vmia_isa_info info;
    arm_call(ARM_EMPTY, 0, 0, 0, 0, 0, 0, 0, 0);
    for (int pass = 0; pass < 3; ++pass) {
        double start = seconds();
        for (long i = 0; i < count; ++i) {
            arm_prepare(&run, ARM_EMPTY);
            if (ioctl(device, VMIA_ISA_RUN, &run) || run.exit_reason != VMIA_ISA_EXIT_HVC) CHECK(!"run");
        }
        double call = seconds();
        for (long i = 0; i < count; ++i)
            if (ioctl(device, VMIA_ISA_INFO, &info)) CHECK(!"info");
        double asked = seconds();
        for (long i = 0; i < count; ++i) (void)syscall(SYS_getppid);
        double end = seconds();
        printf("round trip %.0f ns, VMIA_ISA_INFO %.0f ns, getppid %.0f ns\n", (call - start) / (double)count * 1e9,
               (asked - call) / (double)count * 1e9, (end - asked) / (double)count * 1e9);
    }
}

int main(int argc, char **argv) {
    device = open(VMIA_ISA_DEVICE, O_RDWR | O_CLOEXEC);
    if (device < 0 && errno == ENOENT) {
        puts("isa_call: no /dev/vmia-isa");
        return 0;
    }
    CHECK(device >= 0);
    // The code as a program has it: a file's pages, readable and executable. `--code FILE` maps that
    // file (the same blob, which run.sh made) in place of a copy this run writes: a file that is the
    // same at the next run, as a library's is.
    size_t size = (size_t)(isa_blob_end - isa_blob);
    int file;
    if (argc >= 3 && !strcmp(argv[1], "--code")) {
        file = open(argv[2], O_RDONLY);
        CHECK(file >= 0);
        argc -= 2;
        argv += 2;
    } else {
        char path[] = "/tmp/isa_call.XXXXXX";
        file = mkstemp(path);
        CHECK(file >= 0 && unlink(path) == 0);
        CHECK(write(file, isa_blob, size) == (ssize_t)size);
    }
    code = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, file, 0);
    CHECK(code != MAP_FAILED && !memcmp(code, isa_blob, size));
    close(file);
    if (argc == 2 && !strcmp(argv[1], "--after-exec")) { // test_exec's
        CHECK(collatz(97) == 118 && nest(1, 2) == 3 * (3 * 111 + 3) + 2);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--hold")) { // for a snapshot to be refused: in AArch64 code until killed
        puts("isa_call: holding");
        fflush(stdout);
        stop = 0;
        arm_call(ARM_SPIN, (uint64_t)(uintptr_t)&stop, (uint64_t)-1, 0, 0, 0, 0, 0, 0);
        return 1;
    }
    if (argc == 3 && !strcmp(argv[1], "--bench")) {
        bench(atol(argv[2]));
        return 0;
    }
    test_info();
    isa_values(mix, collatz, poly, fsum, bytes);
    fflush(stdout);
    test_state();
    test_caller_state();
    test_refusals();
    test_system();
    test_forward();
    test_nest();
    test_fault();
    test_write_code();
    test_signal();
    test_code_change();
    test_threads();
    test_fork();
    test_exec();
    puts("isa_call: ok");
    return 0;
}
