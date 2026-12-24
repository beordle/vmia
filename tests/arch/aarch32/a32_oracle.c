// The oracle of test_a32_diff.c: an ARM Linux program (zig cc -target arm-linux-musleabihf) that
// qemu-arm runs. For each case on stdin (a32_case.h) it maps the code and data pages at their
// fixed addresses, runs the code page from its first byte (the entry stub, which loads the
// registers and jumps to the snippet; the snippet's end stub saves them and returns here), and
// writes the outcome to stdout. A signal the snippet raises ends its case with the registers of
// its frame (and the VFP registers of its uc_regspace). After the last case it copies its
// /proc/self/maps (what qemu-arm maps for the guest) to the file argv[1] names, so that the test
// can tell a fault at an address it does not map from one qemu would have taken. Not a test by
// itself: run.sh builds it for test_a32_diff.

#include "a32_case.h"

#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static sigjmp_buf jump;
static A32CaseOut out;

static int read_full(void *p, size_t n) {
    unsigned char *c = p;
    while (n) {
        ssize_t got = read(0, c, n);
        if (got <= 0) return -1;
        c += got, n -= (size_t)got;
    }
    return 0;
}

static int write_full(const void *p, size_t n) {
    const unsigned char *c = p;
    while (n) {
        ssize_t put = write(1, c, n);
        if (put <= 0) return -1;
        c += put, n -= (size_t)put;
    }
    return 0;
}

static void on_signal(int signo, siginfo_t *info, void *uc_) {
    (void)info;
    ucontext_t *uc = uc_;
    const mcontext_t *m = &uc->uc_mcontext;
    const unsigned long *regs = &m->arm_r0; // r0..r10, fp, ip, sp, lr, pc, cpsr in order
    out.signo = (uint32_t)signo;
    for (int i = 0; i < 15; ++i) out.r[i] = (uint32_t)regs[i];
    out.pc = (uint32_t)m->arm_pc;
    out.cpsr = (uint32_t)m->arm_cpsr;
    // The VFP registers: the frame's vfp_sigframe (magic VFP_MAGIC, size, D0..D31, FPSCR) in
    // uc_regspace, after what else the kernel put there.
    const unsigned long *space = (const unsigned long *)(const void *)uc->uc_regspace;
    const unsigned words = (unsigned)(sizeof uc->uc_regspace / 4u); // unsigned long is 4 bytes
    for (unsigned i = 0; i + 2 + 64 < words; i += 2) {
        if (space[i] != 0x56465001ul) continue;
        memcpy(out.d, &space[i + 2], sizeof out.d);
        out.fpscr = (uint32_t)space[i + 2 + 64];
        break;
    }
    siglongjmp(jump, 1);
}

int main(int argc, char **argv) {
    void *code = mmap((void *)(uintptr_t)A32_CODE_BASE, A32_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    void *data = mmap((void *)(uintptr_t)A32_DATA_BASE, A32_PAGE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    A32Context *ctx = mmap((void *)(uintptr_t)A32_CTX_BASE, 4096, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (code == MAP_FAILED || data == MAP_FAILED || ctx == MAP_FAILED) return 2;
    static unsigned char altstack[65536];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    if (sigaltstack(&ss, NULL)) return 3;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    static const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    for (unsigned i = 0; i < sizeof signals / sizeof signals[0]; ++i)
        if (sigaction(signals[i], &sa, NULL)) return 4;
    static A32CaseIn in;
    while (read_full(&in, sizeof in) == 0) {
        if (in.magic != A32_MAGIC) return 5;
        memset(code, 0, A32_PAGE);
        memset(data, 0, A32_PAGE);
        memcpy(code, in.code, A32_CODE_SIZE);
        memcpy(data, in.data, A32_DATA_SIZE);
        __builtin___clear_cache((char *)code, (char *)code + A32_CODE_SIZE);
        memset(ctx, 0, sizeof *ctx);
        memcpy(ctx->r, in.r, sizeof in.r);
        ctx->apsr = in.apsr;
        ctx->fpscr = in.fpscr;
        memcpy(ctx->d, in.d, sizeof in.d);
        memset(&out, 0, sizeof out);
        out.magic = A32_MAGIC;
        __asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(out.tls));
        __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(out.tls_ro));
        if (!sigsetjmp(jump, 1)) {
            ((void (*)(void))(uintptr_t)A32_CODE_BASE)();
            memcpy(out.r, ctx->r, sizeof out.r);
            out.cpsr = ctx->apsr;
            out.fpscr = ctx->fpscr;
            memcpy(out.d, ctx->d, sizeof out.d);
        }
        __asm__ volatile("vmsr fpscr, %0" : : "r"(0)); // the oracle's own floating point, as it started
        memcpy(out.data, data, A32_DATA_SIZE);
        if (write_full(&out, sizeof out)) return 6;
    }
    if (argc > 1) {
        int from = open("/proc/self/maps", O_RDONLY), to = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (from < 0 || to < 0) return 8;
        char buf[4096];
        ssize_t n;
        while ((n = read(from, buf, sizeof buf)) > 0)
            if (write(to, buf, (size_t)n) != n) return 8;
        close(from);
        close(to);
    }
    return 0;
}
