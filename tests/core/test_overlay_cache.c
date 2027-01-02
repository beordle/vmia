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
#include "core/fs/dir_lock.h"
#include "guest_calls.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "fs/imagefs.h"
#include "fs/kernfs.h"
#include "fs/overlayfs.h"

#include <poll.h>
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
    {"/lib", 040755, NULL},
    {"/lib/d", 040755, NULL},
    {"/lib/d/old", 0100644, "old"},
    {"/lib/e", 040755, NULL},
    {"/lib/e/old", 0100644, "old"},
    {"/lib/g", 040755, NULL},
    {"/lib/g/old", 0100644, "old"},
    {"/lib/h", 040755, NULL},
    {"/lib/h/old", 0100644, "old"},
    {"/lib/k", 040755, NULL},
    {"/lib/k/old", 0100644, "old"},
    {"/opt", 040755, NULL},
    {"/opt/a", 040755, NULL},
    {"/opt/a/x", 0100644, "x"},
    {"/srv", 040755, NULL},
    {"/srv/d", 040755, NULL},
    {"/srv/d/old", 0100644, "old"},
    {"/srv/e", 040755, NULL},
    {"/srv/e/old", 0100644, "old"},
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
// It runs within a call of this thread, whose directory locks it cannot wait for: it goes by locks of
// its own, as another instance over the same upper layer does (core/fs/overlayfs.h, "Threads").
static KernelDirLocks other_locks;
static void run_meanwhile(void) {
    void (*run)(void) = meanwhile;
    meanwhile = NULL;
    if (!run) return;
    overlay.locks = &other_locks;
    run();
    overlay.locks = NULL;
}
static int undone_mkdir; // its next mkdir makes the directory, looks at it, takes it away and fails

static int hooked_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    int error = kernel_tmpfs_ops.mkdir(fs, dir, path, mode, owner);
    run_meanwhile();
    if (undone_mkdir && !error) {
        // Seen by another thread, and taken away again: the call failed after all.
        undone_mkdir = 0;
        LinuxStatX86_64 status;
        overlay.locks = &other_locks;
        (void)stat_path("/undone/.", &status);
        overlay.locks = NULL;
        (void)kernel_tmpfs_ops.unlink(fs, dir, path, 1);
        error = -LINUX_ENOSPC;
    }
    return error;
}

// The same after its next rename, and after it next opened (made) a whiteout.
static void (*at_rename)(void), (*at_marker)(void), (*at_unlink)(void);
static void (*before_rename)(void); // at_unlink: before its next rmdir
static int lookup_error; // the upper layer's next answer about a name "g"

static int hooked_rename(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                         unsigned flags) {
    if (before_rename) {
        meanwhile = before_rename;
        before_rename = NULL;
        run_meanwhile();
    }
    int error = kernel_tmpfs_ops.rename(fs, from, from_path, to, to_path, flags);
    if (at_rename) {
        meanwhile = at_rename;
        at_rename = NULL;
        run_meanwhile();
    }
    return error;
}

static int hooked_unlink(void *fs, KernelFsNode dir, const char *path, int directory) {
    if (at_unlink && directory) {
        meanwhile = at_unlink;
        at_unlink = NULL;
        run_meanwhile();
    }
    return kernel_tmpfs_ops.unlink(fs, dir, path, directory);
}

static int hooked_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                       const KernelNewOwner *owner, KernelOpened *out) {
    int error = kernel_tmpfs_ops.open(fs, dir, path, kflags, mode, owner, out);
    if (at_marker && !strncmp(path, ".wh.", 4)) {
        meanwhile = at_marker;
        at_marker = NULL;
        run_meanwhile();
    }
    return error;
}

