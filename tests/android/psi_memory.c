// /proc/pressure/memory as Android's lmkd (libpsi: init_psi_monitor, register_psi_monitor) and
// system_server's LowMemDetector use it, and as Linux has it (kernel/sched/psi.c, 6.6 and later): a
// read gives the "some" and "full" lines; a write of "some|full THRESHOLD_US WINDOW_US" arms a
// trigger on the open file (once: a second write is EBUSY), and EINVAL takes a threshold of 0 or
// above the window, a window above 10 s, a line of another form, and, from a writer without
// CAP_SYS_RESOURCE, a window that is not a multiple of 2 s; epoll takes the file with
// EPOLLPRI; a file without a trigger polls POLLERR|POLLPRI, an armed one does not until its threshold
// is reached (the test's: all of the window stalled, which the host is not expected to see).
// Needs root (for the unprivileged part it gives up root in a child); a root without
// CAP_SYS_RESOURCE (a container's) is checked as unprivileged. Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

static const char *const path = "/proc/pressure/memory";

// A write of `line` (with its NUL, as libpsi writes it) on a new descriptor: 0 or -errno. The
// descriptor stays open in *fd when it is not NULL.
static int arm(const char *line, int *fd) {
    int f = open(path, O_WRONLY | O_CLOEXEC);
    if (f < 0) return -errno;
    int result = write(f, line, strlen(line) + 1) < 0 ? -errno : 0;
    if (fd) *fd = f;
    else close(f);
    return result;
}

int main(void) {
    if (geteuid() != 0) {
        printf("SKIPPED: needs root\n");
        return 0;
    }
    char text[512];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    CHECK(n > 0);
    text[n] = 0;
    double a10, a60, a300;
    unsigned long long total;
    char *full = strstr(text, "\nfull ");
    CHECK(sscanf(text, "some avg10=%lf avg60=%lf avg300=%lf total=%llu", &a10, &a60, &a300, &total) == 4);
    CHECK(full && sscanf(full + 1, "full avg10=%lf avg60=%lf avg300=%lf total=%llu", &a10, &a60, &a300, &total) == 4);

    // A file without a trigger: POLLERR|POLLPRI, as psi_trigger_poll answers it.
    struct pollfd p = {.fd = fd, .events = POLLPRI};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLPRI) && (p.revents & POLLERR));
    close(fd);

    // lmkd's three monitors (Android 10: 70 and 100 ms of some, 70 ms of full, in 1 s), which it
    // has CAP_SYS_RESOURCE for (lmkd.rc); a root without it (a container's) takes 2 s windows.
    int privileged = 0;
    FILE *status_file = fopen("/proc/self/status", "r");
    CHECK(status_file);
    char line[256];
    while (fgets(line, sizeof(line), status_file)) {
        unsigned long long caps;
        if (sscanf(line, "CapEff: %llx", &caps) == 1) privileged = (caps >> 24) & 1; // CAP_SYS_RESOURCE
    }
    fclose(status_file);
    if (!privileged) CHECK(arm("some 70000 1000000", NULL) == -EINVAL);
    const char *window = privileged ? "1000000" : "2000000";
    char lines[3][64];
    snprintf(lines[0], sizeof(lines[0]), "some 70000 %s", window);
    snprintf(lines[1], sizeof(lines[1]), "some 100000 %s", window);
    snprintf(lines[2], sizeof(lines[2]), "full 70000 %s", window);
    int monitors[3];
    for (int i = 0; i < 3; ++i) CHECK(arm(lines[i], &monitors[i]) == 0);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    for (int i = 0; i < 3; ++i) {
        struct epoll_event ev = {.events = EPOLLPRI, .data.u32 = (uint32_t)i};
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, monitors[i], &ev) == 0);
    }
    // Once per open file.
    CHECK(write(monitors[0], "some 80000 2000000", 19) < 0 && errno == EBUSY);
    for (int i = 0; i < 3; ++i) close(monitors[i]);
    close(ep);

    // A trigger that only a whole window of stall reaches does not fire.
    CHECK(arm("full 2000000 2000000", &fd) == 0);
    p = (struct pollfd){.fd = fd, .events = POLLPRI};
    CHECK(poll(&p, 1, 100) == 0);
    close(fd);

    CHECK(arm("some 0 2000000", NULL) == -EINVAL);
    CHECK(arm("some 3000000 2000000", NULL) == -EINVAL);
    CHECK(arm("some 100000 12000000", NULL) == -EINVAL);
    // Below 500 ms: EINVAL before Linux 6.4 for everyone, after it only for want of 2 s steps.
    if (!privileged) CHECK(arm("some 100000 400000", NULL) == -EINVAL);
    CHECK(arm("most 100000 2000000", NULL) == -EINVAL);
    CHECK(arm("some 100000", NULL) == -EINVAL);

    // Without CAP_SYS_RESOURCE (system_server's LowMemDetector): windows of 2 s steps only.
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setgid(1234) == 0 && setuid(1234) == 0);
        int fd2 = open(path, O_WRONLY | O_CLOEXEC);
        if (fd2 < 0 && errno == EACCES) _exit(3); // the host's file is not world-writable
        CHECK(fd2 >= 0);
        close(fd2);
        CHECK(arm("some 100000 1000000", NULL) == -EINVAL);
        CHECK(arm("some 100000 2000000", NULL) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 3);
    printf("PASSED\n");
    return 0;
}
