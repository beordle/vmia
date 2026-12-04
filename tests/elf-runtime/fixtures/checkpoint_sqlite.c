#define _GNU_SOURCE
#include "checkpoint_abi.h"
#include "sqlite3.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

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
    long result = syscall(VMIA_LINUX_CHECKPOINT_SYSCALL);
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
    return sqlite3_create_function(db, "vmia_savepoint", 0, SQLITE_UTF8 | SQLITE_DIRECTONLY,
                                   NULL, savepoint, NULL, NULL);
}

void vmia_sqlite_init(void) {
    if (sqlite3_initialize() != SQLITE_OK || sqlite3_auto_extension((void (*)(void))install_savepoint) != SQLITE_OK)
        exit(125);
}
