// Processes that fork, exec, wait, signal and kill each other: what a host process that runs several
// guest processes (--debug window, refactor/22-single-process.md, section 15) must keep as Linux has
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
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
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

// The lowest free descriptor of the calling process, which the next new one gets.
static int lowest_free(void) {
    int fd = fcntl(0, F_DUPFD, 0);
    if (fd >= 0) close(fd);
    return fd;
}

static int readable(int fd) {
    struct pollfd entry = {.fd = fd, .events = POLLIN};
    return poll(&entry, 1, 4000) == 1 && entry.revents == POLLIN;
}

// What poll, epoll and eventfd do in a child is the child's own: they name its descriptors, a new
// one is the child's next, and the parent's table does not change. An epoll instance and an
// eventfd inherited across fork are the same open file descriptions in both: one interest list, one
// counter. A grandchild's are its own too. 0, or where it went wrong.
static int child_events(int inherited, int parent_closed, int depth) {
    // The child's table is not its parent's: one more descriptor here.
    int own[2];
    if (pipe(own) || write(own[1], "c", 1) != 1) return 10;
    // Readable: the descriptor names the child's pipe, whatever the parent has at that number.
    if (!readable(own[0])) return 11;
    // Still the child's after its parent closed its own copy.
    if (!readable(parent_closed)) return 12;
    struct pollfd closed = {.fd = own[1] + 1, .events = POLLIN};
    if (fcntl(closed.fd, F_GETFD) >= 0 || poll(&closed, 1, 0) != 1 || closed.revents != POLLNVAL) return 13;
    int expected = lowest_free();
    int counter = eventfd(3, EFD_CLOEXEC);
    if (counter != expected) return 14;
    uint64_t value = 0;
    if (read(counter, &value, sizeof(value)) != sizeof(value) || value != 3) return 15;
    expected = lowest_free();
    int queue = epoll_create1(EPOLL_CLOEXEC);
    if (queue != expected) return 16;
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 41}, ready;
    if (epoll_ctl(queue, EPOLL_CTL_ADD, own[0], &event) || epoll_wait(queue, &ready, 1, 4000) != 1 ||
        ready.data.u64 != 41)
        return 17;
    // The inherited epoll instance sees the parent's pipe, which it watches, by the parent's data.
    if (epoll_wait(inherited, &ready, 1, 4000) < 1) return 18;
    // A watch the child adds to the inherited instance is in its one interest list.
    event.data.u64 = 77 + (uint64_t)depth;
    if (epoll_ctl(inherited, EPOLL_CTL_ADD, own[0], &event)) return 19;
    if (depth == 0) {
        // The grandchild's are its own as well.
        pid_t pid = fork();
        if (pid < 0) return 20;
        if (!pid) _exit(child_events(inherited, parent_closed, 1));
        int status = wait_status(pid);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) return 100 + (WIFEXITED(status) ? WEXITSTATUS(status) : 99);
    }
    close(counter);
    close(queue);
    return 0;
}

