// ptrace (refactor/32-ptrace.md), against the host kernel first: tracing set up by TRACEME, ATTACH
// and SEIZE; signal-delivery-stops, which the tracer's wait reports, and what the tracer's restart
// does with their signal (suppressed, passed on, replaced); a signal the tracee ignores stops it
// all the same; PTRACE_KILL; DETACH; the errors of requests that do not apply; a tracer that ends
// lets its tracees go; a stopped tracee's memory and registers, read and written, and a breakpoint;
// two stops in one delivery, and a stop in a system call the signal interrupted, which starts again.
// Prints one line per check and PASSED when all pass.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <asm/prctl.h>
#include <elf.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *name, int ok, const char *detail) {
    printf("%s %s", ok ? "ok" : "FAIL", name);
    if (!ok) printf(": %s (errno %d)", detail, errno);
    printf("\n");
    fflush(stdout);
    if (!ok) ++failures;
}

static long request(int operation, pid_t pid, long address, long data) {
    return syscall(SYS_ptrace, operation, pid, address, data);
}

// A PEEK request as the system call makes it: the word goes to the address in `data`. 0 or -1.
static int peek(int operation, pid_t pid, long address, uint64_t *word) {
    return (int)syscall(SYS_ptrace, operation, pid, address, (long)word);
}

static volatile sig_atomic_t handled;
static void on_usr1(int signo) { (void)signo; handled = 1; }
static void on_usr2(int signo) { (void)signo; handled = 2; }

static void sleep_ms(int ms) {
    struct timespec pause_ = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&pause_, NULL);
}

// A child that asks to be traced, raises `signo` (with handlers for SIGUSR1 and SIGUSR2, or SIGUSR1
// ignored) and exits with 10 + what its handler saw.
static pid_t traced_child(int signo, int ignore) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGUSR1, ignore ? SIG_IGN : on_usr1);
        signal(SIGUSR2, on_usr2);
        if (request(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
        raise(signo);
        _exit(10 + handled);
    }
    return pid;
}

// Whether `pid` stopped with `signo` for its tracer.
static int stopped_with(pid_t pid, int signo) {
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == signo;
}

