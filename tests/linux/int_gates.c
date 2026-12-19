// The gates of the IDT as user mode reaches them in 64-bit code: INT n for every n (CD nn), INT3
// (CC), ICEBP (F1) and INTO (CE, not in 64-bit mode). For each, what the signal says: its number,
// si_code, the trap number and error code of its frame (Windows programs under Wine tell
// EXCEPTION_PRIV_INSTRUCTION from EXCEPTION_ACCESS_VIOLATION by the error code), si_addr and where
// the frame's rip is, both relative to the instruction. INT 0x80 is a 32-bit system call, made
// with a number no kernel has, so that only its ENOSYS is printed. The native run is what every
// engine must print (tests/linux/run.sh, tests/wasm/run.sh; runtime/refactor/37-ir.md, section 3.1).
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>

// Stub i, 16 bytes from stubs + 16 * i: CD i, then RET. After them: INT3, ICEBP and INTO with
// OF set and clear, each followed by RET.
__asm__(".text\n"
        ".balign 16\n"
        "int_gates_stubs:\n"
        ".set vector, 0\n"
        ".rept 256\n"
        ".balign 16\n"
        ".byte 0xcd, vector\n"
        "ret\n"
        ".set vector, vector + 1\n"
        ".endr\n"
        ".balign 16\n"
        "int_gates_int3: int3\n ret\n"
        ".balign 16\n"
        "int_gates_icebp: .byte 0xf1\n ret\n"
        ".balign 16\n"
        "int_gates_into: .byte 0xce\n ret\n"
        ".balign 16\n"
        "int_gates_ret: ret\n");

extern char int_gates_stubs[], int_gates_int3[], int_gates_icebp[], int_gates_into[], int_gates_ret[];

static volatile sig_atomic_t caught;
static struct {
    int signo, code;
    long long trapno, err;
    uintptr_t addr, rip;
} seen;

static void handler(int signo, siginfo_t *si, void *context) {
    ucontext_t *uc = context;
    seen.signo = signo;
    seen.code = si->si_code;
    seen.trapno = uc->uc_mcontext.gregs[REG_TRAPNO];
    seen.err = uc->uc_mcontext.gregs[REG_ERR];
    seen.addr = (uintptr_t)si->si_addr;
    seen.rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    caught = 1;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)int_gates_ret; // back to the stub's caller
}

static void show(const char *name, const char *at, long result) {
    if (!caught) {
        printf("%s: no signal, rax %ld\n", name, result);
        return;
    }
    long long addr = seen.addr ? (long long)(seen.addr - (uintptr_t)at) : 0;
    printf("%s: signal %d code %d trapno %lld err %#llx addr %s%+lld rip %+lld\n", name, seen.signo, seen.code,
           seen.trapno, seen.err, seen.addr ? "insn" : "0", addr, (long long)(seen.rip - (uintptr_t)at));
}

// The call skips the red zone, which the compiler may use, and keeps the flags (INTO reads OF).
static long run(const char *at, int overflow) {
    long rax = 0x7fffffff; // a 32-bit system call no kernel has, for INT 0x80
    caught = 0;
    memset(&seen, 0, sizeof seen);
    if (overflow) // INTO with OF set: 0x7f + 1
        __asm__ volatile("mov $0x7f, %%cl\n add $1, %%cl\n lea -128(%%rsp), %%rsp\n call *%1\n lea 128(%%rsp), %%rsp" : "+a"(rax) : "r"(at) : "rcx", "memory", "cc");
    else
        __asm__ volatile("xor %%ecx, %%ecx\n lea -128(%%rsp), %%rsp\n call *%1\n lea 128(%%rsp), %%rsp" : "+a"(rax) : "r"(at) : "rcx", "memory", "cc");
    return rax;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    int signals[] = {SIGSEGV, SIGBUS, SIGTRAP, SIGILL, SIGFPE};
    for (unsigned i = 0; i < sizeof signals / sizeof *signals; ++i) sigaction(signals[i], &sa, 0);
    setvbuf(stdout, 0, _IOLBF, 0);
    char name[32];
    for (int vector = 0; vector < 256; ++vector) {
        const char *at = int_gates_stubs + 16 * vector;
        snprintf(name, sizeof name, "int 0x%02x", vector);
        show(name, at, run(at, 0));
    }
    show("int3", int_gates_int3, run(int_gates_int3, 0));
    show("icebp", int_gates_icebp, run(int_gates_icebp, 0));
    show("into of=0", int_gates_into, run(int_gates_into, 0));
    show("into of=1", int_gates_into, run(int_gates_into, 1));
    return 0;
}
