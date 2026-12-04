#ifndef ELF_RUNTIME_CORE_SYS_MOUNT_H
#define ELF_RUNTIME_CORE_SYS_MOUNT_H

// mount(2) and umount2(2) in the instance's mount namespace (core/fs/mount_space.h;
// refactor/12-fuse.md, section 7). The file system types are the registry's
// (kernel_fs_type_named); the instance is the calling process's (kernel_current).
//
// Who may mount. Root may mount any type. Another user may mount "fuse" when user_id= is its own
// uid, as fusermount3 lets it: the runtime has no setuid helper, so the kernel applies
// fusermount3's policy itself (nosuid and nodev are forced). umount2 of a FUSE mount is allowed
// to root and to the user who mounted it (fusermount3 -u). Start-up mounts (the worker's) cannot
// be unmounted: EBUSY.
//
// Both return what the system call returns.

#include "core/fd/files.h"
#include "core/guest.h"

int64_t kernel_sys_mount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]);
int64_t kernel_sys_umount(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]);

#endif