static int exited_with(pid_t pid, int code) {
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

static int killed_by(pid_t pid, int signo) {
    int status = 0;
    return waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == signo;
}

static void check_signal_stops(void) {
    pid_t pid = traced_child(SIGUSR1, 0);
    int stopped = stopped_with(pid, SIGUSR1);
    report("traceme-stop", stopped, "the traced child did not stop with its signal");
    report("restart-suppress", !request(PTRACE_CONT, pid, 0, 0) && exited_with(pid, 10),
           "PTRACE_CONT with no signal did not suppress it");

    pid = traced_child(SIGUSR1, 0);
    stopped = stopped_with(pid, SIGUSR1);
    report("restart-pass", stopped && !request(PTRACE_CONT, pid, 0, SIGUSR1) && exited_with(pid, 11),
           "PTRACE_CONT with the signal did not deliver it");

    pid = traced_child(SIGUSR1, 0);
    stopped = stopped_with(pid, SIGUSR1);
    report("restart-replace", stopped && !request(PTRACE_CONT, pid, 0, SIGUSR2) && exited_with(pid, 12),
           "PTRACE_CONT with another signal did not deliver that one");

    pid = traced_child(SIGUSR1, 1);
    stopped = stopped_with(pid, SIGUSR1);
    report("ignored-stops", stopped && !request(PTRACE_CONT, pid, 0, 0) && exited_with(pid, 10),
           "a signal the tracee ignores did not stop it");

    pid = traced_child(SIGUSR1, 0);
    stopped = stopped_with(pid, SIGUSR1);
    report("ptrace-kill", stopped && !request(PTRACE_KILL, pid, 0, 0) && killed_by(pid, SIGKILL),
           "PTRACE_KILL did not end the tracee");

    pid = traced_child(SIGUSR1, 0);
    stopped = stopped_with(pid, SIGUSR1);
    report("sigkill-stopped", stopped && !kill(pid, SIGKILL) && killed_by(pid, SIGKILL),
           "SIGKILL did not end a stopped tracee");
}

// Two signals that become deliverable at once stop the tracee one after the other, the lower
// first, each restart going on with the delivery: SIGUSR1 passed on, SIGUSR2 suppressed.
static void check_two_stops(void) {
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGUSR1, on_usr1);
        signal(SIGUSR2, on_usr2);
        sigset_t both;
        sigemptyset(&both);
        sigaddset(&both, SIGUSR1);
        sigaddset(&both, SIGUSR2);
        sigprocmask(SIG_BLOCK, &both, NULL);
        if (request(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
        raise(SIGUSR2);
        raise(SIGUSR1);
        sigprocmask(SIG_UNBLOCK, &both, NULL);
        _exit(10 + handled);
    }
    int first = stopped_with(pid, SIGUSR1) && !request(PTRACE_CONT, pid, 0, SIGUSR1);
    int second = first && stopped_with(pid, SIGUSR2) && !request(PTRACE_CONT, pid, 0, 0);
    report("two-stops", second && exited_with(pid, 11), "two pending signals did not stop the tracee in turn");
    if (!second) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
}

// A signal that interrupts a read stops the tracee at the read's return (orig_rax is the read);
// the read starts again after the stop: after the handler with SA_RESTART when the signal is
// passed on (`pass`), at once when it is suppressed. The child exits with 10 + what its handler
// saw once the read got the byte its tracer writes.
static void check_stop_in_call(int pass) {
    int ready[2], data[2];
    if (pipe(ready) || pipe(data)) return;
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction action = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
        sigaction(SIGUSR1, &action, NULL);
        if (request(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
        if (write(ready[1], "r", 1) != 1) _exit(4);
        char byte;
        long got = syscall(SYS_read, data[0], &byte, 1);
        _exit(got == 1 && byte == 'd' ? 10 + handled : 3);
    }
    char byte;
    int started = read(ready[0], &byte, 1) == 1;
    sleep_ms(100); // the child is in its read by then
    int stopped = started && !kill(pid, SIGUSR1) && stopped_with(pid, SIGUSR1);
    struct user_regs_struct regs;
    int in_read = stopped && !request(PTRACE_GETREGS, pid, 0, (long)&regs) && regs.orig_rax == SYS_read;
    int resumed = stopped && !request(PTRACE_CONT, pid, 0, pass ? SIGUSR1 : 0);
    sleep_ms(20);
    int wrote = resumed && write(data[1], "d", 1) == 1;
    report(pass ? "stop-in-read-pass" : "stop-in-read-suppress",
           in_read && wrote && exited_with(pid, pass ? 11 : 10),
           "the read the stop interrupted did not start again as the restart said");
    if (!wrote) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    close(ready[0]);
    close(ready[1]);
    close(data[0]);
    close(data[1]);
}

// A child that waits for SIGUSR1 (its handler) and exits 0 once it came, 3 after 10 seconds.
// Returns once its handler is in place.
static pid_t waiting_child(void) {
    int ready[2];
    if (pipe(ready)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGUSR1, on_usr1);
        if (write(ready[1], "r", 1) != 1) _exit(4);
        for (int i = 0; i < 1000 && !handled; ++i) sleep_ms(10);
        _exit(handled ? 0 : 3);
    }
    char byte;
    if (read(ready[0], &byte, 1) != 1) pid = -1;
    close(ready[0]);
    close(ready[1]);
    return pid;
}

static void check_attach(void) {
    pid_t pid = waiting_child();
    int attached = !request(PTRACE_ATTACH, pid, 0, 0);
    int stopped = stopped_with(pid, SIGSTOP);
    report("attach-stop", attached && stopped, "PTRACE_ATTACH did not stop the tracee with SIGSTOP");
    errno = 0;
    report("attach-twice", request(PTRACE_ATTACH, pid, 0, 0) == -1 && errno == EPERM,
           "a second PTRACE_ATTACH did not fail with EPERM");
    report("detach", !request(PTRACE_DETACH, pid, 0, 0) && !kill(pid, SIGUSR1) && exited_with(pid, 0),
           "the detached tracee did not run on");

    pid = waiting_child();
    errno = 0;
    int running = request(PTRACE_CONT, pid, 0, 0) == -1 && errno == ESRCH;
    report("not-traced", running, "PTRACE_CONT of a process not traced did not fail with ESRCH");
    int seized = !request(PTRACE_SEIZE, pid, 0, 0);
    errno = 0;
    int not_stopped = request(PTRACE_CONT, pid, 0, 0) == -1 && errno == ESRCH;
    // Seized, it stops with the next signal it gets, here SIGUSR1, and takes it when passed on.
    int stopped_usr1 = !kill(pid, SIGUSR1) && stopped_with(pid, SIGUSR1);
    report("seize", seized && not_stopped && stopped_usr1 && !request(PTRACE_CONT, pid, 0, SIGUSR1) &&
                        exited_with(pid, 0),
           "PTRACE_SEIZE did not trace without a stop");

    errno = 0;
    report("attach-self", request(PTRACE_ATTACH, getpid(), 0, 0) == -1 && errno == EPERM,
           "attaching to itself did not fail with EPERM");
    pid = fork();
    if (pid == 0) {
        int first = request(PTRACE_TRACEME, 0, 0, 0);
        errno = 0;
        int second = (int)request(PTRACE_TRACEME, 0, 0, 0);
        _exit(!first && second == -1 && errno == EPERM ? 0 : 4);
    }
    report("traceme-twice", exited_with(pid, 0), "a second PTRACE_TRACEME did not fail with EPERM");
}

// A tracer that ends lets its tracees go: the tracee, stopped by the tracer's attach, runs on.
static void check_tracer_exit(void) {
    pid_t tracee = waiting_child();
    pid_t tracer = fork();
    if (tracer == 0) {
        if (request(PTRACE_ATTACH, tracee, 0, 0) || !stopped_with(tracee, SIGSTOP)) _exit(5);
        _exit(0); // without a detach
    }
    int tracer_done = exited_with(tracer, 0);
    sleep_ms(20);
    report("tracer-exit", tracer_done && !kill(tracee, SIGUSR1) && exited_with(tracee, 0),
           "the tracee of a tracer that ended did not run on");
}

// ---- Registers and memory (step 2) ------------------------------------------------------------

static volatile uint64_t poked = 0x1122334455667788;
static volatile uint64_t own_fs_base;

// What the breakpoint goes on: a function the child calls once its tracer has had a look.
__attribute__((noinline)) static int breakpoint_target(int value) {
    __asm__ volatile("" ::: "memory");
    return value + 1;
}

// A traced child that stops on SIGUSR1 sent by tkill, whose result it exits with unless it is 0;
// then calls breakpoint_target and exits 0 when the poked word changed as its tracer said.
static pid_t registers_child(void) {
    pid_t pid = fork();
    if (pid == 0) {
        uint64_t base = 0;
        syscall(SYS_arch_prctl, ARCH_GET_FS, &base);
        own_fs_base = base;
        if (request(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
        long result = syscall(SYS_tkill, syscall(SYS_gettid), SIGUSR1);
        if (result != 42) _exit(3);
        if (breakpoint_target(1) != 2) _exit(4);
        _exit(poked == 0x0102030405060708 ? 0 : 5);
    }
    return pid;
}

static void check_registers(void) {
    pid_t pid = registers_child();
    int stopped = stopped_with(pid, SIGUSR1);
    report("registers-stop", stopped, "the child did not stop");
    if (!stopped) return;
    uint64_t word = 0;
    report("peekdata", !peek(PTRACE_PEEKDATA, pid, (long)&poked, &word) && word == 0x1122334455667788,
           "PTRACE_PEEKDATA read another word");
    report("pokedata", !request(PTRACE_POKEDATA, pid, (long)&poked, 0x0102030405060708) &&
                           !peek(PTRACE_PEEKDATA, pid, (long)&poked, &word) && word == 0x0102030405060708,
           "PTRACE_POKEDATA did not change the word");
    errno = 0;
    report("peek-unmapped", peek(PTRACE_PEEKDATA, pid, 16, &word) == -1 && errno == EIO,
           "PTRACE_PEEKDATA of an unmapped address did not fail with EIO");

    struct user_regs_struct regs;
    int got = !request(PTRACE_GETREGS, pid, 0, (long)&regs);
    uint64_t fs_base = 0;
    peek(PTRACE_PEEKDATA, pid, (long)&own_fs_base, &fs_base);
    report("getregs", got && regs.orig_rax == SYS_tkill && regs.rax == 0 && regs.rsp && regs.fs_base == fs_base,
           "PTRACE_GETREGS: not the stop at the tkill's return, or another FS base");
    uint64_t rip = 0;
    report("peekuser", !peek(PTRACE_PEEKUSER, pid, offsetof(struct user, regs.rip), &rip) && rip == regs.rip,
           "PTRACE_PEEKUSER of rip");
    struct user_regs_struct set_regs;
    struct iovec vector = {&set_regs, sizeof(set_regs)};
    report("getregset", !request(PTRACE_GETREGSET, pid, NT_PRSTATUS, (long)&vector) &&
                            vector.iov_len == sizeof(set_regs) && set_regs.rip == regs.rip,
           "PTRACE_GETREGSET NT_PRSTATUS");
    struct user_fpregs_struct fpregs;
    report("getfpregs", !request(PTRACE_GETFPREGS, pid, 0, (long)&fpregs) && (fpregs.mxcsr & 0xffc0) == 0x1f80,
           "PTRACE_GETFPREGS: not the default MXCSR");
    uint64_t mask = 0;
    report("getsigmask", !request(PTRACE_GETSIGMASK, pid, sizeof(mask), (long)&mask) && !(mask & (1u << (SIGUSR1 - 1))),
           "PTRACE_GETSIGMASK");

    // The tkill returns 42; a breakpoint at breakpoint_target stops the child with SIGTRAP after it.
    regs.rax = 42;
    int set = !request(PTRACE_SETREGS, pid, 0, (long)&regs);
    long target = (long)(uintptr_t)breakpoint_target;
    uint64_t original = 0;
    int read_text = !peek(PTRACE_PEEKTEXT, pid, target, &original);
    int poked_text = !request(PTRACE_POKETEXT, pid, target, (long)((original & ~(uint64_t)0xff) | 0xcc));
    int trapped = set && read_text && poked_text && !request(PTRACE_CONT, pid, 0, 0) && stopped_with(pid, SIGTRAP);
    struct user_regs_struct at;
    int at_breakpoint = trapped && !request(PTRACE_GETREGS, pid, 0, (long)&at) && at.rip == (unsigned long long)target + 1;
    report("breakpoint", trapped && at_breakpoint, "the int3 written to the text did not stop the child after it");
    // Put the code back, step back to it, and let the child go on.
    at.rip = (unsigned long long)target;
    int resumed = at_breakpoint && !request(PTRACE_POKETEXT, pid, target, (long)original) &&
                  !request(PTRACE_SETREGS, pid, 0, (long)&at) && !request(PTRACE_CONT, pid, 0, 0);
    int status = 0;
    int ended = resumed && waitpid(pid, &status, 0) == pid;
    char detail[96];
    snprintf(detail, sizeof(detail), "the child after the breakpoint (status %#x)", status);
    report("setregs-resume", ended && WIFEXITED(status) && WEXITSTATUS(status) == 0, detail);
    if (!ended) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
}

int main(void) {
    check_signal_stops();
    check_two_stops();
    check_stop_in_call(1);
    check_stop_in_call(0);
    check_attach();
    check_tracer_exit();
    check_registers();
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
