// Syscall User Dispatch (prctl PR_SET_SYSCALL_USER_DISPATCH), checked against the native kernel as
// the oracle: this program exits 0 only when the behaviour matches, so tests/linux/run.sh runs it
// both natively and under the worker and expects 0 from each. x86-64 only (SUD is where Wine's PE
// ntdll reaches its dispatcher; 57-windows.md).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdint.h>
#include <stdlib.h>

extern char **environ;

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#endif
#define SUD_OFF 0
#define SUD_ON 1
#define FILTER_ALLOW 0
#define FILTER_BLOCK 1
#define SYS_USER_DISPATCH 2

// An exempt syscall site with known bounds: `mov $SYS_getpid, eax; syscall; ret`. Calls through it
// run even while the selector blocks, because the instruction pointer is inside the armed range.
extern long sud_in_range(void);
extern char sud_in_range_end[];
__asm__(".pushsection .text\n"
        ".globl sud_in_range\n"
        "sud_in_range:\n"
        "  mov $39, %eax\n"       // __NR_getpid
        "  syscall\n"
        "  ret\n"
        ".globl sud_in_range_end\n"
        "sud_in_range_end:\n"
        ".popsection\n");

// A syscall from here (main's text, outside the armed range) is the one the dispatch governs.
static inline long raw_getpid(void) {
    long r;
    __asm__ volatile("mov $39, %%eax\n\tsyscall" : "=a"(r) : : "rcx", "r11", "memory");
    return r;
}

static volatile char selector;
static volatile sig_atomic_t got, code, scall;
static volatile unsigned long addr;

static void on_sigsys(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)uc;
    selector = FILTER_ALLOW; // let the handler's own (and later) syscalls run
    got = 1;
    code = si->si_code;
    scall = si->si_syscall;
    addr = (unsigned long)si->si_call_addr;
}

static int fails;
static void check(const char *name, int ok) {
    if (!ok) { fprintf(stderr, "FAIL %s\n", name); ++fails; }
}

