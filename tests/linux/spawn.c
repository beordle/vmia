// Process creation under load: many rounds of fork, fork+exec, vfork+exec and posix_spawn, nested,
// from a process with threads, and with a process-shared robust mutex whose owner, a child that
// mapped the shared memory only after its execve, is killed (the mutex reads EOWNERDEAD as soon as
// the parent's wait returns). A vfork child is a process of its own while it runs on its parent's
// thread: the parent's other threads keep the parent's pid, children, descriptors and
// dispositions meanwhile (vfork-sibling); a signal that kills it kills it alone (vfork-killed); and
// it starts with nothing pending (vfork-pending). A fork child zeroes MADV_WIPEONFORK memory and
// lacks MADV_DONTFORK memory (fork-advice). Children have every descriptor, past what one
// SCM_RIGHTS message carries too (many-descriptors). Prints PASSED, or each check that failed.
//
//   spawn [ROUNDS]           the checks, ROUNDS rounds of each kind (default 200)
//   spawn child CODE         exits with CODE
//   spawn nested CODE        forks, the child runs `spawn child CODE`, and exits with its status
//   spawn echo TEXT          writes TEXT to stdout
//   spawn lock FD            maps the mutex in file FD, takes it, says so on stdout and waits
//   spawn descriptors LAST   exits with 0 when descriptors 100 to LAST are open
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static const char *self;
static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) return;
    printf("%s: FAILED %s\n", name, detail);
    failures++;
}

// The status of child `pid` as the shell reports it: its exit code, or 128 + the signal. -1 on error.
static int exit_status(pid_t pid) {
    int status;
    pid_t got;
    while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    if (got != pid) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

// Whether round `round` of `kind` lost its child `pid` (or made none), which should end with `expected`;
// if so, says how on stderr.
static int lost(const char *kind, int round, pid_t pid, int expected) {
    int saved = errno;
    int status = pid < 0 ? -1 : exit_status(pid);
    if (pid >= 0 && status == expected) return 0;
    fprintf(stderr, "%s round %d: pid %d, status %d, expected %d (%s)\n", kind, round, (int)pid, status, expected,
            strerror(pid < 0 ? saved : errno));
    return 1;
}

static void run_self(char *mode, char *argument) {
    char *argv[] = {(char *)self, mode, argument, NULL};
    execve(self, argv, environ);
    _exit(127);
}

static int forks(int rounds) {
    for (int i = 0; i < rounds; ++i) {
        pid_t pid = fork();
        if (pid == 0) _exit(i & 0x7f);
        if (lost("fork", i, pid, i & 0x7f)) return 0;
    }
    return 1;
}

static int fork_execs(int rounds, char *mode) {
    for (int i = 0; i < rounds; ++i) {
        char code[16];
        snprintf(code, sizeof(code), "%d", i & 0x7f);
        pid_t pid = fork();
        if (pid == 0) run_self(mode, code);
        if (lost(mode, i, pid, i & 0x7f)) return 0;
    }
    return 1;
}

static int vfork_execs(int rounds) {
    for (int i = 0; i < rounds; ++i) {
        char code[16];
        snprintf(code, sizeof(code), "%d", i & 0x7f);
        char *argv[] = {(char *)self, "child", code, NULL};
        pid_t pid = vfork();
        if (pid == 0) {
            execve(self, argv, environ);
            _exit(127);
        }
        if (lost("vfork", i, pid, i & 0x7f)) return 0;
    }
    return 1;
}

// posix_spawn with file actions: the child's stdout is a pipe, which the parent reads back.
static int spawns(int rounds) {
    for (int i = 0; i < rounds; ++i) {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC)) return 0;
        char text[32];
        snprintf(text, sizeof(text), "round %d", i);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
        posix_spawn_file_actions_addclose(&actions, ends[0]);
        char *argv[] = {(char *)self, "echo", text, NULL};
        pid_t pid;
        int failed = posix_spawn(&pid, self, &actions, NULL, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
        close(ends[1]);
        char got[64] = {0};
        size_t size = 0;
        ssize_t n;
        while (!failed && size < sizeof(got) - 1 && (n = read(ends[0], got + size, sizeof(got) - 1 - size)) > 0)
            size += (size_t)n;
        close(ends[0]);
        if (failed || exit_status(pid) != 0 || strcmp(got, text)) return 0;
    }
    return 1;
}

