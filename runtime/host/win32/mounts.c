#include "mounts.h"
#include "host_file.h"
#include "win_hal.h"
#include "host/win32/errno_map.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

static const char *guest_path(const char *path, char out[WINDOWS_MOUNTS_PATH]) {
    if (!path || kernel_path_normalize("/", path, out, WINDOWS_MOUNTS_PATH, NULL))
        return "invalid guest path for a file system the worker was handed";
    return NULL;
}

const char *windows_mounts_host_directory(WindowsMounts *mounts, void *root, const char *path, int read_only,
                                          int immutable) {
    if (mounts->host_count == WINDOWS_WORKER_MOUNTS) return "too many host directories for one instance";
    WindowsHostMount *host = &mounts->host[mounts->host_count];
    const char *failure = guest_path(path, host->path);
    if (failure) return failure;
    for (size_t index = 0; index < mounts->host_count; ++index)
        if (!strcmp(mounts->host[index].path, host->path)) return "two host directories at one guest path";
    host->root = root;
    host->read_only = read_only || immutable;
    host->immutable = immutable;
    ++mounts->host_count;
    return NULL;
}

const char *windows_mounts_from_options(WindowsMounts *mounts, const WindowsWorkerOptions *options) {
    mounts->rootfs = options->rootfs != INVALID_HANDLE_VALUE ? options->rootfs : NULL;
    mounts->rootfs_upper = mounts->rootfs && options->rootfs_upper != INVALID_HANDLE_VALUE ? options->rootfs_upper : NULL;
    mounts->rootfs_writable = mounts->rootfs && (options->rootfs_writable || mounts->rootfs_upper);
    const char *failure = NULL;
    for (size_t index = 0; !failure && index < options->mount_count; ++index) {
        const WindowsWorkerMount *mount = &options->mounts[index];
        failure = windows_mounts_host_directory(mounts, mount->root, mount->guest_path, mount->read_only,
                                                mount->immutable);
    }
    return failure;
}

// The host directory mounted at "/", which is the root file system itself, in place of the pack;
// NULL when there is none.
static WindowsHostMount *host_root(WindowsMounts *mounts) {
    for (size_t index = 0; index < mounts->host_count; ++index)
        if (!strcmp(mounts->host[index].path, "/")) return &mounts->host[index];
    return NULL;
}

// A host directory; an immutable one through an index of it (core/fs/indexfs.h).
static KernelMount *mount_host(WindowsMounts *mounts, WindowsHostMount *host, KernelFiles *files) {
    if (windows_dir_fs_adopt(&host->fs, host->root, mounts->block)) return NULL;
    kernel_hostfs_init(&host->hostfs, &windows_dir_fs_hostfs, &host->fs, windows_dir_fs_root(&host->fs), NULL,
                       mounts->block);
    KernelFsLayer layer = {kernel_hostfs_ops(&host->hostfs), &host->hostfs, windows_dir_fs_root(&host->fs)};
    if (host->immutable) {
        if (kernel_indexfs_init_layer(&host->index, layer)) return NULL;
        layer = (KernelFsLayer){kernel_indexfs_ops_of(&host->index), &host->index, kernel_indexfs_root(&host->index)};
    }
    return kernel_files_mount(files, host->path, layer.ops, layer.fs, layer.root,
                              host->read_only ? KERNEL_MOUNT_READ_ONLY : 0);
}

static KernelMount *mount_root(WindowsMounts *mounts, KernelFiles *files) {
    if (host_root(mounts)) return mount_host(mounts, host_root(mounts), files);
    if ((!mounts->rootfs || (mounts->rootfs_writable && !mounts->rootfs_upper)) &&
        kernel_tmpfs_attach(&mounts->empty_root, NULL, "/"))
        return NULL;
    if (!mounts->rootfs)
        return kernel_files_mount(files, "/", &kernel_tmpfs_ops, &mounts->empty_root, (KernelFsNode){0}, 0);
    LARGE_INTEGER size;
    // A section that may execute where the pack's handle allows it: copy-on-write views of it are what
    // the loader maps the pack's programs and libraries with (KernelImageFs.host_file, core/task/image.h).
    // Without, the loader copies them, as it did before.
    HANDLE section = NULL;
    int views = 0;
    if (GetFileSizeEx(mounts->rootfs, &size)) {
        SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
        section = CreateFileMappingW(mounts->rootfs, &inherit, PAGE_EXECUTE_READ, 0, 0, NULL);
        views = section != NULL;
        if (!section) section = CreateFileMappingW(mounts->rootfs, NULL, PAGE_READONLY, 0, 0, NULL);
    }
    mounts->rootfs_view = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!views && section) CloseHandle(section);
    if (!mounts->rootfs_view || kernel_imagefs_init(&mounts->image, mounts->rootfs_view, (size_t)size.QuadPart)) {
        if (views) CloseHandle(section);
        return NULL;
    }
    // Kept open for as long as the worker runs, as the view is.
    if (views) mounts->image.host_file = (int64_t)(uintptr_t)section;
    KernelFsLayer image = {kernel_indexfs_ops_of(&mounts->image.index), &mounts->image.index,
                           kernel_imagefs_root(&mounts->image)};
    if (!mounts->rootfs_writable)
        return kernel_files_mount(files, "/", image.ops, image.fs, image.root, KERNEL_MOUNT_READ_ONLY);
    KernelFsLayer upper = {&kernel_tmpfs_ops, &mounts->empty_root, {0, 0}};
    if (mounts->rootfs_upper) {
        if (windows_dir_fs_adopt(&mounts->upper, mounts->rootfs_upper, mounts->block)) return NULL;
        kernel_hostfs_init(&mounts->upper_host, &windows_dir_fs_hostfs, &mounts->upper,
                           windows_dir_fs_root(&mounts->upper), NULL, mounts->block);
        upper = (KernelFsLayer){kernel_hostfs_ops(&mounts->upper_host), &mounts->upper_host,
                                windows_dir_fs_root(&mounts->upper)};
    }
    if (kernel_overlayfs_init(&mounts->overlay, upper, &image, 1)) return NULL;
    return kernel_files_mount(files, "/", &kernel_overlayfs_ops, &mounts->overlay,
                              kernel_overlayfs_root(&mounts->overlay), 0);
}

