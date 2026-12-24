// How the CPU fetches an instruction before it runs it: its length first. One longer than 15 bytes
// is #GP(0) (SIGSEGV, error code 0) whatever its opcode, also one the CPU would refuse with #UD at
// 15 bytes or fewer; one cut short by memory that cannot be executed is a page fault at the first
// byte that cannot (SIGSEGV with si_addr there, trap 14, SEGV_ACCERR or SEGV_MAPERR as Linux finds
// the memory, the error code's P bit set for a mapping that may be accessed somehow), also where
// the bytes before it are no instruction; one that goes on into another executable mapping runs.
//
// First, encodings an Intel CPU refuses, after 8 to 15 CS prefixes, so that the line where #UD
// becomes #GP says how long the CPU takes each to be (runtime/arch/x86_64/decode.c says what it
// found). Then instructions at the end of a page, the next one not mapped, PROT_NONE, readable or
// executable (another mapping), the last also from a page of code and data written often, and
// jumps into such pages. The native run is what every engine must print (tests/linux/run.sh,
// tests/wasm/run.sh; runtime/refactor/37-ir.md, section 3.3).
//
// 15 bytes at the end of a page that do not end an instruction: #GP(0) on most CPUs, but some fetch
// the 16th byte first and fault there where it cannot be executed (an Intel Ice Lake server or
// Cascade Lake, family 6 model 0x6a and 0x55). The engines follow the model the guest is shown, its CPUID leaf 1 (the host's,
// which the native run sees too): abi/cpu_model.h, guest_cpu_x86_fetches_16th_byte.
//
// The lengths of encodings a CPU refuses are its vendor's: those here were measured on Intel's, which
// the decoder follows, so where CPUID leaf 0 names another vendor (natively and in the guest, which
// is shown the host's) those checks print that they were skipped rather than another CPU's lengths.
//
// 8F with an XOP map after it (8 to 10) is POP r/m with a reg that is not 0 on an Intel CPU, #UD
// at POP's length, also where the next page cannot be executed; on an AMD one it is XOP's prefix,
// which the shadow engine decodes for a guest of AMD's (decode.h, X86_DECODE_AS_AMD).
//
// Left out: 3DNow! (0F 0F), which the decoder takes as AMD's CPUs that have it do, where an Intel
// CPU's length is 2 bytes; and AVX encodings at 15 bytes or fewer, which run natively and are #UD
// under --cpu x86-64-v2.
#define _GNU_SOURCE
#include <cpuid.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

__asm__(".text\n"
        "insn_fetch_ret: ret\n");
extern char insn_fetch_ret[];

static struct {
    int signo, code;
    long long trapno, err;
    uintptr_t addr, rip;
} seen;
static volatile sig_atomic_t caught;

static void handler(int signo, siginfo_t *si, void *context) {
    ucontext_t *uc = context;
    seen.signo = signo;
    seen.code = si->si_code;
    seen.trapno = uc->uc_mcontext.gregs[REG_TRAPNO];
    seen.err = uc->uc_mcontext.gregs[REG_ERR];
    seen.addr = (uintptr_t)si->si_addr;
    seen.rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    caught = 1;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)insn_fetch_ret; // back to the caller
}

