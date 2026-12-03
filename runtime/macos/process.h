#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free.
    WORKER_ELF_FD = 3, WORKER_BROKER_FD = 4, WORKER_LIFETIME_FD = 5, WORKER_FIRST_FREE_FD = 6,
    WORKER_TRACE = 1, WORKER_SYSCALL_STATS = 2, WORKER_NATIVE_REBASE = 16, WORKER_NO_WRITE_WATCH = 32,
    WORKER_OPTIONS = WORKER_TRACE | WORKER_SYSCALL_STATS | WORKER_NATIVE_REBASE | WORKER_NO_WRITE_WATCH,
};

#define WORKER_NATIVE_REBASE_ENV "ELFRUN_NATIVE_REBASE"

// Starts the worker with descriptors `elf` (the program, -1 when the worker opens it through the
// broker), `broker` and `lifetime`, each of them -1 when it has none, and the standard streams.
int worker_spawn(pid_t *pid, const char *worker, char *const argv[], int elf, int broker, int lifetime,
                 const int streams[3], unsigned options);
unsigned worker_options(void);
int worker_exit_status(int status);

#endif
