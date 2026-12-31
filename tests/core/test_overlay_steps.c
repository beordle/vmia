// The steps in which an overlay (core/fs/overlayfs.h) changes its upper layer: whichever of them is
// the last, because the process ended there, or fails, the overlay's tree is the one before the
// call or the one after it (refactor/63-overlay-objects.md, section 4). Each call runs once for
// every change of names and modes it makes in the upper layer (not each write of a copy's data, whose
// file has a hidden name), which stops there; a second overlay over the same layers, which shares
// nothing with the first, then reads the tree.

#include "core/task/cred.h"
#include "guest_calls.h"
#include "fs/dir_lock.h"
#include "fs/listing.h"
#include "fs/overlayfs.h"
#include "fs/tmpfs.h"

#include <stdio.h>
#include <string.h>

static KernelTmpFs upper_fs, lower_fs;
static KernelOverlayFs overlay;

// ---- An upper layer that stops ------------------------------------------------------------------

enum { NEVER = 1 << 20 };
static int changes;                  // made in the upper layer so far
static int stop_at = NEVER;          // the change that is refused
static int ended;                    // and every later one, as if the process ended there
static void (*meanwhile)(int change); // another writer, before each change
static int no_noreplace;             // the upper layer cannot rename without replacing
static int no_links;

// The other writer is in the middle of a call of this thread, so it cannot wait for its locks: it is
// another instance's, which shares the upper directory and no locks (overlayfs.h, "Threads").
static KernelDirLocks other_locks;

static int stopped(void) {
    int change = changes++;
    if (meanwhile) {
        void (*writer)(int) = meanwhile;
        meanwhile = NULL; // its own changes are not interrupted
        int own = changes;
        overlay.locks = &other_locks;
        writer(change);
        overlay.locks = NULL;
        changes = own;
        meanwhile = writer;
    }
    return ended ? change >= stop_at : change == stop_at;
}

static int stop_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                     const KernelNewOwner *owner, KernelOpened *out) {
    if ((flags & KOPEN_CREAT) && stopped()) return -LINUX_EIO;
    return kernel_tmpfs_ops.open(fs, dir, path, flags, mode, owner, out);
}
static int stop_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.mkdir(fs, dir, path, mode, owner);
}
static int stop_unlink(void *fs, KernelFsNode dir, const char *path, int directory) {
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.unlink(fs, dir, path, directory);
}
static int stop_rename(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                       unsigned flags) {
    if (no_noreplace && (flags & KERNEL_RENAME_NOREPLACE)) return -LINUX_EINVAL;
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.rename(fs, from, from_path, to, to_path, flags);
}
static int stop_link(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     int follow) {
    if (no_links) return -LINUX_EPERM;
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.link(fs, from, from_path, to, to_path, follow);
}
static int stop_symlink(void *fs, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.symlink(fs, target, dir, path, owner);
}

static int stop_mknod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                      const KernelNewOwner *owner) {
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.mknod(fs, dir, path, mode, device, owner);
}
static int stop_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int follow) {
    return stopped() ? -LINUX_EIO : kernel_tmpfs_ops.chmod(fs, dir, path, mode, follow);
}

// Another call of the instance after the question number `ask_at` that a call asks either layer
// about a name, unless it holds a directory's lock then: the other one would wait.
static int questions, ask_at = NEVER;
static void (*between)(void);

static int asked(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = kernel_tmpfs_ops.lookup(fs, dir, name, out, child);
    if (questions++ == ask_at && between && !kernel_dir_locks_held(kernel_dir_locks_current())) {
        void (*other)(void) = between;
        between = NULL;
        other();
    }
    return error;
}

static KernelFsOps stop_ops, lower_ops;

// ---- The layers -----------------------------------------------------------------------------------

static const KernelFsNode root;

static void put(const KernelFsOps *ops, void *fs, const char *path, const char *text) {
    KernelOpened opened;
    int error = ops->open(fs, root, path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0644, NULL, &opened);
    CHECK_EQ(error, 0);
    if (error) return;
    const GuestFdResource *file = kernel_opened_resource(&opened);
    if (*text) CHECK_EQ(file->ops->pwrite(file->metadata, text, strlen(text), 0), (int64_t)strlen(text));
    kernel_opened_release(&opened);
}

static void make(const KernelFsOps *ops, void *fs, const char *path) {
    CHECK_EQ(ops->mkdir(fs, root, path, 0755, NULL), 0);
}

