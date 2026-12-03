#ifndef ELF_RUNTIME_CORE_SYS_FILE_H
#define ELF_RUNTIME_CORE_SYS_FILE_H

// The file system calls of a process whose files are on the mount table (refactor/03-files.md,
// 3b and 3c): every operation by path or on an open file, answered from KernelFiles, the file
// systems mounted in it and the KernelFileOps of its open files.
//
// A host sets GuestHost.kernel_files to have core/linux.c route these calls here instead of to
// GuestHost.operation. Arguments are as core/linux.c normalizes them (guest.h, GuestOperation).

#include "fs.h"
#include "guest.h"

// Whether `op` is one kernel_files_operation answers.
int kernel_files_handles(GuestOperation op);

int64_t kernel_files_operation(KernelFiles *files, const GuestMemory *memory, GuestOperation op,
                               const uint64_t args[6]);

// read, write, readv and writev of an open file: guest memory `vectors` (already checked) through
// a staging buffer. The process locks are dropped while the file waits (KernelFiles.block).
int64_t kernel_files_transfer(KernelFiles *files, const GuestMemory *memory, GuestFdResource resource,
                              const GuestIOVec *vectors, size_t count, int writing);

// chdir to `path`, a host string: for setting a process's first working directory.
int kernel_files_chdir(KernelFiles *files, const char *path);

// Opens guest path `path` (a host string) for the host itself, with open flags `kflags`: the open
// file, with a reference, in *file. Returns 0 or a negative errno.
int kernel_files_open(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file);

// The whole contents of the regular file at guest path `path`, which the guest may execute, for
// loading programs and their interpreters. *data is malloc'ed; with `file`, *file is the open file
// it was read from, with a reference (for /proc/self/exe). Returns 0 or a negative errno.
int kernel_files_load(KernelFiles *files, const char *path, unsigned char **data, size_t *size,
                      GuestFileDescription **file);
// The same of an open file: a program a host was handed open rather than by path.
int kernel_file_load(GuestFileDescription *file, unsigned char **data, size_t *size);

#endif
