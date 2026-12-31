// overlayfs (core/fs/overlayfs.h) walked node by node under the directory entry cache
// (core/fs/dcache.h), as the Windows worker's root is: an upper tmpfs whose store the instance shares
// over an image (imagefs), with the instance's journal in shared memory. The overlay is TRUST
// (the image is IMMUTABLE, the tmpfs TRUST): a walk the cache knows asks no layer anything, and
// what one process changes (copy-ups, whiteouts, opaque directories, renames across layers,
// names made where the cache had none) shows in another, forked, which holds the directories it
// came through in its cache, as its working directory and as open directories. A tmpfs of the
// instance's on its own, at /tmp, is TRUST as well.

#include "core/task/cred.h"
#include "core/fs/dcache.h"
#include "guest_calls.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "fs/imagefs.h"
#include "fs/kernfs.h"
#include "fs/overlayfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static KernelInstanceShared *shared;
static KernelLocalInstance local;
static KernelProcess process;
static KernelTask task;
static KernelTmpFs upper_fs, tmp_fs;
static KernelImageFs image_fs;
static KernelOverlayFs overlay;
static unsigned char image[4096];

typedef struct {
    const char *path;
    uint32_t mode;
    const char *data;
} ImageRecord;

// The lower layer, sorted by path.
static const ImageRecord image_records[] = {
    {"/bin", 040755, NULL},
    {"/bin/ls", 0100755, "ls"},
    {"/bin/sh", 0100755, "sh"},
    {"/etc", 040755, NULL},
    {"/etc/deep", 040755, NULL},
    {"/etc/deep/er", 040755, NULL},
    {"/etc/deep/er/f", 0100644, "f"},
    {"/etc/hosts", 0100644, "hosts"},
    {"/opt", 040755, NULL},
    {"/opt/a", 040755, NULL},
    {"/opt/a/x", 0100644, "x"},
    {"/srv", 040755, NULL},
    {"/srv/d", 040755, NULL},
    {"/srv/d/old", 0100644, "old"},
    {"/usr", 040755, NULL},
    {"/usr/lib", 040755, NULL},
    {"/usr/lib/a", 0100644, "a"},
    {"/var", 040755, NULL},
    {"/var/d", 040755, NULL},
    {"/var/d/old", 0100644, "old"},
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
    memcpy(image, "ELFROOT2", 8);
    put64(image + 8, COUNT);
    put64(image + 16, cursor);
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

// The upper layer's operations, with `meanwhile` run once after its next mkdir: what another thread
// does once the directory is there and before the copy-up says so.
static KernelFsOps upper_ops;
static void (*meanwhile)(void);

static int hooked_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    int error = kernel_tmpfs_ops.mkdir(fs, dir, path, mode, owner);
    if (meanwhile) {
        void (*run)(void) = meanwhile;
        meanwhile = NULL;
        run();
    }
    return error;
}

static void setup(void) {
    guest_calls_init();
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    process = (KernelProcess){.instance = &local.instance};
    task = (KernelTask){.process = &process};
    kernel_current = &task;
    CHECK_EQ(kernel_imagefs_init(&image_fs, image, build_image()), 0);
    CHECK_EQ(kernel_tmpfs_attach(&upper_fs, &local.instance, "/"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&tmp_fs, &local.instance, "/tmp"), 0);
    upper_ops = kernel_tmpfs_ops;
    upper_ops.mkdir = hooked_mkdir;
    KernelFsLayer upper = {&upper_ops, &upper_fs, {0, 0}};
    KernelFsLayer lower = {&kernel_indexfs_ops, &image_fs.index, kernel_imagefs_root(&image_fs)};
    CHECK_EQ(kernel_overlayfs_init(&overlay, upper, &lower, 1), 0);
    const KernelMount *root =
        kernel_files_mount(&files, "/", &kernel_overlayfs_ops, &overlay, kernel_overlayfs_root(&overlay), 0);
    CHECK(root != NULL);
    CHECK(kernel_files_mount(&files, "/tmp", &kernel_tmpfs_ops, &tmp_fs, (KernelFsNode){0}, 0) != NULL);
    CHECK_EQ(kernel_dcache_policy(root, &shared->dcache), KERNEL_FS_CACHE_TRUST);
    CHECK_EQ(kernel_dcache_policy(&files.fs->mounts[0], &shared->dcache), KERNEL_FS_CACHE_TRUST); // /tmp
}

static KernelDcacheStats stats(void) {
    KernelDcacheStats out;
    kernel_dcache_stats(&out);
    return out;
}

static int64_t make_file(const char *path, const char *text) {
    int64_t fd = open_path(path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0644);
    if (fd < 0) return fd;
    int64_t written = write_text(fd, text);
    close_fd(fd);
    return written == (int64_t)strlen(text) ? 0 : -1;
}

