// Processes that fork, exec, wait, signal and kill each other: what a host process that runs several
// guest processes (ELFRUN_WINDOW, refactor/22-single-process.md, section 15) must keep as Linux has
// it, and what the host's fork does already. Run natively first: every check passes there.
//
//   inprocess [EXEC_PATH]    EXEC_PATH: this program, run again as "inprocess child-exec CODE"
//
// Prints "PASSED" and exits 0 when every check passes; otherwise names the first that does not.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char *self_path;

static void check(int ok, const char *what) {
    if (ok) return;
    printf("FAILED %s (errno %d)\n", what, errno);
    fflush(stdout);
    exit(1);
}

static int wait_status(pid_t pid) {
    int status = -1;
    pid_t got;
    while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    check(got == pid, "waitpid returns the child");
    return status;
}

// fork, and the child's exit status in its parent's wait.
static void fork_wait(void) {
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) _exit(42);
    int status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 42, "fork: the child's exit status");
    check(getpid() != pid, "fork: the child has a pid of its own");
}

// The child's getpid and getppid, and private memory that each process changes for itself.
static void fork_memory(void) {
    static volatile int value = 1;
    char *heap = malloc(1 << 20);
    check(heap != NULL, "malloc");
    memset(heap, 'p', 1 << 20);
    int pipes[2];
    check(!pipe(pipes), "pipe");
    pid_t parent = getpid();
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        close(pipes[0]);
        int ok = getppid() == parent && value == 1 && heap[12345] == 'p' && heap[(1 << 20) - 1] == 'p';
        value = 2;
        memset(heap, 'c', 1 << 20);
        pid_t own = getpid();
        ok = ok && write(pipes[1], &own, sizeof(own)) == sizeof(own);
        _exit(ok ? 0 : 1);
    }
    close(pipes[1]);
    pid_t reported = 0;
    check(read(pipes[0], &reported, sizeof(reported)) == sizeof(reported), "fork: the child writes to the pipe");
    close(pipes[0]);
    check(reported == pid, "fork: the child's getpid is what fork returned");
    int status = wait_status(pid);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "fork: the child sees the parent's memory");
    check(value == 1 && heap[0] == 'p' && heap[(1 << 20) - 1] == 'p', "fork: the child's writes are its own");
    free(heap);
}

// MAP_SHARED memory stays shared across fork; MAP_PRIVATE does not.
static void fork_shared(void) {
    volatile int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    volatile int *private = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED && private != MAP_FAILED, "mmap");
    shared[0] = 5;
    private[0] = 5;
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        int ok = shared[0] == 5 && private[0] == 5;
        shared[0] = 6;
        private[0] = 6;
        // Wait for the parent's write.
        for (int i = 0; i < 5000 && shared[1] != 7; ++i) usleep(1000);
        _exit(ok && shared[1] == 7 ? 0 : 1);
    }
    for (int i = 0; i < 5000 && shared[0] != 6; ++i) usleep(1000);
    check(shared[0] == 6, "MAP_SHARED: the parent sees the child's write");
    shared[1] = 7;
    int status = wait_status(pid);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "MAP_SHARED: the child sees the parent's write");
    check(private[0] == 5, "MAP_PRIVATE: the child's write is its own");
    munmap((void *)shared, 4096);
    munmap((void *)private, 4096);
}

// fork then execve: the program runs in the child, with the descriptors it inherits.
static void fork_exec(void) {
    int pipes[2];
    check(!pipe(pipes), "pipe");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        dup2(pipes[1], 1);
        close(pipes[0]);
        close(pipes[1]);
        execl(self_path, self_path, "child-exec", "17", (char *)NULL);
        _exit(127);
    }
    close(pipes[1]);
    char buffer[64] = {0};
    ssize_t count = 0, got;
    while ((got = read(pipes[0], buffer + count, sizeof(buffer) - 1 - (size_t)count)) > 0) count += got;
    close(pipes[0]);
    check(count > 0 && !strncmp(buffer, "exec 17", 7), "fork+exec: the program's output through the pipe");
    int status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 17, "fork+exec: the program's exit status");
}

// posix_spawn (a vfork child's execve in musl and glibc), and vfork with _exit.
static void spawn_and_vfork(void) {
    char *argv[] = {(char *)self_path, "child-exec", "23", NULL};
    pid_t pid;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    check(!posix_spawn(&pid, self_path, &actions, NULL, argv, environ), "posix_spawn");
    posix_spawn_file_actions_destroy(&actions);
    int status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 23, "posix_spawn: the program's exit status");
    char *missing[] = {"/nonexistent/program", NULL};
    check(posix_spawn(&pid, missing[0], NULL, NULL, missing, environ) == ENOENT, "posix_spawn: ENOENT");
    pid = vfork();
    check(pid >= 0, "vfork");
    if (!pid) _exit(9);
    status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 9, "vfork: the child's _exit status");
}

static volatile sig_atomic_t got_usr1, got_usr2;
static void on_usr1(int signal) { (void)signal; got_usr1 = 1; }
static void on_usr2(int signal) { (void)signal; got_usr2 = 1; }

