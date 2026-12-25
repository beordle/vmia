// Path resolution across mounts (core/fd/files.c, kernel_path_resolve) through the file system calls:
// symbolic links whose targets lead into another mount, ".." across mount boundaries, loops,
// O_NOFOLLOW, AT_SYMLINK_NOFOLLOW, trailing slashes and magic links. The root and /data are two
// tmpfs instances; /proc is procfs. Then which calls that hold the tables only for reading reach a
// file system that is not KernelFsOps.concurrent (core/fd/files.h, kernel_files_may_use), and
// which paths are left to a file system to walk whole (KERNEL_PATH_WHOLE).

#include "guest_calls.h"
#include "abi/darwin/sandbox.h"
#include "fs/builtin.h"
#include "core/event/kernel_lock.h"
#include "core/instance/instance.h"
#include "personality/darwin/state.h"
#include "personality/darwin/ptable.h"
#include "core/task/policy.h"
#include "core/task/task.h"

#include <stdio.h>

static KernelTmpFs root_fs, data_fs;
static KernelBuiltinMounts vfs;

static void setup(void) {
    guest_calls_init();
    CHECK_EQ(kernel_tmpfs_init(&root_fs), 0);
    CHECK_EQ(kernel_tmpfs_init(&data_fs), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &root_fs, (KernelFsNode){0}, 0) != NULL);
    // The root has no "data" directory: the mount covers the name all the same.
    CHECK(kernel_files_mount(&files, "/data", &kernel_tmpfs_ops, &data_fs, (KernelFsNode){0}, 0) != NULL);
    kernel_builtin_init(&vfs, GUEST_X86_64, KERNEL_BUILTIN_PROC, NULL, &memory, &table, pid, ppid);
    CHECK_EQ(kernel_builtin_mount(&vfs, &files), 0);
}

static void test_late_binfmt_mount(void) {
    static KernelBinfmtMisc registry;
    static Instance instance;
    instance.binfmt = &registry;
    unsigned before = files.fs->mount_count;
    CHECK_EQ(kernel_builtin_join(&vfs, &instance, &files), 0);
    CHECK_EQ(files.fs->mount_count, before + 1);
    CHECK_EQ(kernel_builtin_join(&vfs, &instance, &files), 0);
    CHECK_EQ(files.fs->mount_count, before + 1);
    KernelPath path;
    int error = kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/proc/sys/fs/binfmt_misc/status", 0, &path);
    CHECK_EQ(error, 0);
    if (!error) {
        CHECK(path.mount->ops == &kernel_binfmt_fs_ops && path.mount->fs == &registry);
        kernel_path_release(&path);
    }
}

// Creates `path` with `text` in it, executable.
static void make_file(const char *path, const char *text) {
    int64_t fd = open_path(path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0755);
    CHECK(fd >= 0);
    CHECK_EQ(write_text(fd, text), (int64_t)strlen(text));
    close_fd(fd);
}

// What the file at `path` holds ("" when it does not open).
static const char *contents(const char *path) {
    static char text[256];
    int64_t fd = open_path(path, KOPEN_RDONLY, 0);
    text[0] = 0;
    if (fd >= 0) strcpy(text, read_text(fd, sizeof(text) - 1));
    close_fd(fd);
    return text;
}