static void layers_init(void) {
    CHECK_EQ(kernel_tmpfs_init(&upper_fs), 0);
    CHECK_EQ(kernel_tmpfs_init(&lower_fs), 0);
    make(&kernel_tmpfs_ops, &lower_fs, "d");
    put(&kernel_tmpfs_ops, &lower_fs, "d/x", "lower x");
    make(&kernel_tmpfs_ops, &lower_fs, "d/sub");
    put(&kernel_tmpfs_ops, &lower_fs, "d/sub/deep", "deep");
    make(&kernel_tmpfs_ops, &lower_fs, "empty");
    put(&kernel_tmpfs_ops, &lower_fs, "f", "lower f");
    put(&kernel_tmpfs_ops, &lower_fs, "g", "lower g");
    make(&kernel_tmpfs_ops, &upper_fs, "up");
    put(&kernel_tmpfs_ops, &upper_fs, "up/u", "u");
    put(&kernel_tmpfs_ops, &upper_fs, "g", "upper g");
    KernelFsLayer upper = {&stop_ops, &upper_fs, {0, 0}}, lower = {&lower_ops, &lower_fs, {0, 0}};
    CHECK_EQ(kernel_overlayfs_init(&overlay, upper, &lower, 1), 0);
    changes = 0;
}

static void layers_destroy(void) {
    kernel_overlayfs_destroy(&overlay);
    kernel_tmpfs_destroy(&upper_fs);
    kernel_tmpfs_destroy(&lower_fs);
}

// ---- The tree, as text ----------------------------------------------------------------------------

typedef struct {
    KernelOverlayFs *fs;
    const char *path;
    char *out;
    size_t cap;
} Reader;

static void add(Reader *reader, const char *text) {
    size_t used = strlen(reader->out);
    CHECK(used + strlen(text) < reader->cap);
    if (used + strlen(text) < reader->cap) strcpy(reader->out + used, text);
}

static void read_tree(KernelOverlayFs *fs, const char *path, char *out, size_t cap);

static int read_entry(void *context, const char *name, uint64_t ino, uint8_t type) {
    (void)ino, (void)type;
    Reader *reader = context;
    char path[128], text[64] = "";
    snprintf(path, sizeof(path), "%s%s%s", reader->path, *reader->path ? "/" : "", name);
    KernelStat status;
    CHECK_EQ(kernel_overlayfs_ops.stat(reader->fs, root, path, 1, &status), 0); // what is listed is there
    add(reader, path);
    if ((status.mode & 0170000) == 0040000) {
        add(reader, "/ ");
        read_tree(reader->fs, path, reader->out, reader->cap);
        return 0;
    }
    KernelOpened opened;
    CHECK_EQ(kernel_overlayfs_ops.open(reader->fs, root, path, KOPEN_RDONLY, 0, NULL, &opened), 0);
    const GuestFdResource *file = kernel_opened_resource(&opened);
    int64_t got = file->ops->pread(file->metadata, text, sizeof(text) - 1, 0);
    kernel_opened_release(&opened);
    text[got > 0 ? got : 0] = 0;
    add(reader, "=");
    add(reader, text);
    add(reader, " ");
    return 0;
}

static void read_tree(KernelOverlayFs *fs, const char *path, char *out, size_t cap) {
    KernelFsNode dir = root;
    KernelStat status;
    if (*path && kernel_overlayfs_ops.lookup(fs, root, path, &status, &dir)) {
        CHECK(!"directory");
        return;
    }
    Reader reader = {fs, path, out, cap};
    CHECK_EQ(kernel_fs_list(&kernel_overlayfs_ops, fs, dir, read_entry, &reader), 0);
    if (*path) kernel_overlayfs_ops.node_release(fs, dir);
}

// What another process, which starts now, sees.
static const char *tree(char out[1024]) {
    KernelOverlayFs other;
    KernelFsLayer upper = {&kernel_tmpfs_ops, &upper_fs, {0, 0}}, lower = {&kernel_tmpfs_ops, &lower_fs, {0, 0}};
    CHECK_EQ(kernel_overlayfs_init(&other, upper, &lower, 1), 0);
    out[0] = 0;
    read_tree(&other, "", out, 1024);
    kernel_overlayfs_destroy(&other);
    return out;
}

// ---- The calls ------------------------------------------------------------------------------------

#define OPS kernel_overlayfs_ops

static int remove_name(const char *path) { return OPS.unlink(&overlay, root, path, 0); }
static int remove_dir_at(const char *path) { return OPS.unlink(&overlay, root, path, 1); }
static int move(const char *from, const char *to, unsigned flags) {
    return OPS.rename(&overlay, root, from, root, to, flags);
}
static int create(const char *path, const char *text) {
    KernelOpened opened;
    int error = OPS.open(&overlay, root, path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644, NULL, &opened);
    if (error) return error;
    const GuestFdResource *file = kernel_opened_resource(&opened);
    CHECK_EQ(file->ops->pwrite(file->metadata, text, strlen(text), 0), (int64_t)strlen(text));
    kernel_opened_release(&opened);
    return 0;
}

