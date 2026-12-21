// ptrace (refactor/32-ptrace.md), against the host kernel first: tracing set up by TRACEME, ATTACH
// and SEIZE; signal-delivery-stops, which the tracer's wait reports, and what the tracer's restart
// does with their signal (suppressed, passed on, replaced); a signal the tracee ignores stops it
// all the same; PTRACE_KILL; DETACH; the errors of requests that do not apply; a tracer that ends
// lets its tracees go; a stopped tracee's memory and registers, read and written, and a breakpoint;
// two stops in one delivery, a stop in a system call the signal interrupted, which starts again;
// another process's memory read and written while it runs (process_vm_readv, process_vm_writev,
// /proc/PID/mem).
// Prints one line per check and PASSED when all pass.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
// Yama's ptrace_scope (Documentation/admin-guide/LSM/Yama.rst): 1 or more lets a process attach
// only to its descendants, so the sibling below may not. 0 without Yama.
static int yama_scope(void) {
    int fd = open("/proc/sys/kernel/yama/ptrace_scope", O_RDONLY);
    char text[8] = {0};
    if (fd < 0) return 0;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    return n > 0 ? atoi(text) : 0;
}

static void check_tracer_exit(void) {
    pid_t tracee = waiting_child();
    pid_t tracer = fork();
    if (tracer == 0) {
        if (request(PTRACE_ATTACH, tracee, 0, 0)) _exit(errno == EPERM && yama_scope() >= 1 ? 6 : 5);
        if (!stopped_with(tracee, SIGSTOP)) _exit(5);
        _exit(0); // without a detach
    }
    int status = 0;
    if (waitpid(tracer, &status, 0) == tracer && WIFEXITED(status) && WEXITSTATUS(status) == 6) {
        printf("skip tracer-exit: Yama's ptrace_scope lets only a descendant be attached to\n");
        kill(tracee, SIGKILL);
        waitpid(tracee, NULL, 0);
        return;
    }
    int tracer_done = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    sleep_ms(20);
    report("tracer-exit", tracer_done && !kill(tracee, SIGUSR1) && exited_with(tracee, 0),
           "the tracee of a tracer that ended did not run on");
}