// A thread that keeps forking, while the main thread does too.
static void *fork_on_thread(void *rounds) {
    return (void *)(intptr_t)(forks((int)(intptr_t)rounds) && fork_execs((int)(intptr_t)rounds / 4, "child"));
}

// ---- A vfork child beside its parent's other threads --------------------------------------------
//
// The main thread vforks, and each child, before its execve, waits until the parent's other
// thread has done whole rounds of its own while the child runs: a fork and a wait for that child,
// getpid, an open of /proc/self/stat, a read through a descriptor of the parent's, and a real-time
// signal to its own process. The child meanwhile ignores that signal and closes that descriptor;
// neither touches the parent's. Each round checks what the other thread saw, and in the end the
// parent's handler has taken every signal (as on Linux, one may wait for the vforking thread).

// How long a wait that should end goes on before the check fails: 10 s.
static int64_t now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}
enum { SIBLING_PATIENCE_NS = 10 * 1000 * 1000 * 1000LL };
static pid_t parent_pid;
static int shared_fd = -1;
static atomic_int in_child, stop_sibling, sibling_rounds, sibling_failed, signals_sent, signals_taken;
static char sibling_problem[160];

static void take_signal(int signal) {
    (void)signal;
    atomic_fetch_add(&signals_taken, 1);
}

static void sibling_fails(const char *what, int value) {
    if (atomic_exchange(&sibling_failed, 1)) return;
    snprintf(sibling_problem, sizeof(sibling_problem), "the other thread: %s (%d, errno %d)", what, value, errno);
}

static void *sibling(void *unused) {
    (void)unused;
    while (!atomic_load(&stop_sibling)) {
        int during = atomic_load(&in_child);
        if (getpid() != parent_pid) sibling_fails("getpid is not the parent's", getpid());
        pid_t pid = fork();
        if (pid == 0) _exit(7);
        int status = -1;
        pid_t got;
        while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
        if (pid < 0 || got != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 7)
            sibling_fails("its child's wait", got);
        int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
        char text[64] = {0};
        if (fd < 0 || read(fd, text, sizeof(text) - 1) <= 0 || atoi(text) != parent_pid)
            sibling_fails("/proc/self/stat is not the parent's", atoi(text));
        if (fd >= 0) close(fd);
        char byte;
        if (pread(shared_fd, &byte, 1, 0) != 1) sibling_fails("a descriptor of the parent's is gone", shared_fd);
        if (kill(getpid(), SIGRTMIN + 1)) sibling_fails("kill of its own process", errno);
        else atomic_fetch_add(&signals_sent, 1);
        if (during && atomic_load(&in_child)) atomic_fetch_add(&sibling_rounds, 1);
    }
    return NULL;
}