static void nothing(void) {}
static void without_f(void) { CHECK_EQ(remove_name("f"), 0); }
static void hollow_d(void) { // /d empty: whiteouts hide all it has
    CHECK_EQ(remove_name("d/x"), 0);
    CHECK_EQ(remove_name("d/sub/deep"), 0);
    CHECK_EQ(remove_dir_at("d/sub"), 0);
}
static void without_d(void) {
    hollow_d();
    CHECK_EQ(remove_dir_at("d"), 0);
}
static void remade_d(void) {
    without_d();
    CHECK_EQ(OPS.mkdir(&overlay, root, "d", 0755, NULL), 0);
}
// A whiteout as Linux's overlayfs writes it, a device in the name's place.
static void device_f(void) {
    CHECK_EQ(kernel_tmpfs_ops.mknod(&upper_fs, root, "f", 0020000, 0, NULL), 0);
}
static void stale_copy_in_d(void) { // of a process that ended
    hollow_d();
    put(&kernel_tmpfs_ops, &upper_fs, "d/.wh..wh..copy.9", "half");
}
static void hollow_and_device_d(void) {
    hollow_d();
    CHECK_EQ(kernel_tmpfs_ops.unlink(&upper_fs, root, "d/.wh.x", 0), 0);
    CHECK_EQ(kernel_tmpfs_ops.mknod(&upper_fs, root, "d/x", 0020000, 0, NULL), 0);
}

static int do_unlink_lower(void) { return remove_name("f"); }
static int do_unlink_both(void) { return remove_name("g"); }
static int do_unlink_deep(void) { return remove_name("d/sub/deep"); }
static int do_create(void) { return create("f", ""); }
static int do_mkdir(void) { return OPS.mkdir(&overlay, root, "d", 0755, NULL); }
static int do_mkdir_f(void) { return OPS.mkdir(&overlay, root, "f", 0755, NULL); }
static int do_symlink(void) { return OPS.symlink(&overlay, "g", root, "f", NULL); }
static int do_link(void) { return OPS.link(&overlay, root, "g", root, "f", 0); }
static int do_rmdir(void) { return remove_dir_at("d"); }
static int do_rmdir_lower(void) { return remove_dir_at("empty"); }
static int do_move_new(void) { return move("f", "n", 0); }
static int do_move_over(void) { return move("f", "g", 0); }
static int do_move_over_lower(void) { return move("g", "f", 0); }
static int do_move_back(void) { return move("g", "f", 0); }
static int do_move_dir(void) { return move("up", "d", 0); }
static int do_move_dir_away(void) { return move("d", "n", 0); }
static int do_move_dir_over_lower(void) { return move("up", "empty", 0); }
static int do_exchange(void) { return move("f", "g", KERNEL_RENAME_EXCHANGE); }
static int do_exchange_dir(void) { return move("up", "f", KERNEL_RENAME_EXCHANGE); }
static int do_exchange_dir_back(void) { return move("d", "g", KERNEL_RENAME_EXCHANGE); }
static int do_chmod(void) { return OPS.chmod(&overlay, root, "d/sub/deep", 0600, 1); }

typedef struct {
    const char *what;
    void (*before)(void);
    int (*call)(void);
    const char *shows, *lacks; // in the tree after it, when they are not NULL
} Case;

static const Case cases[] = {
    {"unlink of a lower file", nothing, do_unlink_lower, NULL, "f="},
    {"unlink of a file in both layers", nothing, do_unlink_both, NULL, "g="},
    {"unlink in lower directories", nothing, do_unlink_deep, "d/sub/", "deep"},
    {"create over a whiteout", without_f, do_create, "f= ", "lower f"},
    {"create over a device whiteout", device_f, do_create, "f= ", "lower f"},
    {"mkdir over a whiteout", without_d, do_mkdir, "d/ ", "d/x"},
    {"mkdir over a file's whiteout", without_f, do_mkdir_f, "f/ ", "f="},
    {"symlink over a whiteout", without_f, do_symlink, "f=", "lower f"},
    {"link over a whiteout", without_f, do_link, "f=upper g", "lower f"},
    {"rmdir of a merged directory", hollow_d, do_rmdir, NULL, "d/"},
    {"rmdir with a device whiteout in it", hollow_and_device_d, do_rmdir, NULL, "d/"},
    {"rmdir with a stale copy in it", stale_copy_in_d, do_rmdir, NULL, "d/"},
    {"rmdir of a directory made again", remade_d, do_rmdir, NULL, "d/"},
    {"rmdir of a lower directory", nothing, do_rmdir_lower, NULL, "empty"},
    {"rename of a lower file", nothing, do_move_new, "n=lower f", " f="},
    {"rename of a lower file over one in both", nothing, do_move_over, "g=lower f", " f="},
    {"rename over a lower file", nothing, do_move_over_lower, "f=upper g", " g="},
    {"rename over a whiteout", without_f, do_move_back, "f=upper g", " g="},
    {"rename of a directory over a hollow one", hollow_d, do_move_dir, "d/u=u", "d/x"},
    {"rename of a directory over a whiteout", without_d, do_move_dir, "d/u=u", "d/x"},
    {"rename of a directory made again", remade_d, do_move_dir_away, "n/ ", "d/"},
    {"rename of a directory over a lower one", nothing, do_move_dir_over_lower, "empty/u=u", "up/"},
    {"exchange of files", nothing, do_exchange, "g=lower f", NULL},
    {"exchange of a directory and a lower file", nothing, do_exchange_dir, "f/ f/u=u", "up/"},
    {"exchange of a directory made again", remade_d, do_exchange_dir_back, "d=upper g", "d/"},
    {"copy-up", nothing, do_chmod, "d/sub/deep=deep", NULL},
};

