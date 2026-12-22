// The gates of the IDT as user mode reaches them in 64-bit code: INT n for every n (CD nn), INT3
// (CC), ICEBP (F1) and INTO (CE, not in 64-bit mode). For each, what the signal says: its number,
// si_code, the trap number and error code of its frame (Wine's segv_handler reads the error code:
// with 0 any INT n is EXCEPTION_PRIV_INSTRUCTION, with the IDT entry's INT 0x2e is a system call in
// Wine 12; runtime/refactor/37-ir.md, section 3.1), si_addr and where
// the frame's rip is, both relative to the instruction. INT 0x80 is a 32-bit system call, made
// with a number no kernel has, so that only its ENOSYS is printed. Then the same instructions with
// prefixes before them: LOCK (#UD on all of them), the operand and address size, REP, segment
// overrides, REX, repeated prefixes, and so many that the instruction is longer than 15 bytes (#GP
// with error code 0). Last, two instructions whose ignored prefixes the translators once took for
// the instruction's: REX then REX, and a REX before a segment override the shadow engine drops. The
// native run is what every engine must print (tests/linux/run.sh,
// tests/wasm/run.sh; runtime/refactor/37-ir.md, sections 3.1 and 3.2).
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

// The prefixed forms: for each line of PREFIXES (its name, then the directive that puts the
// prefixes down), FORMS's instructions after them, each in a slot of 32 bytes followed by RET.
#define PREFIXES(X) \
    X("lock", ".byte 0xf0") \
    X("66", ".byte 0x66") \
    X("67", ".byte 0x67") \
    X("rep", ".byte 0xf3") \
    X("repne", ".byte 0xf2") \
    X("cs", ".byte 0x2e") \
    X("ds", ".byte 0x3e") \
    X("es", ".byte 0x26") \
    X("ss", ".byte 0x36") \
    X("fs", ".byte 0x64") \
    X("gs", ".byte 0x65") \
    X("rex", ".byte 0x40") \
    X("rex.w", ".byte 0x48") \
    X("rex.b", ".byte 0x41") \
    X("lock lock", ".byte 0xf0, 0xf0") \
    X("66 66", ".byte 0x66, 0x66") \
    X("rep repne", ".byte 0xf3, 0xf2") \
    X("lock 66", ".byte 0xf0, 0x66") \
    X("66 lock", ".byte 0x66, 0xf0") \
    X("rep lock", ".byte 0xf3, 0xf0") \
    X("fs gs cs", ".byte 0x64, 0x65, 0x2e") \
    X("rex.w lock", ".byte 0x48, 0xf0") \
    X("lock rex.w", ".byte 0xf0, 0x48") \
    X("rex.w 66", ".byte 0x48, 0x66") \
    X("66 rex.w", ".byte 0x66, 0x48") \
    X("12x66 lock", ".fill 12, 1, 0x66\n.byte 0xf0") \
    X("13x66", ".fill 13, 1, 0x66") \
    X("14x66", ".fill 14, 1, 0x66") \
    X("15x66", ".fill 15, 1, 0x66") \
    X("13x66 lock", ".fill 13, 1, 0x66\n.byte 0xf0") \
    X("14x rex.w", ".fill 14, 1, 0x48")
#define FORMS(X, p) X(p, "int3", "0xcc") X(p, "int 0x03", "0xcd, 0x03") X(p, "int 0x04", "0xcd, 0x04") \
    X(p, "int 0x2d", "0xcd, 0x2d") X(p, "int 0x2e", "0xcd, 0x2e") X(p, "int 0x80", "0xcd, 0x80") \
    X(p, "icebp", "0xf1") X(p, "into", "0xce")
#define FORM_STUB(prefixes, name, bytes) ".balign 32\n" prefixes "\n.byte " bytes "\nret\n"
#define FORM_NAME(prefixes, name, bytes) name,
#define PREFIX_STUBS(name, prefixes) FORMS(FORM_STUB, prefixes)
#define PREFIX_NAME(name, prefixes) name,
__asm__(".text\n"
        ".balign 32\n"
        "int_gates_prefixed:\n" PREFIXES(PREFIX_STUBS));
extern char int_gates_prefixed[];

// MOV RAX, 5 after an ignored REX.B (REX, then REX); MOV EAX, 1 with FS, an ignored REX.W and ES.
__asm__(".text\n"
        ".balign 16\n"
        "int_gates_rex_rex: .byte 0x41, 0x48, 0xb8\n .quad 5\n ret\n"
        ".balign 16\n"
        "int_gates_rex_segment: .byte 0x64, 0x48, 0x26, 0xb8\n .long 1\n ret\n");
extern char int_gates_rex_rex[], int_gates_rex_segment[];
static const char *const prefix_names[] = {PREFIXES(PREFIX_NAME)};
static const char *const form_names[] = {FORMS(FORM_NAME, )};
enum { NPREFIXES = sizeof prefix_names / sizeof *prefix_names, NFORMS = sizeof form_names / sizeof *form_names };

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
    for (int p = 0; p < NPREFIXES; ++p)
        for (int f = 0; f < NFORMS; ++f) {
            const char *at = int_gates_prefixed + 32 * (p * NFORMS + f);
            char line[64];
            snprintf(line, sizeof line, "%s %s", prefix_names[p], form_names[f]);
            show(line, at, run(at, 0));
        }
    show("rex.b rex.w mov rax, 5", int_gates_rex_rex, run(int_gates_rex_rex, 0));
    show("fs rex.w es mov eax, 1", int_gates_rex_segment, run(int_gates_rex_segment, 0));
    return 0;
}
