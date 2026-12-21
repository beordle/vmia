// Syscall User Dispatch (prctl PR_SET_SYSCALL_USER_DISPATCH), checked against the native kernel as
// the oracle: this program exits 0 only when the behaviour matches, so tests/linux/run.sh runs it
// both natively and under the worker and expects 0 from each. x86-64 only (SUD is where Wine's PE
// ntdll reaches its dispatcher; 57-windows.md).
#define _GNU_SOURCE
#include <stdio.h>
#include <signal.h>
#include <string.h>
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

    // Fork resets dispatch to off in the child (kernel's syscall-user-dispatch contract): with it
    // still armed, a child's out-of-range syscall runs even with the selector blocking.
    selector = FILTER_ALLOW;
    pid_t kid = fork();
    if (kid == 0) {
        got = 0; selector = FILTER_BLOCK;
        raw_getpid();
        _exit(got ? 1 : 0); // 1 = still armed in the child (blocked), 0 = reset
    }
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
