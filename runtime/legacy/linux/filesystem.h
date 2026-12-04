#ifndef VMIA_LINUX_FILESYSTEM_H
#define VMIA_LINUX_FILESYSTEM_H

#include "../bundle/tar.h"
#include "../core/vfs.h"
#include "state.h"

typedef struct {
    GuestFdTable table;
    KernelVfs vfs;
    LinuxState state;
    const VmTar *tar;
    char cwd[KERNEL_VFS_PATH_MAX];
} LinuxFiles;

extern LinuxFiles vmia_linux_files;

int linux_files_init(const VmTar *tar, GuestMachine machine,
                      const GuestMemory *memory, int (*random_bytes)(void *, size_t),
                      int64_t (*pid)(void), int64_t (*ppid)(void));
int linux_path(LinuxFiles *fs, uint64_t dir, uint64_t address, char *out, int *dir_required);
int64_t linux_file_operation(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]);
int linux_files_adopt(int fd, int close_on_exec);
int linux_native_fd(const GuestFdResource *file);
int linux_files_install_native(int slot, int host, unsigned flags, const char *path);
const VmTarEntry *linux_tar_file(const GuestFdResource *file);
int64_t linux_file_rw(GuestFdResource file, GuestAddress start, size_t size, int writing);
int64_t linux_files_pipe(LinuxFiles *fs, uint64_t address, uint64_t flags);
int64_t linux_files_memfd(LinuxFiles *fs, uint64_t address, uint64_t flags);

#endif