static const char *vfork_beside_sibling(int rounds) {
    parent_pid = getpid();
    shared_fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    struct sigaction handler = {.sa_handler = take_signal};
    sigaction(SIGRTMIN + 1, &handler, NULL);
    pthread_t thread;
    if (shared_fd < 0 || pthread_create(&thread, NULL, sibling, NULL)) return "no thread";
    const char *failed = NULL;
    for (int i = 0; i < rounds && !failed && !atomic_load(&sibling_failed); ++i) {
        char code[16];
        snprintf(code, sizeof(code), "%d", i & 0x7f);
        char *argv[] = {(char *)self, "child", code, NULL};
        int before = atomic_load(&sibling_rounds);
        pid_t pid = vfork();
        if (pid == 0) {
            // The child's own: its pid, a disposition, and a descriptor table it closes one of.
            if (getpid() == parent_pid || getppid() != parent_pid) _exit(120);
            signal(SIGRTMIN + 1, SIG_IGN);
            close(shared_fd);
            atomic_store(&in_child, 1);
            int64_t start = now_ns();
            while (atomic_load(&sibling_rounds) < before + 2 && !atomic_load(&sibling_failed)) {
                if (now_ns() - start > SIBLING_PATIENCE_NS) {
                    atomic_store(&in_child, 0);
                    _exit(121);
                }
                sched_yield();
            }
            atomic_store(&in_child, 0);
            execve(self, argv, environ);
            _exit(127);
        }
        int status = exit_status(pid);
        if (status == 120) failed = "the vfork child's pid is its parent's";
        else if (status == 121) failed = "the other thread did no round while the vfork child ran";
        else if (status != (i & 0x7f)) failed = "a vfork child's status was lost";
        struct sigaction now;
        if (!failed && (sigaction(SIGRTMIN + 1, NULL, &now) || now.sa_handler != take_signal))
            failed = "the vfork child's disposition is the parent's";
    }
    atomic_store(&stop_sibling, 1);
    pthread_join(thread, NULL);
    close(shared_fd);
    // Each signal is taken by now, or as soon as this thread looks for it.
    int64_t start = now_ns();
    while (atomic_load(&signals_taken) != atomic_load(&signals_sent) && now_ns() - start < SIBLING_PATIENCE_NS)
        sched_yield();
    if (!failed && atomic_load(&signals_taken) != atomic_load(&signals_sent))
        failed = "a signal to the parent while a vfork child ran was lost";
    signal(SIGRTMIN + 1, SIG_DFL);
    if (atomic_load(&sibling_failed)) return sibling_problem;
    return failed;
}

// ---- Signals and a vfork child ------------------------------------------------------------------
//
// A signal whose default action ends a vfork child before its execve ends the child alone: the
// parent's vfork returns the child's pid, and its wait finds the child killed by the signal. The
// child raises one, takes a fault, or is sent one while it waits, by the parent's other thread or
// by another process.
// The signals pending for the vforking thread are its own, not the child's, and so are those sent
// to that thread while the child runs: the child starts with nothing pending (vfork-pending).

static atomic_int child_waiting, helper_done;
static pid_t helper_target;
static int helper_signal;

// The parent's other thread: once the vfork child waits, sends `helper_signal` to process
// `helper_target` (0: the child) or, with a negative target, to thread -target of this process.
static void *signal_helper(void *unused) {
    (void)unused;
    int64_t start = now_ns();
    while (!atomic_load(&child_waiting) && now_ns() - start < SIBLING_PATIENCE_NS) sched_yield();
    pid_t child = atomic_load(&child_waiting);
    if (helper_target < 0) syscall(SYS_tgkill, getpid(), -helper_target, helper_signal);
    else kill(helper_target ? helper_target : child, helper_signal);
    atomic_store(&helper_done, 1);
    return NULL;
}

// Waits, as a vfork child, until the helper has sent its signal; 121 when it never does.
static void child_waits_for_helper(void) {
    atomic_store(&child_waiting, getpid());
    int64_t start = now_ns();
    while (!atomic_load(&helper_done)) {
        if (now_ns() - start > SIBLING_PATIENCE_NS) _exit(121);
        sched_yield();
    }
}

static int start_helper(pthread_t *thread, pid_t target, int signal) {
    atomic_store(&child_waiting, 0);
    atomic_store(&helper_done, 0);
    helper_target = target;
    helper_signal = signal;
    return !pthread_create(thread, NULL, signal_helper, NULL);
}

// The calling thread's own signal, by its tid: musl's raise names the thread by the tid it keeps,
// which in a vfork child is its parent's.
static void raise_here(int signal) { syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), signal); }

