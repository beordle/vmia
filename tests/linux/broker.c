// The Linux instance broker (runtime/host/linux/broker.h, refactor/13-broker.md) in real processes: an
// instance's broker, its first process, and processes it forks, as the Linux vmia makes them, with
// the process table in memory they share.
//
// - A member imports a descriptor that a sibling holds and reads the sibling's file through it.
// - An unknown pid, a closed descriptor, a process that has ended: refused.
// - A member of a second instance names a process of the first (it writes that host pid into its
//   own table, as a hostile worker could): refused, since the first instance's process is not a
//   descendant of the second broker.
// - The second instance's broker dies: its members die with it.
// - The first process ends: the instance ends, its other members with it (run.sh checks the ones
//   this program prints as "lingering PID"), and the program exits with its status.
//
// Built against core/ and the broker by tests/linux/run.sh; exit status 0 means it passed.

#include "../../runtime/core/linux_errno.h"
#include "core/instance/instance.h"
#include "../../runtime/host/linux/broker.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition, ...)                                                                      \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            ++failures;                                                                            \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fputc('\n', stderr);                                                                   \
        }                                                                                          \
    } while (0)

static void yield_host(void) { sched_yield(); }
static int host_alive(void *context, int64_t host) {
    (void)context;
    return !kill((pid_t)host, 0) || errno == EPERM;
}
static void notify(void *context, const KernelPidNotice *notice) {
    (void)context;
    syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}
static const KernelProcessTableHost table_host = {.yield = yield_host, .alive = host_alive, .notify = notify};

static KernelInstanceShared *new_shared(void) {
    KernelInstanceShared *shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    return shared;
}

// This process, a member, joins the instance in `shared` as a guest process: child of `parent`
// (0 for the first one).
static int32_t join(KernelLocalInstance *local, KernelInstanceShared *shared, int32_t parent) {
    if (kernel_local_instance_init(local, shared, 0, &table_host, kernel_wake_host(), NULL)) {
        fprintf(stderr, "cannot attach the table\n");
        exit(2);
    }
    local->instance.import_handle = linux_broker_import;
    int32_t pid = kernel_ptable_add_process(&local->processes, 0, parent, SIGCHLD, getpid(), 0, "member");
    local->processes.self = pid;
    return pid;
}

static int gone(pid_t pid) {
    for (int tries = 0; tries < 500; ++tries) {
        if (kill(pid, 0) && errno == ESRCH) return 1;
        struct timespec pause = {0, 10 * 1000 * 1000};
        nanosleep(&pause, NULL);
    }
    return 0;
}

// The second instance, started from a member of the first: its first process tries to reach
// `victim` (a host process of the first instance), reports through `report`, then waits to be
// ended with its broker.
static void second_instance(pid_t victim, int victim_fd, int report) {
    KernelInstanceShared *shared = new_shared();
    linux_broker_start(shared, &table_host, NULL, NULL); // returns in the second instance's first process
    KernelLocalInstance local;
    join(&local, shared, 0);
    // A forged record: the victim's host pid under a pid of this instance.
    int32_t forged = kernel_ptable_add_process(&local.processes, 0, 1, SIGCHLD, victim, 0, "forged");
    int64_t fd = -1;
    int result = local.instance.import_handle(&local.instance, forged, victim_fd, &fd);
    int32_t message[2] = {result, (int32_t)getpid()};
    if (write(report, message, sizeof(message)) != (ssize_t)sizeof(message)) _exit(3);
    for (;;) pause();
}

// A walk has already resolved the last component. Neither transport may follow a replacement link.
static void check_chmod(void) {
    char path[] = "/tmp/broker-mode-XXXXXX";
    if (!mkdtemp(path)) {
        CHECK(0, "mkdtemp: %s", strerror(errno));
        return;
    }
    int dir = open(path, O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0 && !mkdirat(dir, "target", 0700) && !symlinkat("target", dir, "link"), "chmod fixture");
    for (int caged = 0; caged <= 1; ++caged) {
        linux_broker_set_caged(caged);
        unsigned mode = caged ? 0711 : 0750;
        CHECK(!linux_broker_fchmodat(dir, "target", mode), "broker chmod: %s", strerror(errno));
        CHECK(linux_broker_fchmodat(dir, "link", 0777) == -1, "broker chmod followed a link");
        struct stat st;
        CHECK(!fstatat(dir, "target", &st, 0) && (st.st_mode & 07777) == mode, "wrong target mode");
    }
    linux_broker_set_caged(0);
    linux_broker_forget_dir(dir);
    unlinkat(dir, "link", 0);
    unlinkat(dir, "target", AT_REMOVEDIR);
    close(dir);
    rmdir(path);
}

