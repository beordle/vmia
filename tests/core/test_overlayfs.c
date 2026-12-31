// overlayfs (core/fs/overlayfs.h) through the file system calls: an upper tmpfs over a middle
// tmpfs over an image (imagefs), mounted at "/". The layers are also mounted on their own, at
// /upper and /middle, to look at what the overlay leaves in them.

#include "core/task/cred.h"
#include "guest_calls.h"
#include "fs/imagefs.h"
#include "fs/dcache.h"
#include "fs/kernfs.h"
#include "fs/listing.h"
#include "fs/overlayfs.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static KernelTmpFs upper_fs, middle_fs;
static KernelImageFs image_fs;
static KernelOverlayFs overlay;
static unsigned char image[4096];

// ---- The image ----------------------------------------------------------------------------------

typedef struct {
    const char *path;
    uint32_t mode;
    const char *data;
} ImageRecord;

// The bottom layer, sorted by path.
static const ImageRecord image_records[] = {
    {"/bin", 040755, NULL},
    {"/bin/ls", 0100755, "ls"},
    {"/bin/sh", 0100755, "sh-image"},
    {"/etc", 040755, NULL},
    {"/etc/dir", 040755, NULL},
    {"/etc/dir/x", 0100644, "x"},
    {"/etc/hosts", 0100644, "127.0.0.1 localhost\n"},
    {"/etc/link", 0120777, "/etc/hosts"},
    {"/etc/secret", 0100600, "secret"},
    {"/usr", 040755, NULL},
    {"/usr/lib", 040755, NULL},
    {"/usr/lib/a", 0100644, "a"},
};