static void test_links_across_mounts(void) {
    CHECK_EQ(make_dir("/etc", 0755), 0);
    CHECK_EQ(make_dir("/data/dir", 0755), 0);
    make_file("/data/file", "data");
    make_file("/etc/conf", "conf");
    make_file("/data/dir/f", "inner");

    // An absolute target in another mount, and one from that mount back into the root.
    CHECK_EQ(symlink_at("/data/file", "/etc/link"), 0);
    CHECK(!strcmp(contents("/etc/link"), "data"));
    CHECK_EQ(symlink_at("/etc/conf", "/data/up"), 0);
    CHECK(!strcmp(contents("/data/up"), "conf"));
    // A relative target whose ".." leaves the mount at its root.
    CHECK_EQ(symlink_at("../etc/conf", "/data/rel"), 0);
    CHECK(!strcmp(contents("/data/rel"), "conf"));
    // A link to a directory of another mount, in the middle of a path.
    CHECK_EQ(symlink_at("/data/dir", "/lnkdir"), 0);
    CHECK(!strcmp(contents("/lnkdir/f"), "inner"));
    CHECK(!strcmp(contents("/etc/../lnkdir/./f"), "inner"));
    // ".." after a link goes up from where the link led, as Linux.
    CHECK(!strcmp(contents("/lnkdir/../file"), "data"));
    // A chain of links that crosses mounts twice.
    CHECK_EQ(symlink_at("/lnkdir", "/data/back"), 0);
    CHECK(!strcmp(contents("/data/back/f"), "inner"));

    LinuxStatX86_64 status, target;
    CHECK_EQ(stat_path("/etc/link", &status), 0);
    CHECK_EQ(stat_path("/data/file", &target), 0);
    CHECK(status.st_ino == target.st_ino && status.st_dev == target.st_dev);
    CHECK_EQ(lstat_path("/etc/link", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    int64_t result;
    CHECK(!strcmp(read_link("/etc/link", &result), "/data/file"));
    CHECK_EQ(access_path("/etc/link", 4), 0);

    // execve's loading follows links too.
    KernelFileBytes bytes;
    CHECK_EQ(symlink_at("/data/file", "/prog"), 0);
    CHECK_EQ(kernel_files_load(&files, "/prog", &bytes, NULL), 0);
    CHECK(bytes.size == 4 && !memcmp(bytes.data, "data", 4));
    kernel_file_bytes_release(&bytes);
}

static void test_last_component(void) {
    // O_NOFOLLOW stops at the link; O_PATH with it opens the link itself.
    CHECK_EQ(open_path("/etc/link", KOPEN_RDONLY | KOPEN_NOFOLLOW, 0), -LINUX_ELOOP);
    int64_t fd = open_path("/etc/link", KOPEN_PATH | KOPEN_NOFOLLOW, 0);
    CHECK(fd >= 0);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_fd(fd, &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    close_fd(fd);
    // A link to a directory with a trailing slash is the directory, whether or not stat follows.
    CHECK_EQ(stat_at(CWD, "/lnkdir/", KERNEL_AT_SYMLINK_NOFOLLOW, &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0040000);
    // A link to a file with one is not a directory.
    CHECK_EQ(open_path("/etc/link/", KOPEN_RDONLY, 0), -LINUX_ENOTDIR);
    CHECK_EQ(stat_path("/etc/link/", &status), -LINUX_ENOTDIR);
    // Calls on the name itself never follow it, slash or not.
    CHECK_EQ(unlink_at("/lnkdir/", 0), -LINUX_ENOTDIR);
    CHECK_EQ(remove_dir("/lnkdir/"), -LINUX_ENOTDIR);
    CHECK_EQ(make_dir("/lnkdir", 0755), -LINUX_EEXIST);
    // A dangling link: mkdir does not follow it, open(O_CREAT) creates its target, O_EXCL does not.
    CHECK_EQ(symlink_at("/data/made", "/dangle"), 0);
    CHECK_EQ(make_dir("/dangle", 0755), -LINUX_EEXIST);
    CHECK_EQ(open_path("/dangle", KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644), -LINUX_EEXIST);
    fd = open_path("/dangle", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK_EQ(stat_path("/data/made", &status), 0);
    // Renaming through a link whose target is in another mount crosses mounts.
    CHECK_EQ(rename_at("/lnkdir/f", "/g", 0), -LINUX_EXDEV);
    CHECK_EQ(rename_at("/lnkdir/f", "/data/g", 0), 0);
    CHECK_EQ(rename_at("/data/g", "/lnkdir/f", 0), 0);
    // A hard link of what a link names, with AT_SYMLINK_FOLLOW.
    CHECK_EQ(link_at("/etc/link", "/data/hard", KERNEL_AT_SYMLINK_FOLLOW), 0);
    CHECK(!strcmp(contents("/data/hard"), "data"));
    CHECK_EQ(link_at("/etc/link", "/data/hard2", 0), -LINUX_EXDEV);
}

static void test_directories(void) {
    // The working directory through a link is where the link leads; ".." from it crosses mounts.
    CHECK_EQ(change_dir("/lnkdir"), 0);
    CHECK(!strcmp(cwd(), "/data/dir"));
    CHECK(!strcmp(contents("f"), "inner"));
    CHECK(!strcmp(contents("../file"), "data"));
    CHECK(!strcmp(contents("../../etc/conf"), "conf"));
    CHECK(!strcmp(contents("../../../../etc/conf"), "conf"));
    CHECK_EQ(change_dir(".."), 0);
    CHECK(!strcmp(cwd(), "/data"));
    CHECK_EQ(change_dir(".."), 0);
    CHECK(!strcmp(cwd(), "/"));
    // A directory descriptor in /data: relative paths and links from it.
    int64_t dir = open_path("/data/dir", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dir >= 0);
    int64_t fd = open_at(dir, "../up", KOPEN_RDONLY, 0);
    CHECK(fd >= 0 && !strcmp(read_text(fd, 16), "conf"));
    close_fd(fd);
    fd = open_at(dir, "../../etc/link", KOPEN_RDONLY, 0);
    CHECK(fd >= 0 && !strcmp(read_text(fd, 16), "data"));
    close_fd(fd);
    close_fd(dir);
    CHECK_EQ(change_dir("/etc/link"), -LINUX_ENOTDIR);
}

static void test_loops(void) {
    CHECK_EQ(symlink_at("/data/loop2", "/loop1"), 0);
    CHECK_EQ(symlink_at("/loop1", "/data/loop2"), 0);
    CHECK_EQ(open_path("/loop1", KOPEN_RDONLY, 0), -LINUX_ELOOP);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/loop1/x", &status), -LINUX_ELOOP);
    CHECK_EQ(lstat_path("/loop1", &status), 0);
    CHECK_EQ(symlink_at("self", "/data/self"), 0);
    CHECK_EQ(stat_path("/data/self", &status), -LINUX_ELOOP);
    // 40 links in a row resolve; 41 do not (Linux's MAXSYMLINKS).
    char name[32], target[32];
    for (int i = 1; i <= 41; ++i) {
        snprintf(name, sizeof(name), "/chain%d", i);
        snprintf(target, sizeof(target), (i - 1) % 2 ? "/data/chain%d" : "/chain%d", i - 1);
        if (i % 2) memmove(name + 5, name, strlen(name) + 1), memcpy(name, "/data", 5);
        CHECK_EQ(symlink_at(i == 1 ? "/etc/conf" : target, name), 0);
    }
    CHECK(!strcmp(contents("/chain40"), "conf"));
    CHECK_EQ(open_path("/data/chain41", KOPEN_RDONLY, 0), -LINUX_ELOOP);
}

static void test_magic_links(void) {
    // A link to a magic link opens the open file it names, as the magic link does.
    int64_t fd = open_path("/etc/conf", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    char target[32];
    snprintf(target, sizeof(target), "/proc/self/fd/%d", (int)fd);
    CHECK_EQ(symlink_at(target, "/data/magic"), 0);
    int64_t again = open_path("/data/magic", KOPEN_RDONLY, 0);
    CHECK(again >= 0 && guest_fd_file(&table, (int)again) == guest_fd_file(&table, (int)fd));
    close_fd(again);
    // /proc/self is an ordinary link: its target is a directory of procfs.
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/proc/self/fd", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0040000);
    close_fd(fd);
}

// openat2 (KFILE_OPENAT2): its struct open_how, and walks under RESOLVE_* rules (core/fd/files.h,
// KERNEL_PATH_RESOLVE), from /scope: BENEATH fails with EXDEV where the walk would leave it,
// IN_ROOT takes it as "/", NO_XDEV crosses no mount, NO_SYMLINKS and NO_MAGICLINKS follow none.
static int64_t open_how(int64_t dirfd, const char *path, uint64_t flags, uint64_t mode, uint64_t resolve, uint64_t size) {
    uint64_t how = guest_alloc(32);
    uint64_t *fields = host(how);
    fields[0] = flags, fields[1] = mode, fields[2] = resolve, fields[3] = 0;
    return call(KFILE_OPENAT2, (uint64_t)dirfd, guest_string(path), how, size, 0);
}

static int same_file(int64_t fd, const char *path) {
    LinuxStatX86_64 a, b;
    return fd >= 0 && !stat_fd(fd, &a) && !stat_path(path, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev;
}

enum { BENEATH = 0x08, IN_ROOT = 0x10, NO_XDEV = 0x01, NO_MAGICLINKS = 0x02, NO_SYMLINKS = 0x04, CACHED = 0x20 };

static void check_open(int64_t fd, const char *path) {
    CHECK(same_file(fd, path));
    if (fd >= 0) close_fd(fd);
}

static void test_openat2(void) {
    CHECK_EQ(make_dir("/scope", 0755), 0);
    CHECK_EQ(make_dir("/scope/sub", 0755), 0);
    make_file("/scope/f", "f");
    CHECK_EQ(symlink_at("/etc/conf", "/scope/abs"), 0);
    CHECK_EQ(symlink_at("../etc/conf", "/scope/up"), 0);
    CHECK_EQ(symlink_at("sub/../f", "/scope/rel"), 0);
    CHECK_EQ(symlink_at("/f", "/scope/rooted"), 0);
    int64_t dir = open_path("/scope", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    int64_t root = open_path("/", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dir >= 0 && root >= 0);

    // The struct, as Linux's copy_struct_from_user and build_open_flags take it.
    check_open(open_how(dir, "f", 0, 0, 0, 24), "/scope/f");
    check_open(open_how(dir, "f", 0, 0, 0, 32), "/scope/f"); // a longer one, zero past ours
    CHECK_EQ(open_how(dir, "f", 0, 0, 0, 20), -LINUX_EINVAL);
    CHECK_EQ(open_how(dir, "f", 0, 0, 0, 4097), -LINUX_E2BIG);
    CHECK_EQ(open_how(dir, "f", 0, 0644, 0, 24), -LINUX_EINVAL);      // a mode without O_CREAT
    CHECK_EQ(open_how(dir, "f", 1u << 30, 0, 0, 24), -LINUX_EINVAL);  // an unknown flag
    CHECK_EQ(open_how(dir, "f", 0, 0, 1u << 20, 24), -LINUX_EINVAL);  // an unknown rule
    CHECK_EQ(open_how(dir, "f", 0, 0, BENEATH | IN_ROOT, 24), -LINUX_EINVAL);
    CHECK_EQ(open_how(dir, "f", 0, 0, CACHED, 24), -LINUX_EAGAIN);

    // RESOLVE_BENEATH: inside the scope only.
    check_open(open_how(dir, "sub/../f", 0, 0, BENEATH, 24), "/scope/f");
    check_open(open_how(dir, "rel", 0, 0, BENEATH, 24), "/scope/f");
    CHECK_EQ(open_how(dir, "..", 0, 0, BENEATH, 24), -LINUX_EXDEV);
    CHECK_EQ(open_how(dir, "/scope/f", 0, 0, BENEATH, 24), -LINUX_EXDEV);
    CHECK_EQ(open_how(dir, "abs", 0, 0, BENEATH, 24), -LINUX_EXDEV);
    CHECK_EQ(open_how(dir, "up", 0, 0, BENEATH, 24), -LINUX_EXDEV);

    // RESOLVE_IN_ROOT: the scope is "/", and ".." stays in it.
    check_open(open_how(dir, "/f", 0, 0, IN_ROOT, 24), "/scope/f");
    check_open(open_how(dir, "../../f", 0, 0, IN_ROOT, 24), "/scope/f");
    check_open(open_how(dir, "rooted", 0, 0, IN_ROOT, 24), "/scope/f");
    CHECK_EQ(open_how(dir, "abs", 0, 0, IN_ROOT, 24), -LINUX_ENOENT); // /scope/etc/conf
    CHECK_EQ(open_how(dir, "up", 0, 0, IN_ROOT, 24), -LINUX_ENOENT);
    // The path named the scope itself: the result keeps the node the scope held.
    int64_t self = open_how(dir, ".", 0, 0, IN_ROOT, 24);
    check_open(self, "/scope");

    // RESOLVE_NO_XDEV: no mount crossed, into one or out of one.
    check_open(open_how(root, "etc/conf", 0, 0, NO_XDEV, 24), "/etc/conf");
    CHECK_EQ(open_how(root, "data/file", 0, 0, NO_XDEV, 24), -LINUX_EXDEV);
    int64_t data = open_path("/data", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(open_how(data, "../etc/conf", 0, 0, NO_XDEV, 24), -LINUX_EXDEV);
    CHECK_EQ(open_how(data, "up", 0, 0, NO_XDEV, 24), -LINUX_EXDEV); // a link's target crosses
    close_fd(data);

    // RESOLVE_NO_SYMLINKS, and the magic links: none under NO_MAGICLINKS, none in a scope, and
    // under NO_XDEV only one to a file of the same mount.
    CHECK_EQ(open_how(dir, "rel", 0, 0, NO_SYMLINKS, 24), -LINUX_ELOOP);
    int64_t file = open_path("/scope/f", KOPEN_RDONLY, 0);
    char magic[64];
    snprintf(magic, sizeof(magic), "proc/self/fd/%d", (int)file);
    check_open(open_how(root, magic, 0, 0, 0, 24), "/scope/f");
    CHECK_EQ(open_how(root, magic, 0, 0, NO_MAGICLINKS, 24), -LINUX_ELOOP);
    CHECK_EQ(open_how(root, magic, 0, 0, NO_SYMLINKS, 24), -LINUX_ELOOP);
    CHECK_EQ(open_how(root, magic, 0, 0, BENEATH, 24), -LINUX_EXDEV);
    int64_t fds = open_path("/proc/self/fd", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    snprintf(magic, sizeof(magic), "%d", (int)file);
    CHECK_EQ(open_how(fds, magic, 0, 0, NO_XDEV, 24), -LINUX_EXDEV); // to the root's tmpfs
    int64_t status = open_path("/proc/self/status", KOPEN_RDONLY, 0);
    snprintf(magic, sizeof(magic), "%d", (int)status);
    int64_t same = open_how(fds, magic, 0, 0, NO_XDEV, 24); // to procfs, where the link is
    CHECK(same >= 0);
    if (same >= 0) close_fd(same);
    close_fd(status);
    close_fd(fds);
    close_fd(file);
    close_fd(root);
    close_fd(dir);
}

// A path a call keeps while it sleeps without the tables (KernelPath: a FIFO's open), when another
// thread puts a mount in meanwhile: the table's entries move, and kernel_path_mount finds the
// path's mount where it is now, while kernel_path_release lets go of the node without the table.
static KernelTmpFs moved_fs;

static void test_path_outlives_table_move(void) {
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&files, (int)KERNEL_AT_FDCWD, "/data/dir/f", KERNEL_PATH_FOLLOW, &path), 0);
    const KernelMount *before = path.mount;
    CHECK(!strcmp(before->prefix, "/data") && kernel_path_mount(&path) == before);
    CHECK_EQ(kernel_tmpfs_init(&moved_fs), 0);
    // Longer than /data: it goes in front of it, which moves /data's entry.
    CHECK(kernel_files_mount(&files, "/data/elsewhere", &kernel_tmpfs_ops, &moved_fs, (KernelFsNode){0}, 0) != NULL);
    const KernelMount *now = kernel_path_mount(&path);
    CHECK(now != NULL && now != before && !strcmp(now->prefix, "/data"));
    kernel_path_release(&path);
    CHECK(!strcmp(contents("/data/dir/f"), "inner"));
}

// A file system that is not concurrent: tmpfs's operations, without the flag. /serial is one, and
// /serial/inner a tmpfs again in it.
static KernelTmpFs serial_fs, inner_fs;
static KernelFsOps serial_ops;
// Every process is one of an instance's; this one's has no directory entry cache to journal to.
static Instance instance;
static KernelProcess process = {.instance = &instance};
static KernelTask task = {.process = &process};

// Runs as a KSYS_LOCK_PATH call does, holding the tables only for reading, or no longer.
static void shared(int on) {
    if (on) {
        kernel_current = &task;
        kernel_lock_acquire(&task, KSYS_LOCK_PATH);
        CHECK(kernel_lock_files_shared(&task));
    } else {
        kernel_lock_release(&task);
        kernel_current = NULL;
    }
}

static void test_shared_calls(void) {
    serial_ops = kernel_tmpfs_ops;
    serial_ops.concurrent = 0;
    kernel_locks_init(&process.locks);
    CHECK_EQ(kernel_tmpfs_init(&serial_fs), 0);
    CHECK_EQ(kernel_tmpfs_init(&inner_fs), 0);
    CHECK(kernel_files_mount(&files, "/serial", &serial_ops, &serial_fs, (KernelFsNode){0}, 0) != NULL);
    CHECK(kernel_files_mount(&files, "/serial/inner", &kernel_tmpfs_ops, &inner_fs, (KernelFsNode){0}, 0) != NULL);
    make_file("/serial/file", "serial");
    make_file("/serial/inner/file", "inner");
    CHECK_EQ(symlink_at("/serial/file", "/data/to-serial"), 0);
    CHECK_EQ(symlink_at("../file", "/serial/inner/up"), 0);
    int64_t serial_dir = open_path("/serial", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    int64_t data_dir = open_path("/data", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    int64_t inner_dir = open_path("/serial/inner", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    int64_t serial_file = open_path("/serial/file", KOPEN_RDONLY, 0);
    CHECK(serial_dir >= 0 && data_dir >= 0 && inner_dir >= 0 && serial_file >= 0);

    shared(1);
    LinuxStatX86_64 status;
    // What does not reach /serial runs, mounted beside it or below it.
    CHECK_EQ(stat_path("/etc/conf", &status), 0);
    CHECK_EQ(stat_path("/data/file", &status), 0);
    CHECK_EQ(stat_path("/serial/inner/file", &status), KERNEL_RESTART_EXCLUSIVE); // the walk passes /serial
    CHECK_EQ(stat_at(data_dir, "file", 0, &status), 0);
    CHECK_EQ(stat_at(inner_dir, "file", 0, &status), 0);
    // Its path leads in, or a link's target, a ".." out of a mount below it, a directory of it.
    CHECK_EQ(stat_path("/serial/file", &status), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(stat_path("/data/to-serial", &status), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(lstat_path("/data/to-serial", &status), 0); // the link itself is /data's
    CHECK_EQ(stat_at(inner_dir, "up", 0, &status), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(stat_at(inner_dir, "../file", 0, &status), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(open_at(serial_dir, "file", KOPEN_RDONLY, 0), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(open_path("/serial/new", KOPEN_WRONLY | KOPEN_CREAT, 0644), KERNEL_RESTART_EXCLUSIVE);
    // The name of an open file of it, which only its file system knows.
    char link[32];
    int64_t result;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)serial_file);
    read_link(link, &result);
    CHECK_EQ(result, KERNEL_RESTART_EXCLUSIVE);
    // Nothing was made on the way.
    shared(0);
    CHECK_EQ(stat_path("/serial/new", &status), -LINUX_ENOENT);

    // Holding the tables alone, as the dispatcher runs them again, they do.
    CHECK_EQ(stat_path("/serial/file", &status), 0);
    CHECK_EQ(stat_path("/data/to-serial", &status), 0);
    CHECK(!strcmp(contents("/serial/inner/up"), "serial"));
    int64_t fd = open_at(serial_dir, "file", KOPEN_RDONLY, 0);
    CHECK(fd >= 0 && !strcmp(read_text(fd, 16), "serial"));
    close_fd(fd);
    CHECK(!strcmp(read_link(link, &result), "/serial/file"));

    // A working directory in it sends back every relative path, and getcwd only when it must ask.
    CHECK_EQ(change_dir("/serial"), 0);
    shared(1);
    CHECK_EQ(stat_path("file", &status), KERNEL_RESTART_EXCLUSIVE);
    CHECK_EQ(stat_path("/etc/conf", &status), 0);
    CHECK(!strcmp(cwd(), "/serial"));
    shared(0);
    CHECK_EQ(change_dir("/"), 0);
    close_fd(serial_file);
    close_fd(inner_dir);
    close_fd(data_dir);
    close_fd(serial_dir);
}

// A file system that walks a path of several components itself (KernelFsOps.open_whole and
// stat_whole, core/fd/files.c "Whole paths"): tmpfs's operations, and those two refusing any link
// on the way as a host's openat2 with RESOLVE_NO_SYMLINKS does. /whole is one.
static KernelTmpFs whole_fs, below_fs;
static KernelFsOps whole_ops;
static char whole_asked[KERNEL_PATH_MAX];
static int whole_calls;

// 0 when no component of `path` is a link, else KERNEL_FS_WALK, or what the path is (-ENOENT,
// -ENOTDIR). The last may be one: itself with `link_ok`, else KERNEL_FS_LINK with its target in
// *link (KERNEL_FS_WALK without `link`).
static int no_links(KernelFsNode dir, const char *path, int link_ok, KernelFsLink *link) {
    ++whole_calls;
    snprintf(whole_asked, sizeof(whole_asked), "%s", path);
    char prefix[KERNEL_PATH_MAX];
    for (const char *end = path;; ++end) {
        end += strcspn(end, "/");
        memcpy(prefix, path, (size_t)(end - path));
        prefix[end - path] = 0;
        KernelStat status;
        int error = kernel_tmpfs_ops.stat(&whole_fs, dir, prefix, 1, &status);
        if (error) return error;
        uint32_t type = status.mode & 0170000;
        if (type == 0120000 && !(link_ok && !*end)) {
            if (*end || !link) return KERNEL_FS_WALK;
            int64_t length = kernel_tmpfs_ops.readlink(&whole_fs, dir, prefix, link->target, sizeof(link->target) - 1);
            if (length < 0) return KERNEL_FS_WALK;
            link->target[length] = 0;
            link->length = (size_t)length;
            return KERNEL_FS_LINK;
        }
        if (!*end) return 0;
        if (type != 0040000) return -LINUX_ENOTDIR;
    }
}

static int whole_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                      KernelFsLink *link) {
    int error = no_links(dir, path, (kflags & (KOPEN_PATH | KOPEN_NOFOLLOW)) == (KOPEN_PATH | KOPEN_NOFOLLOW),
                         kflags & KOPEN_NOFOLLOW ? NULL : link);
    return error ? error : kernel_tmpfs_ops.open(fs, dir, path, kflags, 0, NULL, out);
}

static int whole_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                      KernelFsLink *link) {
    int error = no_links(dir, path, nofollow, link);
    return error ? error : kernel_tmpfs_ops.stat(fs, dir, path, nofollow, out);
}

static void test_whole_paths(void) {
    whole_ops = kernel_tmpfs_ops;
    whole_ops.open_whole = whole_open;
    whole_ops.stat_whole = whole_stat;
    CHECK_EQ(kernel_tmpfs_init(&whole_fs), 0);
    CHECK_EQ(kernel_tmpfs_init(&below_fs), 0);
    CHECK(kernel_files_mount(&files, "/whole", &whole_ops, &whole_fs, (KernelFsNode){0}, 0) != NULL);
    CHECK_EQ(make_dir("/whole/a", 0755), 0);
    CHECK_EQ(make_dir("/whole/a/b", 0755), 0);
    CHECK_EQ(make_dir("/whole/a/m", 0755), 0);
    make_file("/whole/a/b/f", "deep");
    CHECK_EQ(symlink_at("b", "/whole/a/link"), 0);
    CHECK(kernel_files_mount(&files, "/whole/a/m", &kernel_tmpfs_ops, &below_fs, (KernelFsNode){0}, 0) != NULL);
    make_file("/whole/a/m/g", "below");

    // A deep path: the file system walks the rest of it in one call.
    whole_calls = 0;
    CHECK(!strcmp(contents("/whole/a/b/f"), "deep"));
    CHECK_EQ(whole_calls, 1);
    CHECK(!strcmp(whole_asked, "a/b/f"));
    // What it finds missing, or not a directory, is the open's answer.
    whole_calls = 0;
    CHECK_EQ(open_path("/whole/a/b/none", KOPEN_RDONLY, 0), -LINUX_ENOENT);
    CHECK_EQ(open_path("/whole/a/b/f/", KOPEN_RDONLY, 0), -LINUX_ENOTDIR);
    CHECK_EQ(whole_calls, 2);
    // A link on the way: core/ walks by component and follows it.
    CHECK(!strcmp(contents("/whole/a/link/f"), "deep"));
    // A link at the end: the file system reads it, and core/ follows it from where it is, whole
    // again, its ".." on the path the file system walked.
    CHECK_EQ(symlink_at("b/f", "/whole/a/to-f"), 0);
    CHECK_EQ(symlink_at("../b/f", "/whole/a/b/up-f"), 0);
    CHECK_EQ(symlink_at("up-f", "/whole/a/b/chain"), 0);
    CHECK_EQ(symlink_at("/whole/a/b/f", "/whole/a/b/absolute"), 0);
    CHECK_EQ(symlink_at("../m/g", "/whole/a/b/into-mount"), 0);
    whole_calls = 0;
    CHECK(!strcmp(contents("/whole/a/to-f"), "deep"));
    CHECK_EQ(whole_calls, 2);
    CHECK(!strcmp(whole_asked, "a/b/f"));
    whole_calls = 0;
    CHECK(!strcmp(contents("/whole/a/b/chain"), "deep"));
    CHECK_EQ(whole_calls, 3);
    CHECK(!strcmp(contents("/whole/a/b/absolute"), "deep"));
    CHECK(!strcmp(contents("/whole/a/b/into-mount"), "below"));
    LinuxStatX86_64 linked;
    CHECK_EQ(stat_path("/whole/a/b/up-f", &linked), 0);
    CHECK_EQ(linked.st_mode & 0170000, 0100000);
    CHECK_EQ(stat_path("/whole/a/b/up-f/", &linked), -LINUX_ENOTDIR);
    // A link to itself is a loop, found by the walk once the links run out.
    CHECK_EQ(symlink_at("loop", "/whole/a/loop"), 0);
    CHECK_EQ(open_path("/whole/a/loop", KOPEN_RDONLY, 0), -LINUX_ELOOP);
    CHECK_EQ(stat_path("/whole/a/loop", &linked), -LINUX_ELOOP);
    // A mount on the way is never in what the file system is given.
    whole_calls = 0;
    CHECK(!strcmp(contents("/whole/a/m/g"), "below"));
    CHECK_EQ(whole_calls, 0);
    // "..": by component, then whole again after it.
    whole_calls = 0;
    CHECK(!strcmp(contents("/whole/a/../a/b/f"), "deep"));
    CHECK_EQ(whole_calls, 1);
    CHECK(!strcmp(whole_asked, "a/b/f"));
    // stat: a link itself without following it, what it names with.
    LinuxStatX86_64 status;
    CHECK_EQ(lstat_path("/whole/a/link", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    CHECK_EQ(stat_path("/whole/a/link", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0040000);
    CHECK_EQ(stat_path("/whole/a/b/f", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0100000);
    CHECK_EQ(stat_path("/whole/a/b/none", &status), -LINUX_ENOENT);
    // Making a file is never whole: its directory and owner are core/'s to check.
    whole_calls = 0;
    int64_t fd = open_path("/whole/a/b/new", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK_EQ(whole_calls, 0);
}

static unsigned tree_calls, lookup_calls;

static int count_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    ++lookup_calls;
    return kernel_tmpfs_ops.lookup(fs, dir, name, out, child);
}

static int access_tree(void *fs, const char *name, unsigned flags, KernelStat *out, char *redirect) {
    (void)flags;
    (void)redirect;
    ++tree_calls;
    if (!strcmp(name, "etc/absent")) return -LINUX_ENOENT;
    if (strcmp(name, "etc/conf")) return KERNEL_FS_WALK;
    return kernel_tmpfs_ops.stat(fs, (KernelFsNode){0}, name, 1, out);
}

// Emulate a root tree server. Real links remain in tmpfs for a fallback
// walk and the final hop through the /data mount always uses that walk.
static int redirect_tree(void *fs, const char *name, unsigned flags, KernelStat *out, char *redirect) {
    (void)out;
    if (flags || !redirect) return KERNEL_FS_WALK;
    int64_t n = kernel_tmpfs_ops.readlink(fs, (KernelFsNode){0}, name, redirect, KERNEL_PATH_MAX);
    if (n <= 0 || n >= KERNEL_PATH_MAX) return KERNEL_FS_WALK;
    redirect[n] = 0;
    ++tree_calls;
    return KERNEL_FS_LINK;
}

static int redirect_open(void *fs, const char *name, uint64_t flags, KernelOpened *out, char *redirect) {
    (void)out;
    if (flags & KOPEN_NOFOLLOW) return KERNEL_FS_WALK;
    return redirect_tree(fs, name, 0, NULL, redirect);
}

static void test_tree_redirects(KernelMount *root) {
    LinuxStatX86_64 st;
    root->stat_tree = redirect_tree;
    root->open_tree = redirect_open;
    tree_calls = 0;
    CHECK_EQ(stat_path("/etc/link", &st), 0);
    CHECK_EQ(st.st_size, 4);
    CHECK(!strcmp(contents("/etc/link"), "data"));
    CHECK_EQ(tree_calls, 2);
    CHECK_EQ(lstat_path("/etc/link", &st), 0);
    CHECK_EQ(st.st_mode & 0170000, 0120000);
    CHECK_EQ(open_path("/etc/link", KOPEN_NOFOLLOW, 0), -LINUX_ELOOP);
    CHECK_EQ(tree_calls, 2);
    CHECK_EQ(stat_path("/etc/link/", &st), -LINUX_ENOTDIR);
    CHECK_EQ(open_path("/etc/link/", KOPEN_RDONLY, 0), -LINUX_ENOTDIR);

    char target[64] = "/data/up", path[64];
    for (unsigned i = 1; i <= KERNEL_LINKS_MAX; ++i) {
        snprintf(path, sizeof(path), "/etc/hop-%u", i);
        CHECK_EQ(symlink_at(target, path), 0);
        if (i == KERNEL_LINKS_MAX - 1) {
            CHECK_EQ(stat_path(path, &st), 0);
            CHECK(!strcmp(contents(path), "conf"));
        }
        strcpy(target, path);
    }
    CHECK_EQ(stat_path(path, &st), -LINUX_ELOOP);
    CHECK_EQ(open_path(path, KOPEN_RDONLY, 0), -LINUX_ELOOP);
    root->open_tree = NULL;
    root->stat_tree = NULL;
}

static int deny_access(void *fs, KernelFsNode dir, const char *name, int nofollow, unsigned mode) {
    (void)fs;
    (void)dir;
    (void)nofollow;
    // The walk asks for search permission in each directory too (KERNEL_ACCESS_LOOKUP): the mode decides.
    if (mode & KERNEL_ACCESS_LOOKUP) return KERNEL_FS_ACCESS_BY_MODE;
    CHECK_EQ(mode, R_OK_);
    CHECK(!strcmp(name, "conf"));
    return -LINUX_EACCES;
}

static void test_access_tree(void) {
    KernelMount *root = NULL;
    for (size_t i = 0; i < files.fs->mount_count; ++i)
        if (!strcmp(files.fs->mounts[i].prefix, "/")) root = &files.fs->mounts[i];
    CHECK(root);
    if (!root) return;
    test_tree_redirects(root);
    KernelFsOps counted = kernel_tmpfs_ops;
    counted.lookup = count_lookup;
    root->ops = &counted;
    root->stat_tree = access_tree;
    tree_calls = lookup_calls = 0;
    CHECK_EQ(access_path("/etc/conf", R_OK_), 0);
    CHECK_EQ(access_path("/etc/conf/", R_OK_), -LINUX_ENOTDIR);
    CHECK_EQ(access_path("/etc/absent", X_OK_), -LINUX_ENOENT);
    CHECK_EQ(tree_calls, 3);
    CHECK_EQ(lookup_calls, 0);
    CHECK_EQ(access_path("/lnkdir/f", R_OK_), 0);
    // Filesystems that decide access must still see the parent and basename.
    counted.access = deny_access;
    tree_calls = 0;
    CHECK_EQ(access_path("/etc/conf", R_OK_), -LINUX_EACCES);
    CHECK_EQ(tree_calls, 0);
    root->stat_tree = NULL;
    root->ops = &kernel_tmpfs_ops;
}

static void test_container_resolution(void) {
    static const char base[] = "/Users/test/Library/Containers/com.example.app/Data";
    static const char file[] = "/Users/test/Library/Containers/com.example.app/Data/value";
    CHECK_EQ(make_dir("/Users", 0755), 0);
    CHECK_EQ(make_dir("/Users/test", 0755), 0);
    CHECK_EQ(make_dir("/Users/test/Library", 0755), 0);
    CHECK_EQ(make_dir("/Users/test/Library/Containers", 0755), 0);
    CHECK_EQ(make_dir("/Users/test/Library/Containers/com.example.app", 0755), 0);
    CHECK_EQ(make_dir(base, 0755), 0);
    make_file(file, "private");
    CHECK_EQ(symlink_at(file, "/data/alias"), 0);
    int64_t dirfd = open_path(base, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dirfd >= 0);

    struct { KernelPidTable table; KernelDarwinProcessArea darwin; } *memory = calloc(1, sizeof(*memory));
    if (!memory) abort();
    KernelPidTable *records = &memory->table;
    KernelProcessTable processes;
    kernel_ptable_format(records);
    kernel_ptable_darwin_format(records, &memory->darwin);
    kernel_ptable_attach(&processes, records, NULL, NULL);
    kernel_ptable_darwin_attach(&processes);
    CHECK_EQ(kernel_ptable_add_process(&processes, 42, 0, 17, 0, 0, "/bin/app"), 42);
    records->flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
    memory->darwin.sandbox_schema = DARWIN_SANDBOX_MACOS_25A362;
    kernel_ptable_set_darwin_platform(&processes, 42, 1);
    CHECK_EQ(kernel_ptable_register_darwin_container(&processes, 42, 0, base), 0);
    KernelLeaseTable leases = {0};
    kernel_lease_format(&leases);
    instance.leases = &leases;
    instance.processes = &processes;
    process.pid = 42;
    process.personality = &kernel_darwin_personality;
    kernel_current = &task;
    CHECK_EQ(open_path(file, KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(open_path("/data/alias", KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(open_at(dirfd, "value", KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(rename_at("/Users/test/Library/Containers/com.example.app", "/Users/test/moved", 0), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_add_process(&processes, 43, 42, 17, 0, 0, "/bin/issuer"), 43);
    kernel_ptable_finish_darwin_exec(&processes, 43, 0, NULL, 0, NULL, 0, NULL, "com.apple.secinitd", NULL, 0, 0);
    kernel_ptable_set_darwin_platform(&processes, 43, 1);
    kernel_ptable_finish_darwin_exec(&processes, 42, 0, NULL, 0, NULL, 0, NULL, "com.example.app", NULL, 0, 0);
    kernel_ptable_set_darwin_platform(&processes, 42, 1);
    KernelPidRecord target;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&processes, 42, &target, &state), 0);
    static const char token[KERNEL_DARWIN_CONTAINER_TOKEN] = "0123456789abcdef0123456789abcdef";
    CHECK_EQ(kernel_ptable_issue_darwin_container(&processes, 43, 42, kernel_darwin_process_version(&target, &state),
                                                 base, token), 0);
    CHECK_EQ(open_path(file, KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&processes, 42, token, 100), 0);
    int64_t fd = open_path("/data/alias", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    if (fd >= 0) close_fd(fd);
    CHECK_EQ(kernel_ptable_release_darwin_container(&processes, 42, 100), 0);
    CHECK_EQ(open_at(dirfd, "value", KOPEN_RDONLY, 0), -LINUX_EPERM);
    kernel_current = NULL;
    process.personality = NULL;
    instance.processes = NULL;
    instance.leases = NULL;
    free(records);
    close_fd(dirfd);
}

// A process's own policy (core/policy.h): each call asks, of the file it is about and by its name,
// before it does the thing, and only what was refused fails.
static struct { KernelPolicyFileOp refuse; int asked; } policy;

static int policy_file(KernelProcess *asking, KernelPolicyFileOp op, const KernelPolicyFile *file) {
    CHECK(asking == &process);
    if (op != policy.refuse) return 0;
    if (!file->path) return 1; // not every file
    ++policy.asked;
    return !strcmp(file->path, "/policy/held") || !strcmp(file->path, "/policy/new");
}

static int policy_operation(KernelProcess *asking, KernelPolicyOp op) {
    CHECK(asking == &process);
    return op == KERNEL_POLICY_SETUGID;
}

static int policy_walk(KernelProcess *asking, uint32_t uid, const char *path) {
    (void)asking, (void)uid;
    return strcmp(path, "/policy/walled") ? 0 : -LINUX_EPERM;
}

static int64_t chmod_path(const char *path, uint32_t mode) {
    return call(KFILE_FCHMODAT, CWD, guest_string(path), mode, 0, 0);
}

static void test_policy(void) {
    static const KernelPolicy rules = {.file = policy_file, .operation = policy_operation, .walk = policy_walk};
    static const KernelPersonality personality = {.name = "test", .policy = &rules};
    CHECK_EQ(make_dir("/policy", 0755), 0);
    make_file("/policy/held", "held");
    make_file("/policy/free", "free");
    make_file("/policy/walled", "walled");
    KernelLeaseTable leases = {0};
    kernel_lease_format(&leases);
    instance.leases = &leases;
    process.personality = &personality;
    kernel_current = &task;

    policy.refuse = KERNEL_POLICY_READ_DATA;
    CHECK_EQ(open_path("/policy/held", KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(policy.asked, 1);
    int64_t fd = open_path("/policy/held", KOPEN_WRONLY, 0);
    CHECK(fd >= 0);
    close_fd(fd);
    fd = open_path("/policy/free", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    close_fd(fd);
    policy.refuse = KERNEL_POLICY_WRITE_DATA;
    CHECK_EQ(open_path("/policy/held", KOPEN_RDWR, 0), -LINUX_EPERM);
    policy.refuse = KERNEL_POLICY_CREATE;
    CHECK_EQ(open_path("/policy/new", KOPEN_WRONLY | KOPEN_CREAT, 0644), -LINUX_EPERM);
    CHECK_EQ(make_dir("/policy/new", 0755), -LINUX_EPERM);
    CHECK_EQ(symlink_at("free", "/policy/new"), -LINUX_EPERM);
    CHECK_EQ(link_at("/policy/free", "/policy/new", 0), -LINUX_EPERM);
    CHECK_EQ(rename_at("/policy/free", "/policy/new", 0), -LINUX_EPERM);
    policy.refuse = KERNEL_POLICY_UNLINK;
    CHECK_EQ(unlink_at("/policy/held", 0), -LINUX_EPERM);
    CHECK_EQ(rename_at("/policy/held", "/policy/other", 0), -LINUX_EPERM);
    policy.refuse = KERNEL_POLICY_WRITE_MODE;
    CHECK_EQ(chmod_path("/policy/held", 0600), -LINUX_EPERM);
    CHECK_EQ(chmod_path("/policy/free", 0600), 0);
    policy.refuse = KERNEL_POLICY_WRITE_TIMES;
    CHECK_EQ(set_times("/policy/held", 1, 1, 0), -LINUX_EPERM);
    CHECK_EQ(set_times("/policy/free", 1, 1, 0), 0);

    policy.refuse = KERNEL_POLICY_EXEC; // asked by none of the calls below
    CHECK_EQ(open_path("/policy/walled", KOPEN_RDONLY, 0), -LINUX_EPERM);
    CHECK_EQ(chmod_path("/policy/free", 04755), -LINUX_EPERM);
    fd = open_path("/policy/new", KOPEN_WRONLY | KOPEN_CREAT, 04755); // made, without the bit
    LinuxStatX86_64 status;
    CHECK_EQ(stat_fd(fd, &status), 0);
    CHECK_EQ(status.st_mode & 07777, 0755);
    close_fd(fd);

    process.personality = NULL; // and Linux's own processes are asked of nothing
    CHECK_EQ(unlink_at("/policy/held", 0), 0);
    CHECK_EQ(unlink_at("/policy/walled", 0), 0);
    kernel_current = NULL;
    instance.leases = NULL;
}

int main(void) {
    setup();
    test_late_binfmt_mount();
    test_links_across_mounts();
    test_access_tree();
    test_last_component();
    test_directories();
    test_loops();
    test_magic_links();
    test_openat2();
    test_path_outlives_table_move();
    test_shared_calls();
    test_whole_paths();
    test_container_resolution();
    test_policy();
    guest_fd_table_close_all(&table);
    return check_result();
}
