#define _GNU_SOURCE
#include "checkpoint_abi.h"
#include "sqlite3.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef VMIA_SQLITE_SESSION
static long session_savepoint(void) {
    static const char ready[] = "VMIA_SQLITE_READY\n";
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) ||
        write(STDOUT_FILENO, ready, sizeof(ready) - 1) != sizeof(ready) - 1)
        return -1;
    // The host freezes the CLI with its database still open. Only the new
    // worker receives the release byte and proceeds to the real SQL input.
    for (;;) {
        char release;
        ssize_t count = read(STDIN_FILENO, &release, 1);
        if (count == 1)
            return release == 'G' ? fcntl(STDIN_FILENO, F_SETFL, flags) : -1;
        if (!count || (errno != EAGAIN && errno != EINTR)) return -1;
        for (volatile unsigned i = 0; i < 10000; ++i) {}
    }
}

static void exit_after_benchmark(sqlite3_context *context, int argc, sqlite3_value **argv) {
    (void)context;
    (void)argc;
    (void)argv;
    // Freeing the whole in-memory database would fault in allocator state
    // after the query and warm the server for the next restore.
    _exit(fflush(stdout) ? 125 : 0);
}
#endif

static void savepoint(sqlite3_context *context, int argc, sqlite3_value **argv) {
    (void)argc;
    (void)argv;
    // Restore the shell's handlers when the cooperative checkpoint returns.
    // The local checkpoint accepts default dispositions at the save point.
    static const int signals[] = {SIGINT, SIGTERM, SIGHUP};
    enum { SIGNAL_COUNT = sizeof(signals) / sizeof(*signals) };
    struct KernelSigaction { uint64_t handler, flags, restorer, mask; };
    const struct KernelSigaction default_action = {0};
    struct KernelSigaction shell_actions[SIGNAL_COUNT];
    for (int i = 0; i < SIGNAL_COUNT; ++i) {
        if (syscall(SYS_rt_sigaction, signals[i], &default_action, &shell_actions[i], sizeof(uint64_t))) {
            perror("clear SQLite CLI signal disposition");
            _exit(125);
        }
    }
#ifdef VMIA_SQLITE_SESSION
    long result = session_savepoint();
#else
    long result = syscall(VMIA_LINUX_CHECKPOINT_SYSCALL);
#endif
    for (int i = 0; i < SIGNAL_COUNT; ++i) {
        if (syscall(SYS_rt_sigaction, signals[i], &shell_actions[i], NULL, sizeof(uint64_t))) {
            perror("restore SQLite CLI signal disposition");
            _exit(125);
        }
    }
    if (result) {
        sqlite3_result_error(context, "VMIA checkpoint did not resume", -1);
        return;
    }
    sqlite3_result_int(context, 0);
}

static int install_savepoint(sqlite3 *db, char **error, const sqlite3_api_routines *api) {
    (void)error;
    (void)api;
    int result = sqlite3_create_function(db, "vmia_savepoint", 0, SQLITE_UTF8 | SQLITE_DIRECTONLY,
                                         NULL, savepoint, NULL, NULL);
#ifdef VMIA_SQLITE_SESSION
    if (result == SQLITE_OK)
        result = sqlite3_create_function(db, "vmia_benchmark_exit", 0, SQLITE_UTF8 | SQLITE_DIRECTONLY,
                                         NULL, exit_after_benchmark, NULL, NULL);
#endif
    return result;
}

void vmia_sqlite_init(void) {
    if (sqlite3_initialize() != SQLITE_OK || sqlite3_auto_extension((void (*)(void))install_savepoint) != SQLITE_OK)
        exit(125);
}
