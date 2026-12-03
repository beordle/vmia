// Process creation under load: many rounds of fork, fork+exec, vfork+exec and posix_spawn, nested,
// from a process with threads, and with a process-shared robust mutex whose owner, a child that
// mapped the shared memory only after its execve, is killed (the mutex reads EOWNERDEAD as soon as
// the parent's wait returns). Prints PASSED, or each check that failed.
//
//   spawn [ROUNDS]           the checks, ROUNDS rounds of each kind (default 200)
//   spawn child CODE         exits with CODE
//   spawn nested CODE        forks, the child runs `spawn child CODE`, and exits with its status
//   spawn echo TEXT          writes TEXT to stdout
//   spawn lock FD            maps the mutex in file FD, takes it, says so on stdout and waits
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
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
    if (argc == 3 && !strcmp(argv[1], "nested")) {
        pid_t pid = fork();
        if (pid == 0) run_self("child", argv[2]);
        return pid < 0 ? 1 : exit_status(pid);
    }
    int rounds = argc > 1 ? atoi(argv[1]) : 200;
    if (rounds < 1) rounds = 1;

    report("fork", forks(rounds), "a child's status was lost");
    report("fork-exec", fork_execs(rounds, "child"), "a child's status was lost");
    report("vfork-exec", vfork_execs(rounds), "a child's status was lost");
    report("posix-spawn", spawns(rounds), "a child's output or status was lost");
    report("fork-exec-nested", fork_execs(rounds / 4, "nested"), "a grandchild's status was lost");

    // The same from a process with threads: two threads fork at once. (Not vfork: a vfork child
    // takes over its parent's process identity while it runs, which the other threads see;
    // refactor/90-known-defects.md.)
    pthread_t thread;
    void *result = NULL;
    int created = !pthread_create(&thread, NULL, fork_on_thread, (void *)(intptr_t)(rounds / 2));
    int ours = forks(rounds / 2) && fork_execs(rounds / 8, "child");
    if (created) pthread_join(thread, &result);
    report("threads", created && ours && result, "a child's status was lost");

    const char *failed = owner_killed_after_exec();
    report("robust-mutex-after-exec", !failed, failed ? failed : "");

    if (!failures) printf("PASSED\n");
    return failures != 0;
}
