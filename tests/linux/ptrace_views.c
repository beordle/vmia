// ptrace between IA-32 and x86-64 programs (runtime/refactor/57-ia32.md, "ptrace"), against the
// host kernel: built for both, each traces the program named by its argument (itself or the other
// build) and prints what it sees, which must be what Linux shows:
//   - PTRACE_GETREGSET is in the tracee's view: NT_PRSTATUS is 68 bytes of an IA-32 tracee, 216 of
//     an x86-64 one; NT_PRFPREG 108 or 512;
//   - PTRACE_GETREGS, PEEKUSER and POKEUSER are in the tracer's view: an IA-32 tracer sees an
//     x86-64 tracee's registers cut to 32 bits, an x86-64 tracer an IA-32 tracee's widened;
//   - PEEKDATA and POKEDATA move a word of the tracer's size;
//   - GETSIGINFO and GETEVENTMSG are in the tracer's layout.
// Run as `ptrace_views PROGRAM`; PROGRAM is run as `PROGRAM child`. Prints PASSED at the end.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(const char *name, int ok) {
    printf("%s %s\n", ok ? "ok" : "FAIL", name);
    if (!ok) ++failures;
}

static volatile uint64_t marker = 0x1122334455667788ull;

static int child(void) {
    if (ptrace(PTRACE_TRACEME, 0, 0, 0)) return 2;
    // The tracer finds the marker at the address the first line of stdout names.
    printf("%llx\n", (unsigned long long)(uintptr_t)&marker);
    fflush(stdout);
    raise(SIGSTOP);
    return marker == 0x1122334455667788ull ? 7 : 8;
}

