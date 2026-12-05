#include "process.h"
#include "../core/dns.h"
#include "../core/egress.h"
#include "../core/timezone.h"
#include "../perf/darwin/perf.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

unsigned worker_options(void) {
    const char *aot = getenv("ELFRUN_FIXED_AOT");
    const char *pack = getenv("ELFRUN_AOT_PACK");
    const char *rebase = getenv(WORKER_NATIVE_REBASE_ENV);
    const char *watch = getenv("ELFRUN_CODE_WRITE_WATCH");
    const char *traces = getenv(WORKER_HOT_TRACES_ENV);
    const char *fixed_native = getenv(WORKER_FIXED_NATIVE_ENV);
    const char *file_io = getenv(WORKER_TRACE_FILE_IO_ENV);
    return (getenv("ELFRUN_TRACE") ? WORKER_TRACE : 0) |
           (getenv("ELFRUN_SYSCALL_STATS") ? WORKER_SYSCALL_STATS : 0) |
           ((aot && !strcmp(aot, "1")) || (pack && *pack) ? WORKER_FIXED_AOT : 0) |
           (rebase && !strcmp(rebase, "1") ? WORKER_NATIVE_REBASE : 0) |
           (watch && !strcmp(watch, "0") ? WORKER_NO_WRITE_WATCH : 0) |
           (traces && !strcmp(traces, "1") ? WORKER_HOT_TRACES : 0) |
           (fixed_native && !strcmp(fixed_native, "1") ? WORKER_FIXED_NATIVE : 0) |
           (file_io && !strcmp(file_io, "1") ? WORKER_TRACE_FILE_IO : 0);
}

int worker_open_aot_pack(void) {
    const char *path = getenv("ELFRUN_AOT_PACK");
    return path && *path ? open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
}

int worker_perf_channel(void) {
    const char *value = getenv(VMIA_PERF_CHANNEL_ENV);
    if (!value || !*value) return -1;
    char *end;
    long descriptor = strtol(value, &end, 10);
    if (*end || descriptor <= STDERR_FILENO || descriptor > INT_MAX) return -1;
    int type;
    socklen_t length = sizeof(type);
    if (getsockopt((int)descriptor, SOL_SOCKET, SO_TYPE, &type, &length) || type != SOCK_DGRAM)
        return -1;
    return (int)descriptor;
}

int worker_exit_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
}

