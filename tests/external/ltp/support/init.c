/* The first process of every LTP case: what a container's init or shell is to the program it starts.
 *
 * A guest's first process is pid 1. LTP's library takes getppid() == 1 in a test's main process to
 * mean that the library's own process has gone ("Main test process might have exit!"), so a test that
 * is itself pid 1's child stops there. This init runs the case as its child and waits for it, the way
 * an init or a shell does, so the case's parent is never pid 1. It runs on linux-native too: there it
 * is a subreaper, so the case's orphans come back to it as they do to pid 1 in a guest.
 *
 * Usage: init PROGRAM [ARG...]. Exits as the program does: with its status, or by its signal. */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile pid_t child;

static void forward(int sig)
{
    if (child > 0)
        kill(child, sig);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s PROGRAM [ARG...]\n", argv[0]);
        return 2;
    }
    /* Not every kernel or runtime has subreapers; pid 1 needs none. */
    prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    child = fork();
    if (child < 0) {
        fprintf(stderr, "init: fork: %s\n", strerror(errno));
        return 127;
    }
    if (child == 0) {
        execvp(argv[1], argv + 1);
        fprintf(stderr, "init: %s: %s\n", argv[1], strerror(errno));
        _exit(127);
    }
    signal(SIGTERM, forward);
    signal(SIGINT, forward);
    signal(SIGHUP, forward);
    /* Reap every child, orphans too, until the case's own process ends. */
    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "init: waitpid: %s\n", strerror(errno));
            return 127;
        }
        if (pid != child)
            continue;
        if (WIFEXITED(status))
            return WEXITSTATUS(status);
        int sig = WTERMSIG(status);
        signal(sig, SIG_DFL);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        sigprocmask(SIG_UNBLOCK, &set, 0);
        raise(sig);
        /* pid 1 may be immune to its own signal: say so the way a shell does. */
        return 128 + sig;
    }
}
