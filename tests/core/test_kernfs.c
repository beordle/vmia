// The kernel's own file systems (core/kernfs.h), through the mount table and through the
// path-based entry points (core/vfs.h) that hosts not yet on the mount table use.

#include "abi_wire.h"
#include "check.h"
#include "errno_map.h"
#include "epoll.h"
#include "pipe.h"
#include "vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t pid(void) { return 42; }
static int64_t ppid(void) { return 1; }

static int fill_random(void *buffer, size_t length) {
    memset(buffer, 0xa5, length);
    return 0;
}

static const KernelFileOps *ops_of(GuestFdTable *table, int fd) {
    const GuestFdResource *resource = guest_fd_get(table, fd);
    return resource ? resource->ops : NULL;
}

static void *object_of(GuestFdTable *table, int fd) { return guest_fd_get(table, fd)->metadata; }

static int64_t read_fd(GuestFdTable *table, int fd, char *buffer, size_t length) {
    return ops_of(table, fd)->read(object_of(table, fd), buffer, length, 0);
}

static int64_t write_fd(GuestFdTable *table, int fd, const char *text) {
    return ops_of(table, fd)->write(object_of(table, fd), text, strlen(text), 0);
}

// Every name a directory descriptor lists, as " a b c".
static void list_fd(GuestFdTable *table, int fd, char *out, size_t cap) {
    uint8_t buffer[4096];
    out[0] = 0;
    int64_t length = ops_of(table, fd)->getdents(object_of(table, fd), buffer, sizeof(buffer));
    for (int64_t offset = 0; offset < length;) {
        uint16_t record;
        memcpy(&record, buffer + offset + 16, 2);
        strncat(out, " ", cap - strlen(out) - 1);
        strncat(out, (const char *)buffer + offset + 19, cap - strlen(out) - 1);
        offset += record;
    }
}

