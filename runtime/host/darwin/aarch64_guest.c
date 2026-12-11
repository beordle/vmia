// The AArch64 guest processes of a Darwin worker (aarch64_guest.h).

#include "aarch64_guest.h"
#include "host_abilities.h"
#include "rootfs.h"
#include "../../abi/guest_abi.h"
#include "host/posix/errno_map.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static struct {
    int diagnostic_fd;
    int trace;
} diagnostics = {.diagnostic_fd = STDERR_FILENO};

void aarch64_guest_set_diagnostics(int diagnostic_fd, int trace) {
    diagnostics.diagnostic_fd = diagnostic_fd;
    diagnostics.trace = trace;
}

// Checks a program core/ prepared (core/task/program.h). Returns NULL, or what keeps it from running.
static const char *check_program(const KernelProgram *program) {
    const char *error = NULL;
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        error = "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    if (error && diagnostics.trace)
        dprintf(diagnostics.diagnostic_fd, "vmia exec %s: %s\n", program->exec.path, error);
    return error;
}

// execve's DarwinGuestEngine.replace: the running engine restarts itself on the new program, which
// starts once the system call returns, in the calling process's address space.
static int replace_program(KernelProgram *program) {
    DarwinGuestSpace *space = fixed_native_space(kernel_current->process);
    fixed_native_reset(space);
    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(space, kernel_current->process, &program->image, &program_file,
                                             &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    if (error) {
        // The old program is gone: the process cannot go on (core ends it with SIGSEGV).
        dprintf(diagnostics.diagnostic_fd, "vmia: %s\n", error);
        return -LINUX_ENOMEM;
    }
    fixed_native_set_pending_exec(sp, entry);
    return 0;
}

static void fork_child(void) { fixed_native_fork_child(1); }

const DarwinGuestEngine aarch64_guest_engine = {
    .machine = GUEST_AARCH64, .abi = &guest_abi_aarch64, .check = check_program, .replace = replace_program,
    .forked = fork_child,
};

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// A fork makes the child in this host process, in a window of its own, and a vfork child's execve
// starts its program in a new one: core does it (core/task/inprocess.h), with what this gives it,
// each the engine's (fixed_native.h) over darwin_guest.c's process and window_memory.h's space. The
// first process, the root, ends the instance when it ends (darwin_host_end); any other ends alone.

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

void aarch64_guest_start_inprocess(KernelInprocess *inprocess) {
    kernel_inprocess_init(inprocess, darwin_guest_process(), &inprocess_ops, NULL, getpid());
    darwin_guest_set_inprocess(inprocess);
    fixed_native_set_inprocess(inprocess);
}

const char *aarch64_guest_first_program(DarwinGuestSpace *space, size_t argc, char *const argv[], size_t envc,
                                        char *const envp[], GuestAddress *sp, GuestAddress *entry, char *message,
                                        size_t capacity) {
    KernelProgram program;
    int failure = darwin_guest_first_program(argc, argv, envc, envp, &program);
    if (failure) {
        snprintf(message, capacity, "cannot run %s: %s", argv[0], strerror(rootfs_host_error(failure)));
        return message;
    }
    const char *error = check_program(&program);
    if (!error) {
        darwin_guest_show_program(&program);
        KernelImageFile program_file = kernel_program_image(&program);
        KernelImageFile interpreter_file = kernel_program_interpreter_image(&program);
        error = fixed_native_install(space, darwin_guest_process(), &program.image, &program_file,
                                     &program.interpreter,
                                     program.interpreter_contents.data ? &interpreter_file : NULL, program.exec.path,
                                     program.exec.argc, program.exec.argv, program.exec.envc, program.exec.envp, sp,
                                     entry);
    }
    kernel_program_release(&program);
    return error;
}
