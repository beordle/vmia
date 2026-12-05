// Losing the last peer generates the appropriate pipe async signal.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static sigset_t signals;

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int expect_event(int fd, int code, long band) {
    const struct timespec timeout = {.tv_sec = 4};
    siginfo_t info;
    int signum = sigtimedwait(&signals, &info, &timeout);
    if (signum < 0) return fail("wait for peer close signal");
    if (signum != SIGIO || info.si_fd != fd || info.si_code != code || info.si_band != band) {
        fprintf(stderr, "siginfo on peer close: signal=%d fd=%d code=%d band=%#lx\n",
                signum, info.si_fd, info.si_code, (long)info.si_band);
        return 1;
    }
    return 0;
}

static int expect_quiet(void) {
    const struct timespec timeout = {.tv_nsec = 50000000};
    siginfo_t info;
    if (sigtimedwait(&signals, &info, &timeout) == -1 && errno == EAGAIN) return 0;
    fputs("unexpected process-directed or premature pipe signal\n", stderr);
    return 1;
}

static int check_last_reader(void) {
    int ends[2];
    if (pipe(ends)) return fail("make pipe");
    int reader = dup(ends[0]);
    if (reader < 0 || fcntl(ends[1], F_SETOWN, getpid()) || fcntl(ends[1], F_SETSIG, SIGIO) ||
        fcntl(ends[1], F_SETFL, O_ASYNC) || close(ends[0])) return fail("register writer and close one reader fd");
    if (expect_quiet()) return 1;
    if (close(reader)) return fail("close last reader");
    if (expect_event(ends[1], POLL_OUT, POLLOUT | POLLWRNORM | POLLWRBAND)) return 1;
    return close(ends[1]) < 0 ? fail("close writer") : 0;
}

struct Reader {
    int pipe_fd, gate;
    int result;
};

static void *target_reader(void *opaque) {
    struct Reader *reader = opaque;
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = (pid_t)syscall(SYS_gettid)};
    if (fcntl(reader->pipe_fd, F_SETOWN_EX, &owner) || fcntl(reader->pipe_fd, F_SETSIG, SIGIO) ||
        fcntl(reader->pipe_fd, F_SETFL, O_ASYNC)) {
        reader->result = fail("register async reader thread");
        close(reader->gate);
        return NULL;
    }
    if (write(reader->gate, "g", 1) != 1 || close(reader->gate)) {
        reader->result = fail("release writer process");
        return NULL;
    }
    reader->result = expect_event(reader->pipe_fd, POLL_IN, POLLIN | POLLRDNORM);
    return NULL;
}

static int check_dead_writer(void) {
    int ends[2], gate[2];
    if (pipe(ends) || pipe(gate)) return fail("make writer and gate pipes");
    pid_t writer = fork();
    if (writer < 0) return fail("fork writer");
    if (writer == 0) {
        char go;
        if (close(ends[0]) || close(gate[1]) || read(gate[0], &go, 1) != 1) _exit(1);
        // The last write end is recovered when the process dies, without a guest close call.
        kill(getpid(), SIGKILL);
        _exit(2);
    }
    if (close(ends[1]) || close(gate[0])) return fail("leave writer as the only peer");
    struct Reader reader = {.pipe_fd = ends[0], .gate = gate[1]};
    pthread_t thread;
    int error = pthread_create(&thread, NULL, target_reader, &reader);
    if (error) { errno = error; return fail("start async reader thread"); }
    int status;
    if (waitpid(writer, &status, 0) != writer) return fail("wait for killed writer");
    error = pthread_join(thread, NULL);
    if (error) { errno = error; return fail("join async reader thread"); }
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL || reader.result || expect_quiet()) return 1;
    char byte;
    if (read(ends[0], &byte, 1) != 0 || close(ends[0])) return fail("read EOF after writer death");
    return 0;
}

int main(void) {
    sigemptyset(&signals);
    sigaddset(&signals, SIGIO);
    int error = pthread_sigmask(SIG_BLOCK, &signals, NULL);
    if (error) { errno = error; return fail("block SIGIO"); }
    if (check_last_reader() || check_dead_writer()) return 1;
    puts("last pipe peers sent async signals on close and process death");
    return 0;
}
