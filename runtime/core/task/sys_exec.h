#ifndef ELF_RUNTIME_CORE_SYS_EXEC_H
#define ELF_RUNTIME_CORE_SYS_EXEC_H

// What execve runs (refactor/04-kernel.md, 4f): the program file read through the mount table,
// with "#!" scripts resolved to their interpreter as Linux does, and the argument and environment
// strings it starts with. The host loads the ELF file and replaces the process image.

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/guest.h"
#include "core/task/cred.h"

typedef struct {
    // The path execve was given, for AT_EXECFN; and the absolute guest path of the ELF file that
    // runs (a script's interpreter), for /proc/self/exe.
    char path[KERNEL_PATH_MAX];
    char program[KERNEL_PATH_MAX];
    // The ELF file's contents, until the host has loaded it (kernel_program_loaded).
    KernelFileBytes contents;
    GuestFileDescription *file; // the ELF file open, with a reference
    size_t argc, envc;
    char **argv, **envp; // NULL-terminated, each string malloc'ed
    uint16_t darwin_release_policy; // active policy slot to release when this image is installed
    int nosuid; // mount of the executed binary has KERNEL_MOUNT_NOSUID
    // The ELF file's capabilities (its security.capability attribute), when it has some that count
    // for the caller (kernel_cred_file_caps).
    int has_caps;
    KernelFileCaps caps;
} KernelExec;

// From host strings: the first program of a process.
int kernel_exec_open(KernelFiles *files, const char *path, size_t argc, char *const argv[], size_t envc,
                     char *const envp[], KernelExec *out);
// The same, with `name` found as execvp(3) finds a program: a name without a slash is looked for
// in each directory of the PATH that `envp` sets (an empty entry is the working directory), or of
// "/bin:/usr/bin" when it sets none. The first program of an instance is named this way
// (refactor/31-cli.md, section 2): `vmia run ... ls` runs /bin/ls.
int kernel_exec_search(KernelFiles *files, const char *name, size_t argc, char *const argv[], size_t envc,
                       char *const envp[], KernelExec *out);
// From an open file, as execveat(fd, "", AT_EMPTY_PATH) runs one: a program a host was handed
// open. Takes the reference to `file` in every case; `path` is what AT_EXECFN and /proc/self/exe
// show.
int kernel_exec_file(KernelFiles *files, GuestFileDescription *file, const char *path, size_t argc,
                     char *const argv[], size_t envc, char *const envp[], KernelExec *out);
// From guest memory: execve(path, argv, envp), whose vectors hold `pointer_bytes`-wide pointers
// (8; IA-32's call 4). Returns 0 or a negative Linux errno.
int kernel_exec_copy(KernelFiles *files, const GuestMemory *memory, uint64_t path, uint64_t argv, uint64_t envp,
                     size_t pointer_bytes, KernelExec *out);
void kernel_exec_release(KernelExec *exec);

// A "#!" line at the start of a file, `head` its first bytes: the interpreter and its optional
// argument, as Linux reads them. Returns 1 for a script, 0 otherwise.
int kernel_exec_shebang(const char *head, size_t size, char interpreter[256], char argument[256], int *has_argument);

#endif
