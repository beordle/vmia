// The macOS worker: one guest process in the App Sandbox, or, with guest windows (ELFRUN_WINDOW),
// that one and the guest processes its forks and vfork children's execve make, all in this host
// process (refactor/22-single-process.md, section 15). Every guest instruction runs through the
// shadow engine (engine/shadow/aarch64.c, hosted by fixed_native.c, with the translator in
// arch/aarch64/); the kernel layer is darwin_guest.c over core/.
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../host/darwin/window_memory.h"
#include "../abi/guest_abi.h"
#include "core/task/cred.h"
#include "core/task/inprocess.h"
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

// A guest window's (ELFRUN_WINDOW): a linear one's size and a chunked one's arena, in GiB, and the
// size of a chunked one's chunks (2^ELFRUN_WINDOW_SHIFT bytes), as the Linux x86-64 worker's.
enum { WINDOW_GIB = 64, WINDOW_SHIFT = 30 };

// Where the process's memory is (host/darwin/window_memory.h). ELFRUN_WINDOW, an experiment
// (refactor/22-single-process.md, sections 13 and 14), off by default: in a guest window
// (arch/window.h), as a host process that holds several guest processes keeps each. "linear": one of
// ELFRUN_WINDOW_SIZE GiB (one of 4 GiB holds every access the guest makes: AARCH64_WINDOW_LINEAR_4G);
// "1" or "chunked": a chunked one, the guest's whole address space, with an arena of
// ELFRUN_WINDOW_ARENA GiB. Without one, a process that can be checkpointed is in the checkpoint
// reservation, any other in the host's own memory. A window is checkpointed as the reservation is: a
// snapshot records guest addresses, and restores in either where its mappings fit. NULL, or why the
// memory is not.
static const char *start_memory(DarwinGuestSpace *space, int checkpoint) {
    size_t page = guest_abi_aarch64.page_size;
    const char *window = getenv("ELFRUN_WINDOW");
    if (!window || !*window || !strcmp(window, "0")) {
        if (checkpoint < 0) darwin_space_init(space, page);
        else if (darwin_space_init_reserved(space, page)) return "cannot reserve guest checkpoint memory";
        return NULL;
    }
    const char *size = getenv("ELFRUN_WINDOW_SIZE"), *arena = getenv("ELFRUN_WINDOW_ARENA");
    const char *shift = getenv("ELFRUN_WINDOW_SHIFT");
    int error;
    if (!strcmp(window, "linear"))
        error = darwin_space_init_linear(space, page, (size ? strtoull(size, NULL, 10) : WINDOW_GIB) << 30);
    else if (!strcmp(window, "1") || !strcmp(window, "chunked"))
        error = darwin_space_init_chunked(space, page, shift ? (unsigned)atoi(shift) : WINDOW_SHIFT,
                                           (arena ? strtoull(arena, NULL, 10) : WINDOW_GIB) << 30);
    else
        return "ELFRUN_WINDOW is not linear, chunked or 1";
    if (error) return "cannot reserve the guest window";
    return NULL;
}

// Checks a program core/ prepared (core/task/program.h). Returns NULL, or what keeps it from running.
static const char *check_program(const KernelProgram *program) {
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

// execve's (DarwinGuestEngine.exec): the running engine restarts itself on the new program, which
// starts once the system call returns, in the calling process's address space.
static int replace_program(KernelProgram *program) {
    const char *error = check_program(program);
    if (error) {
        if (execution.trace) dprintf(execution.diagnostic_fd, "elfrun exec %s: %s\n", program->exec.path, error);
        return -LINUX_ENOEXEC;
    }
    DarwinGuestSpace *space = fixed_native_space(kernel_current->process);
    fixed_native_reset(space);
    darwin_guest_on_exec(&program->exec);
    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    error = fixed_native_install(space, &program->image, &program_file, &program->interpreter,
                                 program->interpreter_contents.data ? &interpreter_file : NULL, program->exec.path,
                                 program->exec.argc,
                                 program->exec.argv, program->exec.envc, program->exec.envp, &sp, &entry);
    if (error) _exit(report(error));
    fixed_native_set_pending_exec(sp, entry);
    return 0;
}

static void fork_child(void) { fixed_native_fork_child(1); }

// The AArch64 engine (fixed_native.c), as the process sees it (darwin_guest.h).
static const DarwinGuestEngine engine = {
    .machine = GUEST_AARCH64, .abi = &guest_abi_aarch64, .check = check_program, .exec = replace_program,
    .forked = fork_child,
};

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With a guest window, a fork makes the child in this host process, in a window of its own, and a
// vfork child's execve starts its program in a new one: core does it (core/task/inprocess.h), with
// what this worker gives it, each the engine's (fixed_native.h) over darwin_guest.c's process and
// window_memory.h's space. The first process, the root, ends the host process when it ends, as
// without windows; any other ends alone. ELFRUN_WINDOW_FORK=host keeps the host's fork, for a
// comparison; a checkpointed or restored process forks none in either way.

static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    return fixed_native_process_new(creator, out);
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    return fixed_native_mm(process);
}