static void check_exitkill(void) {
    pid_t tracee = waiting_child();
    pid_t tracer = fork();
    if (tracer == 0) {
        if (request(PTRACE_SEIZE, tracee, 0, PTRACE_O_EXITKILL)) _exit(errno == EPERM && yama_scope() >= 1 ? 6 : 5);
        _exit(0); // ends while tracing with PTRACE_O_EXITKILL
    }
    int status = 0;
    if (waitpid(tracer, &status, 0) == tracer && WIFEXITED(status) && WEXITSTATUS(status) == 6) {
        printf("skip tracer-exitkill: Yama's ptrace_scope lets only a descendant be attached to\n");
        kill(tracee, SIGKILL);
        waitpid(tracee, NULL, 0);
        return;
    }
    int tracer_done = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    int tstatus = 0;
    int reaped = waitpid(tracee, &tstatus, 0) == tracee;
    report("tracer-exitkill", tracer_done && reaped && WIFSIGNALED(tstatus) && WTERMSIG(tstatus) == SIGKILL,
           "tracee with PTRACE_O_EXITKILL was not killed with SIGKILL when tracer exited");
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

// ---- Another process's memory while it runs ---------------------------------------------------

enum { REMOTE_BYTES = 100 * 1024 }; // more than one transfer at a time
static volatile uint64_t remote_word = 0x5566778899aabbcc;
static unsigned char remote_bytes[REMOTE_BYTES];

static unsigned char pattern(size_t index) { return (unsigned char)(index * 7 + index / 251); }

// A child that fills remote_bytes, says so on `ready`, waits for a byte on `go` (not stopped: it
// sleeps in read), and exits 0 when remote_word is what process_vm_writev wrote.
static pid_t remote_child(int ready, int go) {
    pid_t pid = fork();
    if (pid == 0) {
        for (size_t index = 0; index < REMOTE_BYTES; ++index) remote_bytes[index] = pattern(index);
        char byte = 1;
        if (write(ready, &byte, 1) != 1 || read(go, &byte, 1) != 1) _exit(2);
        _exit(remote_word == 0x0a0b0c0d0e0f1011 ? 0 : 3);
    }
    return pid;
}

static void check_remote_memory(void) {
    int ready[2], go[2];
    if (pipe(ready) || pipe(go)) {
        report("remote-setup", 0, "pipe");
        return;
    }
    pid_t pid = remote_child(ready[1], go[0]);
    char byte;
    int up = read(ready[0], &byte, 1) == 1;
    report("remote-setup", up, "the child did not start");
    if (!up) return;

    // One read across two local pieces of what remote_bytes holds, in one call.
    static unsigned char copy[REMOTE_BYTES];
    struct iovec local[2] = {{copy, 1000}, {copy + 1000, REMOTE_BYTES - 1000}};
    struct iovec remote = {remote_bytes, REMOTE_BYTES};
    ssize_t got = process_vm_readv(pid, local, 2, &remote, 1, 0);
    int same = got == REMOTE_BYTES;
    for (size_t index = 0; same && index < REMOTE_BYTES; ++index) same = copy[index] == pattern(index);
    report("vm-readv", same, "process_vm_readv did not read what the child wrote");

    // A read that starts in unmapped memory fails; one that runs into it stops there.
    struct iovec into = {copy, 64};
    struct iovec unmapped = {(void *)16, 64};
    errno = 0;
    report("vm-readv-unmapped", process_vm_readv(pid, &into, 1, &unmapped, 1, 0) == -1 && errno == EFAULT,
           "a read of unmapped memory did not fail with EFAULT");
    // A partial read: the first piece is the child's, the second is not.
    struct iovec pieces[2] = {{remote_bytes, 32}, {(void *)16, 32}};
    struct iovec whole = {copy, 64};
    report("vm-readv-partial", process_vm_readv(pid, &whole, 1, pieces, 2, 0) == 32,
           "a read that ran into unmapped memory did not stop there");

    // Arguments.
    errno = 0;
    report("vm-readv-flags", process_vm_readv(pid, &into, 1, &remote, 1, 1) == -1 && errno == EINVAL,
           "nonzero flags were not EINVAL");
    errno = 0;
    report("vm-readv-nobody", process_vm_readv(999999, &into, 1, &remote, 1, 0) == -1 && errno == ESRCH,
           "no such process was not ESRCH");

    // Its own memory.
    uint64_t own = 0;
    struct iovec own_local = {&own, sizeof(own)}, own_remote = {(void *)&remote_word, sizeof(own)};
    report("vm-readv-self", process_vm_readv(getpid(), &own_local, 1, &own_remote, 1, 0) == sizeof(own) &&
                                own == 0x5566778899aabbcc,
           "process_vm_readv of the caller's own memory");

    // A write the child sees, and none into its code, which it may not write.
    uint64_t value = 0x0a0b0c0d0e0f1011;
    struct iovec from = {&value, sizeof(value)}, to = {(void *)&remote_word, sizeof(value)};
    report("vm-writev", process_vm_writev(pid, &from, 1, &to, 1, 0) == sizeof(value), "process_vm_writev");
    struct iovec text = {(void *)(uintptr_t)breakpoint_target, sizeof(value)};
    errno = 0;
    report("vm-writev-text", process_vm_writev(pid, &from, 1, &text, 1, 0) == -1 && errno == EFAULT,
           "a write into the child's code was not EFAULT");

    byte = 1;
    int sent = write(go[1], &byte, 1) == 1;
    report("vm-writev-seen", sent && exited_with(pid, 0), "the child did not see what was written");
    close(ready[0]), close(ready[1]), close(go[0]), close(go[1]);
}

// /proc/PID/mem: the child's memory at the file's offsets, its code written as a debugger writes
// it, and nothing once the child has another program.
static void check_proc_mem(const char *self) {
    int ready[2], go[2];
    if (pipe(ready) || pipe(go)) {
        report("mem-setup", 0, "pipe");
        return;
    }
    // A page nobody may read, which the child has too: a debugger reads it all the same.
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *hidden = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hidden == MAP_FAILED) return;
    memset(hidden, 0x5a, page);
    mprotect(hidden, page, PROT_NONE);
    pid_t pid = remote_child(ready[1], go[0]);
    char byte;
    int up = read(ready[0], &byte, 1) == 1;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    int fd = up ? open(path, O_RDWR) : -1;
    report("mem-open", fd >= 0, "open /proc/PID/mem");
    if (fd < 0) return;

    uint64_t word = 0;
    report("mem-pread", pread(fd, &word, sizeof(word), (off_t)(uintptr_t)&remote_word) == sizeof(word) &&
                            word == 0x5566778899aabbcc,
           "pread of the child's word");
    report("mem-lseek", lseek(fd, (off_t)(uintptr_t)&remote_bytes[100], SEEK_SET) == (off_t)(uintptr_t)&remote_bytes[100] &&
                            read(fd, &byte, 1) == 1 && (unsigned char)byte == pattern(100) &&
                            lseek(fd, 0, SEEK_CUR) == (off_t)(uintptr_t)&remote_bytes[101],
           "read at the offset lseek set, which then moved");
    errno = 0;
    report("mem-unmapped", pread(fd, &word, sizeof(word), 16) == -1 && errno == EIO,
           "a read of unmapped memory was not EIO");
    // Its code: written all the same, read back, and put back.
    uint64_t code = 0, changed = 0, back = 0;
    off_t text = (off_t)(uintptr_t)breakpoint_target;
    int read_code = pread(fd, &code, sizeof(code), text) == sizeof(code);
    uint64_t trap = (code & ~(uint64_t)0xff) | 0xcc;
    int wrote = read_code && pwrite(fd, &trap, sizeof(trap), text) == sizeof(trap);
    int seen = wrote && pread(fd, &changed, sizeof(changed), text) == sizeof(changed) && changed == trap;
    int restored = seen && pwrite(fd, &code, sizeof(code), text) == sizeof(code) &&
                   pread(fd, &back, sizeof(back), text) == sizeof(back) && back == code;
    report("mem-write-code", restored, "a write into the child's code (FOLL_FORCE)");
    uint64_t value = 0x0a0b0c0d0e0f1011;
    report("mem-pwrite", pwrite(fd, &value, sizeof(value), (off_t)(uintptr_t)&remote_word) == sizeof(value),
           "pwrite of the child's word");
    word = 0;
    struct iovec into = {&word, sizeof(word)}, none = {hidden, sizeof(word)};
    errno = 0;
    int vm_refused = process_vm_readv(pid, &into, 1, &none, 1, 0) == -1 && errno == EFAULT;
    report("mem-prot-none", vm_refused && pread(fd, &word, sizeof(word), (off_t)(uintptr_t)hidden) == sizeof(word) &&
                                word == 0x5a5a5a5a5a5a5a5a,
           "a PROT_NONE page: process_vm_readv EFAULT, /proc/PID/mem reads it");

    // A fork child's descriptor is the same open file: its read moves the parent's position.
    off_t start = (off_t)(uintptr_t)&remote_bytes[200];
    int placed = lseek(fd, start, SEEK_SET) == start;
    pid_t reader = fork();
    if (reader == 0) _exit(read(fd, &byte, 1) == 1 && (unsigned char)byte == pattern(200) ? 0 : 1);
    report("mem-fork-position", placed && exited_with(reader, 0) && lseek(fd, 0, SEEK_CUR) == start + 1,
           "the fork child's read did not move the parent's position");

    // Its own.
    int own = open("/proc/self/mem", O_RDONLY);
    word = 0;
    report("mem-self", own >= 0 && pread(own, &word, sizeof(word), (off_t)(uintptr_t)&poked) == sizeof(word) &&
                           word == 0x1122334455667788,
           "pread of /proc/self/mem");
    if (own >= 0) close(own);

    byte = 1;
    report("mem-seen", write(go[1], &byte, 1) == 1 && exited_with(pid, 0), "the child did not see what was written");
    munmap(hidden, page);
    close(fd);
    close(ready[0]), close(ready[1]), close(go[0]), close(go[1]);

    // A child that runs another program: the file opened before reads nothing of the new one.
    int synced[2];
    if (pipe(synced)) return;
    pid = fork();
    if (pid == 0) {
        close(synced[0]);
        char fd_text[16];
        snprintf(fd_text, sizeof(fd_text), "%d", synced[1]);
        // It stops while its parent opens its memory, then becomes `self idle FD`, which says so
        // on FD and sleeps.
        kill(getpid(), SIGSTOP);
        execl(self, self, "idle", fd_text, (char *)NULL);
        _exit(3);
    }
    close(synced[1]);
    int stopped = 0;
    int status;
    stopped = waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status);
    snprintf(path, sizeof(path), "/proc/%d/mem", (int)pid);
    fd = stopped ? open(path, O_RDONLY) : -1;
    int before = fd >= 0 && pread(fd, &word, sizeof(word), (off_t)(uintptr_t)&poked) == sizeof(word);
    kill(pid, SIGCONT);
    int execed = read(synced[0], &byte, 1) == 1;
    errno = 0;
    ssize_t after = fd >= 0 ? pread(fd, &word, sizeof(word), (off_t)(uintptr_t)&poked) : -1;
    char detail[96];
    snprintf(detail, sizeof(detail), "read after execve gave %zd (errno %d)", after, errno);
    report("mem-after-exec", before && execed && after == 0, detail);
    if (fd >= 0) close(fd);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(synced[0]);
}