static int hooked_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    if (lookup_error && !strcmp(name, "g")) {
        int error = lookup_error;
        lookup_error = 0;
        return error;
    }
    int error = kernel_tmpfs_ops.lookup(fs, dir, name, out, child);
    // Two roots of other file systems, whose inodes have one number.
    if (!error && !strncmp(name, "twin", 4)) {
        out->ino = 1;
        out->dev = (uint64_t)name[4];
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
    upper_ops.rename = hooked_rename;
    upper_ops.open = hooked_open;
    upper_ops.unlink = hooked_unlink;
    upper_ops.lookup = hooked_lookup;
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

// Who the cache knows `path` of the overlay as.
static KernelNodeId id_of(const char *path) {
    KernelStat status;
    CHECK_EQ(kernel_overlayfs_ops.stat(&overlay, kernel_overlayfs_root(&overlay), path + 1, 1, &status), 0);
    return kernel_node_id(&status);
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
    kernel_dcache_changed(&shared->dcache, NULL, id_of("/srv"), "d");
    CHECK(exists("/srv/d/old"));
    CHECK(exists("old"));
    meanwhile = make_file_in_copied_directory;
    CHECK_EQ(make_file("/srv/d/old", "newer"), 0);
    CHECK(!meanwhile);
    CHECK(new_file_shows);
    CHECK(exists("new") && exists("/srv/d/new"));
    CHECK_EQ(change_dir("/"), 0);
}

// Calls of two processes on one directory. The first stops in the middle, with the directory's lock,
// and the second waits for it: what it does is done once the first is through, to what that left.
// Pipes: [0] says the first is there, [1] lets it go on, [2] is the second's answer.
static int steps[3][2];
static void stop_until_told(void) {
    char byte = 1;
    if (write(steps[0][1], &byte, 1) != 1 || read(steps[1][0], &byte, 1) != 1) _exit(3);
}

static int waits_for(void (**hook)(void), int64_t (*first)(void), int64_t (*second)(void), int64_t answers[2]) {
    for (int i = 0; i < 3; ++i) CHECK_EQ(pipe(steps[i]), 0);
    pid_t children[2];
    for (int which = 0; which < 2; ++which) {
        char byte;
        children[which] = fork();
        if (!children[which]) {
            kernel_local_instance_forked(&local);
            if (!which) *hook = stop_until_told;
            int64_t answer = which ? second() : first();
            _exit(write(steps[which ? 2 : 1][1], &answer, sizeof(answer)) == sizeof(answer) ? 0 : 1);
        }
        if (!which) CHECK_EQ(read(steps[0][0], &byte, 1), 1);
    }
    struct pollfd answer = {.fd = steps[2][0], .events = POLLIN};
    int waited = poll(&answer, 1, 100) == 0;
    char byte = 1;
    int status = -1;
    CHECK_EQ(write(steps[1][1], &byte, 1), 1);
    CHECK(waitpid(children[0], &status, 0) == children[0] && !status);
    CHECK(waitpid(children[1], &status, 0) == children[1] && !status);
    CHECK_EQ(read(steps[1][0], &answers[0], sizeof(answers[0])), (int)sizeof(answers[0]));
    CHECK_EQ(read(steps[2][0], &answers[1], sizeof(answers[1])), (int)sizeof(answers[1]));
    for (int i = 0; i < 6; ++i) close(steps[i / 2][i % 2]);
    return waited;
}

static int64_t copy_d_up(void) { return make_file("/lib/d/old", "newer"); }
static int64_t make_in_d(void) { return make_file("/lib/d/new", "new"); }
static int64_t move_w_to_a(void) { return rename_at("/w/f", "/w/a", 0); }
static int64_t move_w_to_b(void) { return rename_at("/w/f", "/w/b", 0); }
static int64_t remove_k(void) { return remove_dir("/w/k"); }
static int64_t make_in_k(void) { return make_file("/w/k/new", "new"); }
static int64_t move_over_k(void) { return rename_at("/w/moved", "/w/k", 0); }
static int64_t remove_lib_k(void) { return remove_dir("/lib/k"); }
static int64_t stat_lib_k(void) { return exists("/lib/k") ? 0 : -LINUX_ENOENT; }
static int64_t make_f(void) { return open_path("/w/new", KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644) < 0; }
static int64_t open_f(void) { return make_file("/w/new", "new"); }

static void test_two_processes(void) {
    int64_t answers[2];
    // A directory being copied up, and a file made in it.
    CHECK_EQ(make_file("/lib/first", "f"), 0); // /lib is in the upper layer, /lib/d is not
    CHECK_EQ(change_dir("/lib/d"), 0);
    CHECK(exists("/lib/d/old") && exists("old"));
    CHECK(waits_for(&at_rename, copy_d_up, make_in_d, answers));
    CHECK(!answers[0] && !answers[1]);
    CHECK(exists("new") && exists("/lib/d/new") && exists("old"));
    CHECK_EQ(change_dir("/"), 0);
    // Two renames of one file: one of them is the first.
    CHECK_EQ(make_dir("/w", 0755), 0);
    CHECK_EQ(make_file("/w/f", "f"), 0);
    CHECK(waits_for(&before_rename, move_w_to_a, move_w_to_b, answers));
    CHECK_EQ(answers[0], 0);
    CHECK_EQ(answers[1], -LINUX_ENOENT);
    CHECK(exists("/w/a") && !exists("/w/b") && !exists("/w/f"));
    // An open that makes the file when it is missing, beside one that has just made it.
    CHECK(!make_f() && !open_f());
    // Of link's two names the old one is asked for first.
    CHECK_EQ(link_at("/w/f", "/w/a", 0), -LINUX_ENOENT);
    // A directory being emptied and removed, which covers it first: what is made in it, moved over it
    // or taken away as well is after that.
    int64_t (*const seconds[])(void) = {make_in_k, move_over_k, remove_k};
    static const int64_t expected[] = {-LINUX_ENOENT, 0, -LINUX_ENOENT};
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(make_dir("/w/k", 0755), 0);
        CHECK_EQ(make_file("/w/k/x", "x"), 0);
        CHECK_EQ(unlink_at("/w/k/x", 0), 0);
        CHECK_EQ(make_dir("/w/moved", 0755), 0);
        CHECK(waits_for(&at_unlink, remove_k, seconds[i], answers));
        CHECK_EQ(answers[0], 0);
        CHECK_EQ(answers[1], expected[i]);
        CHECK_EQ(exists("/w/k"), i == 1);
        (void)remove_dir("/w/k");
        (void)remove_dir("/w/moved");
    }
    // One that a lower layer has is covered before it is gone: nobody is told of the time between.
    CHECK_EQ(unlink_at("/lib/k/old", 0), 0);
    CHECK(waits_for(&at_unlink, remove_lib_k, stat_lib_k, answers));
    CHECK_EQ(answers[0], 0);
    CHECK_EQ(answers[1], -LINUX_ENOENT);
    for (unsigned i = 0; i < KERNEL_DIR_LOCKS; ++i) CHECK_EQ(atomic_load(&shared->dir_locks.words[i].lock), 0);
}

