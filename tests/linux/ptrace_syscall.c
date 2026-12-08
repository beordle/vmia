// ptrace's system call stops and events (refactor/32-ptrace.md, step 3), against the host kernel
// first: PTRACE_SYSCALL's stops at each call's entry and exit, with and without TRACESYSGOOD, the
// registers a tracer sees there (orig_rax, rax -ENOSYS at the entry, the result at the exit) and
// PTRACE_GET_SYSCALL_INFO (which, as Linux's, knows the stop only with TRACESYSGOOD); a call the tracer skips (orig_rax -1) or replaces at its entry; the
// events of fork, vfork (and its end), clone, execve and exit, with the new task traced from its
// birth and the tracer, not its parent, told of its exit; the SIGTRAP after an execve without
// TRACEEXEC; an execve's entry, event and exit stops, the new program's first entry after them, in
// a fork child and in a vfork child (whose new program runs in another host process under vmia);
// SECCOMP_RET_TRACE: PTRACE_EVENT_SECCOMP with the filter's data, a call the tracer lets run, skips
// or replaces there, its place between the entry and exit stops, and ENOSYS without TRACESECCOMP.
// Prints one line per check and PASSED when all pass. `ptrace_syscall exit7` exits with 7.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

// Linux's, which not every C library declares (linux/ptrace.h).
enum {
    SYSCALL_INFO = 0x420e, // PTRACE_GET_SYSCALL_INFO
    INFO_NONE = 0, INFO_ENTRY = 1, INFO_EXIT = 2,
    O_TRACESYSGOOD = 1, O_TRACEFORK = 2, O_TRACEVFORK = 4, O_TRACECLONE = 8, O_TRACEEXEC = 0x10,
    O_TRACEVFORKDONE = 0x20, O_TRACEEXIT = 0x40, O_TRACESECCOMP = 0x80, INFO_SECCOMP = 3,
    EVENT_FORK = 1, EVENT_VFORK = 2, EVENT_CLONE = 3, EVENT_EXEC = 4, EVENT_VFORK_DONE = 5, EVENT_EXIT = 6,
    EVENT_SECCOMP = 7, SECCOMP_DATA = 0x42,
};
#define AUDIT_ARCH_X86_64_ 0xc000003eu

struct syscall_info {
    uint8_t op;
    uint8_t pad[3];
    uint32_t arch;
    uint64_t instruction_pointer, stack_pointer;
    union {
        struct { uint64_t nr, args[6]; } entry;
        struct { int64_t rval; uint8_t is_error; } exit;
        struct { uint64_t nr, args[6]; uint32_t ret_data; } seccomp;
    };
};

static int failures;
static const char *self;

static void report(const char *name, int ok, const char *detail) {
    printf("%s %s", ok ? "ok" : "FAIL", name);
    if (!ok) printf(": %s", detail);
    printf("\n");
    fflush(stdout);
    if (!ok) ++failures;
}

static long request(int operation, pid_t pid, long address, long data) {
    return syscall(SYS_ptrace, operation, pid, address, data);
}

// The next stop or end of `pid`, as waitpid reports it with __WALL: its status, or -1.
static int next(pid_t pid) {
    int status = 0;
    return waitpid(pid, &status, __WALL) == pid ? status : -1;
}

static int stopped_with(int status, int signo) { return status != -1 && WIFSTOPPED(status) && WSTOPSIG(status) == signo; }
static int event_of(int status) { return status == -1 ? -1 : (status >> 16) & 0xff; }

// The next stop or end of `pid` but the SIGCHLD its children's ends send it, which it is given.
static int next_but_sigchld(pid_t pid) {
    for (;;) {
        int status = next(pid);
        if (!stopped_with(status, SIGCHLD) || event_of(status)) return status;
        if (request(PTRACE_CONT, pid, 0, SIGCHLD)) return -1;
    }
}

static void end(pid_t pid) {
    kill(pid, SIGKILL);
    waitpid(pid, NULL, __WALL);
}