// Signals between parent and child: each catches the other's; the child inherits the handler.
static void signals_between(void) {
    struct sigaction action = {.sa_handler = on_usr1};
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    action.sa_handler = on_usr2;
    sigaction(SIGUSR2, &action, NULL);
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);
    sigprocmask(SIG_BLOCK, &block, &old);
    got_usr1 = got_usr2 = 0;
    pid_t parent = getpid();
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        // Wait for the parent's SIGUSR1, then answer with SIGUSR2.
        sigset_t wait_for = old;
        sigdelset(&wait_for, SIGUSR1);
        while (!got_usr1) sigsuspend(&wait_for);
        kill(parent, SIGUSR2);
        _exit(0);
    }
    check(!kill(pid, SIGUSR1), "kill(child, SIGUSR1)");
    sigset_t wait_for = old;
    sigdelset(&wait_for, SIGUSR2);
    while (!got_usr2) sigsuspend(&wait_for);
    int status = wait_status(pid);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "signals: the child caught SIGUSR1");
    sigprocmask(SIG_SETMASK, &old, NULL);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

static void *spin(void *argument) {
    (void)argument;
    for (;;) pause();
    return NULL;
}

// A child killed: by SIGKILL, by SIGTERM's default action, with threads blocked in calls; by its own
// fault. Its parent sees it killed by the signal, and the parent goes on.
static void kill_child(void) {
    const int signals[] = {SIGKILL, SIGTERM};
    for (int i = 0; i < 2; ++i) {
        int ready[2];
        check(!pipe(ready), "pipe");
        pid_t pid = fork();
        check(pid >= 0, "fork");
        if (!pid) {
            pthread_t thread;
            pthread_create(&thread, NULL, spin, NULL);
            pthread_create(&thread, NULL, spin, NULL);
            char byte = 1;
            if (write(ready[1], &byte, 1) != 1) _exit(1);
            for (volatile unsigned long n = 0;; ++n) {} // computing: stopped at a safe point
        }
        char byte;
        check(read(ready[0], &byte, 1) == 1, "kill: the child started");
        close(ready[0]);
        close(ready[1]);
        check(!kill(pid, signals[i]), "kill(child)");
        int status = wait_status(pid);
        check(WIFSIGNALED(status) && WTERMSIG(status) == signals[i], "kill: the child ends by the signal");
    }
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        signal(SIGSEGV, SIG_DFL);
        *(volatile int *)16 = 1;
        _exit(0);
    }
    int status = wait_status(pid);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "a child's fault ends it with SIGSEGV");
    // exit_group in a child with other threads.
    pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        pthread_t thread;
        pthread_create(&thread, NULL, spin, NULL);
        exit(5);
    }
    status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 5, "exit_group of a child with threads");
}

// Many children at once, each writing to the same pipe, and grandchildren.
static void many_children(void) {
    enum { CHILDREN = 48 };
    int pipes[2];
    check(!pipe(pipes), "pipe");
    pid_t pids[CHILDREN];
    for (int i = 0; i < CHILDREN; ++i) {
        pids[i] = fork();
        check(pids[i] >= 0, "fork of many");
        if (!pids[i]) {
            close(pipes[0]);
            usleep(1000 * (i % 7));
            pid_t grandchild = fork();
            if (!grandchild) _exit(3);
            int status;
            if (waitpid(grandchild, &status, 0) != grandchild || !WIFEXITED(status) || WEXITSTATUS(status) != 3) _exit(1);
            unsigned char byte = (unsigned char)i;
            _exit(write(pipes[1], &byte, 1) == 1 ? 0 : 1);
        }
    }
    close(pipes[1]);
    int seen[CHILDREN] = {0}, count = 0;
    unsigned char byte;
    while (read(pipes[0], &byte, 1) == 1) {
        check(byte < CHILDREN && !seen[byte], "many: each child once");
        seen[byte] = 1;
        ++count;
    }
    close(pipes[0]);
    check(count == CHILDREN, "many: every child wrote");
    for (int i = 0; i < CHILDREN; ++i) {
        int status = wait_status(pids[i]);
        check(WIFEXITED(status) && !WEXITSTATUS(status), "many: every child and grandchild exit 0");
    }
    check(waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD, "many: no child left");
}

// A pipeline as a shell makes one: three processes, the last reading what the first wrote.
static void pipeline(void) {
    int first[2], second[2];
    check(!pipe(first) && !pipe(second), "pipe");
    pid_t writer = fork();
    if (!writer) {
        close(first[0]);
        close(second[0]);
        close(second[1]);
        for (int i = 0; i < 1000; ++i) dprintf(first[1], "line %d\n", i);
        _exit(0);
    }
    pid_t filter = fork();
    if (!filter) {
        close(first[1]);
        close(second[0]);
        char buffer[4096];
        ssize_t got;
        while ((got = read(first[0], buffer, sizeof(buffer))) > 0)
            if (write(second[1], buffer, (size_t)got) != got) _exit(1);
        _exit(0);
    }
    close(first[0]);
    close(first[1]);
    close(second[1]);
    size_t total = 0;
    char buffer[4096];
    ssize_t got;
    while ((got = read(second[0], buffer, sizeof(buffer))) > 0) total += (size_t)got;
    close(second[0]);
    size_t expected = 0;
    for (int i = 0; i < 1000; ++i) expected += (size_t)snprintf(buffer, sizeof(buffer), "line %d\n", i);
    check(total == expected, "pipeline: every byte through two pipes");
    check(WIFEXITED(wait_status(writer)) && WIFEXITED(wait_status(filter)), "pipeline: both exit");
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "child-exec")) {
        printf("exec %s\n", argv[2]);
        return atoi(argv[2]);
    }
    self_path = argc > 1 ? argv[1] : "/proc/self/exe";
    setvbuf(stdout, NULL, _IONBF, 0);
    fork_wait();
    fork_memory();
    fork_shared();
    fork_exec();
    spawn_and_vfork();
    signals_between();
    kill_child();
    many_children();
    pipeline();
    printf("PASSED\n");
    return 0;
}
