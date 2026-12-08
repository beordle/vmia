// The macOS worker: one guest process in the App Sandbox, or, with guest windows (--debug window,
// which its launcher still hands it as ELFRUN_WINDOW: window_from_environment), that one and the
// guest processes its forks and vfork children's execve make, all in this host process
// (refactor/22-single-process.md, section 15). Every guest instruction runs through the
// shadow engine (engine/shadow/aarch64.c, hosted by fixed_native.c, with the translator in
// arch/aarch64/); the kernel layer is darwin_guest.c over core/. What it shares with the iOS worker
// is host/darwin/aarch64_guest.h; what is its own is that a supervisor started it (process.h), and
// the settings it reads from its environment.
#include "../host/darwin/aarch64_guest.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../host/darwin/window_memory.h"
#include "../abi/guest_abi.h"
#include "core/instance/window_setting.h"
#include "core/task/cred.h"
#include "core/task/inprocess.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static DarwinGuestThread main_thread;
static pthread_mutex_t process_lock;

static struct {
    DarwinGuestSpace space; // the first guest process's address space and its memory (window_memory.h)
    int broker; // the instance's channel (process.h)
    int trace;
    int diagnostic_fd;
    // Guest processes in this host process (start_inprocess).
    KernelInprocess inprocess;
} execution;

static int report(const char *what) {
    fprintf(stderr, "elfrun: %s\n", what);
    return 125;
}

// The guest window (core/instance/window_setting.h), as the launcher's environment names it: the
// one step of the window switch this worker has left (refactor/31-cli.md). The macOS command line
// is not the shared one yet, and its launcher (host/darwin/process.c) passes ELFRUN_WINDOW and its
// ELFRUN_WINDOW_* settings through to this worker; this makes of them the text of --debug window
// and window-fork, which every other worker reads from its switches, and parses it as they do.
// ELFRUN_WINDOW: "linear" (with ELFRUN_WINDOW_SIZE GiB), "chunked" or "1" (with
// ELFRUN_WINDOW_ARENA GiB and chunks of 2^ELFRUN_WINDOW_SHIFT bytes), or a setting as --debug window
// takes it; unset, "" or "0": none. ELFRUN_WINDOW_FORK: host or inprocess. Once this worker takes a
// RunSpec, the switches replace this function. NULL, or what is wrong.
static const char *window_from_environment(WindowSetting *setting) {
    const char *window = getenv("ELFRUN_WINDOW"), *fork = getenv("ELFRUN_WINDOW_FORK");
    const char *size = getenv("ELFRUN_WINDOW_SIZE"), *arena = getenv("ELFRUN_WINDOW_ARENA");
    const char *shift = getenv("ELFRUN_WINDOW_SHIFT");
    char text[96];
    if (!window || !*window || !strcmp(window, "0")) window = NULL;
    else if (!strcmp(window, "linear") && size)
        window = snprintf(text, sizeof(text), "linear:%s", size) < (int)sizeof(text) ? text : "";
    else if (!strcmp(window, "1") || (!strcmp(window, "chunked") && (arena || shift)))
        window = snprintf(text, sizeof(text), "chunked%s%s%s%s", arena || shift ? ":" : "",
                          arena ? arena : shift ? "64" : "", shift ? ":" : "", shift ? shift : "") < (int)sizeof(text)
                     ? text
                     : "";
    return window_setting_parse(window, fork, setting);
}

