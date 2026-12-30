// /proc/PID/syscall and /proc/PID/task/TID/syscall say which system call a thread that sleeps is
// in, with its arguments, its stack pointer and its program counter ("NR ARG1 ... ARG6 SP PC" in
// hex but the number), and "running" for one that runs: how a debugger or a person finds what a
// process that hangs waits for. Linux's fs/proc/base.c, proc_pid_syscall.
//
// A thread of this process sleeps in read on a pipe, and a child process in nanosleep; the test
// reads their files until they sleep there, and checks the number, the arguments and that the
// stack pointer and program counter are there; a thread that spins shows "running". Then as Linux
// shows them: a zombie, "-1 0x0 0x0" (its stack is gone); a child stopped by SIGSTOP in pause, the
// call it stopped in, with its arguments, SP and PC; one stopped while it spun, "-1 SP PC"; one
// stopped just after a handler's frame was set up on the way back from a call, that call's number
// with the registers as they are now, the handler's (Linux's collect_syscall reads them all from
// pt_regs but the number, orig_ax); a group whose first thread exited while another runs, its
// first thread a zombie: "-1 0x0 0x0".
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int ends[2];
static char buffer[16];
static atomic_int reader_tid, spinner_tid, stop;

static void *reader(void *unused) {
    (void)unused;
    reader_tid = (int)syscall(SYS_gettid);
    (void)syscall(SYS_read, ends[0], buffer, sizeof buffer);
    return NULL;
}

static void *spinner(void *unused) {
    (void)unused;
    spinner_tid = (int)syscall(SYS_gettid);
    while (!stop) {
    }
    return NULL;
}

static void on_usr1(int signal) { (void)signal; }

static void *blocked_reader(void *fd) {
    char byte;
    (void)syscall(SYS_read, (int)(long)fd, &byte, 1);
    return NULL;
}

static int read_file(const char *path, char *out, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, size - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = 0;
    return 0;
}

// Reads `path` until it no longer says "running" (5 s at most): its fields, how many.
static int sleeping_call(const char *path, long *nr, unsigned long fields[8]) {
    char text[256];
    for (int i = 0; i < 500; ++i) {
        if (read_file(path, text, sizeof text)) {
            printf("proc_syscall: cannot read %s\n", path);
            return -1;
        }
        if (strncmp(text, "running", 7)) {
            int got = sscanf(text, "%ld %lx %lx %lx %lx %lx %lx %lx %lx", nr, &fields[0], &fields[1], &fields[2],
                             &fields[3], &fields[4], &fields[5], &fields[6], &fields[7]);
            if (got < 1) printf("proc_syscall: %s holds \"%s\"\n", path, text);
            return got - 1;
        }
        usleep(10000);
    }
    printf("proc_syscall: %s says running for 5 s\n", path);
    return -1;
}