#if defined(__x86_64__)
extern char step_nop0[], step_nop1[], step_nop2[], step_sys[], step_after_sys[];

__attribute__((noinline)) static long step_target(void) {
    long ret;
    __asm__ volatile(
        ".globl step_nop0, step_nop1, step_nop2, step_sys, step_after_sys\n"
        "step_nop0:\n"
        "nop\n"
        "step_nop1:\n"
        "nop\n"
        "step_nop2:\n"
        "nop\n"
        "mov $39, %%rax\n" // SYS_getpid
        "step_sys:\n"
        "syscall\n"
        "step_after_sys:\n"
        "nop\n"
        : "=a"(ret)
        :
        : "rcx", "r11", "memory");
    return ret;
}

extern char stop_after_kill[], stop_nop1[];

// The child stops itself with its own `syscall` (kill(getpid(), SIGSTOP)), followed by two nops.
__attribute__((noinline)) static void stop_in_call(long self) {
    __asm__ volatile(
        ".globl stop_after_kill, stop_nop1\n"
        "mov $62, %%eax\n" // SYS_kill
        "syscall\n"
        "stop_after_kill:\n"
        "nop\n"
        "stop_nop1:\n"
        "nop\n"
        :
        : "D"(self), "S"((long)SIGSTOP)
        : "rax", "rcx", "r11", "memory");
}

