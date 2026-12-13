#include "mounts.h"
#include "host_file.h"
#include "win_hal.h"
#include "host/win32/errno_map.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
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
    mounts->rootfs_url = options->start.root_url;
    int has_pack = mounts->rootfs != NULL || mounts->rootfs_url != NULL;
    mounts->rootfs_upper = has_pack && options->rootfs_upper != INVALID_HANDLE_VALUE ? options->rootfs_upper : NULL;
    mounts->pinned_pack = options->start.pinned_pack;
    memcpy(mounts->pack_hash, options->pack_hash, sizeof(mounts->pack_hash));
    mounts->rootfs_writable = has_pack && (options->rootfs_writable || mounts->rootfs_upper);
    const char *failure = NULL;
    for (size_t index = 0; !failure && index < options->mount_count; ++index) {
        const WindowsWorkerMount *mount = &options->mounts[index];
        failure = windows_mounts_host_directory(mounts, mount->root, mount->guest_path, mount->read_only,
                                                mount->immutable);
        if (!failure) mounts->host[mounts->host_count - 1].project = mount->project;
        if (!failure && mount->brokered) mounts->host[mounts->host_count - 1].slot = (unsigned)index + 1;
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

// A host directory as a layer, with the flags of its mount; an immutable one through an index of
// it (core/fs/indexfs.h). 0, or -1 when it cannot be.
static int open_host(WindowsMounts *mounts, WindowsHostMount *host, KernelFsLayer *layer, unsigned *flags) {
    if (windows_dir_fs_adopt(&host->fs, host->root, mounts->block)) return -1;
    host->fs.slot = host->slot;
    host->fs.project = host->project;
    const KernelHostfsLower *lower = host->slot ? windows_mount_proxy(&host->proxy) : &windows_dir_fs_hostfs;
    kernel_hostfs_init(&host->hostfs, lower, &host->fs, windows_dir_fs_root(&host->fs), NULL, mounts->block);
    *layer = (KernelFsLayer){kernel_hostfs_ops(&host->hostfs), &host->hostfs, windows_dir_fs_root(&host->fs)};
    // The byte-keyed immutable index cannot reproduce native directory lookups.
    // A project still has its read-only grant and mount flag.
    if (host->immutable && !host->project) {
        if (kernel_indexfs_init_layer(&host->index, *layer)) return -1;
        *layer = (KernelFsLayer){kernel_indexfs_ops_of(&host->index), &host->index, kernel_indexfs_root(&host->index)};
    }
    *flags = host->read_only ? KERNEL_MOUNT_READ_ONLY : 0;
    return 0;
}

// The pack as the root's layer (core/fs/imagefs.h). 0, or -1 when it is not one.
static int open_pack(WindowsMounts *mounts, KernelFsLayer *layer) {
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
        return -1;
    }
    // Kept open for as long as the worker runs, as the view is.
    mounts->image.pinned = mounts->pinned_pack;
    if (mounts->image.pinned && mounts->pack_hash[0]) {
        memcpy(mounts->image.snapshot_identity, mounts->pack_hash, sizeof(mounts->pack_hash));
        mounts->image.has_snapshot_identity = 1;
    }
    if (views) mounts->image.host_file = (int64_t)(uintptr_t)section;
    *layer = (KernelFsLayer){kernel_indexfs_ops_of(&mounts->image.index), &mounts->image.index,
                             kernel_imagefs_root(&mounts->image)};
    return 0;
}

int windows_mounts_join(WindowsMounts *mounts, struct Instance *instance) {
    // A FIFO marker of a host directory is the instance's FIFO from now on.
    mounts->upper_host.instance = instance;
    for (size_t index = 0; index < mounts->host_count; ++index) mounts->host[index].hostfs.instance = instance;
    return kernel_mount_table_join(&mounts->table, instance);
}

