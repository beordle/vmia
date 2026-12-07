// The macOS worker: one guest process in the App Sandbox. Every guest instruction runs through the
// shadow engine (engine/shadow/aarch64.c, hosted by fixed_native.c, with the translator in
// arch/aarch64/); the kernel layer is darwin_guest.c over core/.
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/checkpoint_memory.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../abi/guest_abi.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "../core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { ELF_FD = WORKER_ELF_FD, BROKER_FD = WORKER_BROKER_FD };

static DarwinGuestThread main_thread;
static pthread_mutex_t process_lock;

static struct {
    GuestMemory memory;
    int broker; // the launcher's channel (process.h), -1 without a root directory
    int trace;
    int diagnostic_fd;
} execution;

static int report(const char *what) {
    fprintf(stderr, "elfrun: %s\n", what);
    return 125;
}

// Checks a program core/ prepared (core/task/program.h). Returns NULL, or what keeps it from running.
static const char *check_program(const KernelProgram *program) {
    if (program->darwin_macho && darwin_checkpoint_memory_active()) return "Mach-O checkpoint is unsupported";
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

// execve's DarwinGuestExec (darwin_guest.h): the running engine restarts itself on the new program,
// which starts once the system call returns.
static int replace_program(KernelProgram *program, const DarwinSpawnRequest *set_exec) {
    const char *error = check_program(program);
    if (error) {
        if (execution.trace) dprintf(execution.diagnostic_fd, "elfrun exec %s: %s\n", program->exec.path, error);
        return -LINUX_ENOEXEC;
    }
    if (set_exec) {
        int result = kernel_darwin_spawn_apply(kernel_current, kernel_current->syscall_host, set_exec);
        if (result) return result;
    }
    fixed_native_reset(&execution.memory);
    if (kernel_cred_current()->user_namespace) kernel_process_exec(kernel_current, &program->exec);
    darwin_guest_on_exec();
    GuestAddress sp = {0}, entry = {0};
    error = fixed_native_install(&execution.memory, program, &sp, &entry);
    if (error) _exit(report(error));
    fixed_native_set_pending_exec(sp, entry);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return report("worker requires a guest program");
    pthread_mutexattr_t lock_attributes;
    if (pthread_mutexattr_init(&lock_attributes)) return report("cannot initialize guest process lock attributes");
    int lock_error = pthread_mutexattr_setpolicy_np(&lock_attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    if (!lock_error) lock_error = pthread_mutex_init(&process_lock, &lock_attributes);
    pthread_mutexattr_destroy(&lock_attributes);
    if (lock_error) return report("cannot initialize fair guest process lock");
    const char *page_error = guest_abi_check_host_page(&guest_abi_aarch64, (size_t)getpagesize());
    if (page_error) return report(page_error);
    execution.memory.page_size = guest_abi_aarch64.page_size;
    execution.broker = fcntl(BROKER_FD, F_GETFD) < 0 ? -1 : BROKER_FD;
    int checkpoint = fcntl(WORKER_CHECKPOINT_FD, F_GETFD) < 0 ? -1 : WORKER_CHECKPOINT_FD;
    int restoring = checkpoint >= 0 && argc == 2 && !strcmp(argv[1], "--restore");
    if (checkpoint >= 0 && darwin_checkpoint_memory_init()) return report("cannot reserve guest checkpoint memory");
    // The instance's identity (refactor/15-credentials.md), which its process table keeps.
    if (kernel_identity_setup(getenv("ELFRUN_USER"), getenv("ELFRUN_ALLOW_SETUID")))
        return report("ELFRUN_USER is not UID or UID:GID");
    const char *trace_env = getenv("ELFRUN_TRACE");
    execution.trace = trace_env != NULL && !strcmp(trace_env, "1");
    execution.diagnostic_fd = STDERR_FILENO;
    if (execution.trace || getenv("ELFRUN_SYSCALL_STATS")) {
        // Guest dup2 and close may replace standard error after a fork.
        int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (fd >= 0) execution.diagnostic_fd = fd;
    }
    // The process's first thread, before any other runs; fixed_native_run carries it on.
    main_thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&main_thread, pthread_self());
    darwin_guest_thread_enter(&main_thread);
    int in_instance = execution.broker >= 0 && fcntl(WORKER_LIFETIME_FD, F_GETFD) >= 0;
    pthread_mutex_lock(&process_lock);
    if (darwin_guest_init(&execution.memory, execution.broker, in_instance, replace_program, &process_lock,
                          restoring, execution.trace ? execution.diagnostic_fd : -1))
        return report("cannot initialize guest descriptors");
    int boot_darwin = getenv("ELFRUN_DARWIN_INIT") != NULL;
    if (in_instance && !restoring) {
        KernelProcess *process = darwin_guest_process();
        KernelProcessTable *table = kernel_cred_table(process);
        if (!table || (boot_darwin ? kernel_ptable_darwin_start_init(table, process->pid)
                                  : kernel_ptable_darwin_join_init(table, process->pid)))
            return report("cannot enter the Darwin boot PID namespace");
    }
    if (restoring) {
        pthread_mutex_unlock(&process_lock);
        return fixed_native_restore(&execution.memory, &process_lock, execution.diagnostic_fd, execution.trace, checkpoint);
    }
    const char *host_term = getenv("TERM");
    char term_env[128] = "TERM=xterm-256color";
    if (host_term && *host_term && strlen(host_term) < sizeof(term_env) - 6)
        snprintf(term_env, sizeof(term_env), "TERM=%s", host_term);
    char *environment[] = {
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root",
        "PWD=/",
        term_env,
    };
    size_t envc = execution.broker < 0 || boot_darwin ? 0 : sizeof(environment) / sizeof(environment[0]);
    // With a root directory the program is a path in it; without one, the launcher hands it open.
    KernelProgram program;
    int failure = darwin_guest_first_program(execution.broker < 0 ? ELF_FD : -1, (size_t)argc - 1, argv + 1, envc,
                                             environment, &program);
    char message[256];
    const char *error = message;
    if (failure)
        snprintf(message, sizeof(message), "cannot run %s: %s", argv[1], strerror(rootfs_host_error(failure)));
    else
        error = check_program(&program);
    GuestAddress sp, entry;
    if (!error) {
        darwin_guest_show_program(&program);
        error = fixed_native_install(&execution.memory, &program, &sp, &entry);
        if (!error && execution.trace && boot_darwin && program.darwin_macho)
            dprintf(execution.diagnostic_fd, "elfrun Darwin init pid=%lld path=%s\n",
                    (long long)kernel_getpid(&main_thread.task), program.exec.path);
    }
    if (!failure) kernel_program_release(&program);
    pthread_mutex_unlock(&process_lock);
    if (error) return report(error);
    return fixed_native_run(&execution.memory, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace, checkpoint);
}