static void test_steps(void) {
    for (size_t index = 0; index < sizeof(cases) / sizeof(*cases); ++index) {
        const Case *test = &cases[index];
        char before[1024], after[1024], now[1024];
        layers_init();
        test->before();
        tree(before);
        changes = 0;
        int result = test->call();
        int count = changes;
        tree(after);
        layers_destroy();
        int right = !result && (!test->shows || strstr(after, test->shows)) && (!test->lacks || !strstr(after, test->lacks));
        if (!right) printf("%s: %d\n  before %s\n  after  %s\n", test->what, result, before, after);
        CHECK(right);
        CHECK(count > 0);
        for (int how = 0; how < 2; ++how) {
            for (int step = 0; step < count; ++step) {
                layers_init();
                test->before();
                changes = 0;
                ended = how;
                stop_at = step;
                (void)test->call();
                stop_at = NEVER;
                tree(now);
                int legal = !strcmp(now, before) || !strcmp(now, after);
                if (!legal)
                    printf("%s, %s at change %d of %d:\n  before %s\n  after  %s\n  now    %s\n", test->what,
                           how ? "ended" : "failed", step, count, before, after, now);
                CHECK(legal);
                layers_destroy();
            }
        }
    }
}

// ---- Another writer in between ---------------------------------------------------------------------

static int write_at;

static void make_in_d(int change) {
    if (change != write_at) return;
    KernelOverlayFs other;
    KernelFsLayer upper = {&kernel_tmpfs_ops, &upper_fs, {0, 0}}, lower = {&kernel_tmpfs_ops, &lower_fs, {0, 0}};
    CHECK_EQ(kernel_overlayfs_init(&other, upper, &lower, 1), 0);
    other.locks = &other_locks;
    KernelOpened opened;
    int error = kernel_overlayfs_ops.open(&other, root, "d/new", KOPEN_WRONLY | KOPEN_CREAT, 0644, NULL, &opened);
    CHECK_EQ(error, 0);
    if (!error) kernel_opened_release(&opened);
    kernel_overlayfs_destroy(&other);
}

// A file made in a directory that is being removed or replaced: the call fails, the file stays,
// and what was removed from the directory before does not come back.
static void test_made_meanwhile(void) {
    int (*const calls[])(void) = {do_rmdir, do_move_dir};
    for (int which = 0; which < 2; ++which) {
        for (int step = 0, count = 1; step < count; ++step) {
            char now[1024];
            layers_init();
            hollow_d();
            changes = 0;
            write_at = step;
            meanwhile = make_in_d;
            int result = calls[which]();
            meanwhile = NULL;
            count = step ? count : 5; // cover, three whiteouts or fewer, then the removal
            if (changes <= step) {
                layers_destroy();
                break;
            }
            tree(now);
            int right = strstr(now, "d/new=") && !strstr(now, "d/x") && !strstr(now, "d/sub") &&
                        (result == -LINUX_ENOTEMPTY || result == -LINUX_EEXIST);
            if (!right) printf("call %d, a file made before change %d: %d %s\n", which, step, result, now);
            CHECK(right);
            // As it was: a directory that merges the lower one, which cannot be renamed.
            CHECK_EQ(move("d", "n", 0), -LINUX_EXDEV);
            CHECK(!kernel_tmpfs_ops.stat(&upper_fs, root, "d/.wh.x", 1, &(KernelStat){0}));
            layers_destroy();
        }
    }
}

// The upper layer lacks the name when it is asked, and has it, with a whiteout, a moment later: a
// name that was there all the time is not missing.
static int hide_once;

static int late_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    if (hide_once && !strcmp(name, "g")) {
        hide_once = 0;
        return -LINUX_ENOENT;
    }
    return kernel_tmpfs_ops.lookup(fs, dir, name, out, child);
}

static void test_answers_are_not_one_moment(void) {
    layers_init();
    put(&kernel_tmpfs_ops, &upper_fs, ".wh.g", "");
    stop_ops.lookup = late_lookup;
    hide_once = 1;
    KernelStat status;
    CHECK_EQ(OPS.stat(&overlay, root, "g", 1, &status), 0);
    CHECK_EQ(hide_once, 0);
    stop_ops.lookup = kernel_tmpfs_ops.lookup;
    layers_destroy();
}

// A directory another process removed and made again is not the lower one a node stands for.
static void test_directory_made_again(void) {
    layers_init();
    KernelFsNode held;
    KernelStat status;
    CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &held), 0);
    KernelFsNode node;
    make(&kernel_tmpfs_ops, &upper_fs, "d"); // no opaque marker: only the whiteout beside it says so
    put(&kernel_tmpfs_ops, &upper_fs, ".wh.d", "");
    put(&kernel_tmpfs_ops, &upper_fs, "d/new", "new");
    kernel_files_node_changed((KernelNodeId){0, 0});
    CHECK_EQ(OPS.stat(&overlay, held, "new", 1, &status), -LINUX_ENOENT);
    CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &node), 0);
    CHECK_EQ(OPS.stat(&overlay, node, "new", 1, &status), 0);
    CHECK_EQ(OPS.stat(&overlay, node, "x", 1, &status), -LINUX_ENOENT);
    OPS.node_release(&overlay, node);
    OPS.node_release(&overlay, held);
    layers_destroy();
}