// The sources as core's plan (core/fs/mount_plan.h), which builds the table around them.
const char *windows_mounts_mount(WindowsMounts *mounts, KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                                 const GuestMemory *memory, int64_t (*get_pid)(void), int64_t (*get_ppid)(void),
                                 const KernelBlockHooks *block) {
    mounts->block = block;
    if (kernel_files_init(files, table, machine, block)) return "cannot allocate the filesystem context";
    KernelMountPlan plan = {0};
    KernelMountPlanDir dirs[WINDOWS_WORKER_MOUNTS];
    WindowsHostMount *root = host_root(mounts);
    if (root) {
        if (open_host(mounts, root, &plan.root, &plan.root_flags)) return "the root host directory is not a directory";
        plan.root_is_host = 1;
    } else if (mounts->rootfs || mounts->rootfs_url) {
        if (mounts->rootfs_url) {
            SnapshotHttpImageFs *himg = calloc(1, sizeof(*himg));
            if (!himg) return "out of memory for remote rootfs pack";
            char err[256] = {0};
            if (snapshot_http_imagefs_open(himg, mounts->rootfs_url, err, sizeof(err))) {
                free(himg);
                return "cannot open remote Linux rootfs pack";
            }
            mounts->http_image = himg;
            plan.root = (KernelFsLayer){kernel_indexfs_ops_of(&himg->image.index), &himg->image.index,
                                        kernel_imagefs_root(&himg->image)};
        } else {
            if (open_pack(mounts, &plan.root)) return "invalid read-only Linux rootfs pack";
            // A standby inherits the launcher's verified identity. Only a future
            // capture needs the reverse page index, not restoration.
            plan.defer_page_index = mounts->image.has_snapshot_identity;
        }
        plan.root_flags = KERNEL_MOUNT_READ_ONLY;
        if (mounts->rootfs_upper) {
            if (windows_dir_fs_adopt(&mounts->upper, mounts->rootfs_upper, block)) return "cannot open the upper layer";
            kernel_hostfs_init(&mounts->upper_host, &windows_dir_fs_hostfs, &mounts->upper,
                               windows_dir_fs_root(&mounts->upper), NULL, block);
            plan.upper = KERNEL_MOUNT_UPPER_DIR;
            plan.upper_dir = (KernelFsLayer){kernel_hostfs_ops(&mounts->upper_host), &mounts->upper_host,
                                             windows_dir_fs_root(&mounts->upper)};
        } else if (mounts->rootfs_writable) {
            plan.upper = KERNEL_MOUNT_UPPER_TMPFS;
        }
    }
    for (size_t index = 0; index < mounts->host_count; ++index) {
        WindowsHostMount *host = &mounts->host[index];
        if (host == root) continue;
        KernelMountPlanDir *dir = &dirs[plan.dir_count++];
        dir->path = host->path;
        if (open_host(mounts, host, &dir->layer, &dir->flags)) return "cannot mount a host directory";
    }
    plan.dirs = dirs;
    const KernelMountProcess process = {machine, memory, table, get_pid, get_ppid};
    return kernel_mount_table_build(&mounts->table, &plan, files, &process, NULL);
}

int windows_mounts_inherit(const WindowsMounts *mounts, WindowsSnapshot *snapshot, WindowsMountsRecord *record) {
    *record = (WindowsMountsRecord){.rootfs = (uintptr_t)mounts->rootfs, .rootfs_upper = (uintptr_t)mounts->rootfs_upper,
                                    .host_count = mounts->host_count,
                                    .pinned_pack = (uint32_t)mounts->pinned_pack,
                                    .rootfs_writable = (uint32_t)mounts->rootfs_writable};
    int error = 0;
    for (size_t index = 0; !error && index < mounts->host_count; ++index) {
        const WindowsHostMount *host = &mounts->host[index];
        record->host[index].project = (uint32_t)host->project;
        record->host[index].slot = host->slot;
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
                              .pinned_pack = record->pinned_pack != 0,
                              .rootfs_writable = record->rootfs && record->rootfs_writable};
    mounts->host_count = record->host_count < WINDOWS_WORKER_MOUNTS ? (size_t)record->host_count : WINDOWS_WORKER_MOUNTS;
    for (size_t index = 0; index < mounts->host_count; ++index) {
        WindowsHostMount *host = &mounts->host[index];
        host->project = (int)record->host[index].project;
        host->slot = record->host[index].slot;
        host->root = (void *)(uintptr_t)record->host[index].root;
        host->read_only = (int)record->host[index].read_only;
        host->immutable = (int)record->host[index].immutable;
        memcpy(host->path, record->host[index].path, sizeof(host->path));
        host->path[sizeof(host->path) - 1] = 0;
    }
}