static void check_tmpfs(KernelVfs *vfs, GuestFdTable *table) {
    char buffer[256];
    CHECK_EQ(kernel_vfs_try_mkdir(vfs, "/tmp/a", 0755), 0);
    CHECK_EQ(kernel_vfs_try_mkdir(vfs, "/tmp/a", 0755), -LINUX_EEXIST);
    CHECK_EQ(kernel_vfs_try_mkdir(vfs, "/tmp/missing/b", 0755), -LINUX_ENOENT);
    int fd = (int)kernel_vfs_try_open(vfs, "/tmp/a/file", 0, KOPEN_RDWR | KOPEN_CREAT, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(write_fd(table, fd, "hello"), 5);
    CHECK_EQ(ops_of(table, fd)->pread(object_of(table, fd), buffer, sizeof(buffer), 1), 4);
    CHECK(!memcmp(buffer, "ello", 4));
    guest_fd_close(table, fd);
    CHECK_EQ(kernel_vfs_try_open(vfs, "/tmp/a/file", 0, KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600), -LINUX_EEXIST);
    CHECK_EQ(kernel_vfs_try_open(vfs, "/tmp/a/file", 1, KOPEN_RDONLY, 0), -LINUX_ENOTDIR);

    KernelStat status;
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/tmp/a/file", 0, &status), 0);
    CHECK_EQ(status.mode, 0100600u);
    CHECK_EQ(status.size, 5);

    // A directory descriptor of tmpfs is a starting point for relative paths.
    int dir = (int)kernel_vfs_try_open(vfs, "/tmp/a", 0, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dir >= 0);
    CHECK_EQ(kernel_vfs_dir_path(vfs, dir, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/tmp/a"));
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&vfs->mounts, dir, "file", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_tmpfs_ops && path.node_owned && !strcmp(path.rest, "file"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status), 0);
    CHECK_EQ(status.size, 5);
    kernel_path_release(&path);
    list_fd(table, dir, buffer, sizeof(buffer));
    CHECK(!strcmp(buffer, " . .. file"));

    // Renames keep open directories working, and a directory cannot move below itself.
    CHECK_EQ(kernel_vfs_try_mkdir(vfs, "/tmp/a/sub", 0755), 0);
    CHECK_EQ(kernel_vfs_try_rename(vfs, "/tmp/a", "/tmp/a/sub/x"), -LINUX_EINVAL);
    CHECK_EQ(kernel_vfs_try_rename(vfs, "/tmp/a", "/tmp/b"), 0);
    CHECK_EQ(kernel_vfs_dir_path(vfs, dir, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/tmp/b"));
    CHECK_EQ(kernel_vfs_try_rename(vfs, "/tmp/b/file", "/dev/shm/file"), -LINUX_EXDEV);
    CHECK_EQ(kernel_vfs_try_rename(vfs, "/tmp/b/file", "/home/file"), -LINUX_EXDEV);

    CHECK_EQ(kernel_vfs_try_symlink(vfs, "file", "/tmp/b/link"), 0);
    CHECK_EQ(kernel_vfs_try_readlink(vfs, "/tmp/b/link", buffer, sizeof(buffer)), 4);
    CHECK(!memcmp(buffer, "file", 4));
    CHECK_EQ(kernel_vfs_try_readlink(vfs, "/tmp/b/file", buffer, sizeof(buffer)), -LINUX_EINVAL);

    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b", 1), -LINUX_ENOTEMPTY);
    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b/sub", 0), -LINUX_EISDIR);
    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b/sub", 1), 0);
    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b/file", 0), 0);
    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b/link", 0), 0);
    CHECK_EQ(kernel_vfs_try_unlink(vfs, "/tmp/b", 1), 0);
    // The removed directory is still open: it has no path and takes no new entries.
    CHECK(kernel_vfs_dir_path(vfs, dir, buffer, sizeof(buffer)) < 0);
    CHECK_EQ(kernel_tmpfs_ops.mkdir(&vfs->tmp, (KernelFsNode){(uintptr_t)0}, "b/c", 0755), -LINUX_ENOENT);
    guest_fd_close(table, dir);

    KernelStatfs statfs;
    CHECK_EQ(kernel_vfs_try_statfs(vfs, "/dev/shm", &statfs), 0);
    CHECK_EQ(statfs.f_type, LINUX_TMPFS_MAGIC);
}

static void check_procfs(KernelVfs *vfs, GuestFdTable *table) {
    char buffer[512];
    CHECK_EQ(kernel_vfs_try_readlink(vfs, "/proc/self", buffer, sizeof(buffer)), 2);
    CHECK(!memcmp(buffer, "42", 2));
    CHECK_EQ(kernel_vfs_try_readlink(vfs, "/proc/self/exe", buffer, sizeof(buffer)), 8);
    CHECK(!memcmp(buffer, "/bin/app", 8));

    int fd = (int)kernel_vfs_try_open(vfs, "/proc/42/status", 0, KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    int64_t length = read_fd(table, fd, buffer, sizeof(buffer) - 1);
    CHECK(length > 0);
    buffer[length > 0 ? length : 0] = 0;
    CHECK(strstr(buffer, "Name:\tapp\n") && strstr(buffer, "Pid:\t42\n"));
    CHECK_EQ(kernel_vfs_try_open(vfs, "/proc/self/status", 0, KOPEN_WRONLY, 0), -LINUX_EACCES);

    int cmdline = (int)kernel_vfs_try_open(vfs, "/proc/self/cmdline", 0, KOPEN_RDONLY, 0);
    CHECK_EQ(read_fd(table, cmdline, buffer, sizeof(buffer)), 9);
    CHECK(!memcmp(buffer, "/bin/app\0", 9));
    guest_fd_close(table, cmdline);

    // A magic link opens the open file it names, not a new one.
    int again = (int)kernel_vfs_try_open(vfs, "/proc/self/fd/3", 0, KOPEN_RDONLY, 0);
    CHECK(again >= 0 && again != fd);
    CHECK(guest_fd_file(table, again) == guest_fd_file(table, fd));
    CHECK_EQ(kernel_vfs_try_open(vfs, "/proc/self/fd/99", 0, KOPEN_RDONLY, 0), -LINUX_ENOENT);
    // stat follows it to that file; lstat sees the link.
    KernelStat status;
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/proc/self/fd/3", 0, &status), 0);
    CHECK_EQ(status.mode, 0100444u);
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/proc/self/fd/3", 1, &status), 0);
    CHECK_EQ(status.mode, 0120700u);
    guest_fd_close(table, again);

    int listing = (int)kernel_vfs_try_open(vfs, "/proc/self/fd", 0, KOPEN_RDONLY, 0);
    list_fd(table, listing, buffer, sizeof(buffer));
    // The listing is taken at open, before the listing's own descriptor exists.
    CHECK(!strcmp(buffer, " . .. 0 1 2 3"));
    CHECK_EQ(kernel_vfs_dir_path(vfs, listing, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/proc/self/fd"));
    // Relative paths from a procfs directory: below it, from it; above it, from the mount root.
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&vfs->mounts, listing, "0", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_procfs_ops && path.node_owned && !strcmp(path.rest, "0"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 1, &status), 0);
    CHECK_EQ(status.mode, 0120700u);
    kernel_path_release(&path);
    CHECK_EQ(kernel_path_resolve(&vfs->mounts, listing, "../maps", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_procfs_ops && !path.node_owned && !strcmp(path.rest, "self/maps"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status), 0);
    CHECK_EQ(status.mode, 0100444u);
    kernel_path_release(&path);
    guest_fd_close(table, listing);
    guest_fd_close(table, fd);

    CHECK_EQ(kernel_vfs_try_stat(vfs, "/proc/missing", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(kernel_vfs_try_mkdir(vfs, "/proc/x", 0755), -LINUX_EPERM);

    // The descriptor links name what is open: a file by its path, any other object as Linux does.
    char link[64], expected[64];
    int tmp = (int)kernel_vfs_try_open(vfs, "/tmp/named", 0, KOPEN_RDWR | KOPEN_CREAT, 0600);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", tmp);
    int64_t size = kernel_vfs_try_readlink(vfs, link, buffer, sizeof(buffer));
    CHECK(size == 10 && !memcmp(buffer, "/tmp/named", 10));
    guest_fd_close(table, tmp);
    int ends[2];
    CHECK_EQ(kernel_pipe_create(table, 0, ends), 0);
    CHECK_EQ(ops_of(table, ends[0])->stat(object_of(table, ends[0]), &status), 0);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", ends[0]);
    snprintf(expected, sizeof(expected), "pipe:[%llu]", (unsigned long long)status.ino);
    size = kernel_vfs_try_readlink(vfs, link, buffer, sizeof(buffer));
    CHECK(size == (int64_t)strlen(expected) && !memcmp(buffer, expected, strlen(expected)));
    guest_fd_close(table, ends[0]);
    guest_fd_close(table, ends[1]);
    int event = (int)kernel_eventfd_create(table, 0, 0);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", event);
    size = kernel_vfs_try_readlink(vfs, link, buffer, sizeof(buffer));
    CHECK(size == 20 && !memcmp(buffer, "anon_inode:[eventfd]", 20));
    guest_fd_close(table, event);
}

static void check_devfs(KernelVfs *vfs, GuestFdTable *table) {
    char buffer[16];
    int null = (int)kernel_vfs_try_open(vfs, "/dev/null", 0, KOPEN_RDWR, 0);
    CHECK_EQ(write_fd(table, null, "gone"), 4);
    CHECK_EQ(read_fd(table, null, buffer, sizeof(buffer)), 0);
    int random = (int)kernel_vfs_try_open(vfs, "/dev/urandom", 0, KOPEN_RDONLY, 0);
    CHECK_EQ(read_fd(table, random, buffer, 4), 4);
    CHECK((uint8_t)buffer[0] == 0xa5);
    int full = (int)kernel_vfs_try_open(vfs, "/dev/full", 0, KOPEN_WRONLY, 0);
    CHECK_EQ(write_fd(table, full, "x"), -LINUX_ENOSPC);
    KernelStat status;
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/dev/zero", 0, &status), 0);
    CHECK_EQ(status.mode, 0020666u);
    CHECK_EQ(status.rdev_minor, 5);

    // Terminals are the host's devices; the descriptor links are not.
    CHECK_EQ(kernel_vfs_try_open(vfs, "/dev/tty", 0, KOPEN_RDWR, 0), KERNEL_VFS_PASSTHROUGH);
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/dev/pts/0", 0, &status), KERNEL_VFS_PASSTHROUGH);
    CHECK_EQ(kernel_vfs_try_open(vfs, "/dev/fd/99", 0, KOPEN_RDONLY, 0), -LINUX_ENOENT);
    int stdin_copy = (int)kernel_vfs_try_open(vfs, "/dev/stdin", 0, KOPEN_RDONLY, 0);
    CHECK(stdin_copy >= 0 && guest_fd_file(table, stdin_copy) == guest_fd_file(table, 0));
    guest_fd_close(table, stdin_copy);
    CHECK_EQ(kernel_vfs_try_readlink(vfs, "/dev/stderr", buffer, sizeof(buffer)), 15);
    CHECK(!memcmp(buffer, "/proc/self/fd/2", 15));
    guest_fd_close(table, null);
    guest_fd_close(table, random);
    guest_fd_close(table, full);
}

static void check_sysfs_and_etc(KernelVfs *vfs, GuestFdTable *table) {
    char buffer[32];
    int online = (int)kernel_vfs_try_open(vfs, "/sys/devices/system/cpu/online", 0, KOPEN_RDONLY, 0);
    CHECK(online >= 0);
    CHECK(read_fd(table, online, buffer, sizeof(buffer)) >= 2 && buffer[0] == '0');
    guest_fd_close(table, online);
    KernelStat status;
    CHECK_EQ(kernel_vfs_try_stat(vfs, "/sys/devices/system", 0, &status), 0);
    CHECK_EQ(status.mode, 0040555u);

    CHECK_EQ(kernel_vfs_try_etc_fallback_stat(vfs, "/etc/hosts", &status), 0);
    CHECK_EQ(status.size, 78); // the guest network identity's hosts (core/net/identity.h)
    CHECK_EQ(kernel_vfs_try_etc_fallback_open(vfs, "/etc/passwd", KOPEN_RDONLY), KERNEL_VFS_PASSTHROUGH);
    CHECK_EQ(kernel_vfs_try_etc_fallback_open(vfs, "/usr/hosts", KOPEN_RDONLY), KERNEL_VFS_PASSTHROUGH);
    int hosts = (int)kernel_vfs_try_etc_fallback_open(vfs, "/etc/hosts", KOPEN_RDONLY);
    CHECK(hosts >= 0 && read_fd(table, hosts, buffer, 9) == 9 && !memcmp(buffer, "127.0.0.1", 9));
    guest_fd_close(table, hosts);
}

int main(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    // Standard streams that are host files, which no kernel file system knows how to stat.
    for (int fd = 0; fd < 3; ++fd) guest_fd_install(&table, fd, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    static KernelVfs vfs;
    kernel_vfs_init(&vfs, GUEST_X86_64,
                    KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS | KERNEL_VFS_MOUNT_TMP |
                        KERNEL_VFS_ETC_FALLBACK,
                    NULL, &table, fill_random, pid, ppid);
    char *argv[] = {"/bin/app", NULL};
    kernel_vfs_set_process_info(&vfs, "/bin/app", 1, argv);

    CHECK_EQ(kernel_vfs_try_open(&vfs, "/home/user", 0, KOPEN_RDONLY, 0), KERNEL_VFS_PASSTHROUGH);
    check_tmpfs(&vfs, &table);
    check_procfs(&vfs, &table);
    check_devfs(&vfs, &table);
    check_sysfs_and_etc(&vfs, &table);

    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) guest_fd_close(&table, fd);
    return check_result();
}
