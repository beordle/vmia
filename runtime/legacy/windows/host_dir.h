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
typedef struct WindowsHostNamespace WindowsHostNamespace;

typedef struct {
    int active;
    char mount_prefix[512]; // e.g. "/workspace"
    HANDLE root_dir;
    int read_only;
    int guest_links;
    WindowsHostNamespace *names;
} WindowsHostMount;

// Initialize from environment variable ELFRUN_MOUNT (format: "/guest=C:\host\dir[:ro]").
int windows_host_mount_init_env(WindowsHostMount *m);
int windows_host_mount_init(WindowsHostMount *m, const char *prefix, const wchar_t *host_path, int read_only);
void windows_host_mount_close(WindowsHostMount *m);
int windows_host_mount_enable_namespace(WindowsHostMount *m);
int windows_host_mount_contains(const WindowsHostMount *m, const char *path);
// The worker keeps its descriptor lock across a pathname call so all lookups
// use the same snapshot. Writers additionally hold the mount's shared mutex.
int windows_host_namespace_begin(WindowsHostMount *m, int writing);
void windows_host_namespace_end(WindowsHostMount *m, int writing);
// Zero means the translated path was written. One means to use path as-is.
int windows_host_namespace_path(WindowsHostMount *m, const char *path, char *out, int reverse);

// Dispatch hooks (return KERNEL_VFS_PASSTHROUGH if abs_path is outside mount_prefix).
int64_t windows_host_mount_open(WindowsHostMount *m, GuestFdTable *files, const char *abs_path,
                                int dir_req, uint64_t kflags, uint32_t mode);
int64_t windows_host_mount_stat(WindowsHostMount *m, const char *abs_path, KernelStat *out);
int windows_host_mount_create_marker(WindowsHostMount *m, const char *path);
int windows_host_mount_lock_markers(WindowsHostMount *m, HANDLE *lock);
enum { WINDOWS_WHITEOUT_WORDS = 1024 };
int windows_host_mount_marker_index(WindowsHostMount *m, const wchar_t *name, int fresh, volatile LONG **index);
int64_t windows_host_mount_mkdir(WindowsHostMount *m, const char *abs_path);
int64_t windows_host_mount_unlink(WindowsHostMount *m, const char *abs_path, int rmdir_only);
int64_t windows_host_mount_readlink(WindowsHostMount *m, const char *path, char *out, size_t cap);
int64_t windows_host_mount_symlink(WindowsHostMount *m, const char *path, const char *target);
int64_t windows_host_mount_rename(WindowsHostMount *m, const char *old_path, const char *new_path,
                                  KernelRename request);
int64_t windows_host_mount_set_times(WindowsHostMount *m, const char *path, const KernelTimespec times[2]);
HANDLE windows_host_mount_read_file(WindowsHostMount *m, const char *path, int *error);
HANDLE windows_host_file_handle(GuestFdResource resource, unsigned *open_flags);
int windows_host_file_snapshot(GuestFdResource resource, unsigned char **bytes, size_t *size);
int windows_host_file_import(HANDLE handle, unsigned open_flags, int guest_links, GuestFdResource *resource);
int windows_host_file_guest_links(GuestFdResource resource);
int64_t windows_host_file_readlink(GuestFdResource resource, char *out, size_t cap);
HANDLE windows_host_file_shared_flags(GuestFdResource resource);
int windows_host_file_share_flags(GuestFdResource resource, HANDLE *section);
int windows_host_file_attach_flags(GuestFdResource resource, HANDLE section);
int windows_host_file_import_shared(HANDLE handle, HANDLE anchor, unsigned flags, HANDLE section,
                                    GuestFdResource *resource);
int windows_memfd_create(const char *name, uint64_t flags, GuestFdResource *resource);
int64_t windows_memfd_reopen(GuestFdTable *files, GuestFdResource resource, int dir_required, uint64_t flags);
int windows_memfd_describe(GuestFdResource resource, char *out, size_t capacity);
int windows_is_memfd(GuestFdResource resource);
const char *windows_memfd_backing(GuestFdResource resource, HANDLE *anchor);
int windows_memfd_import(HANDLE handle, HANDLE anchor, unsigned flags, const char *name, GuestFdResource *resource);
const char *windows_host_directory_path(GuestFdResource resource);
int windows_host_set_directory_path(GuestFdResource resource, WindowsHostMount *m, const char *path,
                                     const char *logical, int merge_packed);
int windows_host_file_flock(GuestFdResource resource, unsigned flags);
int windows_host_file_sync(GuestFdResource resource);

#endif
