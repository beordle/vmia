// Every opened FIFO refers to its filesystem inode and the name used for that open.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int same_inode(const struct stat *left, const struct stat *right) {
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino && left->st_mode == right->st_mode &&
           left->st_uid == right->st_uid && left->st_gid == right->st_gid && left->st_nlink == right->st_nlink;
}

static int points_to(int fd, const char *path, int deleted) {
    char link[64], actual[256], expected[256];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    snprintf(expected, sizeof(expected), "%s%s", path, deleted ? " (deleted)" : "");
    ssize_t size = readlink(link, actual, sizeof(actual) - 1);
    if (size < 0) return 0;
    actual[size] = 0;
    printf("fd %d points to %s\n", fd, actual);
    return !strcmp(actual, expected);
}

int main(void) {
    const char *root = getenv("TEST_TMPDIR");
    if (!root) root = "/dev/shm";
    char directory[128], first[160], second[160];
    int length = snprintf(directory, sizeof(directory), "%s/fifo-inode-XXXXXX", root);
    if (length < 0 || (size_t)length >= sizeof(directory)) return 2;
    if (!mkdtemp(directory)) return fail("mkdtemp");
    snprintf(first, sizeof(first), "%s/original", directory);
    snprintf(second, sizeof(second), "%s/alias", directory);
    if (mkfifo(first, 0640) || link(first, second)) return fail("create FIFO and hard link");
    int reader = open(first, O_RDONLY | O_NONBLOCK), writer = open(second, O_WRONLY | O_NONBLOCK);
    if (reader < 0 || writer < 0) return fail("open FIFO");
    struct stat path, read_end, write_end;
    if (stat(first, &path) || fstat(reader, &read_end) || fstat(writer, &write_end)) return fail("stat FIFO");
    printf("path mode=%#o owner=%u:%u links=%lu, fd mode=%#o owner=%u:%u links=%lu\n",
           path.st_mode, path.st_uid, path.st_gid, (unsigned long)path.st_nlink,
           read_end.st_mode, read_end.st_uid, read_end.st_gid, (unsigned long)read_end.st_nlink);
    if (!same_inode(&path, &read_end) || !same_inode(&path, &write_end) || path.st_nlink != 2) return 1;
    if (!points_to(reader, first, 0) || !points_to(writer, second, 0)) return 1;

    struct statfs path_fs, open_fs;
    if (statfs(first, &path_fs) || fstatfs(reader, &open_fs)) return fail("statfs FIFO");
    if (path_fs.f_type != open_fs.f_type || memcmp(&path_fs.f_fsid, &open_fs.f_fsid, sizeof(path_fs.f_fsid)))
        return 1;
    if (fchmod(reader, 0620) || stat(first, &path) || fstat(writer, &write_end)) return fail("fchmod FIFO");
    if ((path.st_mode & 0777) != 0620 || !same_inode(&path, &write_end)) return 1;
    if (unlink(first) || fstat(reader, &read_end) || read_end.st_nlink != 1 ||
        !points_to(reader, first, 1) || !points_to(writer, second, 0)) return 1;
    if (write(writer, "a", 1) != 1 || unlink(second) || fstat(reader, &read_end)) return fail("unlink last name");
    if (read_end.st_nlink != 0 || read_end.st_ino != path.st_ino || !points_to(writer, second, 1)) return 1;

    if (mkfifo(first, 0620)) return fail("recreate FIFO");
    int replacement = open(first, O_RDONLY | O_NONBLOCK);
    if (replacement < 0 || fstat(replacement, &path)) return fail("open replacement FIFO");
    char byte;
    if (path.st_ino == read_end.st_ino || read(replacement, &byte, 1) != 0 ||
        read(reader, &byte, 1) != 1 || byte != 'a') return 1;
    if (close(replacement) || close(writer) || close(reader) || unlink(first) || rmdir(directory))
        return fail("release FIFOs");
    puts("FIFO inode, opened name and queue remained distinct across unlink and replacement");
    return 0;
}
