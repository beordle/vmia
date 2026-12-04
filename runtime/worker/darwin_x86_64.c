#include <errno.h>
#include <fcntl.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi/guest_abi.h"
#include "core/errno_map.h"
#include "core/fd/files.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "host/darwin/guest_services.h"
#include "host/darwin/program_x86_64.h"
#include "host/darwin/shadow_x86_64.h"
#include "host/posix/dir_fs.h"
#include "host/posix/host_file.h"

extern char **environ;

static GuestMemory memory;
static DarwinX86Memory address_space;
static GuestFdTable descriptors;
static KernelFiles files;
static DirFs root;
static KernelProcess process = {.machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .memory = &memory};
static KernelTask task = {.process = &process};

static int64_t operation(KernelTask *current, GuestOperation op, const uint64_t args[6]) {
    switch (op) {
    case GUEST_ARCH_PRCTL: return darwin_x86_arch_prctl(current->process->memory, args[0], args[1]);
    case GUEST_GETPID: return kernel_getpid(current);
    case GUEST_GETPPID: return getppid();
    case GUEST_GETTID: return kernel_gettid(current);
    case GUEST_SET_TID_ADDRESS: return kernel_gettid(current); // one thread owns the address space
    case GUEST_GETRANDOM: return darwin_guest_random(&memory, args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(&memory, op, args, darwin_sample_clock);
    default: return darwin_x86_memory_call(&address_space, &descriptors, op, args);
    }
}

static const GuestHost host = {.files = &descriptors, .kernel_files = &files, .operation = operation};

uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
        .regs = &regs,
    };
    GuestSyscallResult result = linux_x86_64_syscall(&task, &host, &call);
    if (!result.exited) kernel_syscall_exit(&task, call.number, result.value);
    kernel_lock_release(&task);
    if (result.exited) _exit((int)result.value);
    task.regs = NULL;
    guest_abi_x86_64.syscall_return(&regs, result.value);
    x86_shadow_load_context(state, &regs);
    return x86_shadow_continue(state);
}

static const char *run_image(const unsigned char *bytes, size_t size, int mapped_file, int argc, char **argv) {
    X86InsnPolicy policy;
    GuestCpuModel model;
    const char *error = x86_shadow_configure(getenv("ELFRUN_INSN_POLICY"), getenv("ELFRUN_CPU"), &policy, &model);
    if (error) return error;
    memory.page_size = guest_abi_x86_64.page_size;
    if ((size_t)getpagesize() != memory.page_size) return "Darwin x86_64 must provide 4 KiB pages";
    if (darwin_x86_memory_init(&address_space, &memory)) return "cannot reserve the Darwin guest address space";
    GuestAddress entry, stack;
    error = darwin_x86_program_load(&address_space, bytes, size, &model, argc, argv, environ, &entry, &stack);
    if (mapped_file) munmap((void *)bytes, size);
    if (error) return error;

    process.pid = task.tid = getpid();
    guest_fd_table_init(&descriptors);
    kernel_files_init(&files, &descriptors, GUEST_X86_64, NULL);
    const char *root_path = getenv("ELFRUN_ROOT");
    if (root_path && *root_path &&
        (dir_fs_init(&root, root_path, NULL) ||
         !kernel_files_mount(&files, "/", &dir_fs_ops, &root, dir_fs_root(&root),
                             KERNEL_MOUNT_READ_ONLY | KERNEL_MOUNT_NODEV | KERNEL_MOUNT_NOSUID)))
        return "cannot mount the read-only directory specified by ELFRUN_ROOT";
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (copy < 0 && errno == EBADF) continue;
        GuestFdResource resource;
        if (copy < 0 || host_file_open(copy, NULL, NULL, &resource) ||
            guest_fd_install(&descriptors, fd, resource, 0) < 0)
            return "cannot initialize Linux standard streams";
    }
    linux_trace_set_mask(linux_trace_parse_env(getenv("ELFRUN_TRACE")));
    if ((error = darwin_x86_shadow_init(&memory, &policy))) return error;
    return darwin_x86_shadow_enter(entry.value, stack.value);
}

int main(int argc, char **argv) {
    const unsigned char *bytes;
    size_t size;
    int mapped_file = 0;
    if (argc == 1 || !strcmp(argv[1], "embedded")) {
        char *name = argv[0];
        if (argc > 1) {
            --argc;
            ++argv;
            argv[0] = name;
        }
        unsigned long section_size;
        bytes = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__guest_elf", &section_size);
        if (!bytes || !section_size) {
            fputs("elfrun: no embedded ELF. Use elfrun run ELF [ARGS ...]\n", stderr);
            return 2;
        }
        size = section_size;
    } else if (argc >= 3 && !strcmp(argv[1], "run")) {
        argc -= 2;
        argv += 2;
        int fd = open(argv[0], O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        struct stat status;
        int error = fd < 0 || fstat(fd, &status) ? errno : 0;
        if (!error && (!S_ISREG(status.st_mode) || status.st_size <= 0)) error = ENOEXEC;
        if (!error) {
            size = (size_t)status.st_size;
            void *mapping = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (mapping == MAP_FAILED) error = errno;
            else {
                bytes = mapping;
                mapped_file = 1;
            }
        }
        if (fd >= 0) close(fd);
        if (error) {
            fprintf(stderr, "elfrun: %s: %s\n", argv[0], strerror(error));
            return 126;
        }
    } else {
        fputs("usage: elfrun run ELF [ARGS ...] | elfrun embedded [ARGS ...]\n", stderr);
        return 2;
    }
    fprintf(stderr, "elfrun: %s: %s\n", argv[0], run_image(bytes, size, mapped_file, argc, argv));
    return 126;
}
