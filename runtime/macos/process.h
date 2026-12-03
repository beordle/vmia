#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    WORKER_ELF_FD = 3, WORKER_BROKER_FD = 4, WORKER_LIFETIME_FD = 5, WORKER_AOT_FD = 6,
    WORKER_TRACE = 1, WORKER_SYSCALL_STATS = 2, WORKER_FIXED_AOT = 4, WORKER_AOT_EXPORT = 8,
    WORKER_NATIVE_REBASE = 16, WORKER_NO_WRITE_WATCH = 32,
    WORKER_HOT_TRACES = 64, WORKER_FIXED_NATIVE = 128,
};

#define WORKER_ELF_MOUNT_ENV "ELFRUN_ELF_MOUNT"
#define WORKER_AOT_FD_ENV "ELFRUN_AOT_PACK_FD"
#define WORKER_AOT_EXPORT_ENV "ELFRUN_AOT_EXPORT"
#define WORKER_NATIVE_REBASE_ENV "ELFRUN_NATIVE_REBASE"
#define WORKER_HOT_TRACES_ENV "ELFRUN_HOT_TRACES"
#define WORKER_FIXED_NATIVE_ENV "ELFRUN_FIXED_NATIVE"

int worker_spawn(pid_t *pid, const char *worker, char *const argv[], int elf, int elf_mount, int broker, int lifetime,
                 int aot_pack, const int streams[3], unsigned options);
unsigned worker_options(void);
int worker_open_aot_pack(void);
int worker_exit_status(int status);

#endif