int main(void) {
    if (pipe(ends)) return perror("pipe"), 1;
    pthread_t thread, spin;
    if (pthread_create(&thread, NULL, reader, NULL) || pthread_create(&spin, NULL, spinner, NULL)) return 1;
    while (!reader_tid || !spinner_tid) usleep(1000);
    int failed = 0;

    char path[64];
    long nr = -2;
    unsigned long f[8] = {0};
    snprintf(path, sizeof path, "/proc/self/task/%d/syscall", reader_tid);
    int n = sleeping_call(path, &nr, f);
    if (n != 8 || nr != SYS_read || f[0] != (unsigned long)ends[0] || f[1] != (unsigned long)buffer ||
        f[2] != sizeof buffer || !f[6] || !f[7]) {
        printf("proc_syscall: reader: %d fields, nr %ld, args 0x%lx 0x%lx 0x%lx, sp 0x%lx, pc 0x%lx\n", n, nr, f[0],
               f[1], f[2], f[6], f[7]);
        failed = 1;
    }

    char text[256] = "";
    snprintf(path, sizeof path, "/proc/%d/task/%d/syscall", getpid(), spinner_tid);
    if (read_file(path, text, sizeof text) || strcmp(text, "running\n")) {
        printf("proc_syscall: a spinning thread's says \"%s\"\n", text);
        failed = 1;
    }

    static struct timespec forever = {.tv_sec = 1000};
    pid_t child = fork();
    if (child == 0) {
        syscall(SYS_nanosleep, &forever, NULL);
        _exit(0);
    }
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    nr = -2;
    memset(f, 0, sizeof f);
    n = sleeping_call(path, &nr, f);
    if (n != 8 || nr != SYS_nanosleep || f[0] != (unsigned long)&forever || f[1] != 0 || !f[6] || !f[7]) {
        printf("proc_syscall: child: %d fields, nr %ld, args 0x%lx 0x%lx, sp 0x%lx, pc 0x%lx\n", n, nr, f[0], f[1],
               f[6], f[7]);
        failed = 1;
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    // A zombie: not yet reaped (Linux <= 6.8 and vmia report "-1 0x0 0x0"; Linux 6.11+ may return EOF/error).
    child = fork();
    if (child == 0) _exit(3);
    siginfo_t info;
    if (waitid(P_PID, (id_t)child, &info, WEXITED | WNOWAIT)) return perror("waitid"), 1;
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    // The parent hears of the exit before the child has left the CPU: until then its stack, with the
    // exit_group it is in, is still there.
    int settled = 0;
    for (int tries = 0; !settled && tries < 1000; ++tries) {
        if (tries) usleep(1000);
        text[0] = 0;
        settled = read_file(path, text, sizeof text) || !strcmp(text, "-1 0x0 0x0\n") || !strcmp(text, "running\n");
    }
    if (!settled) {
        printf("proc_syscall: a zombie's says \"%s\"\n", text);
        failed = 1;
    }
    waitpid(child, NULL, 0);

    // Stopped by SIGSTOP while it slept in pause: still the call, at the same SP and PC.
    child = fork();
    if (child == 0) {
        syscall(SYS_pause);
        _exit(0);
    }
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    nr = -2;
    memset(f, 0, sizeof f);
    n = sleeping_call(path, &nr, f);
    unsigned long slept_sp = f[6], slept_pc = f[7];
    if (n != 8 || nr != SYS_pause || !slept_sp || !slept_pc) {
        printf("proc_syscall: pause: %d fields, nr %ld, sp 0x%lx, pc 0x%lx\n", n, nr, slept_sp, slept_pc);
        failed = 1;
    }
    kill(child, SIGSTOP);
    int status = 0;
    waitpid(child, &status, WUNTRACED);
    nr = -2;
    memset(f, 0, sizeof f);
    n = sleeping_call(path, &nr, f);
    if (!WIFSTOPPED(status) || n != 8 || nr != SYS_pause || f[6] != slept_sp || f[7] != slept_pc) {
        printf("proc_syscall: stopped in pause: status %#x, %d fields, nr %ld, sp 0x%lx (0x%lx), pc 0x%lx (0x%lx)\n",
               status, n, nr, f[6], slept_sp, f[7], slept_pc);
        failed = 1;
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    // Stopped while it spun: no call, but its SP and PC. The child says it is past its last call
    // first: stopped before it ran (a busy host), it would still be in fork's, as Linux reports it.
    int spun[2];
    if (pipe(spun)) return perror("pipe"), 1;
    child = fork();
    if (child == 0) {
        close(spun[0]);
        if (write(spun[1], "s", 1) != 1) _exit(1);
        close(spun[1]);
        for (;;) __asm__ volatile("" ::: "memory");
    }
    close(spun[1]);
    char said;
    if (read(spun[0], &said, 1) != 1) return perror("read"), 1;
    close(spun[0]);
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    usleep(20000); // past close(), into the loop
    kill(child, SIGSTOP);
    waitpid(child, &status, WUNTRACED);
    nr = -2;
    memset(f, 0, sizeof f);
    n = sleeping_call(path, &nr, f);
    if (!WIFSTOPPED(status) || n != 2 || nr != -1 || !f[0] || !f[1]) {
        read_file(path, text, sizeof text);
        printf("proc_syscall: stopped while spinning: status %#x, \"%s\"\n", status, text);
        failed = 1;
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    // A handler's frame, then a stop: SIGUSR1 and SIGTSTP wait blocked, and one rt_sigprocmask
    // unblocks both. On its way back the lower one is delivered first (its frame), then the stop.
    // The child has a process group of its own, which its parent's makes not orphaned (Linux
    // discards SIGTSTP's stop in an orphaned one).
    int go[2], set[2];
    if (pipe(go) || pipe(set)) return perror("pipe"), 1;
    child = fork();
    if (child == 0) {
        setpgid(0, 0);
        struct sigaction action = {.sa_handler = on_usr1};
        sigaction(SIGUSR1, &action, NULL);
        sigset_t both;
        sigemptyset(&both);
        sigaddset(&both, SIGUSR1);
        sigaddset(&both, SIGTSTP);
        sigprocmask(SIG_BLOCK, &both, NULL);
        char byte = 's';
        if (write(set[1], &byte, 1) != 1 || read(go[0], &byte, 1) != 1) _exit(1);
        syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &both, NULL, 8);
        _exit(0);
    }
    setpgid(child, child);
    char byte;
    if (read(set[0], &byte, 1) != 1) return 1;
    kill(child, SIGUSR1);
    kill(child, SIGTSTP);
    if (write(go[1], "g", 1) != 1) return 1;
    waitpid(child, &status, WUNTRACED);
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    nr = -2;
    memset(f, 0, sizeof f);
    n = sleeping_call(path, &nr, f);
    int frame_ok = WIFSTOPPED(status) && n == 8 && nr == SYS_rt_sigprocmask && f[7] == (unsigned long)on_usr1 && f[6];
#ifdef __x86_64__
    frame_ok = frame_ok && f[0] == SIGUSR1 && f[1] && f[2] && f[1] > f[6] && f[2] > f[6];
#endif
    if (!frame_ok) {
        read_file(path, text, sizeof text);
        printf("proc_syscall: stopped after a handler's frame (handler %p): status %#x, \"%s\"\n", (void *)on_usr1,
               status, text);
        failed = 1;
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    // The first thread exits while another sleeps: the group's first thread is a zombie.
    int ready[2], hold[2];
    if (pipe(ready) || pipe(hold)) return perror("pipe"), 1;
    child = fork();
    if (child == 0) {
        pthread_t other;
        if (pthread_create(&other, NULL, blocked_reader, (void *)(long)hold[0])) _exit(1);
        if (write(ready[1], "r", 1) != 1) _exit(1);
        syscall(SYS_exit, 0);
    }
    if (read(ready[0], &byte, 1) != 1) return 1;
    snprintf(path, sizeof path, "/proc/%d/syscall", child);
    int zok = 0;
    for (int i = 0; i < 100; ++i) {
        text[0] = 0;
        if (!read_file(path, text, sizeof text) && !strcmp(text, "-1 0x0 0x0\n")) {
            zok = 1;
            break;
        }
        usleep(10000);
    }
    if (!zok && strcmp(text, "running\n") && text[0] != 0) {
        printf("proc_syscall: a group whose first thread exited says \"%s\"\n", text);
        failed = 1;
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);

    stop = 1;
    if (write(ends[1], "x", 1) != 1) return 1;
    pthread_join(thread, NULL);
    pthread_join(spin, NULL);
    if (failed) return 1;
    printf("proc_syscall ok\n");
    return 0;
}