// Maps and unmaps memory all over the address space while another thread's calls read their selector.
static atomic_int churning;
static void *churn(void *arg) {
    (void)arg;
    while (atomic_load(&churning)) {
        void *map[16];
        for (int i = 0; i < 16; ++i) // alternating protections: neighbours do not merge into one mapping
            map[i] = mmap(NULL, 4096, i & 1 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (int i = 0; i < 16; ++i)
            if (map[i] != MAP_FAILED) munmap(map[i], 4096);
    }
    return NULL;
}

int main(int argc, char **argv) {
    unsigned long lo = (unsigned long)sud_in_range;
    unsigned long len = (unsigned long)((char *)sud_in_range_end - (char *)sud_in_range);

    // The re-exec'd child (see the exec test below). If exec reset dispatch, no dispatcher is armed,
    // so this out-of-range getpid runs and the child exits 42; if exec failed to reset, the kernel
    // reads the (now BLOCK) selector at the same address the parent armed and kills it with SIGSYS
    // (exec cleared the handler). Startup ran with the selector byte zero (ALLOW) in fresh BSS.
    if (argc > 1 && strcmp(argv[1], "exec-child") == 0) {
        selector = FILTER_BLOCK;
        raw_getpid();
        _exit(42);
    }

    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sigsys; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, NULL);

    // Arm over the exempt range with the selector allowing, then confirm an out-of-range syscall
    // still runs while the selector reads ALLOW.
    selector = FILTER_ALLOW; got = 0;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, lo, len, &selector) != 0) {
        fprintf(stderr, "FAIL arm (prctl unsupported?)\n"); return 2;
    }
    long pid = raw_getpid();
    check("allow-runs", got == 0 && pid > 0);

    // Block: an out-of-range syscall raises SIGSYS with the dispatch si_code and the real number.
    got = 0; selector = FILTER_BLOCK;
    raw_getpid();
    check("block-raises-sigsys", got == 1);
    check("block-si_code", code == SYS_USER_DISPATCH);
    check("block-si_syscall", scall == SYS_getpid);
    check("block-si_call_addr", addr != 0);

    // In-range: a syscall whose instruction pointer is inside the armed range runs even when the
    // selector blocks. (The handler set the selector back to ALLOW; set it blocking again first.)
    got = 0; selector = FILTER_BLOCK;
    long pid2 = sud_in_range();
    check("in-range-runs", got == 0 && pid2 > 0);

    // The selector is read at every call, whatever the process's other threads do to the address space
    // meanwhile: it stays mapped here, so no call may find it gone (which ends the process with SIGSEGV).
    selector = FILTER_ALLOW; got = 0;
    pthread_t churners[2];
    int started = 0;
    atomic_store(&churning, 1);
    while (started < 2 && pthread_create(&churners[started], NULL, churn, NULL) == 0) ++started;
    check("churn-threads", started == 2);
    long wrong = 0;
    for (int i = 0; i < 100000; ++i) wrong += raw_getpid() != pid;
    atomic_store(&churning, 0);
    for (int i = 0; i < started; ++i) pthread_join(churners[i], NULL);
    check("selector-while-mapping", got == 0 && wrong == 0);

    // A selector that is really gone ends the process with SIGSEGV at the next call; one that holds
    // neither ALLOW nor BLOCK ends it with SIGSYS, whatever its handler (on_sigsys is not asked).
    for (int gone = 0; gone < 2; ++gone) {
        pid_t bad = fork();
        if (bad == 0) {
            volatile char *own = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (own == MAP_FAILED || prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, lo, len, own) != 0) _exit(44);
            if (gone) munmap((void *)own, 4096);
            else *own = 5;
            raw_getpid();
            _exit(45);
        }
        int bst = 0;
        waitpid(bad, &bst, 0);
        check(gone ? "selector-unmapped" : "selector-invalid", WIFSIGNALED(bst) && WTERMSIG(bst) == (gone ? SIGSEGV : SIGSYS));
    }

    // Fork resets dispatch to off in the child (kernel's syscall-user-dispatch contract): with it
    // still armed, a child's out-of-range syscall runs even with the selector blocking.
    selector = FILTER_ALLOW;
    pid_t kid = fork();
    if (kid == 0) {
        got = 0; selector = FILTER_BLOCK;
        raw_getpid();
        _exit(got ? 1 : 0); // 1 = still armed in the child (blocked), 0 = reset
    }
    // What arming takes: an address that is not mapped (found out later, as above) but not one the
    // process cannot have; a range from 0 of any length, but no empty or wrapping one elsewhere.
    pid_t args = fork();
    if (args == 0) {
        void *hole = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        munmap(hole, 4096);
        int bad = 0;
        bad |= prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, 0, 0, 0xffff800000000000ul) != -1 || errno != EFAULT ? 1 : 0;
        bad |= prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, lo, 0, &selector) != -1 || errno != EINVAL ? 2 : 0;
        bad |= prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, ~0ul - 9, 10, &selector) != -1 || errno != EINVAL ? 4 : 0;
        if (bad) _exit(bad);
        prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, 0, ~0ul, hole); // exempts every address: calls go on
        _exit(raw_getpid() > 0 ? 0 : 8);
    }
    int ast = 0;
    waitpid(args, &ast, 0);
    check("arguments", WIFEXITED(ast) && WEXITSTATUS(ast) == 0);

    int wst = 0;
    waitpid(kid, &wst, 0);
    check("fork-resets-sud", WIFEXITED(wst) && WEXITSTATUS(wst) == 0);

    // Exec resets dispatch too: a child re-arms it (fork cleared it), then execs this program again.
    // The dispatcher range covers no code in the fresh image, so if exec left dispatch on the child
    // dies on its first blocked syscall; a correct reset lets it reach exit 42. execve itself runs
    // because the selector reads ALLOW at the moment of the call.
    selector = FILTER_ALLOW;
    pid_t ekid = fork();
    if (ekid == 0) {
        selector = FILTER_ALLOW;
        prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_ON, lo, len, &selector);
        char *av[] = {argv[0], (char *)"exec-child", NULL};
        execve("/proc/self/exe", av, environ);
        _exit(43); // execve failed
    }
    int ewst = 0;
    waitpid(ekid, &ewst, 0);
    check("exec-resets-sud", WIFEXITED(ewst) && WEXITSTATUS(ewst) == 42);

    // Off: once disarmed, an out-of-range syscall runs regardless of the selector. Allow the
    // disarming prctl itself through first.
    selector = FILTER_ALLOW;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, SUD_OFF, 0, 0, 0) != 0) { fprintf(stderr, "FAIL disarm\n"); return 2; }
    got = 0; selector = FILTER_BLOCK;
    long pid3 = raw_getpid();
    check("off-runs", got == 0 && pid3 > 0);

    if (fails == 0) printf("sud ok\n");
    return fails ? 1 : 0;
}
