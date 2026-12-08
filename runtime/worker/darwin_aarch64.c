// The macOS worker: one guest process in the App Sandbox, or, with guest windows (--debug window),
// that one and the guest processes its forks and vfork children's execve make, all in this host
// process
// (refactor/22-single-process.md, section 15). Every guest instruction runs through the
// shadow engine (engine/shadow/aarch64.c, hosted by fixed_native.c, with the translator in
// arch/aarch64/); the kernel layer is darwin_guest.c over core/. What it shares with the iOS worker
// is host/darwin/aarch64_guest.h; what is its own is that a supervisor started it (process.h) with
// the specification its launcher made of the RunSpec (worker_start.h).
#include "../host/darwin/aarch64_guest.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../host/darwin/switches.h"
#include "../host/darwin/worker_start.h"
#include "../host/darwin/window_memory.h"
#include "../abi/guest_abi.h"
#include "../engine/shadow/gdb_rsp.h"
#include "core/instance/window_setting.h"
#include "core/util/debug_options.h"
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
    fprintf(stderr, "vmia: %s\n", what);
    return 125;
}

// The switches this worker takes (core/util/debug_options.h): the guest window's, the debugger's
// and its engine host's. Its launcher lists the same (host/darwin/launch.c).
static const DebugOptionInfo *const debug_tables[] = {window_debug_options, gdb_rsp_debug_options,
                                                      fixed_native_debug_options, NULL};

// Where the process's memory is (host/darwin/window_memory.h). A guest window, an experiment
// (refactor/22-single-process.md, sections 13 and 14), off by default: the process's memory in one
// (arch/window.h), as a host process that holds several guest processes keeps each; a linear one of
// 4 GiB holds every access the guest makes (AARCH64_WINDOW_LINEAR_4G). Without one, a process that
// can be snapshotted is in the checkpoint reservation, any other in the host's own memory. A window
// is snapshotted as the reservation is: a snapshot records guest addresses, and restores in either
// where its mappings fit. NULL, or why the memory is not.
static const char *start_memory(DarwinGuestSpace *space, const WindowSetting *window, int snapshots) {
    size_t page = guest_abi_aarch64.page_size;
    int error;
    switch (window->kind) {
    case WINDOW_SETTING_LINEAR: error = darwin_space_init_linear(space, page, window->bytes); break;
    case WINDOW_SETTING_CHUNKED: error = darwin_space_init_chunked(space, page, window->shift, window->bytes); break;
    default:
        if (!snapshots) darwin_space_init(space, page);
        else if (darwin_space_init_reserved(space, page)) return "cannot reserve guest checkpoint memory";
        return NULL;
    }
    return error ? "cannot reserve the guest window" : NULL;
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With a guest window, a fork makes the child in this host process (aarch64_guest_start_inprocess).
// window-fork=host keeps the host's fork, for a comparison; so does a process that can be
// snapshotted or was restored, whose children are processes of their own (a snapshot holds one
// process, the one its control channel reaches).

// Whether forks stay in this host process: with a guest window, unless window-fork=host, and not
// for a process that can be snapshotted.
static int inprocess_wanted(const DarwinGuestSpace *space, const WindowSetting *window, int snapshots) {
    return darwin_space_window(space) && !snapshots && !window->fork_host;
}

int main(void) {
    static WorkerSpec spec;
    const char *refused = darwin_worker_start(&spec, debug_tables);
    if (refused) return report(refused);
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
    // A process of a named instance answers its commands (process.h, WORKER_CONTROL_FD); one that
    // can be snapshotted, or was restored, keeps to what a snapshot records.
    int control = fcntl(WORKER_CONTROL_FD, F_GETFD) < 0 ? -1 : WORKER_CONTROL_FD;
    int restoring = spec.restore;
    if (restoring && fcntl(WORKER_RESTORE_FD, F_GETFD) < 0) return report("a restore without its snapshot");
    int snapshots = control >= 0 || restoring;
    if (snapshots) darwin_guest_set_checkpointable();
    WindowSetting window;
    const char *memory_error = window_setting_from_debug(&window);
    if (!memory_error) memory_error = start_memory(&execution.space, &window, snapshots);
    if (memory_error) return report(memory_error);
    execution.trace = debug_option("shadow-trace") != NULL;
    execution.diagnostic_fd = STDERR_FILENO;
    if (execution.trace || debug_option("shadow-stats")) {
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
    darwin_worker_forget_egress(&spec);
    if (!restoring && inprocess_wanted(&execution.space, &window, snapshots))
        aarch64_guest_start_inprocess(&execution.inprocess);
    if (restoring) {
        pthread_mutex_unlock(&process_lock);
        return fixed_native_restore(&execution.space, &process_lock, execution.diagnostic_fd, execution.trace, WORKER_RESTORE_FD,
                                    control);
    }
    GuestAddress sp, entry;
    char message[256];
    const char *error = aarch64_guest_first_program(&execution.space, spec.argv.count, (char *const *)spec.argv.items,
                                                    spec.env.count, (char *const *)spec.env.items,
                                                    &sp, &entry, message, sizeof(message));
    pthread_mutex_unlock(&process_lock);
    if (error) return report(error);
    return fixed_native_run(&execution.space, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace, control);
}