// Where the process's memory is (host/darwin/window_memory.h). A guest window, an experiment
// (refactor/22-single-process.md, sections 13 and 14), off by default: the process's memory in one
// (arch/window.h), as a host process that holds several guest processes keeps each; a linear one of
// 4 GiB holds every access the guest makes (AARCH64_WINDOW_LINEAR_4G). Without one, a process that
// can be checkpointed is in the checkpoint reservation, any other in the host's own memory. A window
// is checkpointed as the reservation is: a snapshot records guest addresses, and restores in either
// where its mappings fit. NULL, or why the memory is not.
static const char *start_memory(DarwinGuestSpace *space, const WindowSetting *window, int checkpoint) {
    size_t page = guest_abi_aarch64.page_size;
    int error;
    switch (window->kind) {
    case WINDOW_SETTING_LINEAR: error = darwin_space_init_linear(space, page, window->bytes); break;
    case WINDOW_SETTING_CHUNKED: error = darwin_space_init_chunked(space, page, window->shift, window->bytes); break;
    default:
        if (checkpoint < 0) darwin_space_init(space, page);
        else if (darwin_space_init_reserved(space, page)) return "cannot reserve guest checkpoint memory";
        return NULL;
    }
    return error ? "cannot reserve the guest window" : NULL;
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With a guest window, a fork makes the child in this host process (aarch64_guest_start_inprocess).
// window-fork=host keeps the host's fork, for a comparison; a checkpointed or restored process forks
// none in either way.

// Whether forks stay in this host process: with a guest window, unless window-fork=host, and not
// for a process that can be checkpointed (it forks none) or is restored.
static int inprocess_wanted(const DarwinGuestSpace *space, const WindowSetting *window, int checkpoint) {
    return darwin_space_window(space) && checkpoint < 0 && !window->fork_host;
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
    // Every process is one of an instance (host/darwin/instance.c), whose supervisor started it.
    if (fcntl(WORKER_BROKER_FD, F_GETFD) < 0 || fcntl(WORKER_LIFETIME_FD, F_GETFD) < 0)
        return report("worker requires its instance");
    execution.broker = WORKER_BROKER_FD;
    int checkpoint = fcntl(WORKER_CHECKPOINT_FD, F_GETFD) < 0 ? -1 : WORKER_CHECKPOINT_FD;
    int restoring = checkpoint >= 0 && argc == 2 && !strcmp(argv[1], "--restore");
    if (checkpoint >= 0) darwin_guest_set_checkpointable();
    WindowSetting window;
    const char *memory_error = window_from_environment(&window);
    if (!memory_error) memory_error = start_memory(&execution.space, &window, checkpoint);
    if (memory_error) return report(memory_error);
    // The instance's identity (refactor/15-credentials.md), which its process table keeps.
    if (kernel_identity_setup(getenv("ELFRUN_USER"), getenv("ELFRUN_ALLOW_SETUID")))
        return report("ELFRUN_USER is not UID or UID:GID");
    const char *trace_env = getenv("ELFRUN_TRACE");
    execution.trace = trace_env != NULL && !strcmp(trace_env, "1");
    execution.diagnostic_fd = STDERR_FILENO;
    if (execution.trace || getenv("ELFRUN_SYSCALL_STATS") || getenv("ELFRUN_TRACE_PROC") ||
        getenv("ELFRUN_OSLOG_STDERR")) {
        // Guest dup2 and close may replace standard error after a fork.
        int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (fd >= 0) execution.diagnostic_fd = fd;
    }
    // The process's first thread, before any other runs; fixed_native_run carries it on.
    main_thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&main_thread, pthread_self());
    darwin_guest_thread_enter(&main_thread);
    pthread_mutex_lock(&process_lock);
    aarch64_guest_set_diagnostics(execution.diagnostic_fd, execution.trace);
    if (darwin_guest_init(&execution.space.memory, &execution.space, execution.broker, &aarch64_guest_engine,
                          &process_lock, restoring))
        return report("cannot initialize guest descriptors");
    int boot_darwin = getenv("ELFRUN_DARWIN_INIT") != NULL;
    if (!restoring) {
        KernelProcess *process = darwin_guest_process();
        KernelProcessTable *table = kernel_cred_table(process);
        if (!table || (boot_darwin ? kernel_ptable_darwin_start_init(table, process->pid)
                                  : kernel_ptable_darwin_join_init(table, process->pid)))
            return report("cannot enter the Darwin boot PID namespace");
    }
    if (!restoring && inprocess_wanted(&execution.space, &window, checkpoint))
        aarch64_guest_start_inprocess(&execution.inprocess);
    if (restoring) {
        pthread_mutex_unlock(&process_lock);
        return fixed_native_restore(&execution.space, &process_lock, execution.diagnostic_fd, execution.trace, checkpoint);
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
    size_t envc = boot_darwin ? 0 : sizeof(environment) / sizeof(environment[0]);
    GuestAddress sp, entry;
    char message[256];
    const char *error = aarch64_guest_first_program(&execution.space, (size_t)argc - 1, argv + 1, envc, environment,
                                                    &sp, &entry, message, sizeof(message));
    pthread_mutex_unlock(&process_lock);
    if (error) return report(error);
    return fixed_native_run(&execution.space, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace, checkpoint);
}