static void put64(unsigned char *at, uint64_t value) {
    for (int i = 0; i < 8; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

static void put32(unsigned char *at, uint32_t value) {
    for (int i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

static size_t build_image(void) {
    enum { COUNT = sizeof(image_records) / sizeof(image_records[0]) };
    size_t pool = 24 + COUNT * 32, cursor = pool;
    for (size_t i = 0; i < COUNT; ++i) cursor += strlen(image_records[i].path) + 1;
    size_t pool_end = cursor;
    memcpy(image, "ELFROOT2", 8);
    put64(image + 8, COUNT);
    put64(image + 16, pool_end);
    for (size_t i = 0, name = pool; i < COUNT; ++i) {
        const ImageRecord *record = &image_records[i];
        unsigned char *at = image + 24 + i * 32;
        size_t length = record->data ? strlen(record->data) : 0;
        put64(at, name);
        put64(at + 8, cursor);
        put64(at + 16, length);
        put32(at + 24, record->mode);
        strcpy((char *)image + name, record->path);
        name += strlen(record->path) + 1;
        if (length) memcpy(image + cursor, record->data, length);
        cursor += length;
    }
    return cursor;
}

static void setup(void) {
    guest_calls_init();
    CHECK_EQ(kernel_imagefs_init(&image_fs, image, build_image()), 0);
    CHECK_EQ(kernel_tmpfs_init(&upper_fs), 0);
    CHECK_EQ(kernel_tmpfs_init(&middle_fs), 0);
    KernelFsLayer upper = {&kernel_tmpfs_ops, &upper_fs, {0, 0}};
    KernelFsLayer lowers[] = {{&kernel_tmpfs_ops, &middle_fs, {0, 0}},
                              {&kernel_indexfs_ops, &image_fs.index, kernel_imagefs_root(&image_fs)}};
    CHECK_EQ(kernel_overlayfs_init(&overlay, upper, lowers, 0), -LINUX_EINVAL);
    CHECK_EQ(kernel_overlayfs_init(&overlay, upper, lowers, 2), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_overlayfs_ops, &overlay, kernel_overlayfs_root(&overlay), 0));
    CHECK(kernel_files_mount(&files, "/upper", &kernel_tmpfs_ops, &upper_fs, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&files, "/read-only", &kernel_tmpfs_ops, &middle_fs, (KernelFsNode){0},
                             KERNEL_MOUNT_READ_ONLY));
    CHECK(kernel_files_mount(&files, "/middle", &kernel_tmpfs_ops, &middle_fs, (KernelFsNode){0}, 0));
}

// ---- Helpers ------------------------------------------------------------------------------------

static void make_file(const char *path, const char *text) {
    int64_t fd = open_path(path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0644);
    CHECK(fd >= 0);
    CHECK_EQ(write_text(fd, text), (int64_t)strlen(text));
    close_fd(fd);
}

static const char *contents(const char *path) {
    static char text[256];
    int64_t fd = open_path(path, KOPEN_RDONLY, 0);
    text[0] = 0;
    if (fd >= 0) strcpy(text, read_text(fd, sizeof(text) - 1));
    close_fd(fd);
    return text;
}

// The names directory `path` lists, sorted as the overlay lists them, each followed by a space.
static int by_name(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

// The names `path` lists, in the order of their bytes ("." and ".." first): the overlay's order
// is its names' cookies (core/fs/overlayfs.c, "Positions"), as Linux's is its own.
static const char *listing(const char *path) {
    static char names[1024], sorted[1024];
    char *words[128];
    size_t count = 0;
    int64_t fd = open_path(path, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    names[0] = sorted[0] = 0;
    if (fd >= 0) list_dir(fd, names, sizeof(names), 64); // small buffers: several getdents
    close_fd(fd);
    for (char *word = strtok(names, " "); word && count < 128; word = strtok(NULL, " ")) words[count++] = word;
    qsort(words, count, sizeof(*words), by_name);
    for (size_t index = 0, used = 0; index < count && used < sizeof(sorted); ++index)
        used += (size_t)snprintf(sorted + used, sizeof(sorted) - used, "%s ", words[index]);
    return sorted;
}

static int exists(const char *path) {
    LinuxStatX86_64 status;
    return lstat_path(path, &status) == 0;
}

static int64_t change_mode(const char *path, uint32_t mode) {
    return call(KFILE_FCHMODAT, CWD, guest_string(path), mode, 0, 0);
}

// The d_ino directory `path` lists for `name`; 0 when it does not list it.
static uint64_t listed_inode(const char *path, const char *name) {
    int64_t fd = open_path(path, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    uint64_t buffer = guest_alloc(4096), ino = 0;
    int64_t length = fd >= 0 ? call(KFILE_GETDENTS, (uint64_t)fd, buffer, 4096, 0, 0) : 0;
    for (int64_t offset = 0; offset < length;) {
        const unsigned char *record = (const unsigned char *)host(buffer) + offset;
        uint16_t size;
        memcpy(&size, record + 16, 2);
        if (!strcmp((const char *)record + 19, name)) memcpy(&ino, record, sizeof(ino));
        offset += size;
    }
    close_fd(fd);
    return ino;
}

// ---- Tests --------------------------------------------------------------------------------------

// The server holds only two layers. The middle layer is not part of this view.
static int tree_stat(const char *path, KernelStat *out) {
    return kernel_overlayfs_stat_tree(overlay.layers[0], overlay.layers[2], overlay.device, path, 0, out, NULL, NULL);
}

static void test_tree_links(void) {
    KernelFsLayer above = overlay.layers[0], below = overlay.layers[2];
    KernelStat st;
    char target[KERNEL_PATH_MAX] = {0};
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "etc/link", 1, &st, NULL, target),
             KERNEL_FS_LINK);
    CHECK(!strcmp(target, "/etc/hosts"));
    CHECK_EQ(make_dir("/upper/links", 0755), 0);
    CHECK_EQ(symlink_at("../usr", "/upper/links/alias"), 0);
    KernelFsNode node;
    target[0] = 0;
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias/lib/a", 1, &st, &node, target),
             KERNEL_FS_LINK);
    CHECK(!strcmp(target, "/usr/lib/a"));
    CHECK_EQ(tree_stat("links/alias/lib/a", &st), KERNEL_FS_WALK);
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias", KERNEL_TREE_NOFOLLOW,
                                        &st, &node, target), KERNEL_FS_WALK);
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias/lib/a", KERNEL_TREE_NOFOLLOW,
                                        &st, &node, target), KERNEL_FS_LINK);
    CHECK(!strcmp(target, "/usr/lib/a"));
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias", KERNEL_TREE_NOFOLLOW,
                                        &st, NULL, target), 0);
    CHECK_EQ(st.mode & KERNEL_S_IFMT, KERNEL_S_IFLNK);
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias", KERNEL_TREE_READLINK,
                                        &st, NULL, target), KERNEL_FS_RAW_LINK);
    CHECK(!strcmp(target, "../usr"));
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias/lib/a", KERNEL_TREE_READLINK,
                                        &st, NULL, target), KERNEL_FS_LINK);
    CHECK(!strcmp(target, "/usr/lib/a"));
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "etc/link", KERNEL_TREE_READLINK,
                                        &st, NULL, target), KERNEL_FS_RAW_LINK);
    CHECK(!strcmp(target, "/etc/hosts"));
    // A new name could be missing or a link, so a following ".." must
    // remain for the guest even after a leading "../" was consumed.
    CHECK_EQ(symlink_at("../unknown/../usr", "/upper/links/next"), 0);
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/next/lib/a", 0, &st, NULL, target),
             KERNEL_FS_LINK);
    CHECK(!strcmp(target, "/unknown/../usr/lib/a"));
    CHECK_EQ(unlink_at("/upper/links/next", 0), 0);
    // A target that would overflow after appending the suffix must not
    // produce a truncated redirect, even when the original path fits.
    char long_path[KERNEL_PATH_MAX];
    memset(long_path, 'x', sizeof(long_path));
    memcpy(long_path, "links/alias/", 12);
    long_path[sizeof(long_path) - 1] = 0;
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, long_path, 1, &st, NULL, target),
             KERNEL_FS_WALK);
    CHECK_EQ(change_mode("/upper/links", 0700), 0);
    CHECK_EQ(kernel_overlayfs_stat_tree(above, below, overlay.device, "links/alias/lib/a", 0, &st, NULL, target),
             KERNEL_FS_WALK);
    CHECK_EQ(unlink_at("/upper/links/alias", 0), 0);
    CHECK_EQ(remove_dir("/upper/links"), 0);
}