static const KernelMount *root_mount(void) {
    for (unsigned i = 0; i < files.fs->mount_count; ++i)
        if (files.fs->mounts[i].fs == &overlay) return &files.fs->mounts[i];
    CHECK(!"the overlay is mounted");
    return NULL;
}

static int add_files(void) { return make_file("/lib/e/new", "new") || make_file("/lib/e/late", "late"); }

// What a call that resolves no path goes by is checked as well: an open directory lists what another
// process made in it, and one entry is not used once a change to it was reported, whatever the walk
// it belongs to read before.
static void test_without_a_walk(void) {
    int64_t dir = open_path("/lib/e", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/lib/e", &status), 0);
    CHECK_EQ(stat_path("/lib/e/late/x", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/lib/e", &status), 0);
    KernelNodeId id = id_of("/lib/e");
    const KernelMount *root = root_mount();
    KernelDentry *entry = kernel_dcache_find(root, KERNEL_FS_CACHE_TRUST, id, (KernelFsNode){0}, "late");
    CHECK(entry && kernel_dentry_negative(entry));
    kernel_dcache_put(entry);
    CHECK_EQ(in_child(add_files), 0);
    CHECK(!kernel_dcache_find(root, KERNEL_FS_CACHE_TRUST, id, (KernelFsNode){0}, "late"));
    CHECK(!strcmp(listing_of(dir), ". .. late new old "));
    close_fd(dir);
}

// The same for the listing alone, with nothing else asked in between.
static int add_one_more(void) { return make_file("/srv/e/new", "new"); }

static void test_listing_alone(void) {
    int64_t dir = open_path("/srv/e", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(!strcmp(listing_of(dir), ". .. old "));
    CHECK_EQ(in_child(add_one_more), 0);
    CHECK(!strcmp(listing_of(dir), ". .. new old "));
    close_fd(dir);
}

// How many of the entries a stat of `path` walks are asked of the file system.
static uint64_t asked(const char *path) {
    LinuxStatX86_64 status;
    uint64_t before = stats().misses;
    (void)stat_path(path, &status);
    return stats().misses - before;
}

// An announced change makes the cache ask for what it is about and for nothing else, until it ends.
static void test_announced(void) {
    LinuxStatX86_64 dir, file;
    CHECK_EQ(stat_path("/lib/d", &dir), 0);
    CHECK_EQ(stat_path("/lib/d/old", &file), 0);
    CHECK_EQ(asked("/lib/d/old"), 0);
    KernelNodeId dir_id = id_of("/lib/d"), file_id = id_of("/lib/d/old");
    const struct {
        KernelChangeKind kind;
        KernelNodeId id;
        const char *name;
        int here; // whether it is about what /lib/d/old's walk uses
    } cases[] = {
        {KERNEL_CHANGE_NAME, dir_id, "old", 1},   {KERNEL_CHANGE_NAME, dir_id, "other", 0},
        {KERNEL_CHANGE_NODE, dir_id, NULL, 1},    {KERNEL_CHANGE_NODE, {1, 2}, NULL, 0},
        {KERNEL_CHANGE_FILE, file_id, NULL, 1},   {KERNEL_CHANGE_FILE, {1, 2}, NULL, 0},
        {KERNEL_CHANGE_ANY, {0, 0}, NULL, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        KernelChange change;
        kernel_dcache_changing(&shared->dcache, cases[i].kind, cases[i].id, cases[i].name, &change);
        CHECK_EQ(asked("/lib/d/old") != 0, cases[i].here);
        CHECK(exists("/lib/d/old"));
        kernel_change_end(&change);
        kernel_change_end(&change); // once is enough, twice does nothing
        (void)exists("/lib/d/old");
        CHECK_EQ(asked("/lib/d/old"), 0);
    }
    // More at once than the table has places for: none is lost.
    KernelChange many[KERNEL_CHANGE_GROUP + 2];
    enum { MANY = sizeof(many) / sizeof(many[0]) };
    for (int i = 0; i < MANY; ++i)
        kernel_dcache_changing(&shared->dcache, KERNEL_CHANGE_FILE, (KernelNodeId){1, (uint64_t)i + 1}, NULL, &many[i]);
    CHECK_EQ(atomic_load(&shared->dcache.changes.crowd), 2);
    CHECK(asked("/lib/d/old") != 0);
    for (int i = 0; i < MANY; ++i) kernel_change_end(&many[i]);
    CHECK_EQ(atomic_load(&shared->dcache.changes.crowd), 0);
    (void)exists("/lib/d/old");
    CHECK_EQ(asked("/lib/d/old"), 0);
}

// A process that is killed between its change and the report: its end reports it.
static void test_killed_while_changing(void) {
    CHECK(exists("/lib/d/old") && !exists("/lib/d/late/x"));
    CHECK_EQ(asked("/lib/d/late/x"), 0);
    int32_t mine = process.pid;
    process.pid = 77;
    KernelChange change;
    LinuxStatX86_64 dir;
    CHECK_EQ(stat_path("/lib/d", &dir), 0);
    kernel_dcache_changing(&shared->dcache, KERNEL_CHANGE_NAME, id_of("/lib/d"), "late", &change);
    process.pid = mine;
    kernel_dcache_process_gone(&shared->dcache, 78); // another's end changes nothing
    CHECK(asked("/lib/d/late/x") != 0);
    uint64_t flushes = stats().flushes;
    kernel_dcache_process_gone(&shared->dcache, 77);
    CHECK(!exists("/lib/d/late/x"));
    CHECK_EQ(stats().flushes, flushes + 1);
    CHECK_EQ(asked("/lib/d/late/x"), 0);
}

// A directory renamed and not yet reported: a working directory in it is where it is now.
static int64_t moved_file;
static int parent_found, wrong_place;
static void look_from_moved_directory(void) {
    LinuxStatX86_64 up, there;
    parent_found = !stat_path("..", &up) && !stat_path("/q2", &there) && up.st_ino == there.st_ino;
    CHECK_EQ(make_dir("/q", 0755), 0);
    CHECK_EQ(make_dir("/q/n", 0755), 0);
    moved_file = rename_at("f", "/q/n/f", 0);
    wrong_place = !exists("/q/n/f") || exists("/q2/n/f");
}

static void test_rename_under_way(void) {
    CHECK_EQ(make_dir("/q", 0755), 0);
    CHECK_EQ(make_dir("/q/n", 0755), 0);
    CHECK_EQ(make_file("/q/n/f", "f"), 0);
    CHECK_EQ(change_dir("/q/n"), 0);
    at_rename = look_from_moved_directory;
    CHECK_EQ(rename_at("/q", "/q2", 0), 0);
    CHECK(!at_rename && parent_found);
    CHECK_EQ(moved_file, 0);
    CHECK(!wrong_place);
    CHECK_EQ(change_dir("/"), 0);
}

// An rmdir under way, which fails because of what is made in the directory meanwhile: that shows to
// a working directory from before, which knew the name as missing.
static int made_shows;
static void make_in_emptied_directory(void) {
    CHECK_EQ(make_dir("/lib/h/h", 0755), 0);
    CHECK_EQ(make_file("/lib/h/h/x", "x"), 0);
    made_shows = exists("h/x");
}

static void test_rmdir_under_way(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(unlink_at("/lib/h/old", 0), 0);
    CHECK_EQ(change_dir("/lib/h"), 0);
    CHECK_EQ(stat_path("h/x", &status), -LINUX_ENOENT);
    at_marker = make_in_emptied_directory;
    CHECK_EQ(remove_dir("/lib/h"), -LINUX_ENOTEMPTY);
    CHECK(!at_marker && made_shows);
    CHECK(exists("h/x") && exists("/lib/h/h/x"));
    CHECK_EQ(change_dir("/"), 0);
}

// An upper layer that cannot say once whether it has the directory is asked again.
static int add_to_g(void) { return make_file("/lib/g/new", "new") != 0; }

static void test_unknown_once(void) {
    CHECK_EQ(change_dir("/lib/g"), 0);
    CHECK(exists("old"));
    CHECK_EQ(in_child(add_to_g), 0);
    lookup_error = -LINUX_EMFILE;
    LinuxStatX86_64 status;
    int64_t answer = stat_path("new", &status);
    CHECK(!answer || answer == -LINUX_EMFILE); // not that it is missing
    CHECK(!lookup_error && exists("new"));
    CHECK_EQ(change_dir("/"), 0);
}

// A name that was made and taken away again by a call that failed, and seen in between.
static void test_undone(void) {
    LinuxStatX86_64 status;
    undone_mkdir = 1;
    CHECK_EQ(make_dir("/undone", 0755), -LINUX_ENOSPC);
    CHECK_EQ(stat_path("/", &status), 0);
    CHECK(!kernel_dcache_find(root_mount(), KERNEL_FS_CACHE_TRUST, id_of("/"),
                              (KernelFsNode){0}, "undone"));
    CHECK_EQ(stat_path("/undone/.", &status), -LINUX_ENOENT);
}

// Stats `path` as user 1000, without capabilities.
static int64_t stat_as_user(const char *path) {
    LinuxStatX86_64 status;
    task.cred = kernel_cred_make(1000, 1000);
    task.has_cred = 1;
    int64_t result = stat_path(path, &status);
    task.has_cred = 0;
    return result;
}

// An ACL is the directory's mode, which a walk goes by.
static void test_acl(void) {
    CHECK_EQ(make_dir("/tmp/acl", 0755), 0);
    CHECK_EQ(make_file("/tmp/acl/f", "f"), 0);
    int64_t dir = open_path("/tmp/acl", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK_EQ(stat_as_user("/tmp/acl/f"), 0); // the cache knows the directory
    for (int step = 0; step < 4; ++step) { // shut and open, by path and then by descriptor
        int shut = step % 2 == 0;
        struct {
            uint32_t version;
            struct {
                uint16_t tag, permissions;
                uint32_t id;
            } entries[5];
        } acl = {2, {{1, 7, ~0u}, {2, 7, 2000}, {4, 0, ~0u}, {16, 7, ~0u}, {32, shut ? 0 : 5, ~0u}}};
        uint64_t value = guest_alloc(sizeof(acl)), name = guest_string("system.posix_acl_access");
        memcpy(host(value), &acl, sizeof(acl));
        const uint64_t args[6] = {step < 2 ? guest_string("/tmp/acl") : (uint64_t)dir, name, value, sizeof(acl), 0,
                                  step < 2 ? 0 : KFILE_XATTR_FD};
        CHECK_EQ(kernel_files_operation(&files, &memory, KFILE_SETXATTR, args), 0);
        CHECK_EQ(stat_as_user("/tmp/acl/f"), shut ? -LINUX_EACCES : 0);
    }
    close_fd(dir);
}

// A file moves between two directories that differ in their device only, under the same name.
static void test_equal_inodes(void) {
    CHECK_EQ(make_dir("/twin1", 0755), 0);
    CHECK_EQ(make_dir("/twin2", 0755), 0);
    CHECK_EQ(make_file("/twin1/f", "f"), 0);
    CHECK_EQ(rename_at("/twin1/f", "/twin2/f", 0), 0);
    kernel_dcache_flush(&shared->dcache);
    CHECK(!exists("/twin1/f") && exists("/twin2/f"));
    CHECK_EQ(rename_at("/twin2/f", "/twin2/f", 0), 0);
    CHECK(exists("/twin2/f"));
    // Neither has a name because the other has it, nor lacks it because the other does.
    CHECK_EQ(make_dir("/twin1/only", 0755), 0);
    CHECK_EQ(make_file("/twin1/only/f", "f"), 0);
    CHECK(exists("/twin1/only/f"));
    CHECK(!exists("/twin2/only/f"));
    CHECK(exists("/twin1/only/f"));
    uint64_t misses = stats().misses;
    CHECK(exists("/twin1/only/f"));
    CHECK_EQ(stats().misses, misses);
    // ".." of the one does not end there because the other is the root.
    CHECK_EQ(change_dir("/twin2"), 0);
    CHECK_EQ(kernel_files_chroot_path(&files, "/twin1"), 0);
    CHECK(exists("../twin1/only"));
    CHECK_EQ(change_dir(".."), 0);
    CHECK_EQ(kernel_files_chroot_path(&files, "."), 0);
}

// A change from a descriptor or the working directory is about its name only, whether it is made or
// refused: what the cache has of other names stays.
static void test_relative_changes(void) {
    CHECK_EQ(make_dir("/rel", 0755), 0);
    CHECK_EQ(make_dir("/rel/there", 0755), 0);
    int64_t dir = open_path("/rel", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(exists("/etc/deep/er/."));
    CHECK_EQ(asked("/etc/deep/er/."), 0);
    uint64_t flushes = stats().flushes;
    const uint64_t create = KOPEN_WRONLY | KOPEN_CREAT;
    CHECK_EQ(call(KFILE_MKDIRAT, (uint64_t)dir, guest_string("there"), 0755, 0, 0), -LINUX_EEXIST);
    CHECK_EQ(call(KFILE_UNLINKAT, (uint64_t)dir, guest_string("missing"), 0, 0, 0), -LINUX_ENOENT);
    CHECK_EQ(open_at(dir, "there", create | KOPEN_EXCL, 0644), -LINUX_EEXIST);
    close_fd(open_at(dir, "file", create, 0644));
    CHECK_EQ(call(KFILE_UNLINKAT, (uint64_t)dir, guest_string("file"), 0, 0, 0), 0);
    CHECK_EQ(change_dir("/rel"), 0);
    CHECK_EQ(make_dir("there", 0755), -LINUX_EEXIST);
    CHECK_EQ(make_dir("new", 0755), 0);
    CHECK_EQ(change_dir("/"), 0);
    CHECK_EQ(stats().flushes, flushes);
    CHECK_EQ(asked("/etc/deep/er/."), 0);
    close_fd(dir);
}

int main(void) {
    setup();
    test_hits();
    test_whiteouts();
    test_other_process();
    test_same_process();
    test_copy_up_under_way();
    test_two_processes();
    test_without_a_walk();
    test_listing_alone();
    test_rename_under_way();
    test_rmdir_under_way();
    test_unknown_once();
    test_undone();
    test_acl();
    test_equal_inodes();
    test_relative_changes();
    test_announced();
    test_killed_while_changing();
    guest_fd_table_close_all(&table);
    kernel_local_instance_destroy(&local);
    return check_result();
}
