#include "mounts.h"
#include "host_file.h"
#include "win_hal.h"
#include "../../core/errno_map.h"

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
    mounts->rootfs_upper = options->rootfs_upper != INVALID_HANDLE_VALUE ? options->rootfs_upper : NULL;
    mounts->rootfs_writable = mounts->rootfs && options->rootfs_writable;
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

// A host directory as the guest sees it, an immutable one through an index of it
// (core/fs/indexfs.h); 0, or -1.
static int host_layer(WindowsMounts *mounts, WindowsHostMount *host, KernelFsLayer *layer) {
    if (windows_dir_fs_adopt(&host->fs, host->root, mounts->block)) return -1;
    kernel_hostfs_init(&host->hostfs, &windows_dir_fs_hostfs, &host->fs, windows_dir_fs_root(&host->fs), NULL,
                       mounts->block);
    *layer = (KernelFsLayer){kernel_hostfs_ops(&host->hostfs), &host->hostfs, windows_dir_fs_root(&host->fs)};
    if (host->immutable) {
        if (kernel_indexfs_init_layer(&host->index, *layer)) return -1;
        *layer = (KernelFsLayer){kernel_indexfs_ops_of(&host->index), &host->index, kernel_indexfs_root(&host->index)};
    }
    return 0;
}

static KernelMount *mount_host(WindowsMounts *mounts, WindowsHostMount *host, KernelFiles *files) {
    KernelFsLayer layer;
    if (host_layer(mounts, host, &layer)) return NULL;
    return kernel_files_mount(files, host->path, layer.ops, layer.fs, layer.root,
                              host->read_only ? KERNEL_MOUNT_READ_ONLY : 0);
}

// Maps the pack for `source`. 0, or -1.
static int map_pack(WindowsMounts *mounts, KernelRootSource *source) {
    LARGE_INTEGER size;
    if (!GetFileSizeEx(mounts->rootfs, &size)) return -1;
    // A section that may execute where the pack's handle allows it: copy-on-write views of it are what
    // the loader maps the pack's programs and libraries with (KernelImageFs.host_file, core/task/image.h).
    // Without, the loader copies them, as it did before.
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    HANDLE section = CreateFileMappingW(mounts->rootfs, &inherit, PAGE_EXECUTE_READ, 0, 0, NULL);
    int views = section != NULL;
    if (!section) section = CreateFileMappingW(mounts->rootfs, NULL, PAGE_READONLY, 0, 0, NULL);
    mounts->rootfs_view = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!views && section) CloseHandle(section);
    if (!mounts->rootfs_view) {
        if (views) CloseHandle(section);
        return -1;
    }
    source->pack = mounts->rootfs_view;
    source->pack_size = (size_t)size.QuadPart;
    // Kept open for as long as the worker runs, as the view is.
    source->pack_file = views ? (int64_t)(uintptr_t)section : -1;
    return 0;
}

// The root (core/fs/root.h) from the sources.
static KernelMount *mount_root(WindowsMounts *mounts, KernelFiles *files) {
    KernelRootSource source = {.kind = KERNEL_ROOT_EMPTY, .pack_file = -1};
    WindowsHostMount *directory = host_root(mounts);
    if (directory) {
        source.kind = KERNEL_ROOT_DIRECTORY;
        source.directory_read_only = directory->read_only;
        if (host_layer(mounts, directory, &source.directory)) return NULL;
    } else if (mounts->rootfs) {
        source.kind = KERNEL_ROOT_PACK;
        source.pack_alone = !mounts->rootfs_writable;
        if (map_pack(mounts, &source)) return NULL;
    }
    KernelFsLayer upper;
    if (mounts->rootfs_upper && source.kind != KERNEL_ROOT_EMPTY) {
        if (windows_dir_fs_adopt(&mounts->upper, mounts->rootfs_upper, mounts->block)) return NULL;
        kernel_hostfs_init(&mounts->upper_host, &windows_dir_fs_hostfs, &mounts->upper,
                           windows_dir_fs_root(&mounts->upper), NULL, mounts->block);
        upper = (KernelFsLayer){kernel_hostfs_ops(&mounts->upper_host), &mounts->upper_host,
                                windows_dir_fs_root(&mounts->upper)};
        source.upper = &upper;
    }
    int error;
    return kernel_root_mount(&mounts->root, &source, files, &error);
}

int windows_mounts_join(WindowsMounts *mounts, struct Instance *instance) {
    // A FIFO marker of a host directory is the instance's FIFO from now on.
    mounts->upper_host.instance = instance;
    for (size_t index = 0; index < mounts->host_count; ++index) mounts->host[index].hostfs.instance = instance;
    int error = kernel_builtin_join(&mounts->vfs, instance);
    return error ? error : kernel_root_join(&mounts->root, instance);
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
    // /tmp is the root's own where it is a host directory (kernel_root_builtins).
    kernel_builtin_init(&mounts->vfs, machine,
                        KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS | KERNEL_BUILTIN_TRACE |
                        kernel_root_builtins(mounts->root.kind) | KERNEL_BUILTIN_IDENTITY,
                        memory, table, windows_get_random, get_pid, get_ppid);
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
                              .rootfs_upper = (void *)(uintptr_t)record->rootfs_upper,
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