#if defined(__x86_64__)
#define SP(r) (r).rsp
#define ORIG(r) (r).orig_rax
#define CS(r) (r).cs
#define BX(r) (r).rbx
#define ORIG_OFFSET offsetof(struct user, regs.orig_rax)
#define DEBUG_OFFSET offsetof(struct user, u_debugreg)
#else
#define SP(r) (r).esp
#define ORIG(r) (r).orig_eax
#define CS(r) (r).xcs
#define BX(r) (r).ebx
#define ORIG_OFFSET offsetof(struct user, regs.orig_eax)
#define DEBUG_OFFSET offsetof(struct user, u_debugreg)
#endif

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    if (argc < 2) {
        fprintf(stderr, "usage: ptrace_views PROGRAM\n");
        return 2;
    }
    printf("tracer %u bits, struct user %u bytes, u_debugreg at %u\n", (unsigned)sizeof(long) * 8,
           (unsigned)sizeof(struct user), (unsigned)DEBUG_OFFSET);
    int out[2];
    if (pipe(out)) return 2;
    pid_t pid = fork();
    if (!pid) {
        dup2(out[1], 1);
        close(out[0]);
        close(out[1]);
        execl(argv[1], argv[1], "child", (char *)0);
        _exit(3);
    }
    close(out[1]);
    int status = 0;
    // The child's SIGSTOP (it asks to be traced after the exec, so the exec makes no stop).
    if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) {
        printf("FAIL signal stop (%#x)\n", status);
        return 1;
    }
    ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACEEXIT);
    char line[64] = {0};
    ssize_t got = read(out[0], line, sizeof line - 1);
    unsigned long long address = got > 0 ? strtoull(line, 0, 16) : 0;

    // The tracee's view.
    unsigned char regset[1024];
    struct iovec iov = {regset, sizeof regset};
    errno = 0;
    long r = ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, &iov);
    unsigned tracee_bits = iov.iov_len == 68 ? 32 : 64;
    unsigned char saved[sizeof regset];
    size_t saved_bytes = iov.iov_len;
    memcpy(saved, regset, saved_bytes);
    printf("tracee %u bits\n", tracee_bits);
    printf("GETREGSET NT_PRSTATUS %ld, %u bytes\n", r, (unsigned)iov.iov_len);
    uint64_t set_sp = tracee_bits == 32 ? ((uint32_t *)regset)[15] : ((uint64_t *)regset)[19];
    uint64_t set_orig = tracee_bits == 32 ? ((uint32_t *)regset)[11] : ((uint64_t *)regset)[15];
    iov.iov_len = sizeof regset;
    r = ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRFPREG, &iov);
    printf("GETREGSET NT_PRFPREG %ld, %u bytes\n", r, (unsigned)iov.iov_len);

    // The tracer's view.
    struct user_regs_struct regs;
    r = ptrace(PTRACE_GETREGS, pid, 0, &regs);
    printf("GETREGS %ld, cs %#llx\n", r, (unsigned long long)CS(regs));
    check("GETREGS stack pointer is the regset's", (uint64_t)(unsigned long)SP(regs) == (sizeof(long) == 4 ? (uint32_t)set_sp : set_sp));
    check("GETREGS orig is the regset's", (uint64_t)(unsigned long)ORIG(regs) == (sizeof(long) == 4 ? (uint32_t)set_orig : set_orig) ||
          (long)ORIG(regs) == (long)(int32_t)set_orig);
    errno = 0;
    long orig = ptrace(PTRACE_PEEKUSER, pid, (void *)ORIG_OFFSET, 0);
    check("PEEKUSER orig is GETREGS's", !errno && orig == (long)ORIG(regs));
    errno = 0;
    long dr7 = ptrace(PTRACE_PEEKUSER, pid, (void *)(DEBUG_OFFSET + 7 * sizeof(long)), 0);
    printf("PEEKUSER DR7 %ld, errno %d\n", dr7, errno);
    errno = 0;
    ptrace(PTRACE_PEEKUSER, pid, (void *)(sizeof(struct user) + sizeof(long)), 0);
    printf("PEEKUSER past struct user, errno %d\n", errno);

    // A word of the tracer's size.
    errno = 0;
    long word = ptrace(PTRACE_PEEKDATA, pid, (void *)(uintptr_t)address, 0);
    printf("PEEKDATA %#lx, errno %d\n", (unsigned long)word, errno);
    r = ptrace(PTRACE_POKEDATA, pid, (void *)(uintptr_t)address, (void *)(long)(sizeof(long) == 4 ? 0x55667788 : 0x1122334455667788ll));
    printf("POKEDATA the same %ld\n", r);

    // A register written in the tracer's view reads back; an IA-32 tracer's write cuts an x86-64
    // tracee's registers to 32 bits, so the tracee's own view (SETREGSET) puts them back.
    BX(regs) = 0x5a5a5a5a;
    r = ptrace(PTRACE_SETREGS, pid, 0, &regs);
    struct user_regs_struct again;
    ptrace(PTRACE_GETREGS, pid, 0, &again);
    printf("SETREGS %ld, bx %#lx\n", r, (unsigned long)BX(again));
    iov.iov_base = saved;
    iov.iov_len = saved_bytes;
    r = ptrace(PTRACE_SETREGSET, pid, (void *)NT_PRSTATUS, &iov);
    printf("SETREGSET NT_PRSTATUS %ld\n", r);
    iov.iov_base = regset;
    iov.iov_len = sizeof regset;
    ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, &iov);
    check("SETREGSET put the registers back", iov.iov_len == saved_bytes && !memcmp(regset, saved, saved_bytes));

    siginfo_t info;
    memset(&info, 0, sizeof info);
    r = ptrace(PTRACE_GETSIGINFO, pid, 0, &info);
    printf("GETSIGINFO %ld, signo %d, code %d, pid %s\n", r, info.si_signo, info.si_code,
           info.si_pid == pid ? "the tracee's" : "another");
    r = ptrace(PTRACE_SETSIGINFO, pid, 0, &info);
    printf("SETSIGINFO %ld\n", r);

    ptrace(PTRACE_CONT, pid, 0, 0);
    if (waitpid(pid, &status, 0) != pid || status >> 8 != (SIGTRAP | PTRACE_EVENT_EXIT << 8)) {
        printf("FAIL exit stop (%#x)\n", status);
        return 1;
    }
    unsigned long message[2] = {0xdeadbeef, 0xdeadbeef};
    r = ptrace(PTRACE_GETEVENTMSG, pid, 0, message);
    printf("GETEVENTMSG %ld, %#lx, next word %#lx\n", r, message[0], message[1]);
    ptrace(PTRACE_CONT, pid, 0, 0);
    waitpid(pid, &status, 0);
    printf("tracee exited %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    check("tracee saw its marker unchanged", WIFEXITED(status) && WEXITSTATUS(status) == 7);
    if (!failures) printf("PASSED\n");
    return failures != 0;
}
