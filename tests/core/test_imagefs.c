// The read-only image file system (core/fs/imagefs.c), on images built in memory, by itself and
// mounted on core's mount table.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/files.h"
#include "fs/imagefs.h"
#include "fs/kernfs.h"
#include "core/fd/sys_file.h"

#include <stdlib.h>
#include <string.h>

enum { T_REG = 0100000, T_DIR = 0040000, T_LNK = 0120000 };

typedef struct {
    const char *path;
    uint32_t mode;
    const char *data; // contents, or a link's target
} Item;

static void put64(unsigned char *at, uint64_t value) {
    for (int i = 0; i < 8; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

// An ELFROOT1, ELFROOT2 or ELFROOT3 image of `items`, in the order given (malloc'ed). ELFROOT3
// records give item i the owner 1000 + i and the group 2000 + i.
static unsigned char *build(int version, const Item *items, size_t count, size_t *size) {
    size_t record = version == 1 ? 24 : version == 2 ? 32 : 40, pool = 24 + count * record, data = pool;
    for (size_t i = 0; i < count; ++i) data += strlen(items[i].path) + 1;
    size_t end = data;
    for (size_t i = 0; i < count; ++i) end += items[i].data ? strlen(items[i].data) : 0;
    unsigned char *image = calloc(1, end);
    memcpy(image, version == 1 ? "ELFROOT1" : version == 2 ? "ELFROOT2" : "ELFROOT3", 8);
    put64(image + 8, count);
    put64(image + 16, data);
    for (size_t i = 0; i < count; ++i) {
        unsigned char *at = image + 24 + i * record;
        size_t length = items[i].data ? strlen(items[i].data) : 0;
        put64(at, pool);
        put64(at + 8, data);
        put64(at + 16, length);
        if (version == 2) put64(at + 24, items[i].mode);
        if (version == 3) {
            uint32_t mtime = (uint32_t)(1700000000u + i);
            put64(at + 24, ((uint64_t)mtime << 32) | items[i].mode);
            put64(at + 32, (uint64_t)(2000 + i) << 32 | (1000 + i));
        }
        strcpy((char *)image + pool, items[i].path);
        pool += strlen(items[i].path) + 1;
        memcpy(image + data, items[i].data ? items[i].data : "", length);
        data += length;
    }
    *size = end;
    return image;
}

static int init_items(int version, const Item *items, size_t count) {
    size_t size;
    unsigned char *image = build(version, items, count, &size);
    KernelImageFs fs;
    int result = kernel_imagefs_init(&fs, image, size);
    if (!result) kernel_imagefs_destroy(&fs);
    free(image);
    return result;
}

static const Item tree[] = {
    {"/bin", T_DIR | 0755, NULL},
    {"/bin/busybox", T_REG | 0755, "BUSYBOX"},
    {"/bin/sh", T_LNK | 0777, "busybox"},
    {"/empty", T_DIR | 0700, NULL},
    {"/etc/abs", T_LNK | 0777, "/bin/busybox"},
    {"/etc/chain", T_LNK | 0777, "abs"},
    {"/etc/dangling", T_LNK | 0777, "missing"},
    {"/etc/escape", T_LNK | 0777, "../../../bin//./busybox"},
    {"/etc/loop1", T_LNK | 0777, "loop2"},
    {"/etc/loop2", T_LNK | 0777, "loop1"},
    {"/etc/notdir", T_LNK | 0777, "passwd/"},
    {"/etc/passwd", T_REG | 0644, "root:x:0:0\n"},
    {"/etc/up", T_LNK | 0777, "../bin"},
    {"/usr/lib-a", T_REG | 0644, "a"},
    {"/usr/lib/x/y.so", T_REG | 0755, "ELF"},
    {"/usr/share", T_DIR | 0750, NULL},
    {"/usr/share-x", T_REG | 0644, ""},
    {"/usr/share/z", T_REG | 0644, "zz"},
};
enum { TREE = sizeof(tree) / sizeof(tree[0]) };

static KernelImageFs fs;
static const KernelFsNode root = {0};

static int stat_of(const char *path, int nofollow, KernelStat *out) {
    return kernel_indexfs_ops.stat(&fs, root, path, nofollow, out);
}

static uint64_t ino_of(const char *path) {
    KernelStat status;
    return stat_of(path, 1, &status) ? 0 : status.ino;
}

static int open_at(KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out) {
    *out = (KernelOpened){0};
    return kernel_indexfs_ops.open(&fs, dir, path, kflags, 0, NULL, out);
}

static int open_errno(const char *path, uint64_t kflags) {
    KernelOpened opened;
    int error = open_at(root, path, kflags, &opened);
    if (!error) kernel_opened_release(&opened);
    return error;
}

// The names getdents lists for `dir`, reading with `capacity`-byte buffers, joined by spaces.
// Checks that each d_ino is the entry's inode and each d_off resumes after the entry.
static void listing(const char *dir, size_t capacity, char *out) {
    KernelOpened opened;
    *out = 0;
    if (open_at(root, dir, KOPEN_DIRECTORY, &opened)) return;
    void *file = opened.resource.metadata;
    const KernelFileOps *ops = opened.resource.ops;
    unsigned char buffer[4096];
    int64_t count;
    while ((count = ops->getdents(file, buffer, capacity)) > 0) {
        for (int64_t at = 0; at < count;) {
            uint64_t ino;
            int64_t next;
            uint16_t length;
            memcpy(&ino, buffer + at, 8);
            memcpy(&next, buffer + at + 8, 8);
            memcpy(&length, buffer + at + 16, 2);
            const char *name = (const char *)buffer + at + 19;
            char path[256];
            snprintf(path, sizeof(path), "%s%s%s", dir, *dir ? "/" : "", name);
            if (strcmp(name, ".") && strcmp(name, "..")) CHECK_EQ(ino, ino_of(path));
            if (*out) strcat(out, " ");
            strcat(out, name);
            at += length;
            if (at == count) CHECK_EQ(ops->lseek(file, 0, 1), next);
        }
    }
    CHECK_EQ(count, 0);
    kernel_opened_release(&opened);
}

static void test_lookup(void) {
    KernelStat status;
    CHECK_EQ(stat_of("", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0755);
    CHECK_EQ(status.ino, 1);
    CHECK_EQ(status.nlink, 6); // ".", "..", bin, empty, etc, usr
    CHECK_EQ(stat_of("bin/busybox", 0, &status), 0);
    CHECK_EQ(status.mode, T_REG | 0755);
    CHECK_EQ(status.size, 7);
    CHECK_EQ(status.blocks, 1);
    CHECK_EQ(status.blksize, 4096);
    CHECK_EQ(status.uid, 0);
    CHECK_EQ(status.nlink, 1);
    uint64_t busybox = status.ino, dev = status.dev;
    CHECK_EQ(stat_of("etc/passwd", 0, &status), 0);
    CHECK_EQ(status.mode, T_REG | 0644);
    CHECK_EQ(status.dev, dev);
    // Directories without records, at any depth, and with records.
    CHECK_EQ(stat_of("etc", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0755);
    CHECK_EQ(stat_of("usr/lib/x", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0755);
    CHECK_EQ(stat_of("empty", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0700);
    CHECK_EQ(status.nlink, 2);
    CHECK_EQ(stat_of("usr", 0, &status), 0);
    CHECK_EQ(status.nlink, 4); // lib and share
    CHECK_EQ(stat_of("usr/share", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0750);
    // Inode numbers are distinct, also between directories that share their first record.
    CHECK(ino_of("usr") != ino_of("usr/lib") && ino_of("usr/lib") != ino_of("usr/lib/x"));
    CHECK(ino_of("usr/lib/x") != ino_of("usr/lib/x/y.so") && ino_of("bin") != busybox);
    CHECK_EQ(stat_of("nope", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(stat_of("usr/li", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(stat_of("usr/lib-", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(stat_of("bin/busybox/x", 0, &status), -LINUX_ENOTDIR);
    CHECK_EQ(stat_of("etc/passwd/x", 0, &status), -LINUX_ENOTDIR);

    KernelStatfs info;
    CHECK_EQ(kernel_indexfs_ops.statfs(&fs, root, "etc", &info), 0);
    CHECK_EQ(info.f_type, 0x73717368);
    CHECK_EQ(info.f_flags & 1, 1);
    CHECK_EQ(kernel_indexfs_ops.statfs(&fs, root, "nope", &info), -LINUX_ENOENT);
}

static void test_links(void) {
    KernelStat status;
    uint64_t busybox = ino_of("bin/busybox");
    CHECK_EQ(stat_of("bin/sh", 1, &status), 0);
    CHECK_EQ(status.mode, T_LNK | 0777);
    CHECK_EQ(status.size, 7);
    // Relative, absolute, chained, through a directory link, and ".." past the root.
    const char *to_busybox[] = {"bin/sh", "etc/abs", "etc/chain", "etc/up/sh", "etc/up/busybox", "etc/escape"};
    for (size_t i = 0; i < sizeof(to_busybox) / sizeof(to_busybox[0]); ++i) {
        CHECK_EQ(stat_of(to_busybox[i], 0, &status), 0);
        CHECK_EQ(status.ino, busybox);
    }
    // A link in the middle of a path is followed even with nofollow.
    CHECK_EQ(stat_of("etc/up/sh", 1, &status), 0);
    CHECK_EQ(status.mode, T_LNK | 0777);
    CHECK_EQ(stat_of("etc/up", 0, &status), 0);
    CHECK_EQ(status.ino, ino_of("bin"));
    CHECK_EQ(stat_of("etc/loop1", 0, &status), -LINUX_ELOOP);
    CHECK_EQ(stat_of("etc/loop1/x", 1, &status), -LINUX_ELOOP);
    CHECK_EQ(stat_of("etc/loop1", 1, &status), 0);
    CHECK_EQ(stat_of("etc/dangling", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(stat_of("etc/dangling", 1, &status), 0);
    CHECK_EQ(stat_of("etc/notdir", 0, &status), -LINUX_ENOTDIR);

    char target[64];
    CHECK_EQ(kernel_indexfs_ops.readlink(&fs, root, "etc/abs", target, sizeof(target)), 12);
    CHECK(!memcmp(target, "/bin/busybox", 12));
    CHECK_EQ(kernel_indexfs_ops.readlink(&fs, root, "etc/up/sh", target, 3), 3);
    CHECK(!memcmp(target, "bus", 3));
    CHECK_EQ(kernel_indexfs_ops.readlink(&fs, root, "bin/busybox", target, sizeof(target)), -LINUX_EINVAL);
    CHECK_EQ(kernel_indexfs_ops.readlink(&fs, root, "nope", target, sizeof(target)), -LINUX_ENOENT);
}

static void test_listing(void) {
    char names[1024];
    listing("", 4096, names);
    CHECK(!strcmp(names, ". .. bin empty etc usr"));
    listing("usr", 4096, names);
    CHECK(!strcmp(names, ". .. lib-a lib share share-x"));
    // A buffer that holds one entry at a time lists the same.
    listing("usr", 32, names);
    CHECK(!strcmp(names, ". .. lib-a lib share share-x"));
    listing("etc", 40, names);
    CHECK(!strcmp(names, ". .. abs chain dangling escape loop1 loop2 notdir passwd up"));
    listing("empty", 24, names);
    CHECK(!strcmp(names, ". .."));
    listing("usr/lib/x", 4096, names);
    CHECK(!strcmp(names, ". .. y.so"));

    KernelOpened opened;
    CHECK_EQ(open_at(root, "usr", KOPEN_DIRECTORY, &opened), 0);
    void *file = opened.resource.metadata;
    const KernelFileOps *ops = opened.resource.ops;
    unsigned char buffer[256];
    CHECK_EQ(ops->getdents(file, buffer, 8), -LINUX_EINVAL);
    // ".." of a directory is its parent.
    CHECK(ops->getdents(file, buffer, 48) > 0);
    uint64_t parent;
    memcpy(&parent, buffer + 24, 8);
    CHECK_EQ(parent, 1);
    // Rewinding starts over; reading a directory is EISDIR.
    CHECK_EQ(ops->lseek(file, 0, 0), 0);
    CHECK_EQ(ops->getdents(file, buffer, 24), 24);
    CHECK(!strcmp((char *)buffer + 19, "."));
    CHECK_EQ(ops->lseek(file, 0, 2), -LINUX_EINVAL);
    CHECK_EQ(ops->read(file, buffer, 4, 0), -LINUX_EISDIR);
    kernel_opened_release(&opened);
}

static void test_files(void) {
    KernelOpened opened;
    CHECK_EQ(open_at(root, "bin/sh", KOPEN_RDONLY, &opened), 0);
    void *file = opened.resource.metadata;
    const KernelFileOps *ops = opened.resource.ops;
    char buffer[16] = {0};
    CHECK_EQ(ops->read(file, buffer, 3, 0), 3);
    CHECK(!memcmp(buffer, "BUS", 3));
    CHECK_EQ(ops->read(file, buffer, sizeof(buffer), 0), 4);
    CHECK(!memcmp(buffer, "YBOX", 4));
    CHECK_EQ(ops->read(file, buffer, sizeof(buffer), 0), 0);
    CHECK_EQ(ops->pread(file, buffer, 2, 5), 2);
    CHECK(!memcmp(buffer, "OX", 2));
    CHECK_EQ(ops->pread(file, buffer, 2, 100), 0);
    CHECK_EQ(ops->pread(file, buffer, 2, -1), -LINUX_EINVAL);
    CHECK_EQ(ops->lseek(file, -2, 2), 5);
    CHECK_EQ(ops->lseek(file, 1, 1), 6);
    CHECK_EQ(ops->read(file, buffer, sizeof(buffer), 0), 1);
    CHECK_EQ(ops->lseek(file, -1, 0), -LINUX_EINVAL);
    CHECK_EQ(ops->lseek(file, 0, 7), -LINUX_EINVAL);
    CHECK_EQ(ops->lseek(file, 100, 0), 100); // past the end reads nothing
    CHECK_EQ(ops->read(file, buffer, sizeof(buffer), 0), 0);
    CHECK(!ops->getdents); // core/ answers ENOTDIR
    KernelStat status;
    CHECK_EQ(ops->stat(file, &status), 0);
    CHECK_EQ(status.ino, ino_of("bin/busybox"));
    CHECK_EQ(ops->get_flags(file) & KOPEN_ACCMODE, KOPEN_RDONLY);
    const void *bytes;
    size_t size;
    CHECK_EQ(kernel_imagefs_contents(&opened.resource, &bytes, &size), 0);
    CHECK(size == 7 && !memcmp(bytes, "BUSYBOX", 7));
    CHECK(bytes > (const void *)fs.bytes && (const unsigned char *)bytes + size <= fs.bytes + fs.size);
    kernel_opened_release(&opened);

    CHECK_EQ(open_at(root, "usr", KOPEN_RDONLY, &opened), 0);
    CHECK_EQ(kernel_imagefs_contents(&opened.resource, &bytes, &size), -LINUX_EINVAL);
    kernel_opened_release(&opened);
}

static void test_open_flags(void) {
    CHECK_EQ(open_errno("etc/passwd", KOPEN_WRONLY), -LINUX_EROFS);
    CHECK_EQ(open_errno("etc/passwd", KOPEN_RDWR), -LINUX_EROFS);
    CHECK_EQ(open_errno("etc/passwd", KOPEN_RDONLY | KOPEN_TRUNC), -LINUX_EROFS);
    CHECK_EQ(open_errno("etc/new", KOPEN_CREAT | KOPEN_WRONLY), -LINUX_EROFS);
    CHECK_EQ(open_errno("etc/dangling", KOPEN_CREAT), -LINUX_EROFS);
    CHECK_EQ(open_errno("nodir/new", KOPEN_CREAT), -LINUX_ENOENT);
    CHECK_EQ(open_errno("etc/passwd", KOPEN_CREAT | KOPEN_EXCL), -LINUX_EEXIST);
    CHECK_EQ(open_errno("etc/passwd", KOPEN_CREAT), 0); // nothing to create
    CHECK_EQ(open_errno("etc", KOPEN_WRONLY), -LINUX_EISDIR);
    CHECK_EQ(open_errno("etc", KOPEN_CREAT), -LINUX_EISDIR);
    // O_TRUNC asks to write, which no directory may (Linux's may_open: EISDIR, before EROFS), and
    // no directory has direct I/O (EINVAL).
    CHECK_EQ(open_errno("etc", KOPEN_RDONLY | KOPEN_TRUNC), -LINUX_EISDIR);
    CHECK_EQ(open_errno("etc", KOPEN_RDONLY | KOPEN_DIRECT), -LINUX_EINVAL);
    CHECK_EQ(open_errno("etc", KOPEN_PATH | KOPEN_TRUNC | KOPEN_DIRECT), 0);
    CHECK_EQ(open_errno("etc/passwd", KOPEN_DIRECTORY), -LINUX_ENOTDIR);
    CHECK_EQ(open_errno("etc/up", KOPEN_DIRECTORY), 0);
    CHECK_EQ(open_errno("bin/sh", KOPEN_NOFOLLOW), -LINUX_ELOOP);
    CHECK_EQ(open_errno("bin/sh", KOPEN_PATH | KOPEN_NOFOLLOW), 0);
    CHECK_EQ(open_errno("etc/loop1", 0), -LINUX_ELOOP);
    CHECK_EQ(open_errno("etc/dangling", 0), -LINUX_ENOENT);
    // Nothing else of a file system that cannot change.
    CHECK(!kernel_indexfs_ops.mkdir && !kernel_indexfs_ops.unlink && !kernel_indexfs_ops.symlink);
}

static void test_nodes(void) {
    KernelOpened opened;
    KernelFsNode usr, share;
    CHECK_EQ(open_at(root, "usr", KOPEN_PATH | KOPEN_DIRECTORY, &opened), 0);
    CHECK_EQ(kernel_indexfs_ops.node_of(&fs, &opened.resource, &usr), 0);
    kernel_opened_release(&opened);
    char path[64];
    CHECK_EQ(kernel_indexfs_ops.describe(&fs, usr, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/usr"));
    CHECK_EQ(kernel_indexfs_ops.describe(&fs, root, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/"));
    CHECK_EQ(kernel_indexfs_ops.describe(&fs, usr, path, 4), -LINUX_ENAMETOOLONG);
    KernelStat status;
    CHECK_EQ(kernel_indexfs_ops.stat(&fs, usr, "lib/x/y.so", 0, &status), 0);
    CHECK_EQ(status.ino, ino_of("usr/lib/x/y.so"));
    CHECK_EQ(open_at(usr, "share", KOPEN_RDONLY, &opened), 0);
    CHECK_EQ(kernel_indexfs_ops.node_of(&fs, &opened.resource, &share), 0);
    kernel_opened_release(&opened);
    CHECK_EQ(kernel_indexfs_ops.describe(&fs, share, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/usr/share"));
    CHECK_EQ(kernel_indexfs_ops.stat(&fs, share, "z", 0, &status), 0);
    CHECK_EQ(status.size, 2);
    kernel_indexfs_ops.node_release(&fs, share);
    kernel_indexfs_ops.node_release(&fs, usr);

    // Only directories of this file system are nodes; any open file of it has a path.
    CHECK_EQ(open_at(root, "etc/passwd", KOPEN_RDONLY, &opened), 0);
    CHECK_EQ(kernel_indexfs_ops.node_of(&fs, &opened.resource, &usr), -LINUX_ENOTDIR);
    CHECK_EQ(kernel_indexfs_ops.describe_file(&fs, &opened.resource, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/etc/passwd"));
    kernel_opened_release(&opened);
    KernelImageFs other = fs;
    CHECK_EQ(open_at(root, "etc", KOPEN_RDONLY, &opened), 0);
    CHECK_EQ(kernel_indexfs_ops.node_of(&other, &opened.resource, &usr), -LINUX_ENOTDIR);
    CHECK_EQ(kernel_indexfs_ops.describe_file(&other, &opened.resource, path, sizeof(path)), -LINUX_ENOENT);
    kernel_opened_release(&opened);
}

// Through core's mount table and path resolution.
static void test_mounted(void) {
    static GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_indexfs_ops, &fs, kernel_imagefs_root(&fs), KERNEL_MOUNT_READ_ONLY));

    KernelFileBytes bytes;
    CHECK_EQ(kernel_files_load(&files, "/etc/../etc/chain", &bytes, NULL), 0);
    CHECK(bytes.size == 7 && !memcmp(bytes.data, "BUSYBOX", 7));
    kernel_file_bytes_release(&bytes);
    CHECK_EQ(kernel_files_load(&files, "/etc/passwd", &bytes, NULL), -LINUX_EACCES); // not executable

    // What the kernel reads for itself: any regular file, links followed, up to a limit.
    unsigned char *text;
    size_t size;
    CHECK_EQ(kernel_files_read(&files, "/etc/passwd", 4096, &text, &size), 0);
    CHECK(size == 11 && !strcmp((char *)text, "root:x:0:0\n"));
    free(text);
    CHECK_EQ(kernel_files_read(&files, "/etc/chain", 4096, &text, &size), 0);
    CHECK(size == 7 && !strcmp((char *)text, "BUSYBOX"));
    free(text);
    CHECK_EQ(kernel_files_read(&files, "/etc/passwd", 4, &text, &size), 0);
    CHECK(size == 4 && !strcmp((char *)text, "root"));
    free(text);
    CHECK_EQ(kernel_files_read(&files, "/etc/passwd", 0, &text, &size), 0);
    CHECK(size == 0 && !*text);
    free(text);
    CHECK_EQ(kernel_files_read(&files, "/etc", 4096, &text, &size), -LINUX_EACCES);
    CHECK_EQ(kernel_files_read(&files, "/etc/nothing", 4096, &text, &size), -LINUX_ENOENT);
    CHECK(!text && !size);
    CHECK(kernel_files_exists(&files, "/etc/chain") && kernel_files_exists(&files, "/etc"));
    CHECK(!kernel_files_exists(&files, "/etc/dangling") && !kernel_files_exists(&files, "/etc/nothing"));

    // openat of a directory, then paths relative to it.
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/usr/lib/", 0, &path), 0);
    KernelOpened opened;
    CHECK_EQ(path.mount->ops->open(path.mount->fs, path.node, path.rest, KOPEN_DIRECTORY, 0, NULL, &opened), 0);
    kernel_path_stamp(&path, &opened.resource); // as the kernel's open does
    kernel_path_release(&path);
    int lib = kernel_files_install(&table, &opened, 0);
    CHECK(lib >= 0);
    CHECK_EQ(kernel_path_resolve(&files, lib, "x/y.so", 0, &path), 0);
    KernelStat status;
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status), 0);
    CHECK_EQ(status.ino, ino_of("usr/lib/x/y.so"));
    kernel_path_release(&path);
    char directory[64];
    CHECK_EQ(kernel_files_directory_path(&files, lib, directory, sizeof(directory)), 0);
    CHECK(!strcmp(directory, "/usr/lib"));

    // The working directory, and readlink of a relative path from it.
    CHECK_EQ(kernel_files_chdir(&files, "/etc/up"), 0);
    CHECK(!strcmp(files.fs->cwd.path, "/bin"));
    CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "sh", 0, &path), 0);
    char target[64];
    CHECK_EQ(path.mount->ops->readlink(path.mount->fs, path.node, path.rest, target, sizeof(target)), 7);
    kernel_path_release(&path);
    CHECK_EQ(kernel_files_chdir(&files, "/etc/passwd"), -LINUX_ENOTDIR);
    guest_fd_table_close_all(&table);
}

static void test_elfroot1(void) {
    static const Item items[] = {{"/a/b", 0, "bb"}, {"/a/c", 0, ""}, {"/d", 0, "ddd"}};
    size_t size;
    unsigned char *image = build(1, items, 3, &size);
    KernelImageFs old;
    CHECK_EQ(kernel_imagefs_init(&old, image, size), 0);
    KernelStat status;
    CHECK_EQ(kernel_indexfs_ops.stat(&old, root, "a/b", 0, &status), 0);
    CHECK_EQ(status.mode, T_REG | 0755);
    CHECK_EQ(status.size, 2);
    CHECK_EQ(kernel_indexfs_ops.stat(&old, root, "a", 0, &status), 0);
    CHECK_EQ(status.mode, T_DIR | 0755);
    CHECK_EQ(kernel_indexfs_ops.stat(&old, root, "d", 0, &status), 0);
    CHECK_EQ(status.size, 3);
    kernel_imagefs_destroy(&old);
    free(image);
}

static void test_owners(void) {
    static const Item items[] = {{"/a", T_DIR | 0750, NULL}, {"/a/b", T_REG | 04755, "bb"}, {"/c/d", T_LNK | 0777, "x"}};
    size_t size;
    unsigned char *image = build(3, items, 3, &size);
    KernelImageFs owned;
    CHECK_EQ(kernel_imagefs_init(&owned, image, size), 0);
    KernelStat status;
    CHECK_EQ(kernel_indexfs_ops.stat(&owned, root, "a", 0, &status), 0);
    CHECK_EQ(status.uid, 1000);
    CHECK_EQ(status.gid, 2000);
    CHECK_EQ(status.mode, T_DIR | 0750);
    CHECK_EQ(status.mtime.sec, 1700000000);
    CHECK_EQ(status.mtime.nsec, 0);
    CHECK_EQ(kernel_indexfs_ops.stat(&owned, root, "a/b", 0, &status), 0);
    CHECK_EQ(status.uid, 1001);
    CHECK_EQ(status.gid, 2001);
    CHECK_EQ(status.mode, T_REG | 04755);
    CHECK_EQ(status.mtime.sec, 1700000001);
    CHECK_EQ(status.size, 2);
    CHECK_EQ(kernel_indexfs_ops.stat(&owned, root, "c/d", 1, &status), 0);
    CHECK_EQ(status.uid, 1002);
    CHECK_EQ(status.mtime.sec, 1700000002);
    // A directory only the paths imply is root's (mtime 0).
    CHECK_EQ(kernel_indexfs_ops.stat(&owned, root, "c", 0, &status), 0);
    CHECK_EQ(status.uid, 0);
    CHECK_EQ(status.gid, 0);
    CHECK_EQ(status.mtime.sec, 0);
    // ELFROOT2's files are root's (mtime 0).
    kernel_imagefs_destroy(&owned);
    free(image);
    image = build(2, items, 3, &size);
    CHECK_EQ(kernel_imagefs_init(&owned, image, size), 0);
    CHECK_EQ(kernel_indexfs_ops.stat(&owned, root, "a/b", 0, &status), 0);
    CHECK_EQ(status.uid, 0);
    CHECK_EQ(status.mtime.sec, 0);
    CHECK_EQ(status.mode, T_REG | 04755);
    kernel_imagefs_destroy(&owned);
    free(image);
}

static void test_malformed(void) {
    unsigned char header[32] = "ELFROOT2";
    KernelImageFs bad;
    CHECK_EQ(kernel_imagefs_init(&bad, header, 23), -LINUX_ENOEXEC);
    CHECK_EQ(kernel_imagefs_init(&bad, "ELFROOT9" "\0\0\0\0\0\0\0\0" "\0\0\0\0\0\0\0\0", 24), -LINUX_ENOEXEC);
    put64(header + 16, 24);
    CHECK_EQ(kernel_imagefs_init(&bad, header, 24), 0); // empty
    KernelStat status;
    CHECK_EQ(kernel_indexfs_ops.stat(&bad, root, "", 0, &status), 0);
    CHECK_EQ(kernel_indexfs_ops.stat(&bad, root, "x", 0, &status), -LINUX_ENOENT);
    kernel_imagefs_destroy(&bad);
    put64(header + 8, 1);
    CHECK_EQ(kernel_imagefs_init(&bad, header, 32), -LINUX_EINVAL); // count past the end

    const Item file = {"/a", T_REG | 0644, "x"};
    CHECK_EQ(init_items(2, &file, 1), 0);
#define REJECTED(...)                                                                          \
    do {                                                                                       \
        const Item items_[] = {__VA_ARGS__};                                                   \
        CHECK_EQ(init_items(2, items_, sizeof(items_) / sizeof(items_[0])), -LINUX_EINVAL);    \
    } while (0)
    REJECTED({"/b", T_REG, ""}, {"/a", T_REG, ""});                  // unsorted
    REJECTED({"/a", T_REG, ""}, {"/a", T_REG, ""});                  // duplicate
    REJECTED({"/a", T_REG, ""}, {"/a/b", T_REG, ""});                // below a file
    REJECTED({"/a", T_LNK | 0777, "b"}, {"/a/b", T_REG, ""});        // below a link
    REJECTED({"a", T_REG, ""});
    REJECTED({"/", T_DIR | 0755, NULL});
    REJECTED({"/a/", T_REG, ""});
    REJECTED({"/a//b", T_REG, ""});
    REJECTED({"/./a", T_REG, ""});
    REJECTED({"/a/..", T_REG, ""});
    REJECTED({"/a", 0020644, ""});                               // a device
    REJECTED({"/a", T_REG | 010000, ""});                          // not a mode bit
    REJECTED({"/a", T_DIR | 0755, "x"});                           // a directory with contents
    REJECTED({"/a", T_LNK | 0777, NULL});                          // an empty target

    // Corruptions of a valid image: offsets out of bounds, a path without NUL, a NUL in a link.
    size_t size;
    const Item items[] = {{"/a", T_REG | 0644, "data"}, {"/l", T_LNK | 0777, "t"}};
    unsigned char *image = build(2, items, 2, &size);
    unsigned char *copy = malloc(size);
    struct { size_t at; uint64_t value; } edits[] = {
        {16, 23},           // pool_end inside the records
        {16, size + 1},     // pool_end past the end
        {24, 0},            // path in the header
        {24, size},         // path past the pool
        {32, 0},            // data inside the pool
        {32, size + 1},     // data past the end
        {40, 6},            // length past the end
        {40, UINT64_MAX},   // length overflowing
        {52, 1},            // reserved
        {84, 1},            // reserved
    };
    for (size_t i = 0; i < sizeof(edits) / sizeof(edits[0]); ++i) {
        memcpy(copy, image, size);
        if (edits[i].at % 8) copy[edits[i].at] = (unsigned char)edits[i].value;
        else put64(copy + edits[i].at, edits[i].value);
        int result = kernel_imagefs_init(&bad, copy, size);
        if (result != -LINUX_EINVAL) fprintf(stderr, "edit %zu: %d\n", i, result);
        CHECK_EQ(result, -LINUX_EINVAL);
    }
    memcpy(copy, image, size);
    copy[24 + 64 + 2] = 'x'; // "/a\0/l\0" becomes "/ax/ly", which runs on into the data
    copy[24 + 64 + 5] = 'y';
    CHECK_EQ(kernel_imagefs_init(&bad, copy, size), -LINUX_EINVAL);
    memcpy(copy, image, size);
    copy[size - 1] = 0; // the link's target "t" becomes "\0"
    CHECK_EQ(kernel_imagefs_init(&bad, copy, size), -LINUX_EINVAL);
    // Every truncation of a valid image is rejected.
    for (size_t length = 0; length < size; ++length) CHECK(kernel_imagefs_init(&bad, image, length) < 0);
    free(copy);
    free(image);
#undef REJECTED
}

// Flipping any byte of a valid image either is rejected or leaves an image that works.
static void test_flips(void) {
    size_t size;
    unsigned char *image = build(2, tree, TREE, &size);
    unsigned char *copy = malloc(size);
    for (size_t at = 0; at < size; ++at) {
        for (int bit = 0; bit < 8; ++bit) {
            memcpy(copy, image, size);
            copy[at] ^= (unsigned char)(1u << bit);
            KernelImageFs flipped;
            if (kernel_imagefs_init(&flipped, copy, size)) continue;
            for (size_t i = 0; i < TREE; ++i) {
                KernelStat status;
                KernelOpened opened;
                kernel_indexfs_ops.stat(&flipped, root, tree[i].path + 1, 0, &status);
                if (kernel_indexfs_ops.open(&flipped, root, tree[i].path + 1, 0, 0, NULL, &opened)) continue;
                unsigned char buffer[64];
                const KernelFileOps *ops = opened.resource.ops;
                if (ops->getdents) ops->getdents(opened.resource.metadata, buffer, sizeof(buffer));
                if (ops->pread) ops->pread(opened.resource.metadata, buffer, sizeof(buffer), 0);
                kernel_opened_release(&opened);
            }
            kernel_imagefs_destroy(&flipped);
        }
    }
    free(copy);
    free(image);
}

// A source that holds the image elsewhere (KernelImageSource with no bytes): what a source that
// fetches the image as it is read gives imagefs. Its errors reach the reads that needed the bytes.
typedef struct {
    const unsigned char *image;
    uint64_t refuse_from; // reads at or past this offset fail
    int reads;
} Remote;

static int remote_read(void *context, uint64_t offset, void *out, size_t length) {
    Remote *remote = context;
    ++remote->reads;
    if (offset + length > remote->refuse_from) return -LINUX_EIO;
    memcpy(out, remote->image + offset, length);
    return 0;
}

static void test_pinned_pages(void) {
    char bytes[8193];
    memset(bytes, 'a', sizeof(bytes) - 1);
    bytes[8192] = 0;
    bytes[8191] = 'b'; // same sampled hash, different page
    const Item items[] = {{"/guest", T_REG | 0755, bytes}};
    size_t size;
    unsigned char *image = build(3, items, 1, &size);
    KernelImageFs fs;
    CHECK_EQ(kernel_imagefs_init(&fs, image, size), 0);
    kernel_imagefs_index_pages(&fs);
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4096), 0);
    CHECK(!fs.has_snapshot_identity);
    fs.pinned = 1;
    kernel_imagefs_index_pages(&fs);
    CHECK(fs.has_snapshot_identity && strlen(fs.snapshot_identity) == 64);
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4096), size - 8192);
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes + 4096, 4096), size - 4096);
    size_t slots = atomic_exchange(&fs.page_slots, 0); // builder has not published yet
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4096), 0);
    atomic_store(&fs.page_slots, slots);
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4096), size - 8192);
    bytes[4095] = 'c';
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4096), 0);
    CHECK_EQ(kernel_imagefs_match_page(&fs, bytes, 4095), 0);
    kernel_imagefs_destroy(&fs);
    free(image);
}

static void test_source(void) {
    size_t size;
    unsigned char *image = build(2, tree, TREE, &size);
    Remote remote = {.image = image, .refuse_from = UINT64_MAX};
    const KernelImageSource source = {.read = remote_read, .context = &remote, .size = size};
    KernelImageFs far;
    CHECK_EQ(kernel_imagefs_open(&far, &source), 0);
    CHECK(far.bytes && far.bytes != image); // its first part, copied
    KernelStat status;
    CHECK_EQ(kernel_indexfs_ops.stat(&far, root, "etc/chain", 0, &status), 0); // two links read
    CHECK_EQ(status.size, 7);
    char target[64];
    CHECK_EQ(kernel_indexfs_ops.readlink(&far, root, "etc/escape", target, sizeof(target)), 23);
    CHECK(!memcmp(target, "../../../bin//./busybox", 23));
    KernelOpened opened = {0};
    CHECK_EQ(kernel_indexfs_ops.open(&far, root, "bin/busybox", KOPEN_RDONLY, 0, NULL, &opened), 0);
    char buffer[16] = {0};
    const KernelFileOps *ops = opened.resource.ops;
    CHECK_EQ(ops->pread(opened.resource.metadata, buffer, sizeof(buffer), 2), 5);
    CHECK(!memcmp(buffer, "SYBOX", 5));
    const void *bytes;
    size_t length;
    CHECK_EQ(kernel_imagefs_contents(&opened.resource, &bytes, &length), -LINUX_EINVAL); // not in place
    remote.refuse_from = 0;
    CHECK_EQ(ops->pread(opened.resource.metadata, buffer, sizeof(buffer), 0), -LINUX_EIO);
    kernel_opened_release(&opened);
    // The same image has the same identity, wherever its bytes are.
    remote.refuse_from = UINT64_MAX;
    KernelFsSnapshot near_snapshot, far_snapshot;
    CHECK_EQ(kernel_indexfs_ops.snapshot(&fs, &near_snapshot), 0);
    CHECK_EQ(kernel_indexfs_ops.snapshot(&far, &far_snapshot), 0);
    CHECK(!strcmp(near_snapshot.identity, far_snapshot.identity) && !strcmp(near_snapshot.kind, far_snapshot.kind));
    kernel_imagefs_destroy(&far);

    // Metadata is required to open a remote image. Link targets are read on demand.
    remote.refuse_from = 10;
    CHECK_EQ(kernel_imagefs_open(&far, &source), -LINUX_EIO);
    remote.refuse_from = 0;
    for (int i = 0; i < 8; ++i) remote.refuse_from |= (uint64_t)image[16 + i] << (8 * i); // pool_end
    int error = kernel_imagefs_open(&far, &source);
    CHECK_EQ(error, 0);
    if (!error) {
        CHECK_EQ(kernel_indexfs_ops.readlink(&far, kernel_imagefs_root(&far), "etc/chain",
                                            target, sizeof(target)), -LINUX_EIO);
        kernel_imagefs_destroy(&far);
    }
    free(image);
}

int main(void) {
    size_t size;
    unsigned char *image = build(2, tree, TREE, &size);
    CHECK_EQ(kernel_imagefs_init(&fs, image, size), 0);
    test_lookup();
    test_links();
    test_listing();
    test_files();
    test_open_flags();
    test_nodes();
    test_mounted();
    test_elfroot1();
    test_owners();
    test_malformed();
    test_flips();
    test_source();
    test_pinned_pages();
    free(image);
    return check_result();
}