// Calls `at`, past the red zone. RAX comes back as the code left it.
static long call(const unsigned char *at) {
    long rax = 0;
    caught = 0;
    memset(&seen, 0, sizeof seen);
    __asm__ volatile("lea -128(%%rsp), %%rsp\n call *%1\n lea 128(%%rsp), %%rsp"
                     : "+a"(rax)
                     : "r"(at)
                     : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
    return rax;
}

static void show(const char *name, const unsigned char *at, long rax) {
    if (!caught) {
        printf("%s: no signal, rax %#lx\n", name, (unsigned long)rax);
        return;
    }
    long long addr = seen.addr ? (long long)(seen.addr - (uintptr_t)at) : 0;
    printf("%s: signal %d code %d trapno %lld err %#llx addr %s%+lld rip %+lld\n", name, seen.signo, seen.code,
           seen.trapno, seen.err, seen.addr ? "insn" : "0", addr, (long long)(seen.rip - (uintptr_t)at));
}

static size_t parse(const char *hex, unsigned char *out) {
    size_t n = 0;
    unsigned value;
    int used;
    while (sscanf(hex, " %2x%n", &value, &used) == 1) {
        out[n++] = (unsigned char)value;
        hex += used;
    }
    return n;
}

static long page_size;
static unsigned char *pages; // two pages: the code's, and the one after it

// The second page as `how` says: "unmapped", or mapped anew with `prot` (and RET at its start).
static void second_page(const char *how, int prot) {
    unsigned char *next = pages + page_size;
    if (!strcmp(how, "unmapped")) {
        munmap(next, (size_t)page_size);
        return;
    }
    mmap(next, (size_t)page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    memset(next, 0xc3, (size_t)page_size);
    mprotect(next, (size_t)page_size, prot);
}

// `bytes` at the end of the first page (`rest` at the start of the second, before its RETs, when it
// is mapped), the second page as `how` and `prot` say.
static const unsigned char *at_end(const unsigned char *bytes, size_t n, const char *rest, const char *how,
                                   int prot) {
    mprotect(pages, (size_t)page_size, PROT_READ | PROT_WRITE);
    memset(pages, 0xcc, (size_t)page_size);
    unsigned char *at = pages + page_size - n;
    memcpy(at, bytes, n);
    mprotect(pages, (size_t)page_size, PROT_READ | PROT_EXEC);
    second_page(how, PROT_READ | PROT_WRITE);
    if (strcmp(how, "unmapped")) {
        unsigned char more[16];
        size_t m = parse(rest, more);
        memcpy(pages + page_size, more, m);
        mprotect(pages + page_size, (size_t)page_size, prot);
    }
    return at;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    int signals[] = {SIGSEGV, SIGBUS, SIGTRAP, SIGILL, SIGFPE};
    for (unsigned i = 0; i < sizeof signals / sizeof *signals; ++i) sigaction(signals[i], &sa, 0);
    setvbuf(stdout, 0, _IOLBF, 0);
    page_size = sysconf(_SC_PAGESIZE);
    pages = mmap(0, 2 * (size_t)page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return 1;
    char name[96];
    unsigned char bytes[48];
    unsigned leaf, vendor[3];
    __cpuid(0, leaf, vendor[0], vendor[2], vendor[1]);
    char vendor_name[13];
    memcpy(vendor_name, vendor, 12);
    vendor_name[12] = 0;
    int intel = strcmp(vendor_name, "GenuineIntel") == 0;
    if (!intel) printf("refused encodings and their cut lengths: skipped, measured on Intel's CPUs, not %s's\n", vendor_name);

    // Encodings a CPU refuses, with prefixes: #UD while they fit in 15 bytes, #GP(0) past that.
    static const char *const refused[] = {
        "d4 0a",                // aam: #UD in 64-bit mode, with its imm8
        "d5 0a",                // aad (APX's REX2 where there is APX)
        "06",                   // push es
        "9a 00 00 00 00 00 00", // call ptr16:32
        "0f 0b",                // ud2
        "0f a6 c0",             // VIA PadLock: a ModRM
        "0f a7 05 00 00 00 00", // ... with a displacement
        "0f 39 c0 c0",          // reserved escapes: 4 and 5 bytes
        "0f 3b c0 c0 c0",
        "fe f8",                // inc/dec group, /7
        "8f ff 78 00 c0",       // pop r/m, /7 (an XOP map there is none of)
        "c4 e0 78 00 c0",       // VEX map 0: 2 bytes
        "c4 e4 78 00 c0",       // map 4: 2 bytes
        "c4 e5 78 00 c0",       // map 5: a ModRM
        "c4 e7 78 00 c0 00",    // map 7: a ModRM and an imm8
        "62 f0 7c 48 10 c0",    // EVEX map 0: 2 bytes
        "62 f7 7c 48 10 c0 00", // map 7: a ModRM and an imm8
        "62 f9 7c 48 10 c0",    // P0 bit 3 set (APX's)
        "62 f1 78 48 10 c0",    // P1 bit 2 clear
        "48 c5 f8 77",          // REX before VEX: the REX, then VEX's length
        "48 c4 e2 79 00 c0",
        "48 8f e8 78 00 c0 00", // REX before what would be XOP: pop r/m
        "8f e8 78 00 c0 00",    // XOP map 8 on AMD's CPUs: pop r/m, /5 on Intel's
        "8f c9 78 00 c0",       // map 9: /1
        "8f 0a 78 00 c0 00 00 00 00", // map 10: /1 with a memory operand
        "66 48 9a 00 00 00 00 00 00", // REX.W over 66: ptr16:32 all the same
    };
    for (unsigned i = 0; intel && i < sizeof refused / sizeof *refused; ++i)
        for (int prefixes = 8; prefixes <= 15; ++prefixes) {
            memset(bytes, 0x2e, (size_t)prefixes);
            size_t n = (size_t)prefixes + parse(refused[i], bytes + prefixes);
            mprotect(pages, (size_t)page_size, PROT_READ | PROT_WRITE);
            memset(pages, 0xc3, (size_t)page_size);
            memcpy(pages + 64, bytes, n);
            mprotect(pages, (size_t)page_size, PROT_READ | PROT_EXEC);
            snprintf(name, sizeof name, "%dx cs %s", prefixes, refused[i]);
            show(name, pages + 64, call(pages + 64));
        }

    // At the end of a page: cut short by the next one, unless that one may be executed.
    static const char *const cut[] = {
        "f0", "48", "0f", "f0 cd", "0f 38", "c5", "c4 e2", "62 f1", "8f", "cd", "d4", "0f a6", "8b 04",
        "b8 00 00", "48 b8 00 00 00 00", "e8 00 00", "41 48", "06", "0f 0b",
        "8f c8", "8f e8", "8f 08", "8f c9 78", "8f ca 78", // XOP's maps after 8F: pop r/m on Intel's CPUs
        "66 66 66 66 66 66 66 66 66 66 66 66 66",       // 13 prefixes
        "66 66 66 66 66 66 66 66 66 66 66 66 66 66",    // 14
        "66 66 66 66 66 66 66 66 66 66 66 66 66 66 66", // 15: #GP, or the 16th byte's fault (above)
        "66 66 66 66 66 66 66 66 66 66 66 66 66 cd",    // 13 and INT n: its imm8 on the next page
        "66 66 66 66 66 66 66 66 66 66 66 66 66 66 cd", // 14 and INT n: 16 bytes, as 15 prefixes
    };
    static const struct {
        const char *how;
        int prot;
    } next[] = {
        {"unmapped", 0},
        {"none", PROT_NONE},
        {"read", PROT_READ},
        {"read write", PROT_READ | PROT_WRITE},
    };
    for (unsigned w = 0; w < sizeof next / sizeof *next; ++w)
        for (unsigned i = 0; i < sizeof cut / sizeof *cut; ++i) {
            if (!intel && (!strcmp(cut[i], "d4") || !strcmp(cut[i], "0f a6") || !strcmp(cut[i], "62 f1") ||
                           !strncmp(cut[i], "8f ", 3)))
                continue; // the vendor's length (and 62 f1: EVEX vs BOUND #UD without AVX-512, e.g. Zen 3)
            size_t n = parse(cut[i], bytes);
            const unsigned char *at = at_end(bytes, n, "", next[w].how, next[w].prot);
            snprintf(name, sizeof name, "end, next %s: %s", next[w].how, cut[i]);
            show(name, at, call(at));
        }

    // Into another mapping that may be executed (other permissions: Linux keeps it apart): the
    // instruction runs. Then the same after a fault there, the next page made executable since.
    static const struct {
        const char *first, *rest;
    } across[] = {
        {"48 b8 11 22 33", "44 55 66 77 88"}, // mov rax, imm64
        {"48", "c7 c0 07 00 00 00"},          // rex.w mov eax, 7
        {"66 66 66 66 66 66 66 66 66 66 66 66 66", "48 c7 c0 09 00 00 00"},   // 21 bytes: #GP
        {"66 66 66 66 66 66 66 66 66 66 66 66 66", "48 b8 01 00 00 00 00 00"}, // 13 + 10: #GP
        {"66 66 66 66 66 66 66 66 66 66 66 66 66", "90"},                      // 14 bytes: nop
    };
    for (unsigned i = 0; i < sizeof across / sizeof *across; ++i) {
        size_t n = parse(across[i].first, bytes);
        const unsigned char *at = at_end(bytes, n, across[i].rest, "rwx", PROT_READ | PROT_WRITE | PROT_EXEC);
        snprintf(name, sizeof name, "across into rwx: %s | %s", across[i].first, across[i].rest);
        show(name, at, call(at));
        at = at_end(bytes, n, across[i].rest, "none", PROT_NONE);
        snprintf(name, sizeof name, "across, none: %s | %s", across[i].first, across[i].rest);
        show(name, at, call(at));
        mprotect(pages + page_size, (size_t)page_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        snprintf(name, sizeof name, "across, made rwx: %s | %s", across[i].first, across[i].rest);
        show(name, at, call(at));
    }

    // The same from a page of code that is written too, as a JIT's code and data share one (read,
    // write and execute), into a next one that may only be read and executed: before and after the
    // page has been written and run often (where an engine stops watching the page for writes and
    // checks its code instead, as the shadow engine does after 10).
    for (int rounds = 0; rounds <= 16; rounds += 16) {
        unsigned char *next = pages + page_size;
        mprotect(pages, 2 * (size_t)page_size, PROT_READ | PROT_WRITE);
        memset(pages, 0xc3, 2 * (size_t)page_size);
        size_t n = parse("48 b8 11", pages + page_size - 3);
        parse("22 33 44 55 66 77 88", next);
        mprotect(next, (size_t)page_size, PROT_READ | PROT_EXEC);
        mprotect(pages, (size_t)page_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        for (int i = 0; i < rounds; ++i) {
            pages[256] = (unsigned char)i; // data beside the code
            call(pages);                   // a RET
        }
        snprintf(name, sizeof name, "across from rwx, %d writes before, into r-x: 48 b8 11 | 22 33 44 55 66 77 88", rounds);
        show(name, next - n, call(next - n));
    }

    // Jumps into a page that cannot be executed.
    for (unsigned w = 0; w < sizeof next / sizeof *next; ++w) {
        at_end((const unsigned char *)"\xc3", 1, "", next[w].how, next[w].prot);
        snprintf(name, sizeof name, "jump into %s", next[w].how);
        show(name, pages + page_size, call(pages + page_size));
    }
    return 0;
}
