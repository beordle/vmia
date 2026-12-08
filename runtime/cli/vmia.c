#define _DARWIN_C_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cli.h"

extern char **environ;

void die(const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "vmia: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

int path_is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

int path_is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

int path_exists_or_symlink(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

int mkdir_p(const char *dir) {
    char tmp[PATH_MAX];
    if (strlen(dir) >= sizeof(tmp)) return -1;
    strcpy(tmp, dir);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
    return 0;
}

int run_wait(char *const argv[], int quiet) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (quiet) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                close(dn);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 125;
}

static volatile sig_atomic_t worker_group;

static void relay_worker_signal(int signo) {
    int saved_errno = errno;
    if (worker_group > 1) kill(-worker_group, signo);
    errno = saved_errno;
}

int run_wait_scoped(char *const argv[]) {
    static const int relayed[] = {SIGHUP, SIGINT, SIGTERM};
    sigset_t signals, old_mask;
    sigemptyset(&signals);
    for (size_t i = 0; i < sizeof(relayed) / sizeof(*relayed); ++i) sigaddset(&signals, relayed[i]);
    if (sigprocmask(SIG_BLOCK, &signals, &old_mask)) return 125;

    pid_t child;
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (!error) {
        error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK);
        if (!error) error = posix_spawnattr_setsigmask(&attributes, &old_mask);
        if (!error) error = posix_spawnp(&child, argv[0], NULL, &attributes, argv, environ);
        posix_spawnattr_destroy(&attributes);
    }
    if (error) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        fprintf(stderr, "vmia: cannot start %s: %s\n", argv[0], strerror(error));
        return error == ENOENT ? 127 : 125;
    }

    struct sigaction action = {.sa_handler = relay_worker_signal};
    sigemptyset(&action.sa_mask);
    struct sigaction previous[sizeof(relayed) / sizeof(*relayed)];
    worker_group = child;
    for (size_t i = 0; i < sizeof(relayed) / sizeof(*relayed); ++i)
        sigaction(relayed[i], &action, &previous[i]);
    sigprocmask(SIG_SETMASK, &old_mask, NULL);

    // Keep the leader's PID reserved until we've stopped its remaining workers.
    siginfo_t status;
    int waited;
    do {
        waited = waitid(P_PID, child, &status, WEXITED | WNOWAIT);
    } while (waited < 0 && errno == EINTR);

    sigprocmask(SIG_BLOCK, &signals, NULL);
    if (!waited) kill(-child, SIGKILL);
    worker_group = 0;
    for (size_t i = 0; i < sizeof(relayed) / sizeof(*relayed); ++i)
        sigaction(relayed[i], &previous[i], NULL);
    sigprocmask(SIG_SETMASK, &old_mask, NULL);

    int native_status;
    pid_t reaped;
    do {
        reaped = waitpid(child, &native_status, 0);
    } while (reaped < 0 && errno == EINTR);
    if (reaped != child) return 125;
    if (WIFEXITED(native_status)) return WEXITSTATUS(native_status);
    if (WIFSIGNALED(native_status)) return 128 + WTERMSIG(native_status);
    return 125;
}

void append_sh_quoted(char *dst, size_t cap, const char *s) {
    size_t len = strlen(dst);
    if (len + 2 >= cap) return;
    dst[len++] = '\'';
    for (const char *p = s; *p && len + 5 < cap; ++p) {
        if (*p == '\'') {
            memcpy(dst + len, "'\\''", 4);
            len += 4;
        } else {
            dst[len++] = *p;
        }
    }
    if (len + 2 < cap) dst[len++] = '\'';
    dst[len] = '\0';
}

void append_str(char *dst, size_t cap, const char *s) {
    size_t len = strlen(dst);
    snprintf(dst + len, cap - len, "%s", s);
}

static void usage(void) {
    fprintf(stderr,
            "vmia: Docker-style CLI for VMIA Linux ELF containers (zero Python, Alpine rootfs + bash)\n\n"
            "Usage:\n"
            "  vmia images\n"
            "  vmia run [-it] [--rm] [-d] [--user UID[:GID]] [--allow-setuid] [--gdb PORT] [--gui|--xvfb] [--name NAME] [-v HOST:GUEST[:ro|rw]] [-w DIR] [-e K=V] [--platform linux/arm64|linux/amd64] IMAGE [CMD...]\n"
            "  vmia exec [-it] [-w DIR] [-e K=V] CONTAINER CMD [ARG...]\n"
            "  vmia screenshot CONTAINER|XWD_FILE [OUT.png]\n"
            "  vmia display CONTROL\n"
            "  vmia commit CONTAINER NEW_IMAGE\n"
            "  vmia ps [-a]\n"
            "  vmia stop CONTAINER [CONTAINER...]\n"
            "  vmia rm [-f] CONTAINER [CONTAINER...]\n"
            "  vmia pull [--platform linux/arm64|linux/amd64] [NAME]\n"
            "  vmia import [--platform linux/arm64|linux/amd64] SOURCE NAME\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return argc < 2 ? 2 : 0;
    }
    init_paths();
    const char *sub = argv[1];
    if (strcmp(sub, "run") == 0) return cmd_run(argc - 2, argv + 2);
    if (strcmp(sub, "exec") == 0) return cmd_exec(argc - 2, argv + 2);
    if (strcmp(sub, "screenshot") == 0) return cmd_screenshot(argc - 2, argv + 2);
    if (strcmp(sub, "display") == 0) return cmd_display(argc - 2, argv + 2);
    if (strcmp(sub, "commit") == 0) return cmd_commit(argc - 2, argv + 2);
    if (strcmp(sub, "ps") == 0) return cmd_ps(argc - 2, argv + 2);
    if (strcmp(sub, "stop") == 0) return cmd_stop(argc - 2, argv + 2);
    if (strcmp(sub, "rm") == 0) return cmd_rm(argc - 2, argv + 2);
    if (strcmp(sub, "images") == 0) return cmd_images();
    if (strcmp(sub, "import") == 0) return cmd_import(argc - 2, argv + 2);
    if (strcmp(sub, "pull") == 0) return cmd_pull(argc - 2, argv + 2);
    fprintf(stderr, "vmia: unknown subcommand '%s'\n", sub);
    usage();
    return 2;
}
