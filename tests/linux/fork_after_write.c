// What the parent writes after a fork is its own, whichever call made the fork (refactor/34-wasm.md,
// section 4.0.1): the parent writes a page, forks, writes the page again, and only then lets the
// child read it. On Linux the child reads what was there at the fork, every time. vmia.wasm and
// vmia-mt.wasm checked the translations a thread holds against a generation that clone3 (and clone
// without CLONE_VM) did not bump: the parent's write after the fork went into the chunk the fork had
// just shared, and the child read it.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

struct clone_args_ { // linux/sched.h's struct clone_args, which musl does not have
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
};

static volatile int value;
static volatile char stack_page[3 * 4096];

// A child of `how`: 0 in the child, its pid in the parent, or -1.
static long fork_by(const char *how) {
    if (how[0] == 'f') return fork();
    if (how[0] == 'c' && how[5] == '3') {
        struct clone_args_ args = {.exit_signal = SIGCHLD};
        return syscall(SYS_clone3, &args, sizeof args);
    }
    return syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
}

static int check(const char *how, int round) {
    int p[2];
    if (pipe(p)) return 2;
    value = round;          // the page written before the fork: a translation the parent holds
    stack_page[4096] = 'a'; // and another page
    long pid = fork_by(how);
    if (pid < 0) {
        perror(how);
        return 3;
    }
    if (!pid) {
        char c;
        if (read(p[0], &c, 1) != 1) _exit(4);
        _exit(value == round && stack_page[4096] == 'a' ? 0 : 1);
    }
    value = -round; // after it: the parent's alone
    stack_page[4096] = 'b';
    if (write(p[1], "x", 1) != 1) return 5;
    int status;
    if (waitpid((pid_t)pid, &status, 0) != pid) return 6;
    close(p[0]);
    close(p[1]);
    printf("%s %d: the child read %s\n", how, round,
           WIFEXITED(status) && !WEXITSTATUS(status) ? "what was there at the fork" : "the parent's later write");
    return value == -round && stack_page[4096] == 'b' ? 0 : 7;
}

int main(void) {
    static const char *const calls[] = {"fork", "clone", "clone3"};
    for (int round = 1; round <= 3; ++round)
        for (unsigned i = 0; i < sizeof calls / sizeof calls[0]; ++i) {
            int status = check(calls[i], round);
            if (status) return status;
        }
    return 0;
}