static void events_in_child(void) {
    int watched[2], gone[2], report[2];
    check(!pipe(watched) && !pipe(gone) && !pipe(report), "pipe");
    check(write(watched[1], "w", 1) == 1 && write(gone[1], "g", 1) == 1, "write");
    int queue = epoll_create1(0), counter = eventfd(0, 0);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 7};
    check(queue >= 0 && counter >= 0 && !epoll_ctl(queue, EPOLL_CTL_ADD, watched[0], &event), "epoll and eventfd");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        close(report[0]);
        int result = child_events(queue, gone[0], 0);
        uint64_t one = 1;
        // The counter is the parent's too: what the child adds the parent reads.
        if (!result && write(counter, &one, sizeof(one)) != sizeof(one)) result = 30;
        // Waits, with its watch in the shared interest list, until the parent has looked.
        char byte = (char)result;
        if (write(report[1], &byte, 1) != 1) result = 31;
        struct pollfd hold = {.fd = report[1], .events = 0};
        poll(&hold, 1, 4000); // POLLERR once the parent closes its end
        _exit(result);
    }
    int lowest = gone[0] < report[1] ? gone[0] : report[1];
    close(report[1]);
    close(gone[0]);
    char byte = 1;
    check(read(report[0], &byte, 1) == 1, "events: the child reports");
    if (byte) printf("events: the child failed at %d\n", byte);
    check(!byte, "events: poll, epoll and eventfd in a child name the child's descriptors");
    // The parent's table is as it was: what the child made is not here.
    check(lowest_free() == lowest, "events: the child's new descriptors are not the parent's");
    uint64_t value = 0;
    check(read(counter, &value, sizeof(value)) == sizeof(value) && value == 1, "events: the eventfd is shared");
    // The child's watch (77) is in the shared interest list beside the parent's (7); the
    // grandchild's (78) went with its pipe.
    struct epoll_event ready[4];
    int count = epoll_wait(queue, ready, 4, 4000), seen = 0;
    for (int i = 0; i < count; ++i) seen |= ready[i].data.u64 == 77 ? 1 : ready[i].data.u64 == 7 ? 2 : 4;
    check(seen == 3, "events: one interest list in parent and child");
    close(report[0]);
    int status = wait_status(pid);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "events: the child exits 0");
    close(queue);
    close(counter);
    close(watched[0]);
    close(watched[1]);
    close(gone[1]);
}

// An internet socket outlives the process that made it: its children use it, waiting in it, after
// it ended and its parent reaped it. One sends a file through it with sendfile (the socket as an open
// file), more than the connection holds, so that it waits until the other reads. 0, or where it went
// wrong.
enum { SENT = 16 << 20 };

static int socket_maker(void) {
    struct sockaddr_in name = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(name);
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0 || client < 0 || bind(listener, (struct sockaddr *)&name, sizeof(name)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&name, &size) || connect(client, (struct sockaddr *)&name, sizeof(name)))
        return 1;
    int server = accept(listener, NULL, NULL);
    if (server < 0) return 2;
    close(listener);
    int file = memfd_create("sent", 0);
    if (file < 0 || ftruncate(file, SENT)) return 3;
    pid_t reader = fork();
    if (!reader) {
        // Reads it all, once the writer waits in sendfile, long after the maker ended.
        usleep(300000);
        static char buffer[1 << 16];
        size_t total = 0;
        ssize_t got;
        while (total < SENT && (got = read(client, buffer, sizeof(buffer))) > 0) total += (size_t)got;
        _exit(!(total == SENT && write(client, "back", 4) == 4));
    }
    pid_t writer = fork();
    if (!writer) {
        off_t offset = 0;
        size_t sent = 0;
        ssize_t done;
        while (sent < SENT && (done = sendfile(server, file, &offset, SENT - sent)) > 0) sent += (size_t)done;
        char buffer[8] = {0};
        _exit(!(sent == SENT && read(server, buffer, sizeof(buffer)) == 4 && !memcmp(buffer, "back", 4)));
    }
    return reader < 0 || writer < 0 ? 4 : 0;
}

static void socket_outlives_maker(void) {
    // The maker's children come to this process when it ends.
    check(!prctl(PR_SET_CHILD_SUBREAPER, 1), "PR_SET_CHILD_SUBREAPER");
    pid_t maker = fork();
    check(maker >= 0, "fork");
    if (!maker) _exit(socket_maker());
    int status = wait_status(maker);
    check(WIFEXITED(status) && !WEXITSTATUS(status), "socket: the maker exits 0");
    for (int i = 0; i < 2; ++i) {
        pid_t pid;
        while ((pid = wait(&status)) < 0 && errno == EINTR) {}
        check(pid > 0 && WIFEXITED(status) && !WEXITSTATUS(status), "socket: read and write after the maker ended");
    }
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
    events_in_child();
    socket_outlives_maker();
    printf("PASSED\n");
    return 0;
}
