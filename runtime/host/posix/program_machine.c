// The guest machine of an instance's first program, before the instance starts (program_machine.h).

#include "program_machine.h"
#include "dir_fs.h"

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/fs/imagefs.h"
#include "core/fs/indexfs.h"
#include "core/linux_errno.h"
#include "core/task/sys_exec.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { VOLUME_MAX = 16 };

// What one look holds open: the root's layer, the -v directories, and the guest's view of them.
typedef struct {
    GuestFdTable *table;
    KernelFiles files;
    int files_ready;
    DirFs root, volumes[VOLUME_MAX];
    int root_ready, volume_count;
    KernelImageFs image;
    int image_ready;
    const void *pack;
    size_t pack_size;
} Look;

static void look_end(Look *look) {
    if (look->files_ready) kernel_files_release(&look->files);
    for (int i = 0; i < look->volume_count; ++i) dir_fs_destroy(&look->volumes[i]);
    if (look->root_ready) dir_fs_destroy(&look->root);
    if (look->image_ready) kernel_imagefs_destroy(&look->image);
    if (look->pack) munmap((void *)look->pack, look->pack_size);
    if (look->table) {
        guest_fd_table_close_all(look->table);
        free(look->table);
    }
}

// The root of one look: the host directory `directory`, or the local rootfs pack `pack`.
static int look_root(Look *look, const char *directory, const char *pack) {
    if (!(look->table = calloc(1, sizeof(*look->table)))) return -LINUX_ENOMEM;
    guest_fd_table_init(look->table);
    // The flags of open are core's own here (KOPEN_*): the machine is no guest's yet.
    int error = kernel_files_init(&look->files, look->table, GUEST_X86_64, NULL);
    if (error) return error;
    look->files_ready = 1;
    if (directory) {
        if ((error = dir_fs_init(&look->root, directory, NULL))) return error;
        look->root_ready = 1;
        return kernel_files_mount(&look->files, "/", &dir_fs_ops, &look->root, dir_fs_root(&look->root),
                                  KERNEL_MOUNT_READ_ONLY) ? 0 : -LINUX_ENOMEM;
    }
    int fd = open(pack, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -LINUX_ENOENT;
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) || !status.st_size) {
        close(fd);
        return -LINUX_EINVAL;
    }
    void *bytes = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (bytes == MAP_FAILED) return -LINUX_ENOMEM;
    look->pack = bytes;
    look->pack_size = (size_t)status.st_size;
    if ((error = kernel_imagefs_init(&look->image, bytes, look->pack_size))) return error;
    look->image_ready = 1;
    return kernel_files_mount(&look->files, "/", kernel_indexfs_ops_of(&look->image.index), &look->image.index,
                              kernel_imagefs_root(&look->image), KERNEL_MOUNT_READ_ONLY)
               ? 0
               : -LINUX_ENOMEM;
}

// One look for the program in the root `directory` or `pack`, with the -v directories over it.
static int look_for(const RunSpec *spec, const RunStrings *env, const char *directory, const char *pack,
                    GuestMachine *machine) {
    Look look = {0};
    int error = look_root(&look, directory, pack);
    for (size_t i = 0; !error && i < spec->mount_count; ++i) {
        if (look.volume_count == VOLUME_MAX) break;
        DirFs *volume = &look.volumes[look.volume_count];
        // A -v directory that cannot be opened is the instance's to report; the program may be elsewhere.
        if (dir_fs_init(volume, spec->mounts[i].host, NULL)) continue;
        ++look.volume_count;
        if (!kernel_files_mount(&look.files, spec->mounts[i].guest, &dir_fs_ops, volume, dir_fs_root(volume),
                                KERNEL_MOUNT_READ_ONLY))
            error = -LINUX_ENOMEM;
    }
    if (!error && spec->cwd) (void)kernel_files_chdir(&look.files, spec->cwd);
    KernelExec exec;
    if (!error)
        error = kernel_exec_search(&look.files, spec->argv.items[0], spec->argv.count, (char *const *)spec->argv.items,
                                   env->count, (char *const *)env->items, &exec);
    if (!error) {
        error = elf_machine(exec.contents.data, exec.contents.size, machine) ? -LINUX_ENOEXEC : 0;
        kernel_exec_release(&exec);
    }
    look_end(&look);
    return error;
}

int posix_program_machine(const RunSpec *spec, const RunStrings *env, GuestMachine *machine) {
    if (spec->restore || !spec->argv.count || !spec->root.host) return -LINUX_ENOENT;
    const char *directory = NULL, *pack = NULL;
    if (spec->root_kind == RUN_ROOT_DIRECTORY) directory = spec->root.host;
    else if (spec->root_kind == RUN_ROOT_PACK && !strstr(spec->root.host, "://")) pack = spec->root.host;
    else return -LINUX_ENOENT;
    // What the guest changed of the root is in the upper layer, over the root's own files.
    if (spec->upper) {
        int error = look_for(spec, env, spec->upper, NULL, machine);
        if (error != -LINUX_ENOENT && error != -LINUX_ENOTDIR) return error;
    }
    return look_for(spec, env, directory, pack, machine);
}