// A child that asks to be traced and stops itself; the tracer finds it stopped (SIGSTOP), sets
// `options` and goes on. Then `body` runs in it.
static pid_t traced(void (*body)(void), int options, const char *name) {
    pid_t pid = fork();
    if (pid == 0) {
        if (request(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
        raise(SIGSTOP);
        body();
        _exit(0);
    }
    int ok = stopped_with(next(pid), SIGSTOP) && !request(PTRACE_SETOPTIONS, pid, 0, options);
    report(name, ok, "the child did not stop for its tracer, or SETOPTIONS failed");
    if (!ok) {
        end(pid);
        return -1;
    }
    return pid;
}

// ---- System call stops ----------------------------------------------------------------------------

static void call_getppid(void) {
    long ppid = syscall(SYS_getppid);
    _exit(ppid == (long)getppid() ? 0 : 1);
}

// Runs the child from stop to stop with PTRACE_SYSCALL until it ends, and looks at its getppid.
static void check_syscall_stops(int sysgood) {
    pid_t pid = traced(call_getppid, sysgood ? O_TRACESYSGOOD : 0, sysgood ? "sysgood-setup" : "syscall-setup");
    if (pid < 0) return;
    int signo = sysgood ? (SIGTRAP | 0x80) : SIGTRAP;
    int all_trap = 1, siginfo = 0, entry_regs = 0, exit_regs = 0, entry_info = 0, exit_info = 0, exit_group = 0, alternate = 1;
    int in_call = 0, stops = 0, status;
    long last_entry = -1;
    char detail[160] = "no stop at all";
    for (;;) {
        if (request(PTRACE_SYSCALL, pid, 0, 0)) break;
        status = next(pid);
        if (status == -1 || !WIFSTOPPED(status)) break;
        if (WSTOPSIG(status) != signo) {
            all_trap = 0;
            snprintf(detail, sizeof(detail), "a stop with %#x", status);
            continue;
        }
        ++stops;
        struct user_regs_struct regs;
        struct syscall_info info;
        memset(&info, 0xff, sizeof(info));
        long size = request(SYSCALL_INFO, pid, sizeof(info), (long)&info);
        if (request(PTRACE_GETREGS, pid, 0, (long)&regs)) break;
        int entry = !in_call;
        // The entry shows rax -ENOSYS (only a call that returned ENOSYS shows it at its exit).
        if (entry != (regs.rax == (unsigned long long)-ENOSYS) && regs.orig_rax != SYS_exit_group) alternate = 0;
        // Without TRACESYSGOOD, Linux cannot tell a system call stop from a SIGTRAP: no call.
        if (!sysgood ? info.op != INFO_NONE || size != 24
                     : (entry && info.op != INFO_ENTRY) || (!entry && info.op != INFO_EXIT))
            alternate = 0;
        if (entry) {
            last_entry = (long)regs.orig_rax;
            if (regs.orig_rax == SYS_getppid) {
                siginfo_t si;
                memset(&si, 0, sizeof(si));
                siginfo = !request(PTRACE_GETSIGINFO, pid, 0, (long)&si) && si.si_signo == SIGTRAP &&
                          si.si_code == signo;
            }
            if (regs.orig_rax == SYS_getppid)
                entry_regs = regs.rax == (unsigned long long)-ENOSYS,
                entry_info = !sysgood || (size == 80 && info.arch == AUDIT_ARCH_X86_64_ && info.entry.nr == SYS_getppid &&
                             info.instruction_pointer == regs.rip && info.stack_pointer == regs.rsp);
            if (regs.orig_rax == SYS_exit_group) exit_group = !sysgood || info.entry.args[0] == 0;
        } else if (regs.orig_rax == SYS_getppid) {
            exit_regs = regs.rax == (unsigned long long)getpid();
            exit_info = !sysgood || (size == 33 && info.exit.rval == getpid() && !info.exit.is_error);
        }
        in_call = !in_call;
    }
    int exited = status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    const char *tag = sysgood ? "sysgood" : "syscall";
    char name[64];
    snprintf(name, sizeof(name), "%s-stops", tag);
    report(name, all_trap && stops >= 5 && alternate, detail);
    snprintf(name, sizeof(name), "%s-siginfo", tag);
    report(name, siginfo, "PTRACE_GETSIGINFO at getppid's entry: not SIGTRAP with the stop's code");
    snprintf(name, sizeof(name), "%s-entry-regs", tag);
    report(name, entry_regs, "getppid's entry: orig_rax, or rax not -ENOSYS");
    snprintf(name, sizeof(name), "%s-exit-regs", tag);
    report(name, exit_regs, "getppid's exit: rax not the tracer's pid");
    snprintf(name, sizeof(name), "%s-info-entry", tag);
    report(name, entry_info, "PTRACE_GET_SYSCALL_INFO at getppid's entry");
    snprintf(name, sizeof(name), "%s-info-exit", tag);
    report(name, exit_info, "PTRACE_GET_SYSCALL_INFO at getppid's exit");
    snprintf(name, sizeof(name), "%s-exit-group", tag);
    report(name, exit_group && last_entry == SYS_exit_group && exited, "exit_group's entry was not the last stop");
    if (!exited) end(pid);
}

// At a signal-delivery-stop there is no call: PTRACE_GET_SYSCALL_INFO says so.
static void check_info_none(void) {
    pid_t pid = traced(call_getppid, 0, "info-none-setup");
    if (pid < 0) return;
    struct syscall_info info;
    memset(&info, 0xff, sizeof(info));
    long size = request(SYSCALL_INFO, pid, sizeof(info), (long)&info);
    report("info-none", size == 24 && info.op == INFO_NONE && info.arch == AUDIT_ARCH_X86_64_,
           "PTRACE_GET_SYSCALL_INFO at a signal-delivery-stop");
    end(pid);
}

static void skip_and_replace(void) {
    long first = syscall(SYS_getppid);  // skipped: the tracer's 4321
    long second = syscall(SYS_getppid); // replaced by getpid
    _exit((first == 4321 ? 1 : 0) | (second == getpid() ? 2 : 0));
}

// The entry stop of the next getppid, with its registers in *regs: 1, or 0 when the child ended.
static int to_getppid(pid_t pid, struct user_regs_struct *regs) {
    for (int in_call = 0;; in_call = !in_call) {
        if (request(PTRACE_SYSCALL, pid, 0, 0) || !WIFSTOPPED(next(pid))) return 0;
        if (request(PTRACE_GETREGS, pid, 0, (long)regs)) return 0;
        if (!in_call && regs->orig_rax == SYS_getppid) return 1;
    }
}

static void check_skip_and_replace(void) {
    pid_t pid = traced(skip_and_replace, O_TRACESYSGOOD, "skip-setup");
    if (pid < 0) return;
    struct user_regs_struct regs;
    int skipped = 0, exit_seen = 0, replaced = 0;
    if (to_getppid(pid, &regs)) {
        regs.orig_rax = (unsigned long long)-1;
        regs.rax = 4321;
        skipped = !request(PTRACE_SETREGS, pid, 0, (long)&regs);
        // A skipped call has its exit stop all the same, with the tracer's value.
        struct user_regs_struct at_exit;
        exit_seen = skipped && !request(PTRACE_SYSCALL, pid, 0, 0) && stopped_with(next(pid), SIGTRAP | 0x80) &&
                    !request(PTRACE_GETREGS, pid, 0, (long)&at_exit) && at_exit.rax == 4321;
    }
    if (exit_seen && to_getppid(pid, &regs)) {
        regs.orig_rax = SYS_getpid;
        replaced = !request(PTRACE_SETREGS, pid, 0, (long)&regs) && !request(PTRACE_CONT, pid, 0, 0);
    }
    int status = replaced ? next(pid) : -1;
    report("skip-exit-stop", exit_seen, "no exit stop after a skipped call, or not with the tracer's rax");
    report("skip-result", status != -1 && WIFEXITED(status) && (WEXITSTATUS(status) & 1),
           "the skipped call did not return the tracer's value");
    report("replace-call", status != -1 && WIFEXITED(status) && (WEXITSTATUS(status) & 2),
           "the call whose number the tracer changed did not run as getpid");
    if (status == -1) end(pid);
}

// ---- Events ---------------------------------------------------------------------------------------

static void fork_exec(void) {
    pid_t pid = fork();
    if (pid == 0) {
        execl(self, self, "exit7", (char *)NULL);
        _exit(3);
    }
    int status = 0;
    _exit(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7 ? 0 : 1);
}

static void check_fork_exec_exit(void) {
    pid_t pid = traced(fork_exec, O_TRACEFORK | O_TRACEEXEC | O_TRACEEXIT, "events-setup");
    if (pid < 0) return;
    unsigned long message = 0;
    int status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    int forked = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_FORK &&
                 !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message > 0;
    report("fork-event", forked, "no PTRACE_EVENT_FORK with the child's pid");
    if (!forked) {
        end(pid);
        return;
    }
    pid_t child = (pid_t)message;
    report("fork-child-traced", stopped_with(next(child), SIGSTOP), "the new child did not start stopped for the tracer");
    request(PTRACE_CONT, pid, 0, 0);
    status = request(PTRACE_CONT, child, 0, 0) ? -1 : next(child);
    report("exec-event", stopped_with(status, SIGTRAP) && event_of(status) == EVENT_EXEC &&
                             !request(PTRACE_GETEVENTMSG, child, 0, (long)&message) && message == (unsigned long)child,
           "no PTRACE_EVENT_EXEC with the former tid");
    status = request(PTRACE_CONT, child, 0, 0) ? -1 : next(child);
    report("exit-event", stopped_with(status, SIGTRAP) && event_of(status) == EVENT_EXIT &&
                             !request(PTRACE_GETEVENTMSG, child, 0, (long)&message) && message == 7 << 8,
           "no PTRACE_EVENT_EXIT with the exit status");
    status = request(PTRACE_CONT, child, 0, 0) ? -1 : next(child);
    report("tracer-sees-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 7,
           "the tracer, not the parent, was not told of the child's exit");
    // The parent saw it too, after the tracer: it exits 0, through its own exit event.
    status = next_but_sigchld(pid);
    int exit_event = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_EXIT;
    status = exit_event && !request(PTRACE_CONT, pid, 0, 0) ? next_but_sigchld(pid) : -1;
    report("parent-sees-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "the parent's waitpid did not see the child's 7 after the tracer");
    if (status == -1) end(pid);
}

static void exec_plain(void) {
    execl(self, self, "exit7", (char *)NULL);
    _exit(3);
}

static void check_exec_sigtrap(void) {
    pid_t pid = traced(exec_plain, 0, "exec-sigtrap-setup");
    if (pid < 0) return;
    int status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    report("exec-sigtrap", stopped_with(status, SIGTRAP) && event_of(status) == 0,
           "no SIGTRAP after an execve without TRACEEXEC");
    status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    report("exec-sigtrap-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 7,
           "the new program did not run on");
    if (status == -1) end(pid);
}

static void *thread_body(void *arg) { return arg; }

static void make_thread(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, thread_body, NULL)) _exit(1);
    pthread_join(thread, NULL);
}

static void check_clone(void) {
    pid_t pid = traced(make_thread, O_TRACECLONE, "clone-setup");
    if (pid < 0) return;
    unsigned long message = 0;
    int status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    int cloned = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_CLONE &&
                 !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message > 0;
    report("clone-event", cloned, "no PTRACE_EVENT_CLONE with the thread's tid");
    if (!cloned) {
        end(pid);
        return;
    }
    pid_t thread = (pid_t)message;
    report("clone-thread-traced", stopped_with(next(thread), SIGSTOP), "the new thread did not start stopped");
    request(PTRACE_CONT, thread, 0, 0);
    request(PTRACE_CONT, pid, 0, 0);
    status = next(thread);
    report("thread-exit-seen", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "the tracer was not told of the thread's end");
    status = next_but_sigchld(pid);
    report("clone-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0, "the process did not end");
    if (status == -1) end(pid);
}

static void make_vfork(void) {
    pid_t pid = vfork();
    if (pid == 0) _exit(5);
    int status = 0;
    _exit(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 5 ? 0 : 1);
}

static void check_vfork(void) {
    pid_t pid = traced(make_vfork, O_TRACEVFORK | O_TRACEVFORKDONE, "vfork-setup");
    if (pid < 0) return;
    unsigned long message = 0;
    int status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    int vforked = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_VFORK &&
                  !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message > 0;
    report("vfork-event", vforked, "no PTRACE_EVENT_VFORK with the child's pid");
    if (!vforked) {
        end(pid);
        return;
    }
    pid_t child = (pid_t)message;
    report("vfork-child-traced", stopped_with(next(child), SIGSTOP), "the vfork child did not start stopped");
    request(PTRACE_CONT, pid, 0, 0);
    request(PTRACE_CONT, child, 0, 0);
    status = next(child);
    report("vfork-child-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 5,
           "the tracer was not told of the vfork child's exit");
    status = next_but_sigchld(pid);
    report("vfork-done-event", stopped_with(status, SIGTRAP) && event_of(status) == EVENT_VFORK_DONE &&
                                   !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message == (unsigned long)child,
           "no PTRACE_EVENT_VFORK_DONE once the child let its parent go");
    status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next_but_sigchld(pid);
    report("vfork-exit", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "the parent did not see its vfork child's 5");
    if (status == -1) end(pid);
}

// ---- An execve's stops, in place and from a vfork child --------------------------------------------

static void vfork_exec(void) {
    pid_t pid = vfork();
    if (pid == 0) {
        execl(self, self, "exit7", (char *)NULL);
        _exit(3);
    }
    int status = 0;
    _exit(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7 ? 0 : 1);
}

// The next stop of `child` from PTRACE_SYSCALL (signal `deliver` passed on): its status, and at a
// system call stop its PTRACE_GET_SYSCALL_INFO and registers.
static int syscall_next(pid_t child, int deliver, struct syscall_info *info, struct user_regs_struct *regs) {
    int status = request(PTRACE_SYSCALL, child, 0, deliver) ? -1 : next(child);
    memset(info, 0xff, sizeof(*info));
    memset(regs, 0, sizeof(*regs));
    if (stopped_with(status, SIGTRAP | 0x80) &&
        (request(SYSCALL_INFO, child, sizeof(*info), (long)info) <= 0 || request(PTRACE_GETREGS, child, 0, (long)regs)))
        return -1;
    return status;
}

// A traced child (fork's or vfork's) calls execve: its tracer sees the call's entry, its
// PTRACE_EVENT_EXEC (or, without TRACEEXEC, the SIGTRAP after it), the call's exit stop with 0,
// and then the new program's first call's entry, wherever the new program runs.
static void check_exec_stops(int by_vfork, int exec_event) {
    char name[64];
    snprintf(name, sizeof(name), "%s-exec%s", by_vfork ? "vfork" : "fork", exec_event ? "-event" : "");
    int options = O_TRACESYSGOOD | (by_vfork ? O_TRACEVFORK : O_TRACEFORK) | (exec_event ? O_TRACEEXEC : 0);
    char setup[80];
    snprintf(setup, sizeof(setup), "%s-setup", name);
    pid_t pid = traced(by_vfork ? vfork_exec : fork_exec, options, setup);
    if (pid < 0) return;
    unsigned long message = 0;
    int status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    int made = stopped_with(status, SIGTRAP) && event_of(status) == (by_vfork ? EVENT_VFORK : EVENT_FORK) &&
               !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message > 0;
    pid_t child = (pid_t)message;
    if (!made || !stopped_with(next(child), SIGSTOP)) {
        report(name, 0, "no new child stopped for the tracer");
        end(pid);
        return;
    }
    request(PTRACE_CONT, pid, 0, 0);
    struct syscall_info info;
    struct user_regs_struct regs;
    char detail[160] = "no execve entry";
    int ok = 0;
    for (int stops = 0; stops < 64; ++stops) {
        status = syscall_next(child, 0, &info, &regs);
        if (!stopped_with(status, SIGTRAP | 0x80)) break;
        if (info.op == INFO_ENTRY && info.entry.nr == SYS_execve) {
            ok = 1;
            break;
        }
    }
    if (ok && exec_event) {
        status = syscall_next(child, 0, &info, &regs);
        ok = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_EXEC;
        if (!ok) snprintf(detail, sizeof(detail), "after execve's entry %#x, not PTRACE_EVENT_EXEC", status);
    }
    if (ok) {
        status = syscall_next(child, 0, &info, &regs);
        ok = stopped_with(status, SIGTRAP | 0x80) && info.op == INFO_EXIT && info.exit.rval == 0 &&
             regs.orig_rax == SYS_execve && regs.rax == 0;
        if (!ok)
            snprintf(detail, sizeof(detail), "no execve exit stop with 0: %#x op %d orig_rax %lld rax %lld", status,
                     info.op, (long long)regs.orig_rax, (long long)regs.rax);
    }
    int deliver = 0;
    if (ok && !exec_event) {
        status = syscall_next(child, 0, &info, &regs);
        ok = stopped_with(status, SIGTRAP) && event_of(status) == 0;
        if (!ok) snprintf(detail, sizeof(detail), "after execve's exit %#x, not its SIGTRAP", status);
    }
    if (ok) {
        status = syscall_next(child, deliver, &info, &regs);
        ok = stopped_with(status, SIGTRAP | 0x80) && info.op == INFO_ENTRY && regs.rax == (unsigned long long)-ENOSYS;
        if (!ok) snprintf(detail, sizeof(detail), "the new program's first stop %#x op %d is no entry", status, info.op);
    }
    report(name, ok, detail);
    status = ok && !request(PTRACE_DETACH, child, 0, 0) ? next_but_sigchld(pid) : -1;
    snprintf(name + strlen(name), sizeof(name) - strlen(name), "-end");
    report(name, status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0, "the parent did not see its child's 7");
    if (status == -1) {
        end(child);
        end(pid);
    }
}

// ---- SECCOMP_RET_TRACE ------------------------------------------------------------------------------

// A filter that hands getppid to the tracer (SECCOMP_RET_TRACE with SECCOMP_DATA) and lets the rest
// run.
static void trace_getppid(void) {
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRACE | SECCOMP_DATA),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {.len = sizeof(code) / sizeof(code[0]), .filter = code};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &program)) _exit(20);
}

