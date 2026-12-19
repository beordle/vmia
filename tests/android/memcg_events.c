// The memory controller's event interface of cgroup v1, as Android's lmkd uses it when the kernel
// has no PSI: memory.pressure_level (no read: EINVAL, mode 0444), memory.oom_control, and
// cgroup.event_control (mode 0200, no "memory." prefix), to which "<eventfd> <control fd> <args>"
// registers the eventfd for the control file's event, checked as Linux's memcg_write_event_control:
// EBADF for a descriptor that is not open, EINVAL for an event descriptor that is no eventfd, for a
// control file of another cgroup or one that has no events, and for arguments its event does not
// take. A registration made here does not fire while nothing presses on memory. lmkd starts once
// these exist ("Using vmpressure for memory pressure detection"). Needs root (mount). With "strict"
// the memory hierarchy must mount; without it a host that refuses it SKIPS. Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

static char base[64], group[96];

static int open_in(const char *dir, const char *name, int flags) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return open(path, flags | O_CLOEXEC);
}

static int control(const char *dir, const char *text) {
    int fd = open_in(dir, "cgroup.event_control", O_WRONLY);
    CHECK(fd >= 0);
    ssize_t n = write(fd, text, strlen(text));
    int error = n < 0 ? -errno : 0;
    CHECK(n < 0 || (size_t)n == strlen(text));
    close(fd);
    return error;
}

static int registers(const char *dir, int event, int fd, const char *arguments) {
    char text[128];
    snprintf(text, sizeof(text), "%d %d %s", event, fd, arguments);
    return control(dir, text);
}

int main(int argc, char **argv) {
    int strict = argc > 1 && !strcmp(argv[1], "strict");
    if (geteuid() != 0) {
        printf("SKIPPED: needs root\n");
        return 0;
    }
    snprintf(base, sizeof(base), "/tmp/vmia-memcg-%d", (int)getpid());
    CHECK(mkdir(base, 0755) == 0);
    if (mount("none", base, "cgroup", 0, "memory")) {
        int error = errno;
        rmdir(base);
        if (strict || (error != EPERM && error != EBUSY && error != ENODEV)) {
            fprintf(stderr, "mount: %s\n", strerror(error));
            return 1;
        }
        printf("SKIPPED: the host refused the memory hierarchy (%s)\n", strerror(error));
        return 0;
    }
    snprintf(group, sizeof(group), "%s/vmiatest", base);
    CHECK(mkdir(group, 0755) == 0);

    struct stat st;
    char path[256];
    snprintf(path, sizeof(path), "%s/cgroup.event_control", group);
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0200);
    snprintf(path, sizeof(path), "%s/memory.pressure_level", group);
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0444);

    // lmkd's init_mp_common: open memory.pressure_level, an eventfd, register "<efd> <mpfd> low".
    int pressure = open_in(group, "memory.pressure_level", O_RDONLY);
    CHECK(pressure >= 0);
    char buffer[128];
    errno = 0;
    CHECK(read(pressure, buffer, sizeof(buffer)) == -1 && errno == EINVAL);
    int no_write = open_in(group, "memory.pressure_level", O_WRONLY); // root passes its mode
    CHECK(no_write >= 0 && write(no_write, "low", 3) == -1 && errno == EINVAL);
    close(no_write);
    int event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(event >= 0);
    CHECK(registers(group, event, pressure, "low") == 0);
    CHECK(registers(group, event, pressure, "medium") == 0);
    CHECK(registers(group, event, pressure, "critical") == 0);
    CHECK(registers(group, event, pressure, "bogus") == -EINVAL);

    int oom = open_in(group, "memory.oom_control", O_RDONLY);
    CHECK(oom >= 0);
    ssize_t n = read(oom, buffer, sizeof(buffer) - 1);
    CHECK(n > 0);
    buffer[n] = 0;
    CHECK(!strncmp(buffer, "oom_kill_disable 0\nunder_oom 0\n", 31));
    CHECK(registers(group, event, oom, "") == 0);
    int oom_write = open_in(group, "memory.oom_control", O_WRONLY);
    CHECK(oom_write >= 0 && write(oom_write, "1", 1) == 1 && write(oom_write, "2", 1) == -1 && errno == EINVAL);
    close(oom_write);
    n = pread(oom, buffer, sizeof(buffer) - 1, 0);
    CHECK(n > 0);
    buffer[n] = 0;
    CHECK(!strncmp(buffer, "oom_kill_disable 1\n", 19));

    int usage = open_in(group, "memory.usage_in_bytes", O_RDONLY);
    CHECK(usage >= 0);
    CHECK(registers(group, event, usage, "64M") == 0);
    CHECK(registers(group, event, usage, "lots") == -EINVAL);

    // What is not a registration.
    CHECK(control(group, "1") == -EINVAL);
    CHECK(registers(group, 1000, pressure, "low") == -EBADF);
    CHECK(registers(group, event, 1000, "low") == -EBADF);
    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    CHECK(registers(group, pipe_fds[0], pressure, "low") == -EINVAL); // not an eventfd
    int swappiness = open_in(group, "memory.swappiness", O_RDONLY);
    CHECK(swappiness >= 0);
    CHECK(registers(group, event, swappiness, "") == -EINVAL); // no events
    int other = open_in(base, "memory.pressure_level", O_RDONLY);
    CHECK(other >= 0);
    CHECK(registers(group, event, other, "low") == -EINVAL); // another cgroup's
    CHECK(registers(base, event, other, "low") == 0);         // the root's, at the root

    // Nothing presses on memory: the eventfd stays quiet.
    struct pollfd watch = {.fd = event, .events = POLLIN};
    CHECK(poll(&watch, 1, 50) == 0);

    close(pressure), close(oom), close(usage), close(swappiness), close(other), close(event);
    close(pipe_fds[0]), close(pipe_fds[1]);
    CHECK(rmdir(group) == 0);
    CHECK(umount(base) == 0 && rmdir(base) == 0);
    printf("PASSED\n");
    return 0;
}
