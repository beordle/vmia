#ifndef ELF_RUNTIME_CORE_PROGRAM_H
#define ELF_RUNTIME_CORE_PROGRAM_H

// A program ready to load, for a process's first program and for execve: the ELF file and its
// interpreter (PT_INTERP) read through the mount table and planned (core/task/elf.c). What is left to a
// host is where the planned images go in its address space, and the initial stack
// (guest_initial_stack).
//
// Preparing changes nothing in the process, so execve can fail without harm; a host replaces the
// old program only once the new one is prepared.

#include "core/task/sys_exec.h"
#include "core/fs/builtin.h"
#include "core/task/image.h"
#include "core/util/sha256.h"
#include "abi/darwin/macho.h"

// Digests enrolled by the rootfs verifier for the storage service and its interpreter.
typedef struct {
    uint8_t dirhelper[SHA256_DIGEST_BYTES], dyld[SHA256_DIGEST_BYTES];
    unsigned verified;
} DarwinBootCode;

typedef struct {
    GuestMachine machine; // GUEST_X86_64, GUEST_I386, GUEST_AARCH64 or GUEST_AARCH32 (resolved when prepared with GUEST_ANY)
    int darwin_macho; // Darwin exec adapter supplies the image and initial stack.
    int darwin_storage_folders;
    int darwin_platform_exec;
    uint8_t darwin_signer[SHA256_DIGEST_BYTES];
    int darwin_signer_verified;
    int darwin_identity_verified; // Main executable only. Independent of platform and library validation.
    DarwinExecutable darwin_executable;
    KernelExec exec;  // the program file, argv and envp (sys_exec.h)
    ElfImage image;   // planned from exec.contents
    KernelFileBytes interpreter_contents;
    GuestFileDescription *interpreter_file; // open, with a reference, until loaded
    ElfImage interpreter; // planned when image.interpreter is set
} KernelProgram;

// The files a host loads the program's images from (core/task/image.h, kernel_image_fill).
static inline KernelImageFile kernel_program_image(const KernelProgram *program) {
    return (KernelImageFile){.bytes = &program->exec.contents, .file = program->exec.file};
}
static inline KernelImageFile kernel_program_interpreter_image(const KernelProgram *program) {
    return (KernelImageFile){.bytes = &program->interpreter_contents, .file = program->interpreter_file};
}

// Plans the program in `program->exec`, filled by kernel_exec_open, kernel_exec_file or
// kernel_exec_copy, for `machine`, and reads and plans its interpreter through `files`. Returns 0,
// -LINUX_ENOEXEC for a program that is not a `machine` ELF executable, -LINUX_ELIBBAD for such an
// interpreter, or the errno of reading it. The caller releases `program` either way.
int kernel_program_prepare(KernelFiles *files, GuestMachine machine, KernelProgram *program);
// The machine to prepare `exec` for in `process` (KernelProcess): its own; GUEST_ANY for a worker
// of two (dual_isa); a 32-bit machine (GUEST_I386, GUEST_AARCH32) for its file where the worker runs those
// (KernelProcess.compat).
// kernel_program_prepare with GUEST_ANY takes 64-bit files alone.
struct KernelProcess;
GuestMachine kernel_program_machine(const struct KernelProcess *process, const KernelExec *exec);
struct Instance;
// kernel_program_prepare, or for a Mach-O file, which is always arm64, its own plan.
int kernel_program_prepare_darwin(KernelFiles *files, GuestMachine machine, KernelProgram *program);
// Whether the instance runs programs of `program`'s personality (kernel_ptable_admit): 0, or
// -LINUX_ENOEXEC with `why` said for the user. For every program a worker has prepared, before it
// is installed.
struct KernelProcessTable;
int kernel_program_admit(struct KernelProcessTable *table, const KernelProgram *program, const char **why);
void kernel_darwin_commpage_fill(uint8_t *page, size_t size, uint64_t page_size);
void kernel_program_verify_darwin_signer(KernelProgram *program);
void kernel_program_verify_darwin_signer_cached(KernelProgram *program, struct Instance *instance);
int kernel_program_matches_darwin_code(const KernelProgram *program,
                                      const uint8_t executable[SHA256_DIGEST_BYTES],
                                      const uint8_t interpreter[SHA256_DIGEST_BYTES]);
void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot);
void kernel_program_release(KernelProgram *program);

// The host has loaded `program`: the files' contents go (and the interpreter's file), while what
// /proc shows of it stays (kernel_program_show). A running process holds no copy of its program
// file, and its fork children none either.
void kernel_program_loaded(KernelProgram *program);

// Makes `program` what /proc/self shows: its path, arguments and executable.
void kernel_program_show(KernelBuiltinMounts *vfs, const KernelProgram *program);

#endif
