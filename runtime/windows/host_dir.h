#ifndef ELF_RUNTIME_WINDOWS_HOST_DIR_H
#define ELF_RUNTIME_WINDOWS_HOST_DIR_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../core/fd_table.h"
#include "../core/types.h"
#include "../core/vfs.h"

// Windows HostDirectVfs: handle-relative component-by-component walk using
// NtCreateFile(RootDirectory, FILE_OPEN_REPARSE_POINT) + namecodec.
// Eliminates MAX_PATH limits, prevents symlink escapes, and preserves case-sensitive
// Linux filenames on NTFS/APFS via .vx~/.vc~ encoding.
typedef struct {
    int active;
    char mount_prefix[512]; // e.g. "/workspace"
    HANDLE root_dir;
    int read_only;
} WindowsHostMount;

// Initialize from environment variable ELFRUN_MOUNT (format: "/guest=C:\host\dir[:ro]").
int windows_host_mount_init_env(WindowsHostMount *m);
void windows_host_mount_close(WindowsHostMount *m);

// Dispatch hooks (return KERNEL_VFS_PASSTHROUGH if abs_path is outside mount_prefix).
int64_t windows_host_mount_open(WindowsHostMount *m, GuestFdTable *files, const char *abs_path,
                                int dir_req, uint64_t kflags, uint32_t mode);
int64_t windows_host_mount_stat(WindowsHostMount *m, const char *abs_path, KernelStat *out);
int64_t windows_host_mount_mkdir(WindowsHostMount *m, const char *abs_path);
int64_t windows_host_mount_unlink(WindowsHostMount *m, const char *abs_path, int rmdir_only);

#endif