static void test_tree_stat(void) {
    KernelStat status;
    CHECK_EQ(tree_stat("bin/ls", &status), 0);
    CHECK_EQ(status.size, 2);
    CHECK_EQ(tree_stat("usr/lib", &status), 0);
    CHECK_EQ(status.dev, overlay.device);
    CHECK(status.file_flags & KERNEL_FILE_BACKING_ID);
    CHECK_EQ(status.mode & KERNEL_S_IFMT, KERNEL_S_IFDIR);
    CHECK_EQ(tree_stat("bin/unknown", &status), -LINUX_ENOENT);
    CHECK_EQ(tree_stat("missing/leaf", &status), -LINUX_ENOENT);
    CHECK_EQ(tree_stat("etc/link", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("etc/link/x", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("bin/../etc/hosts", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("bin/./ls", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("/bin/ls", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("bin//ls", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("bin/ls/", &status), KERNEL_FS_WALK);
    CHECK_EQ(make_dir("/upper/locked", 0700), 0);
    make_file("/upper/locked/private", "p");
    CHECK_EQ(tree_stat("locked/private", &status), KERNEL_FS_WALK);
    CHECK_EQ(tree_stat("locked/missing", &status), KERNEL_FS_WALK);
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], overlay.layers[2], overlay.device,
                                        "locked/private", 1, &status, NULL, NULL), 0);
    CHECK_EQ(status.size, 1);
    CHECK_EQ(unlink_at("/upper/locked/private", 0), 0);
    CHECK_EQ(remove_dir("/upper/locked"), 0);
}

static unsigned descents;

static int descend_image(void *fs, KernelFsNode dir, const char *name, KernelFsNode *child) {
    ++descents;
    CHECK(!strcmp(name, "lib"));
    KernelStat st;
    return kernel_indexfs_ops.lookup(fs, dir, name, &st, child);
}

static void test_tree_descent(void) {
    KernelFsLayer lower = overlay.layers[2];
    KernelFsOps ops = *lower.ops;
    ops.descend = descend_image;
    lower.ops = &ops;
    KernelStat st;
    descents = 0;
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], lower, overlay.device, "usr/lib/a", 1, &st, NULL, NULL), 0);
    CHECK_EQ(st.size, 1);
    CHECK_EQ(descents, 1);
    descents = 0;
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], lower, overlay.device, "usr/lib/a", 0, &st, NULL, NULL), 0);
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], lower, overlay.device, "usr/../a", 1, &st, NULL, NULL),
             KERNEL_FS_WALK);
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], lower, overlay.device, "usr/.wh.lib/a", 1, &st, NULL, NULL),
             -LINUX_ENOENT);
    CHECK_EQ(make_dir("/upper/usr", 0755), 0);
    make_file("/upper/usr/.wh.lib", "");
    CHECK_EQ(kernel_overlayfs_stat_tree(overlay.layers[0], lower, overlay.device, "usr/lib/a", 1, &st, NULL, NULL),
             -LINUX_ENOENT);
    CHECK_EQ(descents, 0);
    CHECK_EQ(unlink_at("/upper/usr/.wh.lib", 0), 0);
    CHECK_EQ(remove_dir("/upper/usr"), 0);
}

// Change the device observed for an intermediate directory without
// changing the lookup key. A prior walk must not decide the next boundary.
static int volume_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = kernel_indexfs_ops.lookup(fs, dir, name, out, child);
    if (!error) out->dev = !strcmp(name, "lib") ? 42 : 41;
    return error;
}

static void test_volume_tree(void) {
    KernelFsLayer upper = overlay.layers[0], lower = overlay.layers[2];
    KernelFsOps ops = *lower.ops;
    ops.lookup = volume_lookup;
    ops.descend = descend_image;
    lower.ops = &ops;
    size_t prefix;
    uint64_t device;
    descents = 0;
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", KERNEL_TREE_SEARCH_ALL, &device, &prefix), 0);
    CHECK_EQ(device, 42);
    CHECK_EQ(prefix, 7);
    CHECK_EQ(descents, 0);
    CHECK_EQ(make_dir("/upper/usr", 0755), 0);
    make_file("/upper/usr/.wh.lib", "");
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", 0, &device, &prefix), -LINUX_ENOENT);
    CHECK_EQ(unlink_at("/upper/usr/.wh.lib", 0), 0);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", 0, &device, &prefix), 0);
    CHECK_EQ(device, 42);
    make_file("/upper/usr/.wh..wh..opq", "");
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", 0, &device, &prefix), -LINUX_ENOENT);
    CHECK_EQ(unlink_at("/upper/usr/.wh..wh..opq", 0), 0);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", 0, &device, &prefix), 0);
    CHECK_EQ(device, 42);
    CHECK_EQ(change_mode("/upper/usr", 0700), 0);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/lib", 0, &device, &prefix), KERNEL_FS_WALK);
    CHECK_EQ(remove_dir("/upper/usr"), 0);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "etc/dir", 0, &device, &prefix), 0);
    CHECK_EQ(prefix, 3);
    CHECK_EQ(device, 41);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "etc/link", 0, &device, &prefix), KERNEL_FS_WALK);
    CHECK_EQ(kernel_overlayfs_volume_tree(upper, lower, "usr/../bin", 0, &device, &prefix), KERNEL_FS_WALK);
}