static const char *vfork_child_killed(void) {
    struct rlimit no_core = {0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    // It raises SIGTERM.
    pid_t pid = vfork();
    if (pid == 0) {
        raise_here(SIGTERM);
        _exit(1);
    }
    if (pid < 0 || exit_status(pid) != 128 + SIGTERM) return "a vfork child that raised SIGTERM did not die of it";
    // It takes a fault.
    pid = vfork();
    if (pid == 0) {
        *(volatile int *)8 = 1;
        _exit(1);
    }
    if (pid < 0 || exit_status(pid) != 128 + SIGSEGV) return "a vfork child that took a fault did not die of SIGSEGV";
    // The parent's other thread sends it SIGUSR1 while it waits.
    pthread_t helper;
    if (!start_helper(&helper, 0, SIGUSR1)) return "no thread";
    pid = vfork();
    if (pid == 0) {
        child_waits_for_helper();
        for (int64_t start = now_ns(); now_ns() - start < SIBLING_PATIENCE_NS;) sched_yield();
        _exit(122);
    }
    pthread_join(helper, NULL);
    int status = pid < 0 ? -1 : exit_status(pid);
    if (status == 121) return "the other thread never saw the vfork child wait";
    if (status != 128 + SIGUSR1) return "a vfork child sent SIGUSR1 did not die of it";
    // Another process sends it SIGUSR2 once it has the child's pid from a pipe.
    int ask[2];
    if (pipe(ask)) return "no pipe";
    pid_t sender = fork();
    if (sender == 0) {
        close(ask[1]);
        pid_t target = 0;
        _exit(read(ask[0], &target, sizeof(target)) == sizeof(target) && !kill(target, SIGUSR2) ? 0 : 1);
    }
    close(ask[0]);
    pid = sender < 0 ? -1 : vfork();
    if (pid == 0) {
        pid_t self = getpid();
        if (write(ask[1], &self, sizeof(self)) != sizeof(self)) _exit(124);
        for (int64_t start = now_ns(); now_ns() - start < SIBLING_PATIENCE_NS;) sched_yield();
        _exit(122);
    }
    close(ask[1]); // a sender still waiting reads the end
    status = pid < 0 ? -1 : exit_status(pid);
    int sent = sender < 0 ? -1 : exit_status(sender);
    if (status != 128 + SIGUSR2 || sent != 0) return "a vfork child that another process sent SIGUSR2 did not die of it";
    return NULL;
}

static uint64_t pending_set(void) {
    sigset_t set;
    sigemptyset(&set);
    sigpending(&set);
    uint64_t bits = 0;
    for (int signal = 1; signal < 64; ++signal)
        if (sigismember(&set, signal)) bits |= UINT64_C(1) << signal;
    return bits;
}

static const char *vfork_pending(void) {
    const int own = SIGUSR1, process = SIGUSR2, later = SIGRTMIN + 2;
    const uint64_t all = UINT64_C(1) << own | UINT64_C(1) << process | UINT64_C(1) << later;
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, own), sigaddset(&blocked, process), sigaddset(&blocked, later);
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    // One for this thread and one for the process, pending as it vforks; and one the other thread
    // sends this thread while the child runs.
    raise_here(own);
    kill(getpid(), process);
    pthread_t helper;
    if (!start_helper(&helper, -(pid_t)syscall(SYS_gettid), later)) return "no thread";
    pid_t pid = vfork();
    if (pid == 0) {
        child_waits_for_helper();
        _exit(pending_set() & all ? 123 : 0);
    }
    pthread_join(helper, NULL);
    int status = pid < 0 ? -1 : exit_status(pid);
    uint64_t pending = pending_set();
    const char *failed = status == 121   ? "the other thread never saw the vfork child wait"
                         : status == 123 ? "the vfork child has its parent's pending signals"
                         : status != 0   ? "the vfork child's status was lost"
                         : (pending & all) != all ? "the parent's thread lost its pending signals to the vfork child"
                                                  : NULL;
    // Taken, so that nothing is left pending.
    struct timespec now = {0, 0};
    for (int signal; (signal = sigtimedwait(&blocked, NULL, &now)) > 0;) {}
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return failed;
}

