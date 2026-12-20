#ifndef ELF_RUNTIME_CORE_FD_SHARED_STATUS_H
#define ELF_RUNTIME_CORE_FD_SHARED_STATUS_H

// The open file description of a file that is nothing but what it is and its status flags (and,
// for one that has it, its position): a device of /dev (core/fs/devfs.c), a signalfd
// (core/task/signalfd.c), /proc/PID/mem (core/fs/proc_mem.c).
//
// fork, SCM_RIGHTS and exec give another process the description itself, which Linux keeps as
// one: a change of its flags (F_SETFL O_NONBLOCK) is seen through every descriptor of it, and a
// signalfd's mask (signalfd4 on it) too. Such a file has no other state, so once a second process
// holds the description the instance shares only those, in a KernelDescriptionStatus
// (core/instance/object.h) whose identity says what the file is, and each process that holds the
// description makes the file again from them (KernelFileOps.share; KernelFsOps.adopt_description
// for a file of a file system, which knows what its identity means). Until then the flags and the
// identity are the process's own: a process that keeps its files to itself pays nothing. The
// file's object stays the process's (KSCOPE_PROCESS, core/scope.h: fork copies it); its
// description is the instance's.

#include "core/fd/fd_table.h"
#include "core/instance/object.h"

#include <stdint.h>

struct Instance;

typedef struct {
    unsigned flags;     // until shared
    uint64_t identity;  // until shared
    uint64_t position;  // until shared
    KernelObjects *objects;
    KernelObjectId id;  // once shared, the description
    KernelDescriptionStatus *status;
    GuestDescriptionFiles *wrappers; // the process's wrappers of shared descriptions, once shared
    GuestFileDescription *wrapper;   // this file's, once made (KernelFileOps.description_created)
} KernelSharedStatus;

void kernel_shared_status_init(KernelSharedStatus *status, unsigned flags, uint64_t identity);

unsigned kernel_shared_status_flags(const KernelSharedStatus *status);
// The bits of `mask` become those of `flags` (F_SETFL changes O_NONBLOCK, say, and not the access mode).
void kernel_shared_status_set_flags(KernelSharedStatus *status, unsigned mask, unsigned flags);
uint64_t kernel_shared_status_identity(const KernelSharedStatus *status);
void kernel_shared_status_set_identity(KernelSharedStatus *status, uint64_t identity);
// The description's position, for a file that has one (KernelDescriptionStatus.position).
uint64_t kernel_shared_status_position(const KernelSharedStatus *status);
void kernel_shared_status_set_position(KernelSharedStatus *status, uint64_t position);

// KernelFileOps.share: the description, made with `create` when it is not shared yet. 1 with *id,
// 0 when it is not shared and `create` is 0 (or the process has no instance to share it in), or a
// negative errno (-ENFILE: the instance's table of objects is full).
int kernel_shared_status_share(KernelSharedStatus *status, struct Instance *instance, int create, KernelObjectId *id);
// A file of shared description `id`, which this process holds already: the description's flags and
// identity from now on. 0, or -ESTALE when `id` is not such a description.
int kernel_shared_status_adopt(KernelSharedStatus *status, struct Instance *instance, KernelObjectId id);

// For the file's KernelFileOps.description_created, fork_prepare and close.
void kernel_shared_status_created(KernelSharedStatus *status, GuestFileDescription *wrapper);
// fork: shares the description first (in `instance`), then process `child` holds it too.
int kernel_shared_status_fork_prepare(KernelSharedStatus *status, struct Instance *instance, int32_t child, int undo);
// The process's hold of the description goes with the file (its last descriptor closed).
void kernel_shared_status_close(KernelSharedStatus *status);

// ---- The file, in another process --------------------------------------------------------------
//
// What makes such a file again where its description arrives (KernelFileOps.remade_by; the route
// is core/task/shared_file.h): the file system that opened it, by its mount
// (KernelFsOps.adopt_description, which knows what the identity means there), or signalfd, whose
// file reads the signals of the process that has it.
enum {
    KERNEL_REMADE_BY_IMAGE = 5, // immutable root pack record, underneath any private upper
    KERNEL_REMADE_BY_MOUNT = 1,
    KERNEL_REMADE_BY_SIGNALFD = 2,
    KERNEL_REMADE_BY_NETLINK = 3, // core/net/netlink.c: the instance's socket record
    KERNEL_REMADE_BY_PTY = 4,     // core/tty/pty.c: the instance's pseudo-terminal end
    KERNEL_REMADE_BY_MQUEUE = 6,  // core/ipc/mqueue.c: the instance's message queue description
};

#endif
