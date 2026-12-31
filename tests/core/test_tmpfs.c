// tmpfs (core/fs/tmpfs.c) as a guest sees it: mounted at /tmp, next to /proc, in a mount table
// whose root is another tmpfs, and driven through core's file system calls (core/fd/sys_file.h).
// The first case is the guest smoke test's check_filesystem (tests/linux/smoke.c), call for call.

#include "core/task/cred.h"
#include "guest_calls.h"
#include "core/event/pipe.h"
#include "core/fd/sys_file.h"
#include "fs/builtin.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static KernelTmpFs root_fs;
static KernelBuiltinMounts vfs;

// ---- Setup ------------------------------------------------------------------------------------

static void setup(void) {
    guest_calls_init();
    CHECK_EQ(kernel_tmpfs_init(&root_fs), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &root_fs, (KernelFsNode){0}, 0) != NULL);
    kernel_builtin_init(&vfs, GUEST_X86_64, KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_TMP, NULL,
                        &memory, &table, pid, ppid);
    char *argv[] = {"/bin/app", NULL};
    kernel_builtin_set_process_info(&vfs, "/bin/app", 1, argv);
    CHECK_EQ(kernel_builtin_mount(&vfs, &files), 0);
}

// ---- Cases ------------------------------------------------------------------------------------

