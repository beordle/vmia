// F_SETSIG chooses the signal, while the notification retains the poll payload.
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int check_event(const char *source, int signal, int code, int fd, long band,
                       int expected_signal, int expected_code, int expected_fd) {
    if (signal == expected_signal && code == expected_code && fd == expected_fd && band == (POLLIN | POLLRDNORM))
        return 0;
    fprintf(stderr, "%s: F_SETSIG %d expected code %d fd %d band %#x; got signal %d code %d fd %d band %#lx\n",
            source, expected_signal, expected_code, expected_fd, POLLIN | POLLRDNORM, signal, code, fd, band);
    return 1;
}

static int check_signal(const int ends[2], int signal, int code) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    int fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0 || fcntl(ends[0], F_SETSIG, signal) != 0) return fail("set notification signal");

    const struct timespec timeout = {.tv_sec = 3};
    siginfo_t info;
    if (write(ends[1], "a", 1) != 1) return fail("write for sigtimedwait");
    int got = sigtimedwait(&set, &info, &timeout);
    if (got < 0) return fail("sigtimedwait");
    int failed = check_event("sigtimedwait", got, info.si_code, info.si_fd, info.si_band, signal, code, ends[0]);
    char byte;
    if (read(ends[0], &byte, 1) != 1 || byte != 'a') return fail("drain first write");

    struct pollfd ready = {.fd = fd, .events = POLLIN};
    struct signalfd_siginfo record;
    if (write(ends[1], "b", 1) != 1 || poll(&ready, 1, 3000) != 1 ||
        read(fd, &record, sizeof(record)) != sizeof(record)) return fail("read pipe notification from signalfd");
    failed |= check_event("signalfd", (int)record.ssi_signo, record.ssi_code, record.ssi_fd, record.ssi_band,
                          signal, code, ends[0]);
    if (read(ends[0], &byte, 1) != 1 || byte != 'b' || close(fd)) return fail("drain second write");
    return failed;
}

int main(void) {
    const int ordinary[] = {SIGUSR1, SIGIO};
    const int specific[] = {SIGCHLD, SIGSYS, SIGTRAP};
    sigset_t mask;
    sigemptyset(&mask);
    for (unsigned i = 0; i < sizeof(ordinary) / sizeof(*ordinary); ++i) sigaddset(&mask, ordinary[i]);
    for (unsigned i = 0; i < sizeof(specific) / sizeof(*specific); ++i) sigaddset(&mask, specific[i]);
    int ends[2];
    if (sigprocmask(SIG_BLOCK, &mask, NULL) || pipe(ends) || fcntl(ends[0], F_SETOWN, getpid()) ||
        fcntl(ends[0], F_SETFL, O_ASYNC)) return fail("register async reader");
    int failed = 0;
    for (unsigned i = 0; i < sizeof(ordinary) / sizeof(*ordinary); ++i)
        failed |= check_signal(ends, ordinary[i], POLL_IN);
    for (unsigned i = 0; i < sizeof(specific) / sizeof(*specific); ++i)
        failed |= check_signal(ends, specific[i], SI_SIGIO);
    if (fcntl(ends[0], F_SETFL, 0) || close(ends[0]) || close(ends[1])) return fail("close test pipe");
    if (!failed) puts("pipe notifications kept their poll payload with POLL_IN and SI_SIGIO");
    return failed;
}
