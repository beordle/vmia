#ifndef ELF_RUNTIME_CORE_TASK_SHARED_FILE_H
#define ELF_RUNTIME_CORE_TASK_SHARED_FILE_H

// The route of a file whose open file description the instance shares by its status flags and
// identity (core/fd/shared_status.h) to another process (SCM_RIGHTS, core/net/unix_socket.c; exec,
// core/task/exec_record.c): what it is there, and how that process makes it again.

#include "core/fd/files.h"
#include "core/fd/shared_status.h"
#include "core/task/task.h"

// A shared file as it travels (SCM_RIGHTS, exec): its maker, its mount for KERNEL_REMADE_BY_MOUNT
// (kernel_files_mount_key), its description, and what it is where the description does not say
// (KernelFileOps.share).
typedef struct {
    uint32_t maker;
    uint32_t mount;
    KernelObjectId id;
    uint64_t identity;
} KernelSharedFile;

// The shared file that `resource` is, its description made with `create`. 1 with *out; 0 when it
// is no such file, or not shared and `create` is 0; or a negative errno.
int kernel_shared_file_of(const KernelFiles *files, const GuestFdResource *resource, int create,
                          KernelSharedFile *out);
// This process's file of `file`, whose description it holds already.
int kernel_shared_file_adopt(const KernelFiles *files, KernelProcess *process,
                             const KernelSharedFile *file, GuestFdResource *out);

#endif
