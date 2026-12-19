/* RLIMIT_NOFILE as Linux keeps it: fork and execve keep a process's limits, whichever way the
   child is started (fork then execve, vfork then execve, posix_spawn, which musl and glibc make
   with clone(CLONE_VM | CLONE_VFORK)), and prlimit on another process changes the limit that
   process's own descriptors are given under. Each child opens descriptors until EMFILE: the last
   it got must be the soft limit less one, whatever the instance started with, a soft limit lower
   than that and one higher alike. Python's subprocess (vfork), posix_spawn and Rust's Command start
   their children so; Wine's server and a service's manager raise a soft limit so.

   Usage: nofile_inherit. Self-checking; the native kernel is its oracle. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { LOW = 64, HIGH = 4096 };

// The child's part: its limit must be `soft`, and it gets descriptors up to soft - 1, then EMFILE.
static int child(const char *how, unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    int last = -1, error = 0;
    for (;;) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) {
            error = errno;
            break;
        }
        last = fd;
        if (fd > (int)soft + 16) break; // past the limit: no need to go on
    }
    if (limit.rlim_cur != soft || last != (int)soft - 1 || error != EMFILE) {
        printf("%s: RLIMIT_NOFILE %lu (wanted %lu), the last descriptor %d, then %s\n", how,
               (unsigned long)limit.rlim_cur, soft, last, error ? strerror(error) : "none");
        return 1;
    }
    return 0;
}

static int wait_for(const char *how, unsigned long soft, pid_t pid) {
    int status;
    if (pid < 0) return printf("%s %lu: cannot start the child: %s\n", how, soft, strerror(errno)), 1;
    if (waitpid(pid, &status, 0) != pid) return perror("waitpid"), 1;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("%s %lu: the child failed (status %#x)\n", how, soft, status);
        return 1;
    }
    return 0;
}

// Sets the soft limit to `soft` and starts this program `how`, as a child that checks it.
static int start(const char *self, const char *how, unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    limit.rlim_cur = soft;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    char number[32];
    snprintf(number, sizeof(number), "%lu", soft);
    char *args[] = {(char *)self, "child", (char *)how, number, NULL};
    pid_t pid;
    if (!strcmp(how, "fork")) {
        if (!(pid = fork())) {
            execv(self, args);
            _exit(127);
        }
    } else if (!strcmp(how, "vfork")) {
        if (!(pid = vfork())) {
            execv(self, args);
            _exit(127);
        }
    } else {
        int error = posix_spawn(&pid, self, NULL, NULL, args, environ);
        if (error) errno = error, pid = -1;
    }
    return wait_for(how, soft, pid);
}

// prlimit on a fork child that waits: the child's soft limit becomes `soft`.
static int other(unsigned long soft) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    limit.rlim_cur = soft == LOW ? HIGH : LOW; // the parent's own, which the child starts with
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    int go[2];
    if (pipe2(go, O_CLOEXEC)) return perror("pipe"), 1;
    pid_t pid = fork();
    if (!pid) {
        char byte;
        close(go[1]);
        if (read(go[0], &byte, 1) != 1) _exit(2);
        close(go[0]);
        _exit(child("prlimit", soft));
    }
    close(go[0]);
    struct rlimit wanted = {soft, limit.rlim_max};
    if (pid > 0 && prlimit(pid, RLIMIT_NOFILE, &wanted, NULL)) perror("prlimit");
    struct rlimit seen;
    if (pid > 0 && !prlimit(pid, RLIMIT_NOFILE, NULL, &seen) && seen.rlim_cur != soft)
        printf("prlimit %lu: the child's limit reads %lu\n", soft, (unsigned long)seen.rlim_cur);
    if (write(go[1], "g", 1) != 1) perror("write");
    close(go[1]);
    return wait_for("prlimit", soft, pid);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0); // nothing buffered for a fork child to write again
    if (argc == 4 && !strcmp(argv[1], "child")) return child(argv[2], strtoul(argv[3], NULL, 10));
    // No descriptor of the parent's but the standard ones goes to a child.
    for (int fd = 3; fd < 1024; ++fd) close(fd);
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < HIGH) {
        printf("nofile_inherit skipped: the hard limit %lu is below %d\n", (unsigned long)limit.rlim_max, HIGH);
        return 0;
    }
    int failed = 0;
    const char *ways[] = {"fork", "vfork", "spawn"};
    const unsigned long limits[] = {LOW, HIGH};
    for (size_t l = 0; l < 2; ++l) {
        for (size_t w = 0; w < 3; ++w) failed |= start(argv[0], ways[w], limits[l]);
        failed |= other(limits[l]);
    }
    if (failed) return 1;
    puts("nofile_inherit ok");
    return 0;
}
