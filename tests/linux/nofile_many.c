/* Many descriptors, as Linux gives them: RLIMIT_NOFILE starts as the caller's (a process inherits
   its parent's limits), its soft limit may be raised to the hard one, and the table then holds
   that many, the numbers above any fixed size included. Wine's server raises its soft limit so,
   and holds a descriptor for every section the Windows programs it serves have made: thousands
   while Chromium (Electron) loads a page.

   Usage: nofile_many [SOFT HARD]: when given, the limits the caller had, which the process must
   start with. Self-checking; the native kernel is its oracle. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MANY = 20000 };

static int failed;

#define CHECK(condition, ...)                                                                      \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf(__VA_ARGS__);                                                                   \
            printf(" (errno %d %s)\n", errno, strerror(errno));                                    \
            failed = 1;                                                                            \
        }                                                                                          \
    } while (0)

// The entries of a /proc/PID/fd directory.
static int count_fd_entries(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return -1;
    int count = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (entry->d_name[0] != '.') ++count;
    closedir(dir);
    return count;
}

static int count_proc_fds(void) { return count_fd_entries("/proc/self/fd") - 1; } // the directory's own

int main(int argc, char **argv) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    if (argc == 3) {
        // The shell's "unlimited" is RLIM_INFINITY; the worker's table stops at Linux's nr_open
        // default, 1 << 20, so a larger limit of the caller's is that there.
        unsigned long long soft = strcmp(argv[1], "unlimited") ? strtoull(argv[1], NULL, 10) : RLIM_INFINITY;
        unsigned long long hard = strcmp(argv[2], "unlimited") ? strtoull(argv[2], NULL, 10) : RLIM_INFINITY;
        const unsigned long long nr_open = 1u << 20;
        CHECK((limit.rlim_cur == soft || (soft > nr_open && limit.rlim_cur == nr_open)) &&
                  (limit.rlim_max == hard || (hard > nr_open && limit.rlim_max == nr_open)),
              "RLIMIT_NOFILE %llu/%llu, the caller's %llu/%llu", (unsigned long long)limit.rlim_cur,
              (unsigned long long)limit.rlim_max, soft, hard);
    }
    if (limit.rlim_max < 8192 + 256) {
        printf("nofile_many skipped: RLIMIT_NOFILE's hard limit is %llu\n", (unsigned long long)limit.rlim_max);
        return failed;
    }
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit to the hard limit"), 1;
    int many = limit.rlim_max - 64 < MANY ? (int)limit.rlim_max - 64 : MANY;

    // Close any high descriptors inherited from the test runner so dup() fills contiguously.
    (void)syscall(SYS_close_range, 3, ~0u, 0);
    // The table fills from the lowest number up, far past any fixed size.
    int base = open("/dev/null", O_RDONLY);
    int last = base;
    for (int i = 0; i < many && !failed; ++i) {
        int fd = dup(base);
        CHECK(fd == last + 1, "dup %d of %d: %d after %d", i, many, fd, last);
        if (fd >= 0) last = fd;
    }
    int opened = count_proc_fds();
    CHECK(opened >= many, "/proc/self/fd lists %d descriptors, %d are open", opened, many);
    // The highest number the limit allows, and nothing above it.
    int top = (int)(limit.rlim_max > (1u << 20) ? (1u << 20) : limit.rlim_max) - 1;
    CHECK(dup2(base, top) == top, "dup2 to %d", top);
    errno = 0;
    CHECK(dup2(base, top + 1) < 0 && errno == EBADF, "dup2 past the limit to %d", top + 1);
    CHECK(fcntl(top, F_GETFD) == 0, "fcntl(F_GETFD) of %d", top);
    errno = 0;
    CHECK(fcntl(base, F_DUPFD, top) < 0 && errno == EMFILE, "F_DUPFD at %d with it taken", top);
    // A fork child has every one of them, and its /proc/PID/fd lists them all to another process.
    int gate[2];
    CHECK(!pipe(gate), "pipe");
    pid_t child = fork();
    if (!child) {
        if (fcntl(last, F_GETFD) < 0 || fcntl(top, F_GETFD) < 0) _exit(1);
        struct rlimit own;
        if (getrlimit(RLIMIT_NOFILE, &own) || own.rlim_cur != limit.rlim_cur) _exit(2);
        char go;
        _exit(read(gate[0], &go, 1) == 1 ? 0 : 3);
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)child);
    int listed = count_fd_entries(path);
    CHECK(listed >= many + 4, "%s lists %d descriptors, more than %d are open", path, listed, many + 4);
    CHECK(write(gate[1], "g", 1) == 1, "release the child");
    close(gate[0]);
    close(gate[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "fork child: status %#x", status);
    // A lower soft limit: the next descriptor is EMFILE though the ones above it stay open.
    struct rlimit lower = {(rlim_t)last + 1, limit.rlim_max};
    CHECK(!setrlimit(RLIMIT_NOFILE, &lower), "setrlimit soft %d", last + 1);
    errno = 0;
    CHECK(dup(base) < 0 && errno == EMFILE, "dup at the lowered limit");
    CHECK(fcntl(top, F_GETFD) == 0, "fcntl(F_GETFD) of %d above the lowered limit", top);
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit), "setrlimit back to the hard limit");
    // close_range takes them all away again.
    CHECK(!syscall(SYS_close_range, base + 1, ~0u, 0), "close_range");
    CHECK(fcntl(top, F_GETFD) < 0 && fcntl(last, F_GETFD) < 0, "descriptors left after close_range");
    CHECK(dup(base) == base + 1, "the lowest free descriptor after close_range");
    close(base + 1);
    close(base);

    if (!failed) printf("nofile_many ok\n");
    return failed;
}