static const char *owner_killed_after_exec(void) {
    char path[] = "/tmp/spawn-robust.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return "no file for the mutex";
    unlink(path);
    pthread_mutex_t *mutex = MAP_FAILED;
    if (!ftruncate(fd, sizeof(*mutex)))
        mutex = mmap(NULL, sizeof(*mutex), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mutex == MAP_FAILED) {
        close(fd);
        return "no shared mapping";
    }
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    const char *failed = pthread_mutex_init(mutex, &attributes) ? "no robust mutex" : NULL;
    for (int round = 0; !failed && round < 3; ++round) {
        int ends[2];
        if (pipe2(ends, O_CLOEXEC)) {
            failed = "no pipe";
            break;
        }
        char number[16];
        snprintf(number, sizeof(number), "%d", fd);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
        char *argv[] = {(char *)self, "lock", number, NULL};
        pid_t pid;
        // vfork, fork and posix_spawn children alike start with no shared memory of their own.
        int spawned;
        if (round == 0) {
            spawned = posix_spawn(&pid, self, &actions, NULL, argv, environ);
        } else {
            pid = round == 1 ? vfork() : fork();
            if (pid == 0) {
                dup2(ends[1], 1);
                execve(self, argv, environ);
                _exit(127);
            }
            spawned = pid < 0;
        }
        posix_spawn_file_actions_destroy(&actions);
        close(ends[1]);
        char said = 0;
        if (spawned || read(ends[0], &said, 1) != 1 || said != 'L') failed = "the child did not take the mutex";
        close(ends[0]);
        if (spawned) break;
        kill(pid, SIGKILL);
        if (exit_status(pid) != 128 + SIGKILL && !failed) failed = "the child did not die of SIGKILL";
        int taken = pthread_mutex_trylock(mutex);
        if (taken == EOWNERDEAD) {
            pthread_mutex_consistent(mutex);
            pthread_mutex_unlock(mutex);
        } else if (!failed) {
            failed = "no EOWNERDEAD right after the wait";
        }
    }
    munmap(mutex, sizeof(*mutex));
    close(fd);
    return failed;
}

// More descriptors than one SCM_RIGHTS message carries (a Linux worker hands a vfork child's
// execve its descriptors in one), each a host pipe: a fork child and a posix_spawn'ed program
// have every one. NULL, or what failed.
static const char *many_descriptors(void) {
    enum { FIRST = 100, COUNT = 40 };
    int ends[2];
    if (pipe(ends)) return "pipe failed";
    for (int fd = FIRST; fd < FIRST + COUNT; ++fd)
        if (dup2(ends[fd & 1], fd) != fd) return "dup2 failed";
    const char *failed = NULL;
    pid_t child = fork();
    if (child == 0) {
        for (int fd = FIRST; fd < FIRST + COUNT; ++fd)
            if (fcntl(fd, F_GETFD) < 0) _exit(1);
        _exit(0);
    }
    if (exit_status(child)) failed = "a fork child lacked a descriptor";
    char range[16];
    snprintf(range, sizeof(range), "%d", FIRST + COUNT - 1);
    char *argv[] = {(char *)self, "descriptors", range, NULL};
    pid_t spawned;
    if (!failed && (posix_spawn(&spawned, self, NULL, NULL, argv, environ) || exit_status(spawned)))
        failed = "a posix_spawn'ed program lacked a descriptor";
    for (int fd = FIRST; fd < FIRST + COUNT; ++fd) close(fd);
    close(ends[0]);
    close(ends[1]);
    return failed;
}