// tests/linux/smoke.c, check_filesystem, with mkdtemp's mkdir.
static void test_smoke_sequence(void) {
    const char *base = "/tmp/smoke.AbC123";
    LinuxStatX86_64 status;
    int64_t result;
    CHECK_EQ(make_dir(base, 0700), 0);
    CHECK_EQ(change_dir(base), 0);
    CHECK(!strcmp(cwd(), base));

    int64_t fd = open_path("file", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0640);
    CHECK(fd >= 0);
    CHECK_EQ(write_text(fd, "hello world"), 11);
    char buffer[32] = {0};
    CHECK_EQ(pread_text(fd, buffer, 5, 6), 5); // pread
    CHECK(!memcmp(buffer, "world", 5));
    uint64_t upper = guest_string("W");
    CHECK_EQ(call(KFILE_PWRITE, (uint64_t)fd, upper, 1, 6, 0), 1); // pwrite
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text(fd, 11), "hello World"));
    CHECK_EQ(call(KFILE_FTRUNCATE, (uint64_t)fd, 5, 0, 0, 0), 0); // ftruncate
    CHECK_EQ(stat_fd(fd, &status), 0);
    CHECK_EQ(status.st_size, 5);
    CHECK_EQ(status.st_mode, 0100640); // create-mode
    CHECK_EQ(call(KFILE_FCHMOD, (uint64_t)fd, 0600, 0, 0, 0), 0); // fchmod
    CHECK_EQ(stat_path("file", &status), 0);
    CHECK_EQ(status.st_mode & 0777, 0600);
    char fd_path[64], expected[128];
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", (int)fd); // proc-fd
    snprintf(expected, sizeof(expected), "%s/file", base);
    CHECK(!strcmp(read_link(fd_path, &result), expected));
    CHECK_EQ(result, (int64_t)strlen(expected));
    CHECK_EQ(open_path("file", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600), -LINUX_EEXIST); // create-exclusive

    CHECK_EQ(make_dir("dir", 0755), 0); // mkdir
    CHECK_EQ(stat_path("dir", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0040000);
    CHECK_EQ(symlink_at("../file", "dir/link"), 0); // symlink
    CHECK(!strcmp(read_link("dir/link", &result), "../file"));
    CHECK_EQ(result, 7);
    CHECK_EQ(stat_path("dir/link", &status), 0); // follow
    CHECK_EQ(status.st_mode & 0170000, 0100000);
    CHECK_EQ(status.st_size, 5);
    CHECK_EQ(lstat_path("dir/link", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    int64_t directory = open_path("dir", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(directory >= 0);
    int64_t inside = open_at(directory, "link", KOPEN_RDONLY, 0); // openat
    CHECK(inside >= 0);
    CHECK(!strcmp(read_text(inside, 5), "hello"));
    close_fd(inside);
    CHECK_EQ(call(KFILE_FCHDIR, (uint64_t)directory, 0, 0, 0, 0), 0); // fchdir
    CHECK(!strncmp(cwd(), base, strlen(base)) && !strcmp(cwd() + strlen(base), "/dir"));
    CHECK_EQ(change_dir(".."), 0);
    close_fd(directory);
    CHECK_EQ(link_at("file", "hard", 0), 0); // link
    CHECK_EQ(stat_path("hard", &status), 0);
    CHECK_EQ(status.st_nlink, 2);
    CHECK_EQ(rename_at("hard", "dir/moved", 0), 0); // rename
    CHECK_EQ(access_path("dir/moved", F_OK_), 0);
    CHECK_EQ(access_path("hard", F_OK_), -LINUX_ENOENT);
    CHECK_EQ(count_entries("."), 4); // readdir: . .. file dir
    CHECK_EQ(count_entries("dir"), 4); // . .. link moved
    CHECK_EQ(set_times("file", 1000000000, 1234567890, 500), 0); // utimensat
    CHECK_EQ(stat_path("file", &status), 0);
    CHECK_EQ(status.st_mtime_sec, 1234567890);
    CHECK_EQ(status.st_mtime_nsec, 500);
    CHECK_EQ(access_path("file", R_OK_ | W_OK_), 0); // access
    CHECK_EQ(access_path(".", X_OK_), 0);
    CHECK_EQ(remove_dir("dir"), -LINUX_ENOTEMPTY); // rmdir-nonempty
    CHECK_EQ(unlink_at("dir", 0), -LINUX_EISDIR); // unlink-directory
    CHECK_EQ(open_path("file/", KOPEN_RDONLY, 0), -LINUX_ENOTDIR); // trailing-slash
    CHECK_EQ(unlink_at("dir/link", 0), 0); // cleanup
    CHECK_EQ(unlink_at("dir/moved", 0), 0);
    CHECK_EQ(remove_dir("dir"), 0);
    CHECK_EQ(unlink_at("file", 0), 0);
    CHECK_EQ(change_dir("/"), 0);
    CHECK_EQ(remove_dir(base), 0);
    close_fd(fd);
    CHECK_EQ(count_entries("/tmp"), 2);
}

// /dev/sysgenid (core/fs/kernfs.h): there for whoever looks, and one more after a restore.
static uint32_t read_generation(int64_t fd) {
    uint32_t value = UINT32_MAX;
    CHECK_EQ(pread_text(fd, (char *)&value, sizeof(value), 0), (int64_t)sizeof(value));
    return value;
}

static void test_sysgenid(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(kernel_devfs_restored(&vfs.dev), 0); // nobody has looked: nothing to tell
    CHECK_EQ(stat_path("/dev/sysgenid", &status), 0);
    CHECK_EQ(status.st_mode, 0100444);
    CHECK_EQ(status.st_uid, 0);
    CHECK_EQ(status.st_size, 4);
    int64_t fd = open_path("/dev/sysgenid", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    CHECK_EQ(read_generation(fd), 0);
    CHECK_EQ(kernel_devfs_restored(&vfs.dev), 0);
    CHECK_EQ(read_generation(fd), 1); // the open file's
    close_fd(fd);
    fd = open_path("/dev/sysgenid", KOPEN_RDONLY, 0);
    CHECK_EQ(read_generation(fd), 1);
    close_fd(fd);
}

static void test_links_and_unlinked_files(void) {
    LinuxStatX86_64 first, second, by_fd;
    int64_t result;
    int64_t fd = open_path("/tmp/a", KOPEN_RDWR | KOPEN_CREAT, 0644);
    CHECK_EQ(write_text(fd, "data"), 4);
    CHECK_EQ(link_at("/tmp/a", "/tmp/b", 0), 0);
    CHECK_EQ(link_at("/tmp/a", "/tmp/b", 0), -LINUX_EEXIST);
    CHECK_EQ(stat_path("/tmp/a", &first), 0);
    CHECK_EQ(stat_path("/tmp/b", &second), 0);
    CHECK_EQ(first.st_ino, second.st_ino);
    CHECK_EQ(first.st_dev, second.st_dev);
    CHECK_EQ(first.st_nlink, 2);
    // Every name is one file: what one writes the other reads.
    int64_t other = open_path("/tmp/b", KOPEN_RDONLY, 0);
    CHECK(!strcmp(read_text(other, 16), "data"));
    close_fd(other);
    // A directory has no hard links; a link to a symbolic link is one to the link unless followed.
    CHECK_EQ(make_dir("/tmp/d", 0755), 0);
    CHECK_EQ(link_at("/tmp/d", "/tmp/e", 0), -LINUX_EPERM);
    CHECK_EQ(symlink_at("a", "/tmp/s"), 0);
    CHECK_EQ(link_at("/tmp/s", "/tmp/s2", 0), 0);
    CHECK_EQ(lstat_path("/tmp/s2", &second), 0);
    CHECK_EQ(second.st_mode & 0170000, 0120000);
    CHECK_EQ(link_at("/tmp/s", "/tmp/s3", KERNEL_AT_SYMLINK_FOLLOW), 0);
    CHECK_EQ(lstat_path("/tmp/s3", &second), 0);
    CHECK_EQ(second.st_ino, first.st_ino);
    CHECK_EQ(second.st_nlink, 3);

    // An unlinked file that is open keeps working, with no links and its old path, deleted.
    CHECK_EQ(unlink_at("/tmp/a", 0), 0);
    CHECK_EQ(unlink_at("/tmp/b", 0), 0);
    CHECK_EQ(unlink_at("/tmp/s3", 0), 0);
    CHECK_EQ(stat_fd(fd, &by_fd), 0);
    CHECK_EQ(by_fd.st_nlink, 0);
    CHECK_EQ(write_text(fd, "+more"), 5);
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text(fd, 16), "data+more"));
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)fd);
    CHECK(!strcmp(read_link(link, &result), "/tmp/a (deleted)"));
    close_fd(fd);
    CHECK_EQ(unlink_at("/tmp/s", 0), 0);
    CHECK_EQ(unlink_at("/tmp/s2", 0), 0);
    CHECK_EQ(remove_dir("/tmp/d"), 0);
}