static const char *contents(const char *path) {
    static char text[64];
    int64_t fd = open_path(path, KOPEN_RDONLY, 0);
    text[0] = 0;
    if (fd >= 0) strcpy(text, read_text(fd, sizeof(text) - 1));
    close_fd(fd);
    return text;
}

static int exists(const char *path) {
    LinuxStatX86_64 status;
    return lstat_path(path, &status) == 0;
}

static int by_name(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

// The names open directory `fd` lists from its start, in the order of their bytes: the overlay's
// order is its names' cookies (core/fs/overlayfs.c, "Positions").
static const char *listing_of(int64_t fd) {
    static char names[512], sorted[512];
    char *words[64];
    size_t count = 0;
    names[0] = sorted[0] = 0;
    if (seek(fd, 0, SEEK_SET_)) return sorted;
    list_dir(fd, names, sizeof(names), 4096);
    for (char *word = strtok(names, " "); word && count < 64; word = strtok(NULL, " ")) words[count++] = word;
    qsort(words, count, sizeof(*words), by_name);
    for (size_t index = 0, used = 0; index < count && used < sizeof(sorted); ++index)
        used += (size_t)snprintf(sorted + used, sizeof(sorted) - used, "%s ", words[index]);
    return sorted;
}

// Runs `body` in a forked process of the instance, as a forked worker is; 0 when it succeeded.
static int in_child(int (*body)(void)) {
    pid_t child = fork();
    if (!child) {
        kernel_local_instance_forked(&local);
        _exit(body() ? 1 : 0);
    }
    int status = -1;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ---- Tests --------------------------------------------------------------------------------------

// A second walk of the same path asks the cache only.
static void test_hits(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/etc/deep/er/f", &status), 0);
    KernelDcacheStats before = stats();
    CHECK_EQ(stat_path("/etc/deep/er/f", &status), 0);
    CHECK_EQ(stat_path("/etc/deep/er", &status), 0);
    KernelDcacheStats after = stats();
    CHECK_EQ(after.misses, before.misses);
    CHECK(after.hits >= before.hits + 5);
    // Negative entries: a missing directory on the way is answered by the cache too.
    CHECK_EQ(stat_path("/etc/none/x", &status), -LINUX_ENOENT);
    before = stats();
    CHECK_EQ(stat_path("/etc/none/x", &status), -LINUX_ENOENT);
    CHECK_EQ(stats().misses, before.misses);
}

// Whiteouts and opaque directories, in this process.
static void test_whiteouts(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/var/d/old", &status), 0);
    CHECK_EQ(unlink_at("/var/d/old", 0), 0);
    CHECK(!exists("/var/d/old"));
    CHECK_EQ(stat_path("/var/d/old/below", &status), -LINUX_ENOENT);
    // rm -r of a lower directory, then a new one by its name: opaque, empty.
    CHECK_EQ(stat_path("/opt/a/x", &status), 0);
    CHECK_EQ(unlink_at("/opt/a/x", 0), 0);
    CHECK_EQ(remove_dir("/opt/a"), 0);
    CHECK_EQ(stat_path("/opt/a/x", &status), -LINUX_ENOENT);
    CHECK_EQ(make_dir("/opt/a", 0755), 0);
    CHECK_EQ(stat_path("/opt/a/x", &status), -LINUX_ENOENT);
    CHECK_EQ(make_file("/opt/a/y", "y"), 0);
    CHECK(!strcmp(contents("/opt/a/y"), "y"));
    int64_t fd = open_path("/opt/a", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(!strcmp(listing_of(fd), ". .. y "));
    close_fd(fd);
}

// What the child of test_other_process changes.
static int change_from_child(void) {
    int bad = 0;
    // Copies /etc/deep and /etc/deep/er up, with a new file in it.
    bad |= make_file("/etc/deep/er/new", "new") != 0;
    // A lower file moves into another lower directory, which is copied up for it.
    bad |= rename_at("/bin/sh", "/usr/lib/sh", 0) != 0;
    // A whiteout, and a name made where the parent has a negative entry.
    bad |= unlink_at("/bin/ls", 0) != 0;
    bad |= make_file("/etc/none", "made") != 0;
    // An upper directory with the parent's working directory in it moves.
    bad |= rename_at("/up", "/up2", 0) != 0;
    // On the instance's own tmpfs.
    bad |= make_dir("/tmp/d", 0755) != 0 || make_file("/tmp/d/x", "x") != 0;
    return bad;
}

// Another process's changes show here, where the cache, the working directory and an open
// directory hold nodes from before them.
static void test_other_process(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/up", 0755), 0);
    CHECK_EQ(make_dir("/up/sub", 0755), 0);
    // What this process knows before: the lower-only directories, their names, and a cwd.
    CHECK_EQ(stat_path("/etc/deep/er/f", &status), 0);
    CHECK_EQ(stat_path("/etc/deep/er/new", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/usr/lib/a", &status), 0);
    CHECK_EQ(stat_path("/bin/ls", &status), 0);
    CHECK_EQ(stat_path("/etc/none/x", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/tmp/d/x", &status), -LINUX_ENOENT);
    int64_t dir = open_path("/etc/deep/er", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dir >= 0);
    CHECK(!strcmp(listing_of(dir), ". .. f "));
    CHECK_EQ(change_dir("/etc/deep/er"), 0);
    CHECK(!strcmp(contents("f"), "f"));

    CHECK_EQ(in_child(change_from_child), 0);

    // Through the cache. (The files' bytes are each process's own here: the test has no broker to
    // share the tmpfs's memory objects, so only names and attributes are compared.)
    CHECK(exists("/etc/deep/er/new"));
    CHECK(exists("/usr/lib/sh") && !exists("/bin/sh"));
    CHECK(!exists("/bin/ls"));
    CHECK(exists("/etc/none"));
    CHECK_EQ(stat_path("/etc/none/x", &status), -LINUX_ENOTDIR);
    CHECK(exists("/tmp/d/x"));
    // The working directory, a node from before the copy-up.
    CHECK(exists("new"));
    CHECK_EQ(make_file("mine", "mine"), 0);
    CHECK(!strcmp(contents("/etc/deep/er/mine"), "mine"));
    // The open directory lists both, and is a dirfd that finds the new name.
    CHECK(!strcmp(listing_of(dir), ". .. f mine new "));
    int64_t file = open_at(dir, "new", KOPEN_RDONLY, 0);
    CHECK(file >= 0);
    close_fd(file);
    close_fd(dir);

    // A working directory in an upper directory that another process renamed goes with it.
    CHECK_EQ(change_dir("/"), 0);
    CHECK_EQ(stat_path("/up/sub", &status), -LINUX_ENOENT);
    CHECK_EQ(change_dir("/up2/sub"), 0);
    CHECK_EQ(make_file("here", "here"), 0);
    CHECK(!strcmp(contents("/up2/sub/here"), "here"));
    CHECK_EQ(change_dir("/"), 0);
}

// The same within one process: a working directory and an open directory taken before a copy-up
// and a rename made here.
static void test_same_process(void) {
    CHECK_EQ(change_dir("/usr"), 0);
    int64_t dir = open_path("/usr", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(make_file("/usr/new", "n"), 0); // /usr was copied up by the rename above
    CHECK(!strcmp(contents("new"), "n"));
    CHECK_EQ(make_dir("/m", 0755), 0);
    CHECK_EQ(make_dir("/m/n", 0755), 0);
    CHECK_EQ(change_dir("/m/n"), 0);
    CHECK_EQ(rename_at("/m", "/m2", 0), 0);
    CHECK_EQ(make_file("f", "f"), 0);
    CHECK(!strcmp(contents("/m2/n/f"), "f"));
    CHECK(!strcmp(cwd(), "/m/n") || !strcmp(cwd(), "/m2/n")); // getcwd is what chdir recorded
    int64_t file = open_at(dir, "new", KOPEN_RDONLY, 0);
    CHECK(file >= 0);
    close_fd(file);
    close_fd(dir);
    CHECK_EQ(change_dir("/"), 0);
}

static int new_file_shows;
static void make_file_in_copied_directory(void) {
    CHECK_EQ(make_file("/srv/d/new", "new"), 0);
    new_file_shows = exists("new");
}

// A directory being copied up, made and not yet reported: a thread that makes a file in it sees that
// file through every node of the directory, the working directory's too.
static void test_copy_up_under_way(void) {
    CHECK_EQ(make_file("/srv/first", "f"), 0); // /srv is in the upper layer, /srv/d is not
    CHECK_EQ(change_dir("/srv/d"), 0);
    // The cache's entry goes, and the next walk's node is another than the working directory's.
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/srv", &status), 0);
    kernel_dcache_changed(&shared->dcache, NULL, (KernelNodeId){status.st_dev, status.st_ino}, "d");
    CHECK(exists("/srv/d/old"));
    CHECK(exists("old"));
    meanwhile = make_file_in_copied_directory;
    CHECK_EQ(make_file("/srv/d/old", "newer"), 0);
    CHECK(!meanwhile);
    CHECK(new_file_shows);
    CHECK(exists("new") && exists("/srv/d/new"));
    CHECK_EQ(change_dir("/"), 0);
}

int main(void) {
    setup();
    test_hits();
    test_whiteouts();
    test_other_process();
    test_same_process();
    test_copy_up_under_way();
    guest_fd_table_close_all(&table);
    kernel_local_instance_destroy(&local);
    return check_result();
}
