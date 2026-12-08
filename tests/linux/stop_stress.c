// Stops and continues under load: a process group whose members fork and reap children in a loop
// is stopped (SIGSTOP, SIGTSTP) and continued (SIGCONT) as a whole, again and again. A stop must
// land where the stopped process holds nothing the others need (core/task/sys_signal.c, "Stops"): one
// stopped inside the process table's lock, or a fork child stopped before it is registered, would
// leave every other process of the instance waiting, and this program would never end (run.sh
// gives it a time limit). Then a direct child's stop and continue must still be reported to wait.
// Last, a child that sleeps in a read is stopped again and again: the stop must reach it wherever
// it is on its way into the read (one lost there leaves it sleeping, never stopped), and once wait
// reports it, /proc shows it stopped (T). And a stopped child that gets SIGCONT and at once SIGSTOP
// is continued and stops again, which wait reports: the SIGCONT is not lost behind the stop that
// follows it. Linux's answers are the same.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { MEMBERS = 8, ROUNDS = 400 };

static int failures;

static void report(const char *name, int ok, const char *why) {
    if (ok) printf("ok %s\n", name);
    else printf("FAIL %s: %s\n", name, why), ++failures;
}

static void sleep_us(long us) {
    struct timespec time = {us / 1000000, (us % 1000000) * 1000};
    while (nanosleep(&time, &time) && errno == EINTR) {}
}

// Forks and reaps a child, and tells `progress` it did, until killed.
static _Noreturn void member(int progress) {
    for (;;) {
        pid_t child = fork();
        if (child == 0) _exit(0);
        if (child > 0) waitpid(child, NULL, 0);
        if (write(progress, "+", 1) < 0 && errno != EAGAIN) _exit(1); // a full pipe is progress shown
    }
}

// Waits up to `ms` for `pid` to change as `options` asks; whether it did.
static int wait_within(pid_t pid, int *status, int options, int ms) {
    for (int waited = 0; waited < ms; ++waited) {
        pid_t got = waitpid(pid, status, options | WNOHANG);
        if (got == pid) return 1;
        if (got < 0 && errno != EINTR) return 0;
        sleep_us(1000);
    }
    return 0;
}

// Whether the members make progress: some byte arrives on `progress` within `ms`.
static int progressing(int progress, int ms) {
    char bytes[256];
    for (int waited = 0; waited < ms; ++waited) {
        if (read(progress, bytes, sizeof(bytes)) > 0) return 1;
        sleep_us(1000);
    }
    return 0;
}

// The state /proc/<pid>/stat shows for `pid`, or 0.
static char state_of(pid_t pid) {
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY);
    ssize_t size = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
    if (fd >= 0) close(fd);
    if (size <= 0) return 0;
    text[size] = 0;
    char *end = strrchr(text, ')');
    return end && end[1] == ' ' ? end[2] : 0;
}

// Stops a child as it goes into a read of a pipe, `rounds` times; how many stops were not
// reported, or reported before /proc showed the child stopped.
static int stops_in_read(int rounds) {
    int failed = 0;
    for (int round = 0; round < rounds; ++round) {
        int ends[2];
        if (pipe(ends)) return rounds;
        pid_t pid = fork();
        if (pid == 0) {
            char byte;
            _exit(read(ends[0], &byte, 1) == 1 ? 0 : 1);
        }
        if (pid < 0) return rounds;
        if (round & 1) sleep_us(round % 7 * 100);
        kill(pid, SIGSTOP);
        int status = 0, stopped = wait_within(pid, &status, WUNTRACED, 10000) && WIFSTOPPED(status);
        if (!stopped || state_of(pid) != 'T') {
            printf("round %d: stopped %d, state %c\n", round, stopped, state_of(pid));
            ++failed;
        }
        kill(pid, SIGCONT);
        if (write(ends[1], "x", 1) != 1) kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        close(ends[0]);
        close(ends[1]);
    }
    return failed;
}

// A stopped child gets SIGCONT and then SIGSTOP, back to back, `rounds` times; how many of the
// stops that follow were not reported.
static int continue_then_stop(int rounds) {
    pid_t pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    if (pid < 0) return rounds;
    int status, failed = 0;
    kill(pid, SIGSTOP);
    if (!wait_within(pid, &status, WUNTRACED, 10000)) failed = rounds;
    for (int round = 0; round < rounds && !failed; ++round) {
        kill(pid, SIGCONT);
        kill(pid, SIGSTOP);
        if (!wait_within(pid, &status, WUNTRACED, 10000) || !WIFSTOPPED(status)) ++failed;
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return failed;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    // The members' children whose parents end come here, to be reaped.
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    int pipes[2];
    if (pipe2(pipes, O_NONBLOCK)) return 1;
    pid_t group = 0, members[MEMBERS];
    for (int index = 0; index < MEMBERS; ++index) {
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, group);
            close(pipes[0]);
            member(pipes[1]);
        }
        if (pid < 0) return 1;
        setpgid(pid, group ? group : pid);
        if (!group) group = pid;
        members[index] = pid;
    }
    close(pipes[1]);
    report("stress-start", progressing(pipes[0], 10000), "the members do not run");
    // The members are stopped and continued while they fork: each round sends a stop, sometimes
    // with a pause for it to land, and a continue.
    for (int round = 0; round < ROUNDS; ++round) {
        kill(-group, round % 3 == 2 ? SIGTSTP : SIGSTOP);
        if (round % 4 == 0) sleep_us(1000);
        kill(-group, SIGCONT);
        if (round % 5 == 0) sleep_us(500);
    }
    report("stress-continued", progressing(pipes[0], 10000) && progressing(pipes[0], 10000),
           "the members do not run again after the last SIGCONT");
    // A direct child's stop and continue, reported to WUNTRACED and WCONTINUED.
    int status = 0, stopped, continued;
    for (;;) // what the rounds left to report
        if (waitpid(members[0], &status, WUNTRACED | WCONTINUED | WNOHANG) <= 0) break;
    kill(members[0], SIGSTOP);
    stopped = wait_within(members[0], &status, WUNTRACED, 10000) && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP;
    kill(members[0], SIGCONT);
    continued = wait_within(members[0], &status, WCONTINUED, 10000) && WIFCONTINUED(status);
    report("stress-stop-reported", stopped && continued, "a member's stop or continue was not reported");
    // A stop that a SIGCONT follows before it is taken may be dropped, but the process runs after.
    kill(members[1], SIGSTOP), kill(members[1], SIGCONT);
    report("stress-stop-then-continue", progressing(pipes[0], 10000), "the members stay stopped");
    kill(-group, SIGKILL);
    int ended = 0;
    for (int index = 0; index < MEMBERS; ++index)
        ended += wait_within(members[index], &status, 0, 10000) && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    report("stress-end", ended == MEMBERS, "a member did not end with SIGKILL");
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
    report("stress-stop-in-read", stops_in_read(300) == 0, "a stop of a child going into a read was lost");
    report("continue-then-stop", continue_then_stop(200) == 0, "a stop right after a SIGCONT was not reported");
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