// Upper layers that cannot rename without replacing: the copy gets its name as a link, or after a
// look at the name, and never replaces what is there.
static void test_copy_without_noreplace(void) {
    for (int links = 0; links < 2; ++links) {
        layers_init();
        no_noreplace = 1;
        no_links = !links;
        CHECK_EQ(OPS.chmod(&overlay, root, "f", 0600, 1), 0);
        no_noreplace = no_links = 0;
        char now[1024];
        CHECK(strstr(tree(now), "f=lower f"));
        KernelStat status;
        CHECK_EQ(kernel_tmpfs_ops.stat(&upper_fs, root, "f", 1, &status), 0);
        CHECK_EQ(status.mode & 07777, 0600);
        CHECK_EQ(status.nlink, 1); // the hidden name is gone
        layers_destroy();
    }
}

static int in_upper(const char *path) {
    KernelStat status;
    return !kernel_tmpfs_ops.stat(&upper_fs, root, path, 1, &status);
}

// Another writer takes the name while the copy is made: it is never replaced.
static int (*take)(void);
static void take_f(int change) {
    if (in_upper("f")) return;
    if (change >= write_at) put(&kernel_tmpfs_ops, &upper_fs, "f", "theirs");
}

static void test_copy_finds_name_taken(void) {
    for (int links = 0; links < 2; ++links) {
        layers_init();
        no_noreplace = 1;
        no_links = !links;
        write_at = 1; // after the copy has its hidden name
        meanwhile = take_f;
        CHECK_EQ(OPS.chmod(&overlay, root, "f", 0600, 1), 0);
        meanwhile = NULL;
        no_noreplace = no_links = 0;
        char now[1024];
        CHECK(strstr(tree(now), "f=theirs"));
        layers_destroy();
    }
}

// Two calls take one directory away, the second in the middle of the first: the name stays gone.
static int taken_result;
static void take_directory(int change) {
    if (change != write_at) return;
    taken_result = take();
}
static int take_empty(void) { return remove_dir_at("empty"); }
static int take_d(void) { return remove_dir_at("d"); }
static int take_d_and_make_it(void) { // the name is there again, as another directory
    int error = remove_dir_at("d");
    if (!error) error = OPS.mkdir(&overlay, root, "d", 0755, NULL);
    return error ? error : create("d/theirs", "");
}
static int take_empty_and_make_it(void) {
    int error = remove_dir_at("empty");
    if (!error) error = OPS.mkdir(&overlay, root, "empty", 0755, NULL);
    return error ? error : create("empty/theirs", "");
}
static void copied_empty(void) { CHECK_EQ(OPS.chmod(&overlay, root, "empty", 0755, 1), 0); }
static int take_d_away(void) { return move("d", "n", 0); }

static void test_taken_twice(void) {
    static const struct {
        void (*before)(void);
        int (*call)(void), (*other)(void);
        const char *lacks, *covered;
    } pairs[] = {{nothing, do_rmdir_lower, take_empty, "empty", ".wh.empty"},
                 {hollow_d, do_rmdir, take_d, " d/", ".wh.d"},
                 {hollow_d, do_rmdir, take_d_away, " d/", ".wh.d"},
                 {hollow_d, do_move_dir, take_d_away, "d/x", ".wh.d"},
                 {hollow_d, do_rmdir, take_d_and_make_it, "d/x", ".wh.d"},
                 {copied_empty, do_rmdir_lower, take_empty_and_make_it, "empty/x", ".wh.empty"}};
    for (size_t index = 0; index < sizeof(pairs) / sizeof(*pairs); ++index) {
        for (int step = 0; step < 8; ++step) {
            char now[1024];
            layers_init();
            pairs[index].before();
            changes = 0;
            write_at = step;
            taken_result = 1;
            take = pairs[index].other;
            meanwhile = take_directory;
            int result = pairs[index].call();
            meanwhile = NULL;
            tree(now);
            int right = (!result || !taken_result) && !strstr(now, pairs[index].lacks) && (pairs[index].before != hollow_d || !strstr(now, "d/x"));
            if (!right) printf("pair %d at change %d: %d and %d: %s\n", (int)index, step, result, taken_result, now);
            CHECK(right);
            CHECK(in_upper(pairs[index].covered)); // one of them took it away: it stays covered
            layers_destroy();
        }
    }
}

// A removal that fails leaves the directories other calls hold what they were, also one that looked
// for its upper directory while the name was covered.
static KernelFsNode held;
static void make_in_d_and_look(int change) {
    make_in_d(change);
    KernelStat status;
    if (change == write_at) (void)OPS.stat(&overlay, held, "new", 1, &status);
}