static void space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    (void)context;
    fixed_native_space_forked(child, parent);
}

static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    return fixed_native_thread_fork(parent, child, request);
}

// KernelInprocessOps.load: `program`, the KernelProgram execve prepared (darwin_guest.c), is the
// child's from now on.
static int load_program(void *context, KernelInprocessChild *child, void *program) {
    (void)context;
    return fixed_native_load(child, program);
}

static int64_t thread_start(void *context, KernelInprocessChild *child, int at_program) {
    (void)context;
    return fixed_native_thread_start(child, at_program);
}

static void process_release(void *context, KernelInprocessChild *child) {
    (void)context;
    fixed_native_process_release(child);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program, .thread_start = thread_start, .process_release = process_release,
};

// Whether forks stay in this host process: with a guest window, unless ELFRUN_WINDOW_FORK=host, and
// not for a process that can be checkpointed (it forks none) or is restored.
static int inprocess_wanted(const DarwinGuestSpace *space, int checkpoint) {
    const char *fork_kind = getenv("ELFRUN_WINDOW_FORK");
    return darwin_space_window(space) && checkpoint < 0 && !(fork_kind && !strcmp(fork_kind, "host"));
}

// The host process runs the root and, from now on, the guest processes it makes (with the process
// lock held, before the root's first program runs).
static void start_inprocess(void) {
    kernel_inprocess_init(&execution.inprocess, darwin_guest_process(), &inprocess_ops, NULL, getpid());
    darwin_guest_set_inprocess(&execution.inprocess);
    fixed_native_set_inprocess(&execution.inprocess);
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
    const char *memory_error = start_memory(&execution.space, checkpoint);
    if (memory_error) return report(memory_error);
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
    pthread_mutex_lock(&process_lock);
    if (darwin_guest_init(&execution.space.memory, &execution.space, execution.broker, &engine, &process_lock,
                          restoring))
        return report("cannot initialize guest descriptors");
    if (!restoring && inprocess_wanted(&execution.space, checkpoint)) start_inprocess();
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
    size_t envc = sizeof(environment) / sizeof(environment[0]);
    KernelProgram program;
    int failure = darwin_guest_first_program((size_t)argc - 1, argv + 1, envc, environment, &program);
    char message[256];
    const char *error = message;
    if (failure)
        snprintf(message, sizeof(message), "cannot run %s: %s", argv[1], strerror(rootfs_host_error(failure)));
    else
        error = check_program(&program);
    GuestAddress sp, entry;
    if (!error) {
        darwin_guest_show_program(&program);
        KernelImageFile program_file = kernel_program_image(&program);
        KernelImageFile interpreter_file = kernel_program_interpreter_image(&program);
        error = fixed_native_install(&execution.space, &program.image, &program_file, &program.interpreter,
                                     program.interpreter_contents.data ? &interpreter_file : NULL, program.exec.path,
                                     program.exec.argc, program.exec.argv,
                                     program.exec.envc, program.exec.envp, &sp, &entry);
    }
    if (!failure) kernel_program_release(&program);
    pthread_mutex_unlock(&process_lock);
    if (error) return report(error);
    return fixed_native_run(&execution.space, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace, checkpoint);
}
