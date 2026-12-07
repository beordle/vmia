// Copies between open files (core/fd/sys_file.c, "Copies between open files"): copy_file_range,
// sendfile and fadvise64 as Linux answers them, on tmpfs, where core/ reads and writes itself, and
// on a host directory (host/posix/dir_fs.h), whose files the host copies between
// (KernelFileOps.copy_range) and, to tmpfs, core/ again.

#include "guest_calls.h"
#include "dir_fs.h"
#include "core/fs/tmpfs.h"

#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static KernelTmpFs root_fs;
static DirFs host_fs;
static char host_root[64];

static int64_t make(const char *path, const char *text) {
    int64_t fd = open_path(path, KOPEN_RDWR | KOPEN_CREAT | KOPEN_TRUNC, 0644);
    if (fd >= 0 && *text) CHECK_EQ(write_text(fd, text), (int64_t)strlen(text));
    if (fd >= 0) CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    return fd;
}

// What `path` holds now.
static const char *holds(const char *path) {
    int64_t fd = open_path(path, KOPEN_RDONLY, 0);
    const char *text = fd >= 0 ? read_text(fd, 255) : "";
    if (fd >= 0) close_fd(fd);
    return text;
}

static uint64_t offset_at(int64_t value) {
    uint64_t address = guest_alloc(sizeof(value));
    memcpy(host(address), &value, sizeof(value));
    return address;
}

static int64_t offset_of(uint64_t address) {
    int64_t value;
    memcpy(&value, host(address), sizeof(value));
    return value;
}

static int64_t copy_range(int64_t in, uint64_t in_offset, int64_t out, uint64_t out_offset, size_t length,
                          unsigned flags) {
    const uint64_t args[6] = {(uint64_t)in, in_offset, (uint64_t)out, out_offset, length, flags};
    return kernel_files_operation(&files, &memory, GUEST_COPY_FILE_RANGE, args);
}

static int64_t send_file(int64_t out, int64_t in, uint64_t offset, size_t count) {
    return call(GUEST_SENDFILE, (uint64_t)out, (uint64_t)in, offset, count, 0);
}

