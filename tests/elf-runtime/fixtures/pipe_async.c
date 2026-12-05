// Signal-driven I/O follows the pipe description across fork, dup and procfs reopen.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int check_signal(const sigset_t *signals, int expected, int fd, int code, long band) {
    struct timespec timeout = {.tv_sec = 3};
    siginfo_t info;
    int signal = sigtimedwait(signals, &info, &timeout);
    if (signal < 0) return fail("wait for pipe signal");
    if (signal != expected || (fd >= 0 && (info.si_fd != fd || info.si_code != code || info.si_band != band))) {
        fprintf(stderr, "signal %d code %d fd %d band %#lx\n", signal, info.si_code, info.si_fd, (long)info.si_band);
        return 1;
    }
    return 0;
}

static int read_byte(int fd, char expected) {
    char byte;
    if (read(fd, &byte, 1) != 1) return fail("read pipe byte");
    if (byte != expected) {
        fprintf(stderr, "read byte %d, expected %d\n", byte, expected);
        return 1;
    }
    return 0;
}

static int check_rearm(const sigset_t *signals, int reader, int alias, int writer, pid_t owner) {
    // Selecting the default signal through either alias keeps the notification enabled.
    if (fcntl(alias, F_SETSIG, 0) || fcntl(reader, F_GETSIG) != 0 ||
        !(fcntl(reader, F_GETFL) & O_ASYNC) || write(writer, "b", 1) != 1)
        return fail("select default pipe signal");
    if (check_signal(signals, SIGIO, -1, 0, 0) || read_byte(reader, 'b')) return 1;

    // Clearing O_ASYNC through the other alias suppresses delivery but keeps owner and signal.
    if (fcntl(alias, F_SETSIG, SIGUSR1) || fcntl(reader, F_SETFL, 0) ||
        (fcntl(alias, F_GETFL) & O_ASYNC) || fcntl(alias, F_GETOWN) != owner ||
        fcntl(alias, F_GETSIG) != SIGUSR1 || write(writer, "c", 1) != 1)
        return fail("disable pipe signal through alias");
    struct timespec quiet = {.tv_nsec = 50000000};
    int signal = sigtimedwait(signals, NULL, &quiet);
    if (signal >= 0 || errno != EAGAIN) {
        fprintf(stderr, "disabled description received signal %d (errno %d)\n", signal, errno);
        return 1;
    }
    if (read_byte(reader, 'c')) return 1;

    if (fcntl(alias, F_SETFL, O_ASYNC) || !(fcntl(reader, F_GETFL) & O_ASYNC) || write(writer, "d", 1) != 1)
        return fail("re-enable pipe signal through a new fd");
    return check_signal(signals, SIGUSR1, alias, POLL_IN, POLLIN | POLLRDNORM);
}

static int check_reaped_recipient(void) {
    int ends[2];
    if (pipe(ends)) return fail("make pipe with a child owner");
    pid_t child = fork();
    if (child < 0) return fail("fork pipe owner");
    if (!child) _exit(0);
    if (fcntl(ends[0], F_SETOWN, child) || fcntl(ends[0], F_GETOWN) != child)
        return fail("register pipe owner");
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("reap pipe owner");
    struct f_owner_ex owner;
    if (fcntl(ends[0], F_GETOWN_EX, &owner)) return fail("get reaped owner");
    if (fcntl(ends[0], F_GETOWN) != 0 || owner.type != F_OWNER_PID || owner.pid != 0) {
        fprintf(stderr, "pipe still reports reaped owner %d (type %d)\n", owner.pid, owner.type);
        return 1;
    }
    return close(ends[0]) || close(ends[1]) ? fail("close owner test pipe") : 0;
}

int main(void) {
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGIO);
    sigaddset(&signals, SIGUSR1);
    int ends[2], gate[2];
    if (sigprocmask(SIG_BLOCK, &signals, NULL) || pipe(ends) || pipe(gate)) return fail("set up pipes");
    int duplicate = dup(ends[0]);
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", ends[0]);
    int reopened = open(path, O_RDONLY);
    if (duplicate < 0 || reopened < 0) return fail("dup or reopen pipe");

    pid_t parent = getpid(), child = fork();
    if (child < 0) return fail("fork writer");
    if (child == 0) {
        char go;
        close(gate[1]);
        if (read(gate[0], &go, 1) != 1 || fcntl(duplicate, F_GETOWN) != parent ||
            !(fcntl(duplicate, F_GETFL) & O_ASYNC) || close(duplicate) || close(ends[0]) || close(reopened))
            _exit(1);
        _exit(write(ends[1], "a", 1) != 1);
    }
    close(gate[0]);
    if (fcntl(ends[0], F_SETOWN, parent) || fcntl(ends[0], F_SETSIG, SIGIO) ||
        fcntl(ends[0], F_SETFL, O_ASYNC) || fcntl(duplicate, F_SETFL, O_ASYNC))
        return fail("register reader through two aliases");
    if (fcntl(reopened, F_GETOWN) != 0 || (fcntl(reopened, F_GETFL) & O_ASYNC)) {
        fprintf(stderr, "reopen inherited the source's async registration\n");
        return 1;
    }
    // Reuse the registration's descriptor number for the independent open.
    // The duplicate still holds the original description and must report the original number.
    int registered_fd = ends[0];
    if (close(registered_fd) || dup2(reopened, registered_fd) != registered_fd)
        return fail("replace registered fd");
    if (fcntl(registered_fd, F_GETOWN) != 0 || (fcntl(registered_fd, F_GETFL) & O_ASYNC)) {
        fprintf(stderr, "reused fd number inherited the source's async registration\n");
        return 1;
    }
    if (write(gate[1], "g", 1) != 1 || close(gate[1])) return fail("release writer");
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("writer did not observe or use the shared description");
    if (check_signal(&signals, SIGIO, registered_fd, POLL_IN, POLLIN | POLLRDNORM)) return 1;
    if (read_byte(reopened, 'a')) return 1;

    int alias = dup(duplicate);
    if (alias < 0) return fail("make second alias");
    if (check_rearm(&signals, duplicate, alias, ends[1], parent)) return 1;
    if (fcntl(duplicate, F_SETFL, 0) || (fcntl(alias, F_GETFL) & O_ASYNC) ||
        fcntl(ends[1], F_SETOWN, parent) || fcntl(ends[1], F_SETSIG, SIGUSR1) || fcntl(ends[1], F_SETFL, O_ASYNC))
        return fail("move registration to the writer");
    if (read_byte(reopened, 'd')) return 1;
    if (check_signal(&signals, SIGUSR1, ends[1], POLL_OUT, POLLOUT | POLLWRNORM | POLLWRBAND)) return 1;
    if (check_reaped_recipient()) return 1;
    puts("pipe async signals followed the shared descriptions");
    return 0;
}