int main(void) {
    KernelInstanceShared *shared = new_shared();
    linux_broker_start(shared, &table_host, NULL, NULL);
    // From here on, this is the instance's first process; the broker exits with its status.
    KernelLocalInstance local;
    int32_t first = join(&local, shared, 0);
    CHECK(first == 1, "the first process is pid %d", first);

    check_chmod();
    char path[] = "/tmp/broker-test-XXXXXX";
    int file = mkstemp(path);
    CHECK(file >= 0, "mkstemp: %s", strerror(errno));
    CHECK(write(file, "sibling's file", 14) == 14, "write");
    close(file);

    // The sibling opens the file and tells its descriptor; it ends when told to.
    int ready[2], finish[2];
    if (pipe(ready) || pipe(finish)) return 2;
    pid_t sibling = fork();
    if (!sibling) {
        KernelLocalInstance own;
        join(&own, shared, first);
        int fd = open(path, O_RDONLY);
        lseek(fd, 10, SEEK_SET);
        int32_t message[2] = {own.processes.self, fd};
        if (write(ready[1], message, sizeof(message)) != (ssize_t)sizeof(message)) _exit(3);
        char byte;
        if (read(finish[0], &byte, 1) < 0) _exit(3);
        _exit(0);
    }
    int32_t told[2] = {0, -1};
    CHECK(read(ready[0], told, sizeof(told)) == (ssize_t)sizeof(told), "the sibling did not start");
    int32_t sibling_pid = told[0];
    int sibling_fd = told[1];

    // The import: the same open file, offset included (a new open would read from the start).
    int64_t imported = -1;
    int result = local.instance.import_handle(&local.instance, sibling_pid, sibling_fd, &imported);
    CHECK(result == 0, "import: %d", result);
    if (!result) {
        char text[16] = {0};
        CHECK(read((int)imported, text, sizeof(text) - 1) == 4 && !strcmp(text, "file"), "read '%s'", text);
        CHECK(fcntl((int)imported, F_GETFD) == FD_CLOEXEC, "not close-on-exec");
        close((int)imported);
    }
    result = local.instance.import_handle(&local.instance, sibling_pid, 1000, &imported);
    CHECK(result == -LINUX_EBADF, "a closed descriptor: %d", result);
    result = local.instance.import_handle(&local.instance, 4242, 0, &imported);
    CHECK(result == -LINUX_ESRCH, "an unknown pid: %d", result);

    // Another instance cannot reach this one's processes, even by forging its own table.
    int report[2];
    if (pipe(report)) return 2;
    pid_t second = fork();
    if (!second) second_instance(sibling, sibling_fd, report[1]);
    int32_t reported[2] = {0, 0};
    CHECK(read(report[0], reported, sizeof(reported)) == (ssize_t)sizeof(reported), "the second instance did not report");
    CHECK(reported[0] == -LINUX_ESRCH, "another instance's import: %d", reported[0]);
    // Its broker (our child `second`) dies, and its first process with it.
    kill(second, SIGKILL);
    CHECK(gone((pid_t)reported[1]), "the second instance's member outlived its broker");
    waitpid(second, NULL, 0);

    // The sibling ends: what it held cannot be imported any more.
    CHECK(write(finish[1], "x", 1) == 1, "finish");
    waitpid(sibling, NULL, 0);
    result = local.instance.import_handle(&local.instance, sibling_pid, sibling_fd, &imported);
    CHECK(result == -LINUX_ESRCH, "an ended process: %d", result);

    unlink(path);

    // Two members outlive the first process: one watches the broker, as every worker does, and one
    // is only in the table. The instance ends with its first process, and both with it; run.sh
    // checks that they are gone once the broker has exited.
    for (int kind = 0; kind < 2; ++kind) {
        int joined[2];
        if (pipe(joined)) return 2;
        fflush(stdout);
        pid_t member = fork();
        if (!member) {
            KernelLocalInstance own;
            if (kind == 0) linux_broker_watch();
            else join(&own, shared, first);
            if (write(joined[1], "x", 1) != 1) _exit(3);
            for (;;) pause();
        }
        char byte;
        CHECK(read(joined[0], &byte, 1) == 1, "a lingering member did not start");
        printf("lingering %d\n", (int)member);
        close(joined[0]);
        close(joined[1]);
    }
    printf("%s\n", failures ? "FAILED" : "PASSED");
    fflush(stdout);
    return failures ? 1 : 0;
}