// copy_file_range between `from` and `to` (one directory or the other).
static void test_copy_range(const char *from, const char *to) {
    char a[64], b[64];
    snprintf(a, sizeof(a), "%s/a", from);
    snprintf(b, sizeof(b), "%s/b", to);
    int64_t in = make(a, "0123456789"), out = make(b, "");
    CHECK(in >= 0 && out >= 0);
    // At the files' positions, which move.
    CHECK_EQ(copy_range(in, 0, out, 0, 4, 0), 4);
    CHECK_EQ(seek(in, 0, SEEK_CUR_), 4);
    CHECK_EQ(seek(out, 0, SEEK_CUR_), 4);
    CHECK(!strcmp(holds(b), "0123"));
    // At offsets, which move instead.
    uint64_t in_offset = offset_at(6), out_offset = offset_at(1);
    CHECK_EQ(copy_range(in, in_offset, out, out_offset, 100, 0), 4); // the rest of the file
    CHECK_EQ(offset_of(in_offset), 10);
    CHECK_EQ(offset_of(out_offset), 5);
    CHECK_EQ(seek(in, 0, SEEK_CUR_), 4);
    CHECK_EQ(seek(out, 0, SEEK_CUR_), 4);
    CHECK(!strcmp(holds(b), "06789"));
    // At the end of the source, nothing; none asked, nothing.
    CHECK_EQ(copy_range(in, offset_at(10), out, 0, 4, 0), 0);
    CHECK_EQ(copy_range(in, 0, out, 0, 0, 0), 0);
    // What Linux refuses.
    CHECK_EQ(copy_range(in, 0, out, 0, 4, 1), -LINUX_EINVAL);
    CHECK_EQ(copy_range(in, offset_at(-1), out, 0, 4, 0), -LINUX_EOVERFLOW);
    CHECK_EQ(copy_range(out, offset_at(0), in, offset_at(20), 0, 0), 0); // either way: both read and write
    int64_t read_only = open_path(a, KOPEN_RDONLY, 0), appending = open_path(b, KOPEN_WRONLY | KOPEN_APPEND, 0);
    CHECK_EQ(copy_range(in, 0, read_only, 0, 4, 0), -LINUX_EBADF);
    CHECK_EQ(copy_range(in, 0, appending, 0, 4, 0), -LINUX_EBADF);
    int64_t dir = open_path(from, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(copy_range(dir, 0, out, 0, 4, 0), -LINUX_EISDIR);
    CHECK_EQ(copy_range(99, 0, out, 0, 4, 0), -LINUX_EBADF);
    // Within one file: ranges that do not overlap copy, ranges that do are refused.
    CHECK_EQ(copy_range(in, offset_at(0), in, offset_at(3), 5, 0), -LINUX_EINVAL);
    CHECK_EQ(copy_range(in, offset_at(5), in, offset_at(0), 5, 0), 5);   // [5, 10) to [0, 5): beside each other
    CHECK_EQ(copy_range(in, offset_at(5), in, offset_at(10), 5, 0), 5);
    CHECK(!strcmp(holds(a), "567895678956789"));
    close_fd(dir);
    close_fd(appending);
    close_fd(read_only);
    close_fd(out);
    close_fd(in);
}

static void test_sendfile(void) {
    int64_t in = make("/t/s", "sendfile!"), out = make("/t/d", "");
    CHECK_EQ(send_file(out, in, 0, 4), 4);
    CHECK_EQ(seek(in, 0, SEEK_CUR_), 4);
    uint64_t offset = offset_at(4);
    CHECK_EQ(send_file(out, in, offset, 100), 5);
    CHECK_EQ(offset_of(offset), 9);
    CHECK_EQ(seek(in, 0, SEEK_CUR_), 4);
    CHECK(!strcmp(holds("/t/d"), "sendfile!"));
    int64_t appending = open_path("/t/d", KOPEN_WRONLY | KOPEN_APPEND, 0);
    CHECK_EQ(send_file(appending, in, 0, 4), -LINUX_EINVAL);
    CHECK_EQ(send_file(in, out, offset_at(0), 4), 4); // any file to any, both readable and writable
    int64_t write_only = open_path("/t/s", KOPEN_WRONLY, 0);
    CHECK_EQ(send_file(out, write_only, 0, 4), -LINUX_EBADF);
    // fadvise: advice only, with Linux's errors.
    CHECK_EQ(call(GUEST_FADVISE, (uint64_t)in, 0, 100, 4, 0), 0);
    CHECK_EQ(call(GUEST_FADVISE, (uint64_t)in, 0, 100, 9, 0), -LINUX_EINVAL);
    CHECK_EQ(call(GUEST_FADVISE, (uint64_t)in, 0, (uint64_t)-1, 0, 0), -LINUX_EINVAL);
    CHECK_EQ(call(GUEST_FADVISE, 99, 0, 100, 0, 0), -LINUX_EBADF);
    close_fd(write_only);
    close_fd(appending);
    close_fd(out);
    close_fd(in);
}

int main(void) {
    guest_calls_init();
    CHECK_EQ(kernel_tmpfs_init(&root_fs), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &root_fs, (KernelFsNode){0}, 0) != NULL);
    CHECK_EQ(make_dir("/t", 0755), 0);
    char template[] = "/tmp/copy.XXXXXX";
    CHECK(mkdtemp(template) != NULL);
    snprintf(host_root, sizeof(host_root), "%s", template);
    CHECK_EQ(dir_fs_init(&host_fs, host_root, NULL), 0);
    CHECK_EQ(make_dir("/h", 0755), 0);
    CHECK(kernel_files_mount(&files, "/h", &dir_fs_ops, &host_fs, dir_fs_root(&host_fs), 0) != NULL);

    test_copy_range("/t", "/t"); // core/ copies
    test_copy_range("/h", "/h"); // the host copies
    test_copy_range("/h", "/t"); // across file systems: core/ again
    test_sendfile();

    char command[128];
    snprintf(command, sizeof(command), "rm -rf '%s'", host_root);
    if (system(command)) fprintf(stderr, "could not remove %s\n", host_root);
    return check_result();
}