// PTRACE_SINGLESTEP from a signal-delivery stop made as a system call returned: the first step runs
// the one instruction after the call (no trap before it runs), with TRAP_TRACE.
static void check_step_from_call(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) _exit(2);
        stop_in_call(getpid());
        _exit(0);
    }
    int status = 0;
    struct user_regs_struct regs = {0};
    siginfo_t si = {0};
    int stopped = waitpid(pid, &status, 0) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP &&
                  ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == (uint64_t)(uintptr_t)stop_after_kill;
    int stepped = stopped && ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0 && waitpid(pid, &status, 0) == pid &&
                  WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP && ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 &&
                  si.si_code == TRAP_TRACE && ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 &&
                  regs.rip == (uint64_t)(uintptr_t)stop_nop1;
    char detail[96];
    snprintf(detail, sizeof(detail), "stopped %d, step stopped at %+ld from the call (code %d)", stopped,
             (long)(regs.rip - (uint64_t)(uintptr_t)stop_after_kill), si.si_code);
    report("singlestep-from-call", stepped, detail);
    if (ptrace(PTRACE_CONT, pid, 0, 0) != 0) kill(pid, SIGKILL);
    report("singlestep-from-call-exit", exited_with(pid, 0), "child exited after the step");
}

static void check_step_xstate_debugreg(void) {
    pid_t pid = fork();
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) != 0) _exit(2);
        raise(SIGSTOP);
        long got = step_target();
        _exit(got == getpid() ? 0 : 3);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) {
        report("step-setup", 0, "child did not stop on SIGSTOP");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return;
    }

    // 1. NT_X86_XSTATE (0x202) GETREGSET / SETREGSET + header validation (LTP ptrace07). The regset is
    // the whole uncompacted XSAVE area of every user feature the kernel enables, which with AMX is
    // over 11 KiB: GETREGSET says how big, and SETREGSET takes exactly that much (xstateregs_set:
    // EFAULT for less), then refuses a header XRSTOR would fault on with EINVAL.
    enum { TEST_NT_X86_XSTATE = 0x202, XSTATE_ROOM = 65536 };
    static unsigned char xbuf[XSTATE_ROOM], bad[XSTATE_ROOM], mod[XSTATE_ROOM], check[XSTATE_ROOM];
    memset(xbuf, 0, sizeof(xbuf));
    struct iovec iov = {.iov_base = xbuf, .iov_len = sizeof(xbuf)};
    errno = 0;
    int got_xstate = ptrace(PTRACE_GETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &iov) == 0;
    report("xstate-get", got_xstate && iov.iov_len >= 576 && iov.iov_len < sizeof(xbuf),
           "GETREGSET(NT_X86_XSTATE) gives the whole XSAVE area");
    if (got_xstate && iov.iov_len >= 576 && iov.iov_len < sizeof(xbuf)) {
        size_t xlen = iov.iov_len;
        memcpy(bad, xbuf, xlen);
        struct iovec biov = {.iov_base = bad, .iov_len = xlen - 64};
        errno = 0;
        int short_refused = ptrace(PTRACE_SETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &biov) == -1 &&
                            errno == EFAULT;
        report("xstate-set-short", short_refused, "SETREGSET(NT_X86_XSTATE) of less than the whole area is EFAULT");

        uint64_t one = 1;
        memcpy(bad + 520, &one, sizeof(one)); // non-zero xcomp_bv
        biov.iov_len = xlen;
        errno = 0;
        int bad_xcomp = ptrace(PTRACE_SETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &biov) == -1 &&
                        errno == EINVAL;

        memcpy(bad, xbuf, xlen);
        uint64_t bad_bv = UINT64_C(1) << 62;
        memcpy(bad + 512, &bad_bv, sizeof(bad_bv)); // unsupported xstate_bv bit
        biov.iov_len = xlen;
        errno = 0;
        int bad_feat = ptrace(PTRACE_SETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &biov) == -1 &&
                       errno == EINVAL;
        report("xstate-set-bad-header", bad_xcomp && bad_feat,
               "SETREGSET(NT_X86_XSTATE) must reject non-zero xcomp_bv and unsupported xstate_bv with EINVAL");

        // Round-trip an XMM0 byte through XSTATE.
        memcpy(mod, xbuf, xlen);
        uint64_t bv = 0;
        memcpy(&bv, mod + 512, sizeof(bv));
        bv |= 2; // SSE present
        memcpy(mod + 512, &bv, sizeof(bv));
        mod[160] ^= 0x5a;
        struct iovec miov = {.iov_base = mod, .iov_len = xlen};
        int set_ok = ptrace(PTRACE_SETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &miov) == 0;
        memset(check, 0, sizeof(check));
        struct iovec ciov = {.iov_base = check, .iov_len = sizeof(check)};
        int reget_ok = set_ok && ptrace(PTRACE_GETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &ciov) == 0 &&
                       ciov.iov_len == xlen && check[160] == mod[160];
        // Restore original XSTATE.
        struct iovec riov = {.iov_base = xbuf, .iov_len = xlen};
        ptrace(PTRACE_SETREGSET, pid, (void *)(uintptr_t)TEST_NT_X86_XSTATE, &riov);
        report("xstate-set-roundtrip", reget_ok, "SETREGSET/GETREGSET(NT_X86_XSTATE) round-trip");
    }

    // 2. Debug registers DR0..DR7 via PEEKUSER / POKEUSER (LTP ptrace08). There are no DR4 and DR5
    // (EIO). An address or a DR7 that would make a breakpoint hw_breakpoint refuses (in the kernel's
    // half, an I/O breakpoint) is EINVAL and changes nothing. DR7's reserved bits, GD among them,
    // are not acted on but read back as written.
    const unsigned long dr0_off = 848, dr7_off = dr0_off + 7 * 8;
    unsigned long valid_addr = (unsigned long)(uintptr_t)step_nop0;
    int dr0_set = ptrace(PTRACE_POKEUSER, pid, (void *)dr0_off, (void *)valid_addr) == 0;
    errno = 0;
    unsigned long dr0_got = (unsigned long)ptrace(PTRACE_PEEKUSER, pid, (void *)dr0_off, 0);
    int dr0_ok = dr0_set && errno == 0 && dr0_got == valid_addr;

    errno = 0;
    int dr0_kern = ptrace(PTRACE_POKEUSER, pid, (void *)dr0_off, (void *)0xffffffff80000000UL) == -1 && errno == EINVAL;
    errno = 0;
    int dr0_kept = (unsigned long)ptrace(PTRACE_PEEKUSER, pid, (void *)dr0_off, 0) == valid_addr && errno == 0;
    errno = 0;
    int dr4_bad = ptrace(PTRACE_POKEUSER, pid, (void *)(dr0_off + 4 * 8), (void *)0x1000UL) == -1 && errno == EIO;
    errno = 0;
    int dr7_gd = ptrace(PTRACE_POKEUSER, pid, (void *)dr7_off, (void *)(1UL << 13)) == 0;
    errno = 0;
    int dr7_gd_read = (unsigned long)ptrace(PTRACE_PEEKUSER, pid, (void *)dr7_off, 0) == (1UL << 13) && errno == 0;
    errno = 0;
    int dr7_io = ptrace(PTRACE_POKEUSER, pid, (void *)dr7_off, (void *)((2UL << 16) | 1UL)) == -1 && errno == EINVAL;
    errno = 0;
    int dr7_kept = (unsigned long)ptrace(PTRACE_PEEKUSER, pid, (void *)dr7_off, 0) == (1UL << 13) && errno == 0;
    // Clear DR0 back to 0 so the child runs cleanly.
    ptrace(PTRACE_POKEUSER, pid, (void *)dr7_off, (void *)0UL);
    ptrace(PTRACE_POKEUSER, pid, (void *)dr0_off, (void *)0UL);
    report("debugreg-rw", dr0_ok, "POKEUSER/PEEKUSER DR0");
    report("debugreg-validate", dr0_kern && dr0_kept && dr4_bad && dr7_io && dr7_kept,
           "POKEUSER: kernel DR0 and a DR7 I/O breakpoint EINVAL and unchanged, DR4 EIO");
    report("debugreg-dr7-reserved", dr7_gd && dr7_gd_read, "POKEUSER DR7.GD is accepted and reads back");

    // 3. PTRACE_SINGLESTEP: place a software breakpoint at step_nop0, hit it, restore, then step
    // across step_nop0 -> step_nop1 -> step_nop2 -> mov -> syscall -> step_after_sys.
    unsigned long bp_addr = (unsigned long)(uintptr_t)step_nop0;
    errno = 0;
    unsigned long orig_word = (unsigned long)ptrace(PTRACE_PEEKTEXT, pid, (void *)bp_addr, 0);
    unsigned long trap_word = (orig_word & ~0xffUL) | 0xccUL;
    int bp_set = errno == 0 && ptrace(PTRACE_POKETEXT, pid, (void *)bp_addr, (void *)trap_word) == 0 &&
                 ptrace(PTRACE_CONT, pid, 0, 0) == 0;
    int hit_bp = bp_set && waitpid(pid, &status, 0) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP;
    struct user_regs_struct regs = {0};
    int restored_bp = hit_bp && ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == bp_addr + 1 &&
                      ptrace(PTRACE_POKETEXT, pid, (void *)bp_addr, (void *)orig_word) == 0;
    if (restored_bp) {
        regs.rip = bp_addr;
        restored_bp = ptrace(PTRACE_SETREGS, pid, 0, &regs) == 0;
    }

    int step_ok = restored_bp;
    int clean_tf = 1;
    uint64_t expected_rips[3] = {(uint64_t)(uintptr_t)step_nop1, (uint64_t)(uintptr_t)step_nop2,
                                 (uint64_t)(uintptr_t)step_nop2 + 1};
    for (int i = 0; i < 3 && step_ok; ++i) {
        siginfo_t si = {0};
        step_ok = ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0 && waitpid(pid, &status, 0) == pid &&
                  WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
                  ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == TRAP_TRACE &&
                  ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == expected_rips[i];
        if (regs.eflags & 0x100) clean_tf = 0;
    }
    report("singlestep-insns", step_ok, "PTRACE_SINGLESTEP advances one instruction at a time with TRAP_TRACE");
    report("singlestep-clean-tf", step_ok && clean_tf, "GETREGS hides synthetic TF set by PTRACE_SINGLESTEP");

    // Step across `mov $39, %rax` and then `syscall`: must stop at step_after_sys with rax == pid.
    int sys_ok = step_ok;
    if (sys_ok) {
        // Step over `mov $39, %rax` onto `step_sys`.
        sys_ok = ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0 && waitpid(pid, &status, 0) == pid &&
                 WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
                 ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == (uint64_t)(uintptr_t)step_sys;
    }
    if (sys_ok) {
        // Step over `syscall` onto `step_after_sys`: the kernel reports the step as the call returns
        // (syscall_exit_work, x86's user_single_step_report), so with TRAP_BRKPT, not a #DB's TRAP_TRACE.
        siginfo_t si = {0};
        sys_ok = ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0 && waitpid(pid, &status, 0) == pid &&
                 WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
                 ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_code == TRAP_BRKPT &&
                 (uintptr_t)si.si_addr == (uintptr_t)step_after_sys &&
                 ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && regs.rip == (uint64_t)(uintptr_t)step_after_sys &&
                 (pid_t)regs.rax == pid && !(regs.eflags & 0x100);
    }
    report("singlestep-syscall", sys_ok, "PTRACE_SINGLESTEP over syscall stops at next instruction with result");

    if (ptrace(PTRACE_CONT, pid, 0, 0) != 0) kill(pid, SIGKILL);
    report("step-child-exit", exited_with(pid, 0), "child exited cleanly after single-stepping");
}
#endif

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "idle")) {
        // Another program in a child (check_proc_mem): says so, then sleeps until it is killed.
        char byte = 1;
        if (write(atoi(argv[2]), &byte, 1) != 1) return 2;
        for (;;) pause();
    }
    check_signal_stops();
    check_two_stops();
    check_stop_in_call(1);
    check_stop_in_call(0);
    check_attach();
    check_tracer_exit();
    check_exitkill();
    check_registers();
#if defined(__x86_64__)
    check_step_xstate_debugreg();
    check_step_from_call();
#endif
    check_remote_memory();
    check_proc_mem(argv[0][0] == '/' ? argv[0] : "/proc/self/exe");
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
