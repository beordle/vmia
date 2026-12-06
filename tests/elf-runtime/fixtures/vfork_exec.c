#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024, EXIT_CODE = 29 };

typedef struct {
    volatile pid_t before_exec;
    pid_t parent;
    char cwd[64];
    int gate[2], report[2], closed_fd;
} ChildState;

static int start_exec(void *opaque) {
    ChildState *child = opaque;
    child->before_exec = getpid();
    assert(getppid() == child->parent);
    assert(chdir(child->cwd) == 0);
    char report[20], gate[20], closed[20], parent[20];
    snprintf(report, sizeof(report), "%d", child->report[1]);
    snprintf(gate, sizeof(gate), "%d", child->gate[0]);
    snprintf(closed, sizeof(closed), "%d", child->closed_fd);
    snprintf(parent, sizeof(parent), "%d", child->parent);
    char *const args[] = {"vfork_exec", report, gate, closed, child->cwd, parent, NULL};
    assert(execve("/vmia-missing-vfork-test", args, NULL) == -1 && errno == ENOENT);
    execve("/proc/self/exe", args, NULL);
    perror("exec from vfork");
    return 99;
}

static int after_exec(char **argv) {
    int report = atoi(argv[1]), gate = atoi(argv[2]), closed = atoi(argv[3]);
    assert(fcntl(closed, F_GETFD) == -1 && errno == EBADF);
    char cwd[4096];
    assert(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, argv[4]));
    assert(getppid() == atoi(argv[5]));
    sigset_t mask;
    assert(sigprocmask(SIG_SETMASK, NULL, &mask) == 0 && sigismember(&mask, SIGCHLD) == 1);
    pid_t pid = getpid();
    assert(write(report, &pid, sizeof(pid)) == sizeof(pid));
    char byte;
    assert(read(gate, &byte, 1) == 1 && byte == 'x');
    return EXIT_CODE;
}

static void check_autoreap_wait(pid_t selector) {
    pid_t reaped = waitpid(selector, NULL, 0);
    int error = reaped < 0 ? errno : 0;
    if (reaped != -1 || error != ECHILD)
        fprintf(stderr, "SA_NOCLDWAIT: waitpid=%d (errno %d)\n", reaped, error);
    assert(reaped == -1 && error == ECHILD);
}

static void check_exit_notice(pid_t pid, const sigset_t *mask, const struct timespec *timeout,
                              int terminated, int autoreap) {
    siginfo_t info;
    int received = sigtimedwait(mask, &info, timeout);
    if (received < 0) perror("sigtimedwait(SIGCHLD)");
    assert(received == SIGCHLD);
    assert(info.si_pid == pid && info.si_code == (terminated ? CLD_KILLED : CLD_EXITED));
    assert(info.si_status == (terminated ? SIGKILL : EXIT_CODE));
    if (autoreap) assert(info.si_uid == getuid());
}

static void exercise(void *stack, int flags, int autoreap, int terminated) {
    ChildState child = {.parent = getpid(), .cwd = "/tmp/vmia-vfork-exec-XXXXXX"};
    char original[4096], cwd[4096];
    assert(getcwd(original, sizeof(original)) && mkdtemp(child.cwd));
    assert(pipe(child.gate) == 0 && pipe(child.report) == 0);
    child.closed_fd = fcntl(child.report[1], F_DUPFD_CLOEXEC, 64);
    assert(child.closed_fd >= 64);
    sigset_t mask, previous;
    assert(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &mask, &previous) == 0);
    pid_t pid = clone(start_exec, (char *)stack + STACK_SIZE, CLONE_VM | CLONE_VFORK | SIGCHLD | flags, &child);
    assert(pid > 0 && child.before_exec == pid);
    assert(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, original));
    assert(fcntl(child.closed_fd, F_GETFD) == FD_CLOEXEC);
    pid_t reported;
    assert(read(child.report[0], &reported, sizeof(reported)) == sizeof(reported) && reported == pid);
    assert(kill(pid, 0) == 0);
    siginfo_t info;
    assert(waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG) == 0 && !info.si_pid);
    if (terminated) assert(kill(pid, SIGKILL) == 0);
    else assert(write(child.gate[1], "x", 1) == 1);
    const struct timespec timeout = {2, 0};
    const struct timespec now = {0, 0};
    if (autoreap && flags) check_autoreap_wait(-1);
    check_exit_notice(pid, &mask, autoreap && flags ? &now : &timeout, terminated, autoreap);
    if (autoreap) {
        if (!flags) check_autoreap_wait(pid);
    } else {
        int status;
        assert(waitid(flags ? P_ALL : P_PID, flags ? 0 : (id_t)pid, &info, WEXITED | WNOWAIT) == 0);
        assert(info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == EXIT_CODE);
        assert(waitpid(flags ? -1 : pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == EXIT_CODE);
    }
    assert(sigtimedwait(&mask, NULL, &now) == -1 && errno == EAGAIN);
    assert(sigprocmask(SIG_SETMASK, &previous, NULL) == 0);
    assert(close(child.gate[0]) == 0 && close(child.gate[1]) == 0);
    assert(close(child.report[0]) == 0 && close(child.report[1]) == 0 && close(child.closed_fd) == 0);
    assert(rmdir(child.cwd) == 0);
}

static void exercise_fork_autoreap(void) {
    sigset_t mask, previous;
    assert(sigemptyset(&mask) == 0 && sigaddset(&mask, SIGCHLD) == 0);
    assert(sigprocmask(SIG_BLOCK, &mask, &previous) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(EXIT_CODE);
    check_autoreap_wait(child);
    const struct timespec now = {0, 0};
    check_exit_notice(child, &mask, &now, 0, 1);
    assert(sigprocmask(SIG_SETMASK, &previous, NULL) == 0);
}

int main(int argc, char **argv) {
    if (argc == 6) return after_exec(argv);
    int autoreap = argc == 2 && !strcmp(argv[1], "autoreap");
    assert(argc == 1 || autoreap);
    if (autoreap) {
        struct sigaction action = {.sa_handler = SIG_DFL, .sa_flags = SA_NOCLDWAIT};
        assert(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGCHLD, &action, NULL) == 0);
    }
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    exercise(stack, 0, autoreap, 0);
    exercise(stack, CLONE_FILES, autoreap, 0);
    if (autoreap) {
        exercise(stack, 0, 1, 1);
        exercise_fork_autoreap();
    }
    assert(munmap(stack, STACK_SIZE) == 0);
    puts(autoreap ? "vfork exec with SA_NOCLDWAIT delivers SIGCHLD and leaves no waitable child"
                  : "vfork exec preserves PID and cwd, isolates close-on-exec, and reports exit");
    return 0;
}