static void test_tree_directory(void) {
    KernelOverlayFs two;
    CHECK_EQ(kernel_overlayfs_init(&two, overlay.layers[0], &overlay.layers[2], 1), 0);
    KernelStat raw, merged;
    KernelFsNode node;
    const char *path = "usr/lib";
    uint64_t generation = kernel_dcache_generation();
    int result = kernel_overlayfs_stat_tree(two.layers[0], two.layers[1], two.device, path, 1, &raw, &node, NULL);
    CHECK_EQ(result, 0);
    if (!result) {
        KernelOpened opened = {0};
        result = kernel_overlayfs_open_lower(&two, path, generation, node, &raw, KOPEN_DIRECTORY, &opened);
        CHECK_EQ(result, 0);
        if (!result) {
            GuestFdResource *dir = &opened.resource;
            CHECK_EQ(dir->ops->stat(dir->metadata, &merged), 0);
            CHECK_EQ(merged.dev, two.device);
            CHECK_EQ(merged.backing_ino, raw.ino);
            CHECK_EQ(merged.backing_dev, raw.dev);
            unsigned char names[256] = {0};
            uint64_t ino;
            CHECK(dir->ops->getdents(dir->metadata, names, sizeof(names)) > 0);
            memcpy(&ino, names, sizeof(ino));
            CHECK_EQ(ino, merged.ino);
            CHECK_EQ(dir->ops->lseek(dir->metadata, 0, 0), 0);
            CHECK(kernel_overlayfs_volume_dirents(dir, names, sizeof(names)) > 0);
            memcpy(&ino, names, sizeof(ino));
            CHECK_EQ(ino, raw.ino);
            kernel_opened_release(&opened);
        }
    }
    CHECK_EQ(make_dir("/upper/usr", 0755), 0);
    CHECK_EQ(make_dir("/upper/usr/lib", 0755), 0);
    // A lower file in a merged directory yields the lower parent, so the
    // regular layer open still runs with its normal flags and file owner.
    const char *leaf = "usr/lib/a";
    result = kernel_overlayfs_stat_tree(two.layers[0], two.layers[1], two.device, leaf, 1, &raw, &node, NULL);
    CHECK_EQ(result, 0);
    if (!result) {
        KernelOpened opened = {0};
        result = kernel_overlayfs_open_lower(&two, leaf, generation, node, &raw, KOPEN_RDONLY, &opened);
        CHECK_EQ(result, 0);
        if (!result) {
            char byte = 0;
            const GuestFdResource *file = kernel_opened_resource(&opened);
            CHECK_EQ(file->ops->read(file->metadata, &byte, 1, KOPEN_RDONLY), 1);
            CHECK_EQ(byte, 'a');
            kernel_opened_release(&opened);
        }
    }
    const uint64_t flags[] = {KOPEN_DIRECTORY, KOPEN_WRONLY, KOPEN_TRUNC};
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        result = kernel_overlayfs_stat_tree(two.layers[0], two.layers[1], two.device, leaf, 1, &raw, &node, NULL);
        CHECK_EQ(result, 0);
        if (result) continue;
        KernelOpened opened = {0};
        result = kernel_overlayfs_open_lower(&two, leaf, generation, node, &raw, flags[i], &opened);
        CHECK_EQ(result, flags[i] == KOPEN_DIRECTORY ? -LINUX_ENOTDIR : KERNEL_FS_WALK);
        if (!result) kernel_opened_release(&opened);
    }
    make_file("/upper/usr/lib/.wh.a", "");
    CHECK_EQ(kernel_overlayfs_stat_tree(two.layers[0], two.layers[1], two.device, leaf, 1, &raw, &node, NULL),
             -LINUX_ENOENT);
    CHECK_EQ(unlink_at("/upper/usr/lib/.wh.a", 0), 0);
    make_file("/upper/usr/lib/a", "upper");
    const char *fallback[] = {"usr/lib", "etc/link", "usr/lib/a"};
    for (size_t i = 0; i < sizeof(fallback) / sizeof(fallback[0]); ++i)
        CHECK_EQ(kernel_overlayfs_stat_tree(two.layers[0], two.layers[1], two.device, fallback[i], 1, &raw, &node, NULL),
                 KERNEL_FS_WALK);
    CHECK_EQ(unlink_at("/upper/usr/lib/a", 0), 0);
    CHECK_EQ(remove_dir("/upper/usr/lib"), 0);
    CHECK_EQ(remove_dir("/upper/usr"), 0);
    kernel_overlayfs_destroy(&two);
}

static void test_merge(void) {
    // The middle layer adds names, and has one the image has: the middle one wins.
    CHECK_EQ(make_dir("/middle/bin", 0755), 0);
    make_file("/middle/bin/sh", "sh-middle");
    make_file("/middle/bin/busybox", "bb");
    make_file("/middle/top", "top");
    CHECK(!strcmp(listing("/bin"), ". .. busybox ls sh "));
    CHECK(!strcmp(listing("/"), ". .. bin etc top usr "));
    CHECK(!strcmp(contents("/bin/sh"), "sh-middle"));
    CHECK(!strcmp(contents("/bin/ls"), "ls"));
    CHECK(!strcmp(contents("/etc/link"), "127.0.0.1 localhost\n"));
    int64_t result;
    CHECK(!strcmp(read_link("/etc/link", &result), "/etc/hosts"));
    // Nothing is in the upper layer yet.
    CHECK(!strcmp(listing("/upper"), ". .. "));
    // A file shadows a directory of a layer below; a whiteout of the middle layer hides the image's.
    make_file("/middle/usr", "file");
    CHECK(!strcmp(contents("/usr"), "file"));
    CHECK_EQ(unlink_at("/middle/usr", 0), 0);
    CHECK(!strcmp(listing("/usr/lib"), ". .. a "));
    CHECK_EQ(make_dir("/middle/usr", 0755), 0);
    make_file("/middle/usr/.wh.lib", "");
    CHECK(!exists("/usr/lib"));
    CHECK(!strcmp(listing("/usr"), ". .. "));
    CHECK_EQ(unlink_at("/middle/usr/.wh.lib", 0), 0);
    CHECK(exists("/usr/lib/a"));
    // Reserved names are neither shown nor made.
    CHECK(!exists("/usr/.wh.lib"));
    CHECK_EQ(open_path("/.wh.x", KOPEN_WRONLY | KOPEN_CREAT, 0644), -LINUX_EINVAL);
    CHECK_EQ(make_dir("/etc/.wh..wh..opq", 0755), -LINUX_EINVAL);
}

