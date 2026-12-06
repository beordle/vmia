#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { GET_SYSCALL_INFO = 0x420e, SYSCALL_ENTRY = 1, SYSCALL_EXIT = 2, MAX_TASKS = 8 };
enum { TRACE_FORK = 1, TRACE_VFORK = 2, TRACE_CLONE = 3, TRACE_EXEC = 4, TRACE_VFORK_DONE = 5, TRACE_EXIT = 6 };

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "ptrace syscalls:%d: %s (errno %d)\n", __LINE__, #condition, errno); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint8_t op, pad[3];
    uint32_t arch;
    uint64_t ip, sp;
    union {
        struct { uint64_t nr, args[6]; } entry;
        struct { int64_t result; uint8_t is_error; } exit;
    };
} SyscallInfo;

typedef struct {
    pid_t tid;
    uint64_t entered;
    int invalid_close;
} Tracee;

static long request(long op, pid_t tid, unsigned long address, unsigned long data) {
    return syscall(SYS_ptrace, op, tid, address, data);
}

static void mark(const char *message) {
    size_t len = strlen(message);
    CHECK(syscall(SYS_getpid) > 0);
    CHECK(syscall(SYS_close, -1L) == -1 && errno == EBADF);
    CHECK(write(STDOUT_FILENO, message, len) == (ssize_t)len);
}

static void *thread_work(void *unused) {
    (void)unused;
    mark("trace-fixture-thread\n");
    return NULL;
}

static void join_process(pid_t pid) {
    int status;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int workload(char *path) {
    mark("trace-fixture-parent\n");
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, thread_work, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    pid_t forked = fork();
    if (!forked) {
        mark("trace-fixture-fork\n");
        char *argv[] = {path, "exec-child", NULL};
        execv(path, argv);
        _exit(90);
    }
    join_process(forked);

    char *argv[] = {path, "vfork-child", NULL};
    pid_t spawned = vfork();
    if (!spawned) {
        execve(path, argv, environ);
        _exit(91);
    }
    join_process(spawned);
    return 0;
}

static Tracee *tracee(Tracee tasks[MAX_TASKS], pid_t tid) {
    for (int i = 0; i < MAX_TASKS; ++i) {
        if (tasks[i].tid == tid) return &tasks[i];
        if (!tasks[i].tid) {
            tasks[i] = (Tracee){.tid = tid, .entered = UINT64_MAX};
            return &tasks[i];
        }
    }
    CHECK(!"task array capacity");
    return NULL;
}

static void check_trace(char *path) {
    const unsigned long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK |
                                  PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC | PTRACE_O_TRACEVFORKDONE |
                                  PTRACE_O_TRACEEXIT;
    alarm(40);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        // Let the parent enter waitpid before the trace relationship exists.
        usleep(10000);
        CHECK(request(PTRACE_TRACEME, 0, 0, 0) == 0);
        CHECK(raise(SIGSTOP) == 0);
        _exit(workload(path));
    }

    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(request(PTRACE_SETOPTIONS, child, 0, options) == 0);
    CHECK(request(PTRACE_SYSCALL, child, 0, 0) == 0);
    Tracee tasks[MAX_TASKS] = {0};
    unsigned events = 0;
    int matching_getpid = 0, matching_badfd = 0, finished = 0;
    for (;;) {
        pid_t tid = waitpid(-1, &status, __WALL);
        if (tid < 0 && errno == EINTR) continue;
        if (tid < 0 && errno == ECHILD) break;
        CHECK(tid > 0);
        Tracee *current = tracee(tasks, tid);
        if (WIFEXITED(status)) {
            CHECK(WEXITSTATUS(status) == 0);
            ++finished;
            continue;
        }
        CHECK(WIFSTOPPED(status));
        unsigned event = (unsigned)status >> 16;
        if (event >= TRACE_FORK && event <= TRACE_EXIT) {
            uint64_t message = UINT64_MAX;
            CHECK(request(PTRACE_GETEVENTMSG, tid, 0, (unsigned long)&message) == 0);
            if (event <= TRACE_VFORK_DONE) {
                CHECK(message > 0);
                tracee(tasks, (pid_t)message);
            }
            if (event == TRACE_EXIT) CHECK(message == 0);
            events |= 1u << event;
        } else if (WSTOPSIG(status) == (SIGTRAP | 0x80)) {
            SyscallInfo info = {0};
            long bytes = request(GET_SYSCALL_INFO, tid, sizeof(info), (unsigned long)&info);
            CHECK(info.arch == UINT32_C(0xc000003e) && info.ip != 0 && info.sp != 0);
            if (info.op == SYSCALL_ENTRY) {
                CHECK(bytes == 80);
                current->entered = info.entry.nr;
                current->invalid_close = info.entry.nr == SYS_close && (int)info.entry.args[0] == -1;
            } else {
                CHECK(bytes == 33 && info.op == SYSCALL_EXIT);
                if (current->entered == SYS_getpid) {
                    CHECK(!info.exit.is_error && info.exit.result > 0);
                    ++matching_getpid;
                }
                if (current->invalid_close) {
                    CHECK(info.exit.is_error && info.exit.result == -EBADF);
                    ++matching_badfd;
                }
                current->entered = UINT64_MAX;
                current->invalid_close = 0;
            }
        }
        CHECK(request(PTRACE_SYSCALL, tid, 0, 0) == 0);
    }
    unsigned expected = (1u << TRACE_FORK) | (1u << TRACE_VFORK) | (1u << TRACE_CLONE) |
                        (1u << TRACE_EXEC) | (1u << TRACE_VFORK_DONE) | (1u << TRACE_EXIT);
    CHECK((events & expected) == expected && matching_getpid >= 5 && matching_badfd >= 5 && finished == 4);
    puts("ptrace syscall stops and task events OK");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "exec-child")) {
        mark("trace-fixture-exec\n");
    } else if (argc == 2 && !strcmp(argv[1], "vfork-child")) {
        mark("trace-fixture-vfork\n");
    } else if (argc == 2 && !strcmp(argv[1], "workload")) {
        return workload(argv[0]);
    } else {
        check_trace(argv[0]);
    }
    return 0;
}