int windows_mounts_join(WindowsMounts *mounts, struct Instance *instance) {
    // A FIFO marker of a host directory is the instance's FIFO from now on.
    mounts->upper_host.instance = instance;
    for (size_t index = 0; index < mounts->host_count; ++index) mounts->host[index].hostfs.instance = instance;
    int error = kernel_builtin_join(&mounts->vfs, instance);
    if (!error && mounts->empty_root.store) error = kernel_tmpfs_attach(&mounts->empty_root, instance, "/");
    return error;
}

const char *windows_mounts_mount(WindowsMounts *mounts, KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                                 const GuestMemory *memory, int64_t (*get_pid)(void), int64_t (*get_ppid)(void),
                                 const KernelBlockHooks *block) {
    mounts->block = block;
    if (kernel_files_init(files, table, machine, block)) return "cannot allocate the filesystem context";
    KernelMount *root = mount_root(mounts, files);
    if (!root)
        return host_root(mounts) ? "the root host directory is not a directory"
               : mounts->rootfs  ? "invalid read-only Linux rootfs pack"
                                 : "cannot mount the root file system";
    // /tmp is a tmpfs where the root cannot hold it: a pack, or the root's own tmpfs. A host
    // directory at "/" holds it, as the Linux worker's root does.
    kernel_builtin_init(&mounts->vfs, machine,
                        KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS | KERNEL_BUILTIN_TRACE |
                        (host_root(mounts) ? 0 : KERNEL_BUILTIN_TMP) | KERNEL_BUILTIN_IDENTITY,
                        NULL, memory, table, windows_get_random, get_pid, get_ppid);
    if (kernel_builtin_mount(&mounts->vfs, files)) return "cannot mount the kernel's file systems";
    // kernel_files_mount keeps the table sorted: find the root again.
    for (unsigned index = 0; index < files->fs->mount_count; ++index)
        if (!strcmp(files->fs->mounts[index].prefix, "/")) files->fs->mounts[index].fallback = &mounts->vfs.etc;
    for (size_t index = 0; index < mounts->host_count; ++index) {
        WindowsHostMount *host = &mounts->host[index];
        if (host != host_root(mounts) && !mount_host(mounts, host, files)) return "cannot mount a host directory";
    }
    return NULL;
}

int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record) {
    *record = (WindowsMountsRecord){.rootfs = (uintptr_t)mounts->rootfs, .rootfs_upper = (uintptr_t)mounts->rootfs_upper,
                                    .host_count = mounts->host_count,
                                    .rootfs_writable = (uint32_t)mounts->rootfs_writable};
    int error = 0;
    for (size_t index = 0; !error && index < mounts->host_count; ++index) {
        const WindowsHostMount *host = &mounts->host[index];
        record->host[index].root = (uintptr_t)host->root;
        record->host[index].read_only = (uint32_t)host->read_only;
        record->host[index].immutable = (uint32_t)host->immutable;
        memcpy(record->host[index].path, host->path, sizeof(record->host[index].path));
        error = windows_snapshot_inherit(snapshot, host->root);
    }
    if (!error && mounts->rootfs) error = windows_snapshot_inherit(snapshot, mounts->rootfs);
    if (!error && mounts->rootfs_upper) error = windows_snapshot_inherit(snapshot, mounts->rootfs_upper);
    return error;
}

void windows_mounts_adopt(WindowsMounts *mounts, const WindowsMountsRecord *record) {
    *mounts = (WindowsMounts){.rootfs = (void *)(uintptr_t)record->rootfs,
                              .rootfs_upper = record->rootfs ? (void *)(uintptr_t)record->rootfs_upper : NULL,
                              .rootfs_writable = record->rootfs && record->rootfs_writable};
    mounts->host_count = record->host_count < WINDOWS_WORKER_MOUNTS ? (size_t)record->host_count : WINDOWS_WORKER_MOUNTS;
    for (size_t index = 0; index < mounts->host_count; ++index) {
        WindowsHostMount *host = &mounts->host[index];
        host->root = (void *)(uintptr_t)record->host[index].root;
        host->read_only = (int)record->host[index].read_only;
        host->immutable = (int)record->host[index].immutable;
        memcpy(host->path, record->host[index].path, sizeof(host->path));
        host->path[sizeof(host->path) - 1] = 0;
    }
}