static void test_stat(void) {
    LinuxStatX86_64 before, after, upper;
    // A directory keeps its device and inode number when it is copied up.
    CHECK_EQ(stat_path("/etc", &before), 0);
    CHECK_EQ(stat_path("/upper", &upper), 0);
    CHECK(before.st_dev != upper.st_dev);
    make_file("/etc/new", "new");
    CHECK(exists("/upper/etc/new"));
    CHECK_EQ(stat_path("/etc", &after), 0);
    CHECK(before.st_ino == after.st_ino && before.st_dev == after.st_dev);
    // An open directory's fstat agrees with stat.
    int64_t fd = open_path("/etc", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK(before.st_ino == after.st_ino && before.st_dev == after.st_dev);
    close_fd(fd);
    // A file is its layer's: fstat of it open agrees with stat.
    CHECK_EQ(stat_path("/bin/ls", &before), 0);
    fd = open_path("/bin/ls", KOPEN_RDONLY, 0);
    CHECK_EQ(stat_fd(fd, &after), 0);
    CHECK(before.st_ino == after.st_ino && before.st_dev == after.st_dev);
    close_fd(fd);
    // readdir agrees with stat, for a merged directory and a file.
    CHECK_EQ(stat_path("/bin", &before), 0);
    CHECK_EQ(listed_inode("/", "bin"), before.st_ino);
    CHECK_EQ(stat_path("/bin/sh", &before), 0);
    CHECK_EQ(listed_inode("/bin", "sh"), before.st_ino);
    // statfs is the upper layer's, as an overlay.
    uint64_t buffer = guest_alloc(sizeof(LinuxStatfs));
    CHECK_EQ(call(KFILE_STATFS, guest_string("/bin"), buffer, 0, 0, 0), 0);
    CHECK_EQ(((LinuxStatfs *)host(buffer))->f_type, 0x794c7630);
}

// Every change through descriptor `fd` that needs no writable description: EROFS.
static void check_unchangeable(uint64_t fd) {
    const uint64_t attribute[6] = {fd, guest_string("user.t"), guest_string("x"), 1, 0, KFILE_XATTR_FD};
    CHECK_EQ(call(KFILE_FCHMOD, fd, 0600, 0, 0, 0), -LINUX_EROFS);
    CHECK_EQ(call(KFILE_FCHOWN, fd, 7, 7, 0, 0), -LINUX_EROFS);
    CHECK_EQ(call(KFILE_UTIMENSAT, fd, 0, 0, 0, 0), -LINUX_EROFS);
    CHECK_EQ(kernel_files_operation(&files, &memory, KFILE_SETXATTR, attribute), -LINUX_EROFS);
    CHECK_EQ(kernel_files_operation(&files, &memory, KFILE_REMOVEXATTR, attribute), -LINUX_EROFS);
}

// A descriptor of a lower layer's file, opened to read, changes nothing of it, though the layer's own
// file system would (GuestFdResource.read_only); nor does one of a read-only mount.
static void test_lower_descriptor(void) {
    make_file("/middle/bin/kept", "kept");
    LinuxStatX86_64 before, after;
    CHECK_EQ(stat_path("/middle/bin/kept", &before), 0);
    int64_t fd = open_path("/bin/kept", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    check_unchangeable((uint64_t)fd);
    close_fd(fd);
    fd = open_path("/read-only/bin/kept", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    check_unchangeable((uint64_t)fd);
    close_fd(fd);
    CHECK_EQ(stat_path("/middle/bin/kept", &after), 0);
    CHECK(after.st_mode == before.st_mode && after.st_uid == before.st_uid && after.st_ctime_sec == before.st_ctime_sec &&
          after.st_ctime_nsec == before.st_ctime_nsec);
    // The upper layer's own file is one like any other.
    CHECK_EQ(change_mode("/bin/kept", 0640), 0);
    fd = open_path("/bin/kept", KOPEN_RDONLY, 0);
    CHECK_EQ(call(KFILE_FCHMOD, (uint64_t)fd, 0600, 0, 0, 0), 0);
    close_fd(fd);
    CHECK_EQ(stat_path("/bin/kept", &after), 0);
    CHECK_EQ(after.st_mode, 0100600);
    CHECK_EQ(unlink_at("/bin/kept", 0), 0);
}

static void test_copy_up(void) {
    // A read before the copy-up keeps reading what it opened.
    int64_t reader = open_path("/etc/hosts", KOPEN_RDONLY, 0);
    CHECK(reader >= 0);
    int64_t writer = open_path("/etc/hosts", KOPEN_WRONLY | KOPEN_APPEND, 0);
    CHECK(writer >= 0);
    CHECK_EQ(write_text(writer, "10.0.0.1 x\n"), 11);
    CHECK(!strcmp(contents("/etc/hosts"), "127.0.0.1 localhost\n10.0.0.1 x\n"));
    CHECK(!strcmp(contents("/upper/etc/hosts"), "127.0.0.1 localhost\n10.0.0.1 x\n"));
    CHECK(!strcmp(read_text(reader, 64), "127.0.0.1 localhost\n"));
    // The writer keeps writing to the copy after other opens.
    int64_t again = open_path("/etc/hosts", KOPEN_RDWR, 0);
    CHECK_EQ(write_text(writer, "y\n"), 2);
    CHECK(!strcmp(read_text(again, 64), "127.0.0.1 localhost\n10.0.0.1 x\ny\n"));
    close_fd(again);
    close_fd(writer);
    close_fd(reader);
    // Mode and times go with the copy; the hidden copy's name does not stay.
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/upper/etc/hosts", &status), 0);
    CHECK_EQ(status.st_mode, 0100644);
    CHECK_EQ(count_entries("/upper/etc"), 4); // ., .., hosts and new
    // O_TRUNC copies no data; truncate, chmod and utimens copy up.
    make_file("/bin/sh", "new-sh");
    CHECK(!strcmp(contents("/bin/sh"), "new-sh"));
    CHECK(!strcmp(contents("/middle/bin/sh"), "sh-middle"));
    CHECK_EQ(call(KFILE_TRUNCATE, guest_string("/usr/lib/a"), 0, 0, 0, 0), 0);
    CHECK(exists("/upper/usr/lib/a"));
    CHECK_EQ(change_mode("/etc/dir/x", 0600), 0);
    CHECK_EQ(stat_path("/etc/dir/x", &status), 0);
    CHECK_EQ(status.st_mode, 0100600);
    CHECK(!strcmp(contents("/upper/etc/dir/x"), "x"));
    CHECK_EQ(set_times("/bin/ls", 5, 7, 0), 0);
    CHECK_EQ(stat_path("/bin/ls", &status), 0);
    CHECK(status.st_mtime_sec == 7 && !strcmp(contents("/upper/bin/ls"), "ls"));
    // A directory's chmod copies it up alone.
    CHECK_EQ(change_mode("/usr", 0700), 0);
    CHECK_EQ(stat_path("/upper/usr", &status), 0);
    CHECK_EQ(status.st_mode, 040700);
    CHECK_EQ(change_mode("/usr", 0755), 0);
    // Opening a link for writing writes its target.
    int64_t fd = open_path("/etc/link", KOPEN_WRONLY | KOPEN_TRUNC, 0);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK(!strcmp(contents("/etc/hosts"), ""));
    CHECK_EQ(lstat_path("/etc/link", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
}

static void test_whiteouts(void) {
    // rm /bin/ls: the image's file is hidden by a whiteout in the upper layer.
    CHECK_EQ(unlink_at("/upper/bin/ls", 0), 0); // as if it had never been copied up
    CHECK(!strcmp(contents("/bin/ls"), "ls"));
    CHECK_EQ(unlink_at("/bin/ls", 0), 0);
    CHECK(!exists("/bin/ls"));
    CHECK_EQ(tree_stat("bin/ls", &(KernelStat){0}), -LINUX_ENOENT);
    CHECK(!strcmp(listing("/bin"), ". .. busybox sh "));
    CHECK(exists("/upper/bin/.wh.ls"));
    CHECK_EQ(unlink_at("/bin/ls", 0), -LINUX_ENOENT);
    // A new file where the whiteout is takes the name back; the whiteout goes on hiding the image's.
    make_file("/bin/ls", "new-ls");
    CHECK(!strcmp(contents("/bin/ls"), "new-ls"));
    CHECK(!strcmp(listing("/bin"), ". .. busybox ls sh "));
    CHECK(exists("/upper/bin/.wh.ls"));
    // Removing a file only the upper layer has leaves no whiteout.
    CHECK_EQ(unlink_at("/etc/new", 0), 0);
    CHECK(!exists("/upper/etc/.wh.new"));
    // A file that was copied up and removed needs one.
    CHECK_EQ(unlink_at("/bin/sh", 0), 0);
    CHECK(!exists("/bin/sh") && exists("/upper/bin/.wh.sh"));
}

static void test_directories(void) {
    // rmdir needs the merged directory to be empty.
    CHECK_EQ(remove_dir("/etc/dir"), -LINUX_ENOTEMPTY);
    CHECK_EQ(unlink_at("/etc/dir/x", 0), 0);
    CHECK_EQ(remove_dir("/etc/dir"), 0);
    CHECK(!exists("/etc/dir") && exists("/upper/etc/.wh.dir"));
    // A directory made where a whiteout is is opaque: the image's x stays hidden.
    CHECK_EQ(make_dir("/etc/dir", 0755), 0);
    CHECK(!strcmp(listing("/etc/dir"), ". .. "));
    CHECK(!exists("/etc/dir/x"));
    CHECK(exists("/upper/etc/dir/.wh..wh..opq"));
    make_file("/etc/dir/y", "y");
    CHECK_EQ(tree_stat("etc/dir/x", &(KernelStat){0}), -LINUX_ENOENT);
    CHECK_EQ(tree_stat("etc/dir/y", &(KernelStat){0}), 0);
    CHECK(!strcmp(listing("/etc/dir"), ". .. y "));
    // rmdir of an opaque directory removes its marker with it.
    CHECK_EQ(unlink_at("/etc/dir/y", 0), 0);
    CHECK_EQ(remove_dir("/etc/dir"), 0);
    CHECK(!exists("/etc/dir"));
    // rm -r of a lower directory.
    CHECK_EQ(unlink_at("/usr/lib/a", 0), 0);
    CHECK_EQ(remove_dir("/usr/lib"), 0);
    CHECK(!strcmp(listing("/usr"), ". .. "));
    CHECK_EQ(remove_dir("/"), -LINUX_EBUSY);
}

// Another writer creates the destination after the overlay checked for its absence.
static int rename_after_create(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                               const char *to_path, unsigned flags) {
    KernelOpened entry;
    int error = kernel_tmpfs_ops.open(fs, to, to_path, KOPEN_CREAT | KOPEN_EXCL | KOPEN_WRONLY, 0600, NULL, &entry);
    if (error) return error;
    kernel_opened_release(&entry);
    return kernel_tmpfs_ops.rename(fs, from, from_path, to, to_path, flags);
}

static void test_rename(void) {
    // A directory of a lower layer cannot move.
    CHECK_EQ(rename_at("/bin", "/bin2", 0), -LINUX_EXDEV);
    CHECK_EQ(rename_at("/usr", "/usr2", 0), -LINUX_EXDEV);
    // One only the upper layer has can.
    CHECK_EQ(make_dir("/new", 0755), 0);
    make_file("/new/f", "f");
    CHECK_EQ(rename_at("/new", "/new2", 0), 0);
    CHECK(!strcmp(contents("/new2/f"), "f"));
    // A file of a lower layer moves by copy-up, and leaves a whiteout.
    CHECK_EQ(rename_at("/top", "/new2/top", 0), 0);
    CHECK(!exists("/top") && exists("/upper/.wh.top"));
    CHECK(!strcmp(contents("/new2/top"), "top"));
    // Onto a lower file: it is replaced.
    make_file("/etc/a", "a");
    CHECK_EQ(rename_at("/etc/a", "/etc/secret", 0), 0);
    CHECK(!strcmp(contents("/etc/secret"), "a") && !exists("/etc/a"));
    // A link moves as a link.
    CHECK_EQ(rename_at("/etc/link", "/etc/link2", 0), 0);
    LinuxStatX86_64 status;
    CHECK_EQ(lstat_path("/etc/link2", &status), 0);
    CHECK_EQ(status.st_mode & 0170000, 0120000);
    CHECK(!exists("/etc/link"));
    // An upper directory moved onto the name of a removed lower directory hides what was there.
    CHECK_EQ(make_dir("/d", 0755), 0);
    CHECK_EQ(rename_at("/d", "/usr/lib", 0), 0);
    CHECK(!strcmp(listing("/usr/lib"), ". .. "));
    CHECK_EQ(remove_dir("/usr/lib"), 0);
    // Exchanging names, NOREPLACE, into itself.
    make_file("/p", "p");
    make_file("/q", "q");
    CHECK_EQ(rename_at("/p", "/q", KERNEL_RENAME_NOREPLACE), -LINUX_EEXIST);
    KernelFsOps competing_upper = kernel_tmpfs_ops;
    competing_upper.rename = rename_after_create;
    overlay.layers[0].ops = &competing_upper;
    CHECK_EQ(rename_at("/p", "/rename-race-target", KERNEL_RENAME_NOREPLACE), -LINUX_EEXIST);
    overlay.layers[0].ops = &kernel_tmpfs_ops;
    CHECK(!strcmp(contents("/p"), "p"));
    CHECK(exists("/upper/rename-race-target") && !*contents("/upper/rename-race-target"));
    CHECK_EQ(rename_at("/new2", "/new2/sub", 0), -LINUX_EINVAL);
    CHECK_EQ(rename_at("/p", "/bin", 0), -LINUX_EISDIR);
    CHECK_EQ(rename_at("/new2", "/p", 0), -LINUX_ENOTDIR);
}

static void test_links(void) {
    // A hard link to a lower file copies it up; the two names are one file after.
    make_file("/middle/bin/tool", "tool");
    CHECK_EQ(link_at("/bin/tool", "/bin/tool2", 0), 0);
    LinuxStatX86_64 one, two;
    CHECK_EQ(stat_path("/bin/tool", &one), 0);
    CHECK_EQ(stat_path("/bin/tool2", &two), 0);
    CHECK(one.st_ino == two.st_ino && one.st_dev == two.st_dev && two.st_nlink == 2);
    CHECK_EQ(link_at("/bin", "/bin3", 0), -LINUX_EPERM);
    CHECK_EQ(link_at("/bin/tool", "/bin/tool2", 0), -LINUX_EEXIST);
    // Symbolic links are made in the upper layer.
    CHECK_EQ(symlink_at("/bin/tool", "/etc/tool"), 0);
    CHECK(!strcmp(contents("/etc/tool"), "tool"));
}

static void test_open_directories(void) {
    // An open directory goes on listing after its directory is copied up and changed.
    int64_t fd = open_path("/etc", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    char names[512];
    CHECK(list_dir(fd, names, sizeof(names), 4096) > 0);
    make_file("/etc/later", "l");
    CHECK_EQ(seek(fd, 0, SEEK_SET_), 0);
    CHECK(list_dir(fd, names, sizeof(names), 4096) > 0);
    CHECK(strstr(names, "later ") != NULL);
    // A directory descriptor is a working dirfd.
    int64_t file = open_at(fd, "later", KOPEN_RDONLY, 0);
    CHECK(file >= 0 && !strcmp(read_text(file, 8), "l"));
    close_fd(file);
    CHECK_EQ(change_dir("/etc"), 0);
    CHECK(!strcmp(cwd(), "/etc"));
    CHECK(!strcmp(contents("later"), "l"));
    CHECK_EQ(change_dir("/"), 0);
    close_fd(fd);
}

// A snapshot of an earlier vmia counted a merged directory's entries (0 ".", 1 "..", then the
// names in the order of their bytes); a position now is a cookie (core/fs/overlayfs.c,
// "Positions"). kernel_overlayfs_position_of_entry gives the cookie that goes on from entry k
// exactly, when there is one: when the first k - 2 names by bytes are the first k - 2 by cookie;
// otherwise -ERANGE (core/snapshot/snapshot.c refuses the restore).
static void test_position_of_entry(void) {
    enum { COUNT = 12 };
    char path[64], by_cookie[COUNT][16], by_bytes[COUNT][16];
    CHECK_EQ(make_dir("/entries", 0755), 0);
    for (int index = 0; index < COUNT; ++index) {
        snprintf(path, sizeof(path), "/entries/n%02d", index);
        make_file(path, "e");
        snprintf(by_bytes[index], sizeof(by_bytes[index]), "n%02d", index);
    }
    int64_t fd = open_path("/entries", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    char names[512];
    CHECK_EQ(list_dir(fd, names, sizeof(names), 4096), COUNT + 2);
    int count = 0;
    for (char *word = strtok(names, " "); word; word = strtok(NULL, " "))
        if (strcmp(word, ".") && strcmp(word, "..") && count < COUNT) strcpy(by_cookie[count++], word);
    CHECK_EQ(count, COUNT);
    GuestFileDescription *file = guest_fd_acquire(&table, (int)fd);
    CHECK(file != NULL);
    for (int entry = 0; entry <= COUNT + 2; ++entry) {
        int passed = entry > 2 ? entry - 2 : 0, exact = 1;
        // Exact when the names passed by bytes are the names passed by cookie.
        for (int index = 0; index < passed; ++index) {
            int found = 0;
            for (int other = 0; other < passed; ++other) found |= !strcmp(by_bytes[index], by_cookie[other]);
            exact &= found;
        }
        int64_t position = kernel_overlayfs_position_of_entry(guest_file_resource(file), entry);
        if (!exact) {
            CHECK_EQ(position, -LINUX_ERANGE);
            continue;
        }
        CHECK(position >= 0);
        CHECK_EQ(seek(fd, position, SEEK_SET_), position);
        char rest[512];
        int left = list_dir(fd, rest, sizeof(rest), 4096);
        // What is read on: from "." or "..", or the names not passed, each once.
        CHECK_EQ(left, entry < 2 ? COUNT + 2 - entry : COUNT - passed);
        for (int index = passed; index < COUNT; ++index) {
            char word[16];
            snprintf(word, sizeof(word), " %s ", by_bytes[index]);
            char spaced[520];
            snprintf(spaced, sizeof(spaced), " %s", rest);
            CHECK(strstr(spaced, word) != NULL);
        }
    }
    // Entries 0 to 2 and the end are always exact.
    CHECK_EQ(kernel_overlayfs_position_of_entry(guest_file_resource(file), 2), 2);
    CHECK(kernel_overlayfs_position_of_entry(guest_file_resource(file), COUNT + 2) > 2);
    guest_file_release(file);
    close_fd(fd);
    // Not a merged directory.
    fd = open_path("/entries/n00", KOPEN_RDONLY, 0);
    file = guest_fd_acquire(&table, (int)fd);
    CHECK_EQ(kernel_overlayfs_position_of_entry(guest_file_resource(file), 5), -LINUX_ENOTDIR);
    guest_file_release(file);
    close_fd(fd);
}

// A snapshot records an overlay by its layers; a tmpfs upper layer by its name, whose files the
// snapshot's SNAPSHOT_TMPFS section holds.
static void test_snapshot(void) {
    KernelFsSnapshot what = {0};
    CHECK_EQ(kernel_overlayfs_ops.snapshot(&overlay, &what), 0);
    CHECK(!strcmp(what.kind, "overlay"));
    CHECK(!strncmp(what.identity, "tmpfs:tmpfs,", 12));
    KernelOverlayFs images;
    KernelFsLayer image = {&kernel_indexfs_ops, &image_fs.index, kernel_imagefs_root(&image_fs)};
    CHECK_EQ(kernel_overlayfs_init(&images, image, &image, 1), 0);
    CHECK_EQ(kernel_overlayfs_ops.snapshot(&images, &what), 0);
    CHECK(!strncmp(what.identity, "imagefs:", 8) && strstr(what.identity, ",imagefs:") && !what.rebind);
    kernel_overlayfs_destroy(&images);
}

// A guest that is not root may not change root's files: copy-up asks the lower file's permission.
static int test_not_root(void) {
    setup();
    CHECK_EQ(open_path("/etc/hosts", KOPEN_WRONLY, 0), -LINUX_EACCES);
    CHECK_EQ(open_path("/etc/hosts", KOPEN_RDONLY | KOPEN_TRUNC, 0), -LINUX_EACCES);
    CHECK_EQ(call(KFILE_TRUNCATE, guest_string("/etc/hosts"), 0, 0, 0, 0), -LINUX_EACCES);
    CHECK(!strcmp(contents("/etc/hosts"), "127.0.0.1 localhost\n"));
    CHECK(!exists("/upper/etc"));
    return check_result();
}

typedef struct {
    int64_t length;
    int visits, stop;
} ListProbe;

static int64_t probe_small(void *fs, KernelFsNode dir, void *buffer, size_t capacity) {
    (void)dir;
    ListProbe *probe = fs;
    if (probe->length) return probe->length;
    size_t used = 0;
    for (int i = 0; i < 200; i++) {
        size_t n = kernel_dirent64((char *)buffer + used, capacity - used, i + 1, i + 1, 8, "record");
        if (!n) return -LINUX_EOVERFLOW;
        used += n;
    }
    return (int64_t)used;
}

static int probe_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out) {
    (void)fs;
    (void)dir;
    (void)path;
    (void)flags;
    (void)mode;
    (void)owner;
    (void)out;
    return -LINUX_ENOENT;
}

static int probe_visit(void *context, const char *name, uint64_t ino, uint8_t type) {
    ListProbe *probe = context;
    probe->visits++;
    CHECK(!strcmp(name, "record") && ino == (uint64_t)probe->visits && type == 8);
    return probe->stop;
}

static void test_list_small(void) {
    const KernelFsOps ops = {.list_small = probe_small, .open = probe_open};
    KernelFsNode node = {0};
    ListProbe p = {0};
    CHECK(kernel_fs_list(&ops, &p, node, probe_visit, &p) == 0 && p.visits == 200);
    // Only the source can ask to retry. Never repeat a callback after it returns EOVERFLOW.
    p = (ListProbe){.stop = -LINUX_EOVERFLOW};
    CHECK(kernel_fs_list(&ops, &p, node, probe_visit, &p) == -LINUX_EOVERFLOW && p.visits == 1);
    p = (ListProbe){.length = -LINUX_EOVERFLOW};
    CHECK(kernel_fs_list(&ops, &p, node, probe_visit, &p) == -LINUX_ENOENT && !p.visits);
    p = (ListProbe){.length = KERNEL_LISTING_ONESHOT + 1};
    CHECK(kernel_fs_list(&ops, &p, node, probe_visit, &p) == -LINUX_EIO && !p.visits);
}

int main(void) {
    // A child runs as an ordinary user (--user 1000), then this process as root, the default.
    pid_t child = fork();
    if (!child) {
        kernel_identity_configure(&(KernelIdentity){.uid = 1000, .gid = 1000});
        _exit(test_not_root());
    }
    int status = 0;
    CHECK(child > 0 && waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    setup();
    test_list_small();
    test_tree_stat();
    test_tree_links();
    test_tree_descent();
    test_volume_tree();
    test_tree_directory();
    test_merge();
    test_stat();
    test_copy_up();
    test_lower_descriptor();
    test_whiteouts();
    test_directories();
    test_rename();
    test_links();
    test_open_directories();
    test_position_of_entry();
    test_snapshot();
    guest_fd_table_close_all(&table);
    return check_result();
}