static void test_held_over_failed_rmdir(void) {
    for (int step = 0; step < 6; ++step) {
        layers_init();
        KernelStat before, status;
        CHECK_EQ(OPS.lookup(&overlay, root, "d", &before, &held), 0); // the lower layer's alone
        KernelOverlayFs other; // another process, whose copy-up this one is not told of
        KernelFsLayer upper = {&kernel_tmpfs_ops, &upper_fs, {0, 0}}, lower = {&kernel_tmpfs_ops, &lower_fs, {0, 0}};
        CHECK_EQ(kernel_overlayfs_init(&other, upper, &lower, 1), 0);
        CHECK_EQ(kernel_overlayfs_ops.unlink(&other, root, "d/x", 0), 0);
        CHECK_EQ(kernel_overlayfs_ops.unlink(&other, root, "d/sub/deep", 0), 0);
        CHECK_EQ(kernel_overlayfs_ops.unlink(&other, root, "d/sub", 1), 0);
        kernel_overlayfs_destroy(&other);
        put(&kernel_tmpfs_ops, &upper_fs, "d/.wh..wh..copy.9", "half");
        write_at = step;
        changes = 0;
        meanwhile = make_in_d_and_look;
        CHECK_EQ(do_rmdir(), changes > step ? -LINUX_ENOTEMPTY : 0);
        meanwhile = NULL;
        if (changes > step) {
            CHECK_EQ(OPS.stat(&overlay, held, "new", 1, &status), 0);
            CHECK_EQ(OPS.stat(&overlay, held, "x", 1, &status), -LINUX_ENOENT);
            CHECK_EQ(OPS.stat(&overlay, root, "d", 1, &status), 0);
            CHECK_EQ(status.ino, before.ino);
            CHECK(!in_upper(".wh.d"));
            // A copy in progress is its maker's: cleared or not, never made again (empty).
            if (!kernel_tmpfs_ops.stat(&upper_fs, root, "d/.wh..wh..copy.9", 1, &status)) CHECK_EQ(status.size, 4);
        }
        OPS.node_release(&overlay, held);
        layers_destroy();
    }
}

// A whole other call between any two questions of a call that goes by a directory it holds: what both
// answer and the tree they leave are those of one order or the other.
static int held_chmod(void) { return OPS.chmod(&overlay, held, "x", 0600, 1); }
static int held_unlink(void) { return OPS.unlink(&overlay, held, "x", 0); }
static int held_move(void) { return OPS.rename(&overlay, held, "x", root, "n", 0); }
static int held_stat(void) {
    KernelStat status;
    return OPS.stat(&overlay, held, "x", 1, &status);
}
static int held_open(uint64_t kflags) {
    KernelOpened opened;
    int error = OPS.open(&overlay, held, "x", kflags, 0644, NULL, &opened);
    if (!error) kernel_opened_release(&opened);
    return error;
}
static int held_write(void) { return held_open(KOPEN_WRONLY); }
static int held_read(void) { return held_open(KOPEN_RDONLY); }
static int held_create(void) { return held_open(KOPEN_WRONLY | KOPEN_CREAT); }
static int held_mkdir(void) { return OPS.mkdir(&overlay, held, "x", 0755, NULL); }
static int count_name(void *context, const char *name, uint64_t ino, uint8_t type) {
    (void)name, (void)ino, (void)type;
    ++*(int *)context;
    return 0;
}
static int held_list(void) {
    int count = 0, error = kernel_fs_list(&OPS, &overlay, held, count_name, &count);
    return error ? error : count;
}

// A removed directory has no names and gets none, whichever layers it had, also when its name is
// another directory's by then.
static void test_removed_directory(void) {
    for (int way = 0; way < 12; ++way) {
        KernelStat status;
        layers_init();
        if (way & 1) CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &held), 0); // the lower layer's alone
        hollow_d();
        if (!(way & 1)) CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &held), 0);
        if (way & 2) CHECK_EQ(held_stat(), -LINUX_ENOENT); // and looked at in between
        CHECK_EQ(way < 8 ? remove_dir_at("d") : move("up", "d", 0), 0);
        if (way >= 4) CHECK_EQ(way < 8 ? OPS.mkdir(&overlay, root, "d", 0755, NULL) : 0, 0);
        if (way >= 4) CHECK_EQ(create("d/x", "another"), 0);
        char now[1024];
        CHECK_EQ(held_stat(), -LINUX_ENOENT);
        CHECK_EQ(held_read(), -LINUX_ENOENT);
        CHECK_EQ(held_list(), -LINUX_ENOENT);
        CHECK_EQ(held_chmod(), -LINUX_ENOENT);
        CHECK_EQ(held_unlink(), -LINUX_ENOENT);
        CHECK_EQ(held_move(), -LINUX_ENOENT);
        CHECK_EQ(held_create(), -LINUX_ENOENT);
        CHECK_EQ(held_mkdir(), -LINUX_ENOENT);
        CHECK_EQ(move("f", "g", 0), 0);
        CHECK_EQ(OPS.rename(&overlay, root, "g", held, "x", 0), -LINUX_ENOENT);
        CHECK_EQ(move("g", "f", 0), 0);
        CHECK_EQ(OPS.stat(&overlay, held, "", 1, &status), 0);
        CHECK_EQ(status.nlink, 0);
        tree(now);
        CHECK(way < 4 ? !strstr(now, "d/") : strstr(now, "d/x=another") != NULL);
        OPS.node_release(&overlay, held);
        layers_destroy();
    }
}