static void test_symbolic_links(void) {
    LinuxStatX86_64 status;
    int64_t result;
    CHECK_EQ(make_dir("/tmp/l", 0755), 0);
    CHECK_EQ(make_dir("/tmp/l/sub", 0755), 0);
    int64_t fd = open_path("/tmp/l/sub/file", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK_EQ(write_text(fd, "x"), 1);
    close_fd(fd);
    // Relative targets go from the link's directory, through ".." and other links.
    CHECK_EQ(symlink_at("sub", "/tmp/l/to-sub"), 0);
    CHECK_EQ(symlink_at("../to-sub/./file", "/tmp/l/sub/deep"), 0);
    CHECK_EQ(stat_path("/tmp/l/to-sub/deep", &status), 0);
    CHECK_EQ(status.st_size, 1);
    CHECK_EQ(stat_path("/tmp/l/to-sub/file", &status), 0);
    // Absolute targets go through where tmpfs is mounted: back into it, or out of it.
    CHECK_EQ(symlink_at("/tmp/l/sub/file", "/tmp/l/absolute"), 0);
    CHECK_EQ(stat_path("/tmp/l/absolute", &status), 0);
    CHECK_EQ(status.st_size, 1);
    CHECK_EQ(symlink_at("/tmp/../tmp/l/sub", "/tmp/l/around"), 0);
    CHECK_EQ(stat_path("/tmp/l/around/file", &status), 0);
    CHECK_EQ(symlink_at("../../etc/passwd", "/tmp/l/out"), 0);
    CHECK_EQ(stat_path("/tmp/l/out", &status), -LINUX_ENOENT);
    CHECK_EQ(lstat_path("/tmp/l/out", &status), 0);
    CHECK_EQ(status.st_size, 16);
    // A directory through a link, and a link's target that ends in "/".
    CHECK_EQ(symlink_at("sub/", "/tmp/l/slash"), 0);
    CHECK_EQ(stat_path("/tmp/l/slash", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0040000);
    CHECK_EQ(symlink_at("sub/file/", "/tmp/l/not-dir"), 0);
    CHECK_EQ(stat_path("/tmp/l/not-dir", &status), -LINUX_ENOTDIR);
    // Loops, O_NOFOLLOW, and creating through a dangling link.
    CHECK_EQ(symlink_at("loop", "/tmp/l/loop"), 0);
    CHECK_EQ(stat_path("/tmp/l/loop", &status), -LINUX_ELOOP);
    CHECK_EQ(open_path("/tmp/l/absolute", KOPEN_RDONLY | KOPEN_NOFOLLOW, 0), -LINUX_ELOOP);
    fd = open_path("/tmp/l/absolute", KOPEN_PATH | KOPEN_NOFOLLOW, 0);
    CHECK(fd >= 0);
    CHECK_EQ(stat_fd(fd, &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    CHECK_EQ(transfer(fd, guest_alloc(8), 8, 0), -LINUX_EBADF); // O_PATH neither reads nor writes
    close_fd(fd);
    CHECK_EQ(symlink_at("sub/made", "/tmp/l/dangling"), 0);
    CHECK_EQ(open_path("/tmp/l/dangling", KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644), -LINUX_EEXIST);
    fd = open_path("/tmp/l/dangling", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK_EQ(stat_path("/tmp/l/sub/made", &status), 0);
    CHECK_EQ(symlink_at("x", "/tmp/l/sub"), -LINUX_EEXIST);
    CHECK_EQ(make_dir("/tmp/l/dangling", 0755), -LINUX_EEXIST);
    CHECK(!strcmp(read_link("/tmp/l/sub", &result), ""));
    CHECK_EQ(result, -LINUX_EINVAL);
    // A link's own mode does not change.
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/tmp/l/absolute"), 0600, 0, 0), 0);
    CHECK_EQ(lstat_path("/tmp/l/absolute", &status), 0);
    CHECK_EQ(status.st_mode, 0120777);
    CHECK_EQ(stat_path("/tmp/l/sub/file", &status), 0);
    CHECK_EQ(status.st_mode, 0100600);
}

static void test_rename(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/tmp/r", 0755), 0);
    CHECK_EQ(change_dir("/tmp/r"), 0);
    int64_t fd = open_path("one", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK_EQ(write_text(fd, "1"), 1);
    int64_t two = open_path("two", KOPEN_WRONLY | KOPEN_CREAT, 0644);
    CHECK_EQ(write_text(two, "22"), 2);
    close_fd(two);
    CHECK_EQ(rename_at("one", "two", KERNEL_RENAME_NOREPLACE), -LINUX_EEXIST);
    CHECK_EQ(rename_at("one", "missing", KERNEL_RENAME_EXCHANGE), -LINUX_ENOENT);
    CHECK_EQ(rename_at("one", "two", KERNEL_RENAME_EXCHANGE), 0);
    CHECK_EQ(stat_path("one", &status), 0);
    CHECK_EQ(status.st_size, 2);
    CHECK_EQ(stat_path("two", &status), 0);
    CHECK_EQ(status.st_size, 1);
    // An open file's path follows its renames.
    char link[64];
    int64_t result;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)fd);
    CHECK(!strcmp(read_link(link, &result), "/tmp/r/two"));
    CHECK_EQ(rename_at("two", "one", 0), 0);
    CHECK_EQ(access_path("two", F_OK_), -LINUX_ENOENT);
    CHECK_EQ(stat_path("one", &status), 0);
    CHECK_EQ(status.st_size, 1);
    CHECK(!strcmp(read_link(link, &result), "/tmp/r/one"));
    close_fd(fd);

    // Directories: over an empty one, not over a full one, never below themselves.
    CHECK_EQ(make_dir("d1", 0755), 0);
    CHECK_EQ(make_dir("d1/inner", 0755), 0);
    CHECK_EQ(make_dir("d2", 0755), 0);
    CHECK_EQ(make_dir("full", 0755), 0);
    CHECK_EQ(make_dir("full/x", 0755), 0);
    CHECK_EQ(rename_at("d1", "d1/inner/below", 0), -LINUX_EINVAL);
    CHECK_EQ(rename_at("d1", "full", 0), -LINUX_ENOTEMPTY);
    CHECK_EQ(rename_at("d1", "one", 0), -LINUX_ENOTDIR);
    CHECK_EQ(rename_at("one", "d2", 0), -LINUX_EISDIR);
    CHECK_EQ(stat_path(".", &status), 0);
    CHECK_EQ(status.st_nlink, 5); // ".", its entry, and d1, d2 and full's ".."
    CHECK_EQ(rename_at("d1", "d2", 0), 0);
    CHECK_EQ(stat_path(".", &status), 0);
    CHECK_EQ(status.st_nlink, 4);
    CHECK_EQ(stat_path("d2/inner", &status), 0);
    CHECK_EQ(rename_at("d2", "full/x/d", 0), 0);
    CHECK_EQ(stat_path("full/x", &status), 0);
    CHECK_EQ(status.st_nlink, 3);
    CHECK_EQ(rename_at("full/x/d", "d", KERNEL_RENAME_EXCHANGE), -LINUX_ENOENT);
    CHECK_EQ(rename_at("full/x/d", "one", KERNEL_RENAME_EXCHANGE), 0); // a directory with a file
    CHECK_EQ(stat_path("one/inner", &status), 0);
    CHECK_EQ(stat_path("full/x/d", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0100000);
    // Two names of one file: nothing happens.
    CHECK_EQ(link_at("full/x/d", "alias", 0), 0);
    CHECK_EQ(rename_at("alias", "full/x/d", 0), 0);
    CHECK_EQ(access_path("alias", F_OK_), 0);
    CHECK_EQ(change_dir("/"), 0);
}

static void test_directory_listing(void) {
    CHECK_EQ(make_dir("/tmp/list", 0755), 0);
    const char *names[] = {"a", "b", "c", "d", "e"};
    for (size_t i = 0; i < 5; ++i) {
        char path[32];
        snprintf(path, sizeof(path), "/tmp/list/%s", names[i]);
        close_fd(open_path(path, KOPEN_WRONLY | KOPEN_CREAT, 0644));
    }
    int64_t fd = open_path("/tmp/list", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    char listed[256];
    // A buffer for one record at a time: ".", "..", then "a".
    uint64_t buffer = guest_alloc(24);
    CHECK_EQ(call(KFILE_GETDENTS, (uint64_t)fd, buffer, 8, 0, 0), -LINUX_EINVAL);
    for (int i = 0; i < 3; ++i) CHECK_EQ(call(KFILE_GETDENTS, (uint64_t)fd, buffer, 24, 0, 0), 24);
    CHECK(!strcmp((const char *)host(buffer) + 19, "a"));
    int64_t after_a = seek(fd, 0, SEEK_CUR_);
    // Removing what was listed and what is next does not move what is left.
    CHECK_EQ(unlink_at("/tmp/list/a", 0), 0);
    CHECK_EQ(unlink_at("/tmp/list/b", 0), 0);
    CHECK_EQ(list_dir(fd, listed, sizeof(listed), 4096), 3);
    CHECK(!strcmp(listed, "c d e "));
    CHECK_EQ(seek(fd, after_a, SEEK_SET_), after_a);
    CHECK_EQ(list_dir(fd, listed, sizeof(listed), 4096), 3);
    CHECK(!strcmp(listed, "c d e "));
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK_EQ(list_dir(fd, listed, sizeof(listed), 4096), 5);
    CHECK(!strcmp(listed, ". .. c d e "));
    CHECK_EQ(seek(fd, 0, SEEK_END_), -LINUX_EINVAL);
    // d_type and d_ino.
    CHECK_EQ(make_dir("/tmp/list/sub", 0755), 0);
    CHECK_EQ(symlink_at("c", "/tmp/list/ln"), 0);
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    uint64_t big = guest_alloc(4096);
    int64_t length = call(KFILE_GETDENTS, (uint64_t)fd, big, 4096, 0, 0);
    int seen = 0;
    for (int64_t offset = 0; offset < length;) {
        const unsigned char *record = (const unsigned char *)host(big) + offset;
        uint16_t size;
        uint64_t ino;
        memcpy(&size, record + 16, 2);
        memcpy(&ino, record, 8);
        const char *name = (const char *)record + 19;
        LinuxStatX86_64 status;
        char path[64];
        snprintf(path, sizeof(path), "/tmp/list/%s", name);
        CHECK_EQ(lstat_path(path, &status), 0);
        CHECK_EQ(ino, status.st_ino);
        CHECK_EQ(record[18], (status.st_mode >> 12) & 017);
        seen += !strcmp(name, "sub") || !strcmp(name, "ln");
        offset += size;
    }
    CHECK_EQ(seen, 2);
    close_fd(fd);

    // A removed directory still open lists nothing and takes no new names.
    CHECK_EQ(make_dir("/tmp/gone", 0755), 0);
    int64_t gone = open_path("/tmp/gone", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(remove_dir("/tmp/gone"), 0);
    CHECK_EQ(list_dir(gone, listed, sizeof(listed), 4096), -LINUX_ENOENT);
    CHECK_EQ(open_at(gone, "new", KOPEN_WRONLY | KOPEN_CREAT, 0644), -LINUX_ENOENT);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_fd(gone, &status), 0);
    CHECK_EQ(status.st_nlink, 0);
    char link[64];
    int64_t result;
    snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)gone);
    CHECK(!strcmp(read_link(link, &result), "/tmp/gone (deleted)"));
    close_fd(gone);
}

static void test_attributes(void) {
    LinuxStatX86_64 before, after;
    int64_t fd = open_path("/tmp/attr", KOPEN_RDWR | KOPEN_CREAT, 0644);
    CHECK_EQ(set_times("/tmp/attr", 1000, 2000, 0), 0);
    CHECK_EQ(stat_fd(fd, &before), 0);
    CHECK_EQ(before.st_atime_sec, 1000);
    CHECK_EQ(before.st_mtime_sec, 2000);
    CHECK(before.st_ctime_sec > 1600000000);
    // chmod changes the status time only; writing changes the contents' too.
    CHECK_EQ(call(KFILE_FCHMOD, (uint64_t)fd, 0640, 0, 0, 0), 0);
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK_EQ(after.st_mtime_sec, 2000);
    CHECK_EQ(after.st_mode, 0100640);
    CHECK_EQ(write_text(fd, "abc"), 3);
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK(after.st_mtime_sec > 1600000000);
    // Reading updates the access time once it is older than the change (relatime).
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text(fd, 8), "abc"));
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK(after.st_atime_sec > 1600000000);
    // UTIME_OMIT keeps a time.
    uint64_t times = guest_alloc(4 * sizeof(int64_t));
    int64_t values[4] = {5, KERNEL_UTIME_OMIT, 7, 0};
    memcpy(host(times), values, sizeof(values));
    CHECK_EQ(call(KFILE_UTIMENSAT, (uint64_t)fd, 0, times, 0, 0), 0);
    CHECK_EQ(stat_fd(fd, &before), 0);
    CHECK_EQ(before.st_mtime_sec, 7);
    CHECK_EQ(before.st_atime_sec, after.st_atime_sec);

    // Truncating grows with zeros; O_TRUNC empties; SEEK_DATA and SEEK_HOLE.
    CHECK_EQ(call(KFILE_FTRUNCATE, (uint64_t)fd, 6, 0, 0, 0), 0);
    char bytes[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    CHECK_EQ(pread_text(fd, bytes, 8, 0), 6);
    CHECK(!memcmp(bytes, "abc\0\0\0", 6));
    CHECK_EQ(seek(fd, 2, SEEK_DATA_), 2);
    CHECK_EQ(seek(fd, 2, SEEK_HOLE_), 6);
    CHECK_EQ(seek(fd, 6, SEEK_DATA_), -LINUX_ENXIO);
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK_EQ(after.st_size, 6);
    CHECK_EQ(after.st_blocks, 8);
    int64_t reader = open_path("/tmp/attr", KOPEN_RDONLY, 0);
    CHECK_EQ(call(KFILE_FTRUNCATE, (uint64_t)reader, 0, 0, 0, 0), -LINUX_EINVAL);
    CHECK_EQ(write_text(reader, "x"), -LINUX_EBADF);
    close_fd(reader);
    close_fd(open_path("/tmp/attr", KOPEN_WRONLY | KOPEN_TRUNC, 0));
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK_EQ(after.st_size, 0);
    close_fd(fd);

    // Inode numbers are distinct, st_dev is the file system's.
    LinuxStatX86_64 tmp, root, other;
    CHECK_EQ(stat_path("/tmp", &tmp), 0);
    CHECK_EQ(stat_path("/", &root), 0);
    CHECK_EQ(stat_path("/tmp/attr", &other), 0);
    CHECK(tmp.st_dev != root.st_dev);
    CHECK_EQ(other.st_dev, tmp.st_dev);
    CHECK(other.st_ino != tmp.st_ino);
    CHECK_EQ(tmp.st_mode, 0041777);
    CHECK_EQ(tmp.st_uid, 0);

    uint64_t buffer = guest_alloc(sizeof(LinuxStatfs));
    CHECK_EQ(call(KFILE_STATFS, guest_string("/tmp/attr"), buffer, 0, 0, 0), 0);
    LinuxStatfs statfs;
    memcpy(&statfs, host(buffer), sizeof(statfs));
    CHECK_EQ(statfs.f_type, LINUX_TMPFS_MAGIC);
    CHECK(statfs.f_bfree <= statfs.f_blocks && statfs.f_ffree < statfs.f_files);
    CHECK_EQ(statfs.f_namelen, 255);
    CHECK_EQ(unlink_at("/tmp/attr", 0), 0);
}

static void test_permissions(void) {
    // The tests run as an ordinary user (main, --user 1000).
    CHECK(guest_effective_uid() == 1000);
    int64_t fd = open_path("/tmp/locked", KOPEN_WRONLY | KOPEN_CREAT, 0000);
    CHECK(fd >= 0); // the open that creates a file can write it whatever its mode
    close_fd(fd);
    CHECK_EQ(open_path("/tmp/locked", KOPEN_RDONLY, 0), -LINUX_EACCES);
    CHECK_EQ(open_path("/tmp/locked", KOPEN_RDONLY | KOPEN_TRUNC, 0), -LINUX_EACCES);
    CHECK_EQ(access_path("/tmp/locked", R_OK_), -LINUX_EACCES);
    CHECK_EQ(make_dir("/tmp/closed", 0700), 0);
    close_fd(open_path("/tmp/closed/f", KOPEN_WRONLY | KOPEN_CREAT, 0644));
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/tmp/closed"), 0600, 0, 0), 0);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/tmp/closed/f", &status), -LINUX_EACCES);
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/tmp/closed"), 0500, 0, 0), 0);
    CHECK_EQ(unlink_at("/tmp/closed/f", 0), -LINUX_EACCES);
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/tmp/closed"), 0700, 0, 0), 0);
    CHECK_EQ(unlink_at("/tmp/closed/f", 0), 0);
    CHECK_EQ(remove_dir("/tmp/closed"), 0);
    CHECK_EQ(unlink_at("/tmp/locked", 0), 0);
    // /tmp belongs to root.
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/tmp"), 0777, 0, 0), -LINUX_EPERM);
}

static int writer_result = -1;

// Opens /tmp/fifo to write, which waits for a reader, and writes "ready".
static void *open_fifo_writer(void *unused) {
    (void)unused;
    KernelOpened opened;
    writer_result = kernel_tmpfs_ops.open(&vfs.tmp, (KernelFsNode){0}, "fifo", KOPEN_WRONLY, 0, NULL, &opened);
    if (!writer_result) {
        const GuestFdResource *end = kernel_opened_resource(&opened);
        if (kernel_file_write(*end, "ready", 5, NULL) != 5) writer_result = -1;
        kernel_opened_release(&opened);
    }
    return NULL;
}

static void test_tmpfile_and_fifo(void) {
    LinuxStatX86_64 status;
    int64_t result;
    CHECK_EQ(open_path("/tmp", KOPEN_TMPFILE | KOPEN_RDONLY, 0600), -LINUX_EINVAL);
    // A plain user may not write in /proc, which Linux asks before whether it has O_TMPFILE.
    CHECK_EQ(open_path("/proc", KOPEN_TMPFILE | KOPEN_RDWR, 0600), -LINUX_EACCES);
    int64_t fd = open_path("/tmp", KOPEN_TMPFILE | KOPEN_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(write_text(fd, "scratch"), 7);
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text(fd, 16), "scratch"));
    CHECK_EQ(stat_fd(fd, &status), 0);
    CHECK_EQ(status.st_nlink, 0);
    CHECK_EQ(status.st_mode, 0100600);
    char link[64], expected[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", (int)fd);
    snprintf(expected, sizeof(expected), "/tmp/#%llu (deleted)", (unsigned long long)status.st_ino);
    CHECK(!strcmp(read_link(link, &result), expected));
    CHECK_EQ(count_entries("/tmp"), 2 + 3); // l, r, list are what the earlier cases left
    close_fd(fd);

    // A FIFO: a pipe that each open joins.
    CHECK_EQ(call(KFILE_MKNODAT, CWD, guest_string("/tmp/fifo"), 0010644, 0, 0), 0);
    CHECK_EQ(lstat_path("/tmp/fifo", &status), 0);
    CHECK_EQ(status.st_mode, 0010644);
    CHECK_EQ(open_path("/tmp/fifo", KOPEN_WRONLY | KOPEN_NONBLOCK, 0), -LINUX_ENXIO);
    int64_t reader = open_path("/tmp/fifo", KOPEN_RDONLY | KOPEN_NONBLOCK, 0);
    CHECK(reader >= 0);
    LinuxStatX86_64 fd_status;
    CHECK_EQ(stat_fd(reader, &fd_status), 0);
    CHECK_EQ(fd_status.st_ino, status.st_ino);
    CHECK_EQ(fd_status.st_mode, status.st_mode);
    int64_t writer = open_path("/tmp/fifo", KOPEN_WRONLY | KOPEN_NONBLOCK, 0);
    CHECK(writer >= 0);
    CHECK_EQ(write_text(writer, "through"), 7);
    CHECK(!strcmp(read_text(reader, 16), "through"));
    close_fd(writer);
    CHECK(!strcmp(read_text(reader, 16), "")); // no writer: the end of the stream
    close_fd(reader);
    int64_t both = open_path("/tmp/fifo", KOPEN_RDWR, 0);
    CHECK(both >= 0);
    CHECK_EQ(write_text(both, "self"), 4);
    CHECK(!strcmp(read_text(both, 16), "self"));
    close_fd(both);
    CHECK_EQ(call(KFILE_MKNODAT, CWD, guest_string("/tmp/socket"), 0140644, 0, 0), 0);
    CHECK_EQ(open_path("/tmp/socket", KOPEN_RDWR, 0), -LINUX_ENXIO);
    // A character device 0:0 is overlayfs's whiteout, which needs no CAP_MKNOD (vfs_mknod).
    CHECK_EQ(call(KFILE_MKNODAT, CWD, guest_string("/tmp/char"), 0020644, 0, 0), 0);
    CHECK_EQ(unlink_at("/tmp/char", 0), 0);
    CHECK_EQ(unlink_at("/tmp/socket", 0), 0);

    // Blocking opens wait for each other: a writer in another thread, a reader here.
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, open_fifo_writer, NULL), 0);
    KernelOpened opened;
    CHECK_EQ(kernel_tmpfs_ops.open(&vfs.tmp, (KernelFsNode){0}, "fifo", KOPEN_RDONLY, 0, NULL, &opened), 0);
    char text[8] = {0};
    const GuestFdResource *end = kernel_opened_resource(&opened);
    CHECK_EQ(end->ops->get_flags(end->metadata), KOPEN_LARGEFILE | KOPEN_RDONLY);
    CHECK_EQ(end->ops->set_flags(end->metadata, KOPEN_NONBLOCK), 0);
    CHECK_EQ(end->ops->get_flags(end->metadata), KOPEN_LARGEFILE | KOPEN_RDONLY | KOPEN_NONBLOCK);
    CHECK_EQ(end->ops->set_flags(end->metadata, 0), 0);
    CHECK_EQ(kernel_file_read(*end, text, sizeof(text) - 1, NULL), 5);
    CHECK(!strcmp(text, "ready"));
    pthread_join(thread, NULL);
    CHECK_EQ(writer_result, 0);
    kernel_opened_release(&opened);
    reader = open_path("/tmp/fifo", KOPEN_RDONLY | KOPEN_NONBLOCK, 0);
    CHECK(reader >= 0);
    CHECK_EQ(unlink_at("/tmp/fifo", 0), 0);
    CHECK_EQ(stat_fd(reader, &fd_status), 0);
    CHECK_EQ(fd_status.st_ino, status.st_ino);
    CHECK_EQ(fd_status.st_nlink, 0);
    close_fd(reader);
}

int main(void) {
    // An ordinary user, as --user 1000 makes the instance's first process: core/ checks its
    // permissions (core/fd/sys_file.c), whatever the file system.
    kernel_identity_configure(&(KernelIdentity){.uid = 1000, .gid = 1000});
    setup();
    test_smoke_sequence();
    test_sysgenid();
    test_links_and_unlinked_files();
    test_symbolic_links();
    test_rename();
    test_directory_listing();
    test_attributes();
    test_permissions();
    test_tmpfile_and_fifo();
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) guest_fd_close(&table, fd);
    free(arena);
    return check_result();
}