// Three getppid calls, which the tracer lets run, skips with 77, and turns into getpid.
static void getppid_three(void) {
    pid_t parent = getppid();
    trace_getppid();
    long run = syscall(SYS_getppid), skipped = syscall(SYS_getppid), replaced = syscall(SYS_getppid);
    _exit((run == parent ? 0 : 1) | (skipped == 77 ? 0 : 2) | (replaced == getpid() ? 0 : 4));
}

static void getppid_once(void) {
    trace_getppid();
    syscall(SYS_getppid);
    _exit(0);
}

static void getppid_enosys(void) {
    trace_getppid();
    _exit(syscall(SYS_getppid) == -1 && errno == ENOSYS ? 0 : 1);
}

static void check_seccomp(void) {
    pid_t pid = traced(getppid_three, O_TRACESYSGOOD | O_TRACESECCOMP, "seccomp-setup");
    if (pid < 0) return;
    char detail[160] = "no PTRACE_EVENT_SECCOMP";
    int ok = 1, status = -1;
    for (int call = 0; call < 3 && ok; ++call) {
        status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
        unsigned long message = 0;
        siginfo_t si;
        struct syscall_info info;
        struct user_regs_struct regs;
        memset(&si, 0, sizeof(si));
        memset(&info, 0xff, sizeof(info));
        long size = request(SYSCALL_INFO, pid, sizeof(info), (long)&info);
        ok = stopped_with(status, SIGTRAP) && event_of(status) == EVENT_SECCOMP &&
             !request(PTRACE_GETEVENTMSG, pid, 0, (long)&message) && message == SECCOMP_DATA &&
             !request(PTRACE_GETSIGINFO, pid, 0, (long)&si) && si.si_code == (SIGTRAP | EVENT_SECCOMP << 8) &&
             size == 84 && info.op == INFO_SECCOMP && info.seccomp.nr == SYS_getppid &&
             info.seccomp.ret_data == SECCOMP_DATA && !request(PTRACE_GETREGS, pid, 0, (long)&regs) &&
             regs.orig_rax == SYS_getppid && regs.rax == (unsigned long long)-ENOSYS;
        if (!ok) {
            snprintf(detail, sizeof(detail), "call %d: %#x message %#lx size %ld op %d nr %lld", call, status, message,
                     size, info.op, (long long)info.seccomp.nr);
            break;
        }
        if (call == 1) regs.orig_rax = -1, regs.rax = 77;
        if (call == 2) regs.orig_rax = SYS_getpid;
        if (call && request(PTRACE_SETREGS, pid, 0, (long)&regs)) ok = 0;
    }
    report("seccomp-event", ok, detail);
    status = ok && !request(PTRACE_CONT, pid, 0, 0) ? next(pid) : -1;
    report("seccomp-run-skip-replace", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "the calls did not run as the tracer left them (exit status bits: 1 run, 2 skipped, 4 replaced)");
    if (status == -1 || !WIFEXITED(status)) end(pid);

    // With PTRACE_SYSCALL: the call's entry stop, its seccomp stop, its exit stop.
    pid = traced(getppid_once, O_TRACESYSGOOD | O_TRACESECCOMP, "seccomp-order-setup");
    if (pid < 0) return;
    char order[16] = "";
    size_t length = 0;
    for (int stops = 0; stops < 64 && length + 1 < sizeof(order); ++stops) {
        status = request(PTRACE_SYSCALL, pid, 0, 0) ? -1 : next(pid);
        if (status == -1 || !WIFSTOPPED(status)) break;
        struct user_regs_struct regs;
        if (request(PTRACE_GETREGS, pid, 0, (long)&regs) || regs.orig_rax != SYS_getppid) continue;
        struct syscall_info info;
        memset(&info, 0xff, sizeof(info));
        request(SYSCALL_INFO, pid, sizeof(info), (long)&info);
        order[length++] = info.op == INFO_ENTRY ? 'e' : info.op == INFO_SECCOMP ? 's' : info.op == INFO_EXIT ? 'x' : '?';
        order[length] = 0;
    }
    snprintf(detail, sizeof(detail), "getppid's stops: %s, not entry, seccomp, exit (esx)", order);
    report("seccomp-order", !strcmp(order, "esx") && status != -1 && WIFEXITED(status), detail);
    if (status == -1 || !WIFEXITED(status)) end(pid);

    // Without PTRACE_O_TRACESECCOMP, the call fails with ENOSYS and nothing stops.
    pid = traced(getppid_enosys, 0, "seccomp-enosys-setup");
    if (pid < 0) return;
    status = request(PTRACE_CONT, pid, 0, 0) ? -1 : next(pid);
    report("seccomp-enosys", status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
           "SECCOMP_RET_TRACE without a tracer that asked for it: not ENOSYS");
    if (status == -1 || !WIFEXITED(status)) end(pid);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "exit7")) return 7;
    self = argv[0][0] == '/' ? argv[0] : "/proc/self/exe";
    check_syscall_stops(0);
    check_syscall_stops(1);
    check_info_none();
    check_skip_and_replace();
    check_fork_exec_exit();
    check_exec_sigtrap();
    check_clone();
    check_vfork();
    for (int by_vfork = 0; by_vfork < 2; ++by_vfork)
        for (int exec_event = 0; exec_event < 2; ++exec_event) check_exec_stops(by_vfork, exec_event);
    check_seccomp();
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