// An open that makes a missing file finds a link that is new since the path was resolved: it answers.
static void test_open_finds_link(void) {
    layers_init();
    CHECK_EQ(OPS.lookup(&overlay, root, "up", &(KernelStat){0}, &held), 0);
    CHECK_EQ(OPS.symlink(&overlay, "/nowhere/at all", held, "x", NULL), 0);
    CHECK(held_create() < 0);
    OPS.node_release(&overlay, held);
    layers_destroy();
}

static int other_result;
static void other_chmod(void) { other_result = OPS.chmod(&overlay, root, "d/x", 0644, 1); }
static void other_unlink(void) { other_result = remove_name("d/x"); }
static void other_chmod_and_unlink(void) {
    other_chmod();
    other_unlink();
}
static void other_move(void) { other_result = move("d/x", "m", 0); }
static void other_replace(void) { other_result = move("g", "d/x", 0); }
static void other_rmdir(void) { other_result = remove_dir_at("d"); }
static void other_rmdir_and_mkdir(void) {
    other_rmdir();
    if (!other_result) other_result = OPS.mkdir(&overlay, root, "d", 0755, NULL);
    if (!other_result) other_result = create("d/x", "another");
}
static void d_in_upper(void) { CHECK_EQ(OPS.chmod(&overlay, root, "d/sub", 0755, 1), 0); }
static void x_in_upper(void) { CHECK_EQ(OPS.chmod(&overlay, root, "d/x", 0644, 1), 0); }

// Both calls, `other` after question `at` of `call`, or before it (-1): their results and the tree.
// Whether there was such a question.
static int two_calls(void (*before)(void), int hold_first, int (*call)(void), void (*other)(void), int at, char out[1024]) {
    KernelStat status;
    layers_init();
    if (hold_first) CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &held), 0);
    before();
    if (!hold_first) CHECK_EQ(OPS.lookup(&overlay, root, "d", &status, &held), 0);
    kernel_files_node_changed((KernelNodeId){1, 1}); // some directory: `held` is looked for again
    other_result = -1;
    if (at < 0) other();
    questions = 0;
    ask_at = at;
    between = at < 0 || at == NEVER ? NULL : other;
    int result = call(), ran = !between;
    between = NULL;
    ask_at = NEVER;
    if (at == NEVER) other();
    int length = snprintf(out, 1024, "%d %d ", result, other_result);
    char now[1024];
    snprintf(out + length, 1024 - (size_t)length, "%s", tree(now));
    OPS.node_release(&overlay, held);
    layers_destroy();
    return ran;
}

static void test_between_questions(void) {
    static void (*const states[])(void) = {nothing, d_in_upper, x_in_upper, hollow_d};
    static int (*const calls[])(void) = {held_stat, held_read, held_list, held_chmod, held_unlink, held_move,
                                         held_write, held_create, held_mkdir};
    static void (*const others[])(void) = {other_chmod, other_unlink, other_chmod_and_unlink, other_move,
                                           other_replace, other_rmdir, other_rmdir_and_mkdir};
    int runs = 0, wrong = 0;
    for (size_t state = 0; state < sizeof(states) / sizeof(*states); ++state)
        for (int hold_first = 0; hold_first < 2; ++hold_first)
            for (size_t call = 0; call < sizeof(calls) / sizeof(*calls); ++call)
                for (size_t other = 0; other < sizeof(others) / sizeof(*others); ++other) {
                    char first[1024], last[1024], now[1024];
                    two_calls(states[state], hold_first, calls[call], others[other], NEVER, first);
                    int most = questions;
                    two_calls(states[state], hold_first, calls[call], others[other], -1, last);
                    for (int at = 0; at < most; ++at) {
                        if (!two_calls(states[state], hold_first, calls[call], others[other], at, now)) continue;
                        ++runs;
                        if (!strcmp(now, first) || !strcmp(now, last)) continue;
                        if (++wrong <= 10)
                            printf("state %d%s, call %d, other %d at question %d:\n  first %s\n  last  %s\n  now   %s\n",
                                   (int)state, hold_first ? " held before" : "", (int)call, (int)other, at, first, last, now);
                    }
                }
    CHECK(runs > 200);
    if (wrong) printf("%d of %d\n", wrong, runs);
    CHECK_EQ(wrong, 0);
}

// A version of vmia that does not know a whiteout beside a directory goes by the opaque marker.
static void file_at_d(void) {
    without_d();
    CHECK_EQ(create("d", ""), 0);
}
static int do_exchange_onto_file(void) { return move("up", "d", KERNEL_RENAME_EXCHANGE); }