int worker_spawn(pid_t *pid, const char *worker, char *const argv[], int elf, int elf_mount, int broker, int lifetime,
                 int aot_pack, int perf, int checkpoint, int session, const int streams[3], unsigned options,
                 const char *guest_env) {
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_t actions;
    int error = posix_spawnattr_init(&attributes);
    if (error) return error;
    error = posix_spawn_file_actions_init(&actions);
    if (error) {
        posix_spawnattr_destroy(&attributes);
        return error;
    }
    sigset_t mask, defaults;
    sigemptyset(&mask);
    sigfillset(&defaults);
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
    if (lifetime >= 0) flags |= POSIX_SPAWN_SETPGROUP;
    if (!(error = posix_spawnattr_setsigmask(&attributes, &mask)))
        error = posix_spawnattr_setsigdefault(&attributes, &defaults);
    if (!error && lifetime >= 0) error = posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = posix_spawnattr_setflags(&attributes, flags);
    const int sources[] = {streams[0], streams[1], streams[2], elf, broker, lifetime, aot_pack, perf, checkpoint, session};
    int copies[WORKER_SESSION_FD + 1];
    for (int target = 0; target <= WORKER_SESSION_FD; ++target) copies[target] = -1;
    for (int target = 0; !error && target <= WORKER_SESSION_FD; ++target) {
        if (sources[target] < 0) continue;
        int copy = fcntl(sources[target], F_DUPFD_CLOEXEC, WORKER_SESSION_FD + 1);
        if (copy < 0) error = errno;
        else {
            copies[target] = copy;
            error = posix_spawn_file_actions_adddup2(&actions, copy, target);
        }
    }
    char *environment[22], mount_environment[32], trace_environment[128], perf_environment[32];
    char guest_environment[WORKER_GUEST_ENV_BYTES + sizeof(WORKER_GUEST_ENV "=")];
    char timezone_environment[VMIA_TIMEZONE_SIZE + sizeof(VMIA_TIMEZONE_ENV "=")];
    char dns_environment[sizeof(VMIA_DNS_PORT_ENV "=65535")];
    char proxy_environment[sizeof(VMIA_PROXY_WORKER_ENV "=") + VMIA_PROXY_URL_SIZE];
    size_t envc = 0;
    const char *fakeroot = getenv("ELFRUN_FAKEROOT");
    if (fakeroot && fakeroot[0] == '1' && fakeroot[1] == '\0')
        environment[envc++] = "ELFRUN_FAKEROOT=1";
    if (options & WORKER_TRACE) {
        const char *tv = getenv("ELFRUN_TRACE");
        snprintf(trace_environment, sizeof(trace_environment), "ELFRUN_TRACE=%s", (tv && *tv) ? tv : "1");
        environment[envc++] = trace_environment;
    }
    if (options & WORKER_SYSCALL_STATS) environment[envc++] = "ELFRUN_SYSCALL_STATS=1";
    if (options & WORKER_FIXED_AOT) environment[envc++] = "ELFRUN_FIXED_AOT=1";
    if (options & WORKER_AOT_EXPORT) environment[envc++] = WORKER_AOT_EXPORT_ENV "=1";
    if (options & WORKER_NATIVE_REBASE) environment[envc++] = WORKER_NATIVE_REBASE_ENV "=1";
    if (options & WORKER_NO_WRITE_WATCH) environment[envc++] = "ELFRUN_CODE_WRITE_WATCH=0";
    if (options & WORKER_HOT_TRACES) environment[envc++] = WORKER_HOT_TRACES_ENV "=1";
    if (options & WORKER_FIXED_NATIVE) environment[envc++] = WORKER_FIXED_NATIVE_ENV "=1";
    if (options & WORKER_TRACE_FILE_IO) environment[envc++] = WORKER_TRACE_FILE_IO_ENV "=1";
    if (options & WORKER_CHECKPOINT_SAVE) environment[envc++] = WORKER_CHECKPOINT_MODE_ENV "=save";
    if (options & WORKER_CHECKPOINT_RESTORE) environment[envc++] = WORKER_CHECKPOINT_MODE_ENV "=restore";
    if (options & WORKER_SESSION_SAVE) environment[envc++] = WORKER_CHECKPOINT_MODE_ENV "=session-save";
    if (options & WORKER_SESSION_RESTORE) environment[envc++] = WORKER_CHECKPOINT_MODE_ENV "=session-restore";
    if (options & WORKER_SESSION_EAGER) environment[envc++] = WORKER_SESSION_EAGER_ENV "=1";
    if (options & WORKER_SESSION_PAGER_STATS) environment[envc++] = WORKER_SESSION_PAGER_STATS_ENV "=1";
    if (!error && guest_env && *guest_env) {
        int n = snprintf(guest_environment, sizeof(guest_environment), WORKER_GUEST_ENV "=%s", guest_env);
        if (n < 0 || (size_t)n >= sizeof(guest_environment)) error = E2BIG;
        else environment[envc++] = guest_environment;
    }
    if (aot_pack >= 0) environment[envc++] = WORKER_AOT_FD_ENV "=1";
    if (perf >= 0) {
        snprintf(perf_environment, sizeof(perf_environment), VMIA_PERF_CHANNEL_ENV "=%d", WORKER_PERF_FD);
        environment[envc++] = perf_environment;
    }
    if (elf_mount >= 0) {
        snprintf(mount_environment, sizeof(mount_environment), WORKER_ELF_MOUNT_ENV "=%d", elf_mount);
        environment[envc++] = mount_environment;
    }
    const char *timezone = broker >= 0 ? getenv(VMIA_TIMEZONE_ENV) : NULL;
    if (!error && timezone && *timezone) {
        if (strlen(timezone) >= VMIA_TIMEZONE_SIZE) error = E2BIG;
        else {
            snprintf(timezone_environment, sizeof(timezone_environment), VMIA_TIMEZONE_ENV "=%s", timezone);
            environment[envc++] = timezone_environment;
        }
    }
    if (vmia_dns_port()) {
        snprintf(dns_environment, sizeof(dns_environment), VMIA_DNS_PORT_ENV "=%u", (unsigned)vmia_dns_port());
        environment[envc++] = dns_environment;
    }
    if (vmia_egress_proxy()) {
        snprintf(proxy_environment, sizeof(proxy_environment), VMIA_PROXY_WORKER_ENV "=%s", vmia_egress_proxy());
        environment[envc++] = proxy_environment;
    }
    environment[envc] = NULL;
    if (!error) error = posix_spawn(pid, worker, &actions, &attributes, argv, environment);
    for (int i = 0; i <= WORKER_SESSION_FD; ++i)
        if (copies[i] >= 0) close(copies[i]);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}