// What a fork child has of memory the parent gave fork advice, in the pattern OpenSSL's random
// generator uses to notice a fork: a page with MADV_WIPEONFORK holds a nonzero word, which reads as
// zero in a child (and only that page: the next one is the parent's); a page with MADV_DONTFORK
// is not in the child at all (mprotect of it fails with ENOMEM); after MADV_KEEPONFORK and
// MADV_DOFORK a child has both again. Shared memory takes no MADV_WIPEONFORK. NULL, or what failed.
static const char *fork_advice(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *wipe = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *kept = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *shared = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (wipe == MAP_FAILED || kept == MAP_FAILED || shared == MAP_FAILED) return "mmap failed";
    if (madvise(shared, page, MADV_WIPEONFORK) != -1 || errno != EINVAL)
        return "MADV_WIPEONFORK on shared memory did not fail with EINVAL";
    if (madvise(wipe, page, MADV_WIPEONFORK)) return "madvise(MADV_WIPEONFORK) failed";
    if (madvise(kept, page, MADV_DONTFORK)) return "madvise(MADV_DONTFORK) failed";
    memset(wipe, 0xa5, 2 * page);
    memset(kept, 0x5a, page);
    for (int advised = 1; advised >= 0; --advised) {
        pid_t child = fork();
        if (child == 0) {
            int code = 0;
            if (advised ? wipe[0] || wipe[page - 1] : wipe[0] != 0xa5) code |= 1;
            if (wipe[page] != 0xa5) code |= 2;
            if (advised ? mprotect(kept, page, PROT_READ) != -1 || errno != ENOMEM : kept[0] != 0x5a) code |= 4;
            _exit(code);
        }
        int status = exit_status(child);
        if (status < 0 || status > 7) return "the child failed";
        if (status & 1) return advised ? "the MADV_WIPEONFORK page was not zero in the child" : "MADV_KEEPONFORK did not keep the page";
        if (status & 2) return "the page after the MADV_WIPEONFORK one was zero in the child";
        if (status & 4) return advised ? "the child had the MADV_DONTFORK page" : "MADV_DOFORK did not give the child the page";
        if (wipe[0] != 0xa5 || kept[0] != 0x5a) return "the parent's pages changed";
        if (madvise(wipe, page, MADV_KEEPONFORK) || madvise(kept, page, MADV_DOFORK))
            return "madvise(MADV_KEEPONFORK, MADV_DOFORK) failed";
    }
    munmap(wipe, 2 * page);
    munmap(kept, page);
    munmap(shared, page);
    return NULL;
}

static int lock(int fd) {
    pthread_mutex_t *mutex = mmap(NULL, sizeof(*mutex), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mutex == MAP_FAILED || pthread_mutex_lock(mutex)) return 1;
    if (write(1, "L", 1) != 1) return 1;
    for (;;) pause();
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc == 3 && !strcmp(argv[1], "child")) return atoi(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "echo")) return write(1, argv[2], strlen(argv[2])) < 0;
    if (argc == 3 && !strcmp(argv[1], "lock")) return lock(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "descriptors")) {
        for (int fd = 100; fd <= atoi(argv[2]); ++fd)
            if (fcntl(fd, F_GETFD) < 0) return 1;
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "nested")) {
        pid_t pid = fork();
        if (pid == 0) run_self("child", argv[2]);
        return pid < 0 ? 1 : exit_status(pid);
    }
    int baseline = argc == 2 && !strcmp(argv[1], "--baseline");
    int rounds = baseline ? 8 : argc > 1 ? atoi(argv[1]) : 200;
    if (rounds < 1) rounds = 1;

    report("fork", forks(rounds), "a child's status was lost");
    report("fork-exec", fork_execs(rounds, "child"), "a child's status was lost");
    report("vfork-exec", vfork_execs(rounds), "a child's status was lost");
    report("posix-spawn", spawns(rounds), "a child's output or status was lost");
    report("fork-exec-nested", fork_execs(rounds / 4, "nested"), "a grandchild's status was lost");
    if (baseline) {
        if (!failures) printf("PASSED\n");
        return failures != 0;
    }

    // The same from a process with threads: one thread forks while the other forks, vforks and
    // spawns.
    pthread_t thread;
    void *result = NULL;
    int created = !pthread_create(&thread, NULL, fork_on_thread, (void *)(intptr_t)(rounds / 2));
    int ours = forks(rounds / 2) && fork_execs(rounds / 8, "child") && vfork_execs(rounds / 4) && spawns(rounds / 4);
    if (created) pthread_join(thread, &result);
    report("threads", created && ours && result, "a child's status was lost");

    const char *beside = vfork_beside_sibling(rounds / 4 < 20 ? 20 : rounds / 4);
    report("vfork-sibling", !beside, beside ? beside : "");

    const char *killed = vfork_child_killed();
    report("vfork-killed", !killed, killed ? killed : "");
    const char *pending = vfork_pending();
    report("vfork-pending", !pending, pending ? pending : "");

    const char *failed = owner_killed_after_exec();
    report("robust-mutex-after-exec", !failed, failed ? failed : "");

    const char *many = many_descriptors();
    report("many-descriptors", !many, many ? many : "");

    const char *advice = fork_advice();
    report("fork-advice", !advice, advice ? advice : "");

    if (!failures) printf("PASSED\n");
    return failures != 0;
}
