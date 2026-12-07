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

const char *windows_mounts_bind_file(WindowsMounts *mounts, void *handle, const char *path) {
    if (mounts->bound_count == WINDOWS_MOUNTS_BOUND) return "too many files handed to the worker";
    WindowsBoundFile *file = &mounts->bound[mounts->bound_count];
    const char *failure = guest_path(path, file->path);
    if (failure) return failure;
    file->handle = handle;
    ++mounts->bound_count;
    return NULL;
}

const char *windows_mounts_host_directory(WindowsMounts *mounts, void *root, const char *path, int read_only,
                                          int immutable) {
    const char *failure = guest_path(path, mounts->host_path);
    if (failure) return failure;
    mounts->host_root = root;
    mounts->host_read_only = read_only || immutable;
    mounts->host_immutable = immutable;
    return NULL;
}

const char *windows_mounts_from_options(WindowsMounts *mounts, const WindowsWorkerOptions *options) {
    mounts->rootfs = options->rootfs != INVALID_HANDLE_VALUE ? options->rootfs : NULL;
    mounts->rootfs_upper = mounts->rootfs && options->rootfs_upper != INVALID_HANDLE_VALUE ? options->rootfs_upper : NULL;
    mounts->rootfs_writable = mounts->rootfs && (options->rootfs_writable || mounts->rootfs_upper);
    const char *failure = NULL;
    if (options->interpreter != INVALID_HANDLE_VALUE)
        failure = windows_mounts_bind_file(mounts, options->interpreter, options->interpreter_path);
    if (!failure && options->replacement != INVALID_HANDLE_VALUE)
        failure = windows_mounts_bind_file(mounts, options->replacement, options->replacement_path);
    if (!failure && options->mount.guest_path)
        failure = windows_mounts_host_directory(mounts, options->mount.root, options->mount.guest_path,
                                                options->mount.read_only, options->mount.immutable);
    return failure;
}

// A bound file opens as a duplicate of its handle, which shares the handle's file pointer: read()
// through two opens of it moves one position. Loading programs and mapping them read at offsets.
static int open_bound_file(void *source, uint64_t kflags, GuestFdResource *out) {
    const WindowsBoundFile *file = source;
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & KOPEN_TRUNC)) return -LINUX_EROFS;
    HANDLE process = GetCurrentProcess(), copy;
    if (!DuplicateHandle(process, file->handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -LINUX_EMFILE;
    return windows_file_open(copy, kflags, 0, NULL, file->block, out);
}

// The host directory mounted at "/" is the root file system itself, in place of the pack.
static int host_root(const WindowsMounts *mounts) { return mounts->host_root && !strcmp(mounts->host_path, "/"); }

// The host directory; an immutable one through an index of it (core/fs/indexfs.h).
static KernelMount *mount_host(WindowsMounts *mounts, KernelFiles *files) {
    if (windows_dir_fs_adopt(&mounts->host, mounts->host_root, mounts->block)) return NULL;
    kernel_hostfs_init(&mounts->host_host, &windows_dir_fs_hostfs, &mounts->host, windows_dir_fs_root(&mounts->host),
                       NULL, mounts->block);
    KernelFsLayer host = {kernel_hostfs_ops(&mounts->host_host), &mounts->host_host, windows_dir_fs_root(&mounts->host)};
    if (mounts->host_immutable) {
        if (kernel_indexfs_init_layer(&mounts->host_index, host)) return NULL;
        host = (KernelFsLayer){kernel_indexfs_ops_of(&mounts->host_index), &mounts->host_index,
                               kernel_indexfs_root(&mounts->host_index)};
    }
    return kernel_files_mount(files, mounts->host_path, host.ops, host.fs, host.root,
                              mounts->host_read_only ? KERNEL_MOUNT_READ_ONLY : 0);
}

static KernelMount *mount_root(WindowsMounts *mounts, KernelFiles *files) {
    if (host_root(mounts)) return mount_host(mounts, files);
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
    mounts->host_host.instance = mounts->upper_host.instance = instance;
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
                        memory, table, windows_get_random, get_pid, get_ppid);
    if (kernel_builtin_mount(&mounts->vfs, files)) return "cannot mount the kernel's file systems";
    // kernel_files_mount keeps the table sorted: find the root again.
    for (unsigned index = 0; index < files->fs->mount_count; ++index)
        if (!strcmp(files->fs->mounts[index].prefix, "/")) files->fs->mounts[index].fallback = &mounts->vfs.etc;
    if (mounts->host_root && !host_root(mounts) && !mount_host(mounts, files))
        return "cannot mount the host directory";
    for (size_t index = 0; index < mounts->bound_count; ++index) {
        WindowsBoundFile *file = &mounts->bound[index];
        file->block = block;
        file->mount = (KernelFileMount){.open = open_bound_file, .source = file};
        if (!kernel_files_mount(files, file->path, &kernel_filemount_ops, &file->mount, (KernelFsNode){0},
                                KERNEL_MOUNT_READ_ONLY))
            return "cannot mount a file the worker was handed";
    }
    return NULL;
}

int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record) {
    *record = (WindowsMountsRecord){.rootfs = (uintptr_t)mounts->rootfs, .host_root = (uintptr_t)mounts->host_root,
                                    .rootfs_upper = (uintptr_t)mounts->rootfs_upper,
                                    .bound_count = mounts->bound_count,
                                    .host_read_only = (uint32_t)mounts->host_read_only,
                                    .host_immutable = (uint32_t)mounts->host_immutable,
                                    .rootfs_writable = (uint32_t)mounts->rootfs_writable};
    memcpy(record->host_path, mounts->host_path, sizeof(record->host_path));
    int error = 0;
    for (size_t index = 0; !error && index < mounts->bound_count; ++index) {
        record->bound[index].handle = (uintptr_t)mounts->bound[index].handle;
        memcpy(record->bound[index].path, mounts->bound[index].path, sizeof(record->bound[index].path));
        error = windows_snapshot_inherit(snapshot, mounts->bound[index].handle);
    }
    if (!error && mounts->rootfs) error = windows_snapshot_inherit(snapshot, mounts->rootfs);
    if (!error && mounts->host_root) error = windows_snapshot_inherit(snapshot, mounts->host_root);
    if (!error && mounts->rootfs_upper) error = windows_snapshot_inherit(snapshot, mounts->rootfs_upper);
    return error;
}

void windows_mounts_adopt(WindowsMounts *mounts, const WindowsMountsRecord *record) {
    *mounts = (WindowsMounts){.rootfs = (void *)(uintptr_t)record->rootfs,
                              .host_root = (void *)(uintptr_t)record->host_root,
                              .rootfs_upper = record->rootfs ? (void *)(uintptr_t)record->rootfs_upper : NULL,
                              .host_read_only = (int)record->host_read_only,
                              .host_immutable = (int)record->host_immutable,
                              .rootfs_writable = record->rootfs && record->rootfs_writable};
    memcpy(mounts->host_path, record->host_path, sizeof(mounts->host_path));
    mounts->bound_count = record->bound_count < WINDOWS_MOUNTS_BOUND ? (size_t)record->bound_count
                                                                     : WINDOWS_MOUNTS_BOUND;
    for (size_t index = 0; index < mounts->bound_count; ++index) {
        mounts->bound[index].handle = (void *)(uintptr_t)record->bound[index].handle;
        memcpy(mounts->bound[index].path, record->bound[index].path, sizeof(mounts->bound[index].path));
    }
}