static void test_opaque_markers(void) {
    static const struct {
        void (*before)(void);
        int (*call)(void);
    } calls[] = {{without_d, do_mkdir}, {without_d, do_move_dir}, {remade_d, do_move_dir},
                 {hollow_d, do_move_dir}, {file_at_d, do_exchange_onto_file}};
    for (size_t index = 0; index < sizeof(calls) / sizeof(*calls); ++index) {
        layers_init();
        calls[index].before();
        CHECK_EQ(calls[index].call(), 0);
        CHECK(in_upper("d/.wh..wh..opq"));
        layers_destroy();
    }
}

// Names that leave no room for ".wh.": what needs no whiteout works.
static void test_long_names(void) {
    char name[254];
    memset(name, 'L', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    KernelStat status;
    layers_init();
    put(&kernel_tmpfs_ops, &lower_fs, name, "lower");
    CHECK_EQ(remove_name(name), -LINUX_ENAMETOOLONG);
    CHECK_EQ(move("up", name, KERNEL_RENAME_EXCHANGE), 0);
    CHECK_EQ(OPS.stat(&overlay, root, "up", 1, &status), 0);
    CHECK_EQ(status.mode & 0170000, 0100000);
    layers_destroy();

    layers_init();
    make(&kernel_tmpfs_ops, &lower_fs, name);
    make(&kernel_tmpfs_ops, &upper_fs, name);
    CHECK_EQ(remove_dir_at(name), -LINUX_ENAMETOOLONG);
    CHECK_EQ(move("up", name, 0), 0);
    layers_destroy();

    layers_init(); // removed by Linux's overlayfs, which needs no longer name
    put(&kernel_tmpfs_ops, &lower_fs, name, "lower");
    CHECK_EQ(kernel_tmpfs_ops.mknod(&upper_fs, root, name, 0020000, 0, NULL), 0);
    CHECK_EQ(create(name, "new"), 0);
    layers_destroy();

    layers_init(); // a rename that cannot cover its source leaves the target as it is
    char other[254];
    memset(other, 'M', sizeof(other) - 1);
    other[sizeof(other) - 1] = 0;
    put(&kernel_tmpfs_ops, &lower_fs, name, "lower");
    put(&kernel_tmpfs_ops, &lower_fs, other, "lower");
    CHECK_EQ(kernel_tmpfs_ops.mknod(&upper_fs, root, name, 0020000, 0, NULL), 0);
    CHECK_EQ(move(other, name, 0), -LINUX_ENAMETOOLONG);
    CHECK_EQ(OPS.stat(&overlay, root, name, 1, &status), -LINUX_ENOENT);
    layers_destroy();
}

// An upper layer that cannot say whether it has a whiteout has not said that it has none.
static int broken_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    if (!strcmp(name, ".wh.f")) return -LINUX_EIO;
    return kernel_tmpfs_ops.lookup(fs, dir, name, out, child);
}

static void test_whiteout_unknown(void) {
    layers_init();
    without_f();
    stop_ops.lookup = broken_lookup;
    CHECK_EQ(OPS.chmod(&overlay, root, "f", 0600, 1), -LINUX_EIO);
    stop_ops.lookup = kernel_tmpfs_ops.lookup;
    CHECK(!in_upper("f"));
    layers_destroy();
}

// Of two calls that remove one name, one is the first.
static int take_f_name(void) { return remove_name("f"); }

static void test_removed_once(void) {
    static int (*const calls[])(void) = {do_unlink_lower, do_rmdir_lower}, (*const others[])(void) = {take_f_name,
                                                                                                        take_empty};
    for (int which = 0; which < 2; ++which) {
        layers_init();
        // The upper directory of a name in the root is there: the first change is the whiteout.
        write_at = 0;
        take = others[which];
        meanwhile = take_directory;
        CHECK_EQ(calls[which](), -LINUX_ENOENT);
        meanwhile = NULL;
        CHECK_EQ(taken_result, 0);
        CHECK_EQ(changes, 1); // the whiteout that was there: the name was never made again
        layers_destroy();
    }
}

int main(void) {
    guest_calls_init();
    stop_ops = kernel_tmpfs_ops;
    stop_ops.open = stop_open;
    stop_ops.mkdir = stop_mkdir;
    stop_ops.unlink = stop_unlink;
    stop_ops.rename = stop_rename;
    stop_ops.link = stop_link;
    stop_ops.symlink = stop_symlink;
    stop_ops.mknod = stop_mknod;
    stop_ops.chmod = stop_chmod;
    stop_ops.lookup = asked;
    lower_ops = kernel_tmpfs_ops;
    lower_ops.lookup = asked;
    test_steps();
    test_made_meanwhile();
    test_answers_are_not_one_moment();
    test_directory_made_again();
    test_copy_without_noreplace();
    test_copy_finds_name_taken();
    test_taken_twice();
    test_held_over_failed_rmdir();
    test_removed_directory();
    test_open_finds_link();
    test_between_questions();
    test_opaque_markers();
    test_long_names();
    test_whiteout_unknown();
    test_removed_once();
    guest_fd_table_close_all(&table);
    return check_result();
}
