// The directory entry cache (core/fs/dcache.h) under path resolution (core/fd/files.c) of a host
// directory (host/posix/dir_fs.c): a walk the cache knows asks the host nothing; what the guest
// changes (rename, unlink, create, chmod) shows at once, in this process and, through the
// instance's journal, in a forked one; negative entries; ".." stays in the root; symbolic link
// loops; mount crossings; the policies for a directory someone outside changes (TRUST keeps its
// entries, REVALIDATE sees the change); and threads that resolve, list and close beside each other
// under KSYS_LOCK_PATH while another changes names.

#include "core/fs/dcache.h"
#include "dir_fs.h"
#include "../../runtime/core/event/kernel_lock.h"
#include "fs/kernfs.h"
#include "guest_calls.h"
#include "core/instance/instance.h"
#include "instance.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char host_root[256];
static DirFs root_fs;
static KernelTmpFs tmp_fs;
static KernelDcacheJournal *journal;
static TestInstance test; // the process, of an instance whose journal is `journal`

static void host_path(char *out, size_t cap, const char *inside) { snprintf(out, cap, "%s%s", host_root, inside); }

// The root's operations, with `meanwhile` run once in the middle of the next lookup of
// `meanwhile_name`, after the file system answered: what another thread does before the walk goes on.
static KernelFsOps root_ops;
static void (*meanwhile)(void);
static const char *meanwhile_name;

static int hooked_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = dir_fs_ops.lookup(fs, dir, name, out, child);
    if (meanwhile && !strcmp(name, meanwhile_name)) {
        void (*run)(void) = meanwhile;
        meanwhile = NULL;
        run();
    }
    return error;
}

static void setup(int policy) {
    guest_calls_init();
    root_ops = dir_fs_ops;
    root_ops.lookup = hooked_lookup;
    char template[] = "/tmp/dcache.XXXXXX";
    CHECK(mkdtemp(template) != NULL);
    snprintf(host_root, sizeof(host_root), "%s", template);
    CHECK_EQ(dir_fs_init(&root_fs, host_root, NULL), 0);
    root_fs.cache = policy;
    CHECK(kernel_files_mount(&files, "/", &root_ops, &root_fs, dir_fs_root(&root_fs), 0) != NULL);
    CHECK_EQ(kernel_tmpfs_init(&tmp_fs), 0);
    // The journal lives in memory a forked child shares, as KernelInstanceShared does.
    journal = mmap(NULL, sizeof(*journal), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(journal != MAP_FAILED);
    test_instance_start(&test, 1);
    test.local.instance.dcache = journal;
}

static int64_t make_file(const char *path) {
    int64_t fd = open_path(path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644);
    if (fd >= 0) close_fd(fd);
    return fd < 0 ? fd : 0;
}

static KernelDcacheStats stats(void) {
    KernelDcacheStats out;
    kernel_dcache_stats(&out);
    return out;
}

static void test_hits(void) {
    CHECK_EQ(make_dir("/a", 0755), 0);
    CHECK_EQ(make_dir("/a/b", 0755), 0);
    CHECK_EQ(make_dir("/a/b/c", 0755), 0);
    CHECK_EQ(make_file("/a/b/c/f"), 0);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/a/b/c/f", &status), 0);
    // The second walk finds every directory in the cache.
    KernelDcacheStats before = stats();
    CHECK_EQ(stat_path("/a/b/c/f", &status), 0);
    CHECK_EQ(lstat_path("/a/b/c/f", &status), 0);
    KernelDcacheStats after = stats();
    CHECK_EQ(after.misses, before.misses);
    CHECK(after.hits >= before.hits + 6);
    CHECK(after.nodes >= 3);
    // From the working directory, by the same entries.
    CHECK_EQ(change_dir("/a/b"), 0);
    before = stats();
    CHECK_EQ(stat_path("c/f", &status), 0);
    CHECK_EQ(stat_path("../b/c/f", &status), 0);
    CHECK_EQ(stats().misses, before.misses);
    CHECK_EQ(change_dir("/"), 0);
}

static void test_rename_unlink(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/r", 0755), 0);
    CHECK_EQ(make_dir("/r/x", 0755), 0);
    CHECK_EQ(make_file("/r/x/f"), 0);
    CHECK_EQ(stat_path("/r/x/f", &status), 0);
    CHECK_EQ(rename_at("/r/x", "/r/y", 0), 0);
    CHECK_EQ(stat_path("/r/x/f", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/r/y/f", &status), 0);
    // A new directory where the old one was is a different one.
    CHECK_EQ(make_dir("/r/x", 0755), 0);
    CHECK_EQ(stat_path("/r/x/f", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/r/x", &status), 0);
    // A directory replaced by a file: no longer walked through.
    CHECK_EQ(remove_dir("/r/x"), 0);
    CHECK_EQ(make_file("/r/x"), 0);
    CHECK_EQ(stat_path("/r/x/f", &status), -LINUX_ENOTDIR);
    CHECK_EQ(unlink_at("/r/x", 0), 0);
    CHECK_EQ(stat_path("/r/x", &status), -LINUX_ENOENT);
    // Exchanging two directories.
    CHECK_EQ(make_dir("/r/x", 0755), 0);
    CHECK_EQ(make_file("/r/x/only-x"), 0);
    CHECK_EQ(stat_path("/r/y/f", &status), 0);
    CHECK_EQ(stat_path("/r/x/only-x", &status), 0);
    CHECK_EQ(rename_at("/r/x", "/r/y", KERNEL_RENAME_EXCHANGE), 0);
    CHECK_EQ(stat_path("/r/y/only-x", &status), 0);
    CHECK_EQ(stat_path("/r/x/f", &status), 0);
    CHECK_EQ(stat_path("/r/x/only-x", &status), -LINUX_ENOENT);
}

static void test_negative(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/n", 0755), 0);
    CHECK_EQ(stat_path("/n/missing", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/n/missing/deeper", &status), -LINUX_ENOENT);
    KernelDcacheStats before = stats();
    CHECK_EQ(stat_path("/n/missing/deeper", &status), -LINUX_ENOENT);
    CHECK_EQ(stats().misses, before.misses); // the negative entry answered
    CHECK_EQ(make_dir("/n/missing", 0755), 0);
    CHECK_EQ(make_file("/n/missing/deeper"), 0);
    CHECK_EQ(stat_path("/n/missing/deeper", &status), 0);
    CHECK_EQ(symlink_at("/n/missing", "/n/link"), 0);
    CHECK_EQ(stat_path("/n/link/deeper", &status), 0);
    CHECK_EQ(unlink_at("/n/link", 0), 0);
    CHECK_EQ(stat_path("/n/link/deeper", &status), -LINUX_ENOENT);
    CHECK_EQ(link_at("/n/missing/deeper", "/n/hard", 0), 0);
    CHECK_EQ(stat_path("/n/hard", &status), 0);
}

// chmod of a directory changes who may walk through it at once.
static void test_permissions(void) {
    LinuxStatX86_64 status;
    // These two directories must be searchable by a different guest uid even on a
    // host with umask 0077. The fixture is inside mkdtemp's private directory.
    mode_t mask = umask(0022);
    CHECK_EQ(make_dir("/p", 0755), 0);
    CHECK_EQ(make_dir("/p/q", 0755), 0);
    umask(mask);
    CHECK_EQ(make_file("/p/q/f"), 0);
    KernelCredentials user = kernel_cred_make(1000, 1000);
    test.task.cred = user;
    test.task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), 0);
    test.task.has_cred = 0;
    CHECK_EQ(call(KFILE_FCHMODAT, CWD, guest_string("/p/q"), 0700, 0, 0), 0);
    test.task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), -LINUX_EACCES);
    test.task.has_cred = 0;
    // fchmod of an open directory, which names no entry.
    int64_t fd = open_path("/p/q", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(fd >= 0);
    CHECK_EQ(call(KFILE_FCHMOD, (uint64_t)fd, 0755, 0, 0, 0), 0);
    close_fd(fd);
    test.task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), 0);
    test.task.has_cred = 0;
}

static void test_confinement_and_loops(void) {
    LinuxStatX86_64 status, top;
    CHECK_EQ(stat_path("/", &top), 0);
    CHECK_EQ(stat_path("/../../..", &status), 0);
    CHECK(status.st_ino == top.st_ino);
    CHECK_EQ(stat_path("/a/b/../../../../a/b/c/f", &status), 0);
    CHECK_EQ(symlink_at("/l2", "/l1"), 0);
    CHECK_EQ(symlink_at("/l1", "/l2"), 0);
    CHECK_EQ(stat_path("/l1", &status), -LINUX_ELOOP);
    CHECK_EQ(stat_path("/l1", &status), -LINUX_ELOOP); // with the targets the cache keeps
    CHECK_EQ(symlink_at("../../../../a", "/a/b/c/up"), 0);
    CHECK_EQ(stat_path("/a/b/c/up/b/c/f", &status), 0);
    CHECK_EQ(stat_path("/a/b/c/up/b/c/f", &status), 0);
    // A link replaced by another target.
    CHECK_EQ(unlink_at("/l2", 0), 0);
    CHECK_EQ(symlink_at("/a", "/l2"), 0);
    CHECK_EQ(stat_path("/l1/b/c/f", &status), 0);
}

static void test_mounts(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/m", 0755), 0);
    CHECK_EQ(make_file("/m/hidden"), 0);
    CHECK_EQ(stat_path("/m/hidden", &status), 0);
    CHECK(kernel_files_mount(&files, "/m", &kernel_tmpfs_ops, &tmp_fs, (KernelFsNode){0}, 0) != NULL);
    CHECK_EQ(stat_path("/m/hidden", &status), -LINUX_ENOENT);
    CHECK_EQ(make_dir("/m/t", 0755), 0);
    CHECK_EQ(stat_path("/m/t/../../a/b/c/f", &status), 0);
    CHECK_EQ(symlink_at("/a/b", "/m/t/to-root"), 0);
    CHECK_EQ(stat_path("/m/t/to-root/c/f", &status), 0);
}

// A forked process changes names; this one sees the changes through the journal.
static void test_other_process(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/o", 0755), 0);
    CHECK_EQ(make_dir("/o/d", 0755), 0);
    CHECK_EQ(stat_path("/o/d/new", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/o/d", &status), 0);
    pid_t child = fork();
    if (!child) {
        kernel_dcache_forked();
        int bad = make_file("/o/d/new") || rename_at("/o/d", "/o/e", 0) || make_dir("/o/d", 0700);
        // More changes than the journal holds: the parent must forget everything.
        for (int i = 0; i < KERNEL_DCACHE_JOURNAL + 10 && !bad; ++i) {
            char name[64];
            snprintf(name, sizeof(name), "/o/e/f%d", i);
            bad = make_file(name) != 0;
        }
        _exit(bad);
    }
    int wstatus;
    CHECK_EQ(waitpid(child, &wstatus, 0), child);
    CHECK(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    CHECK_EQ(stat_path("/o/d/new", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/o/e/new", &status), 0);
    CHECK_EQ(stat_path("/o/e/f3", &status), 0);
    CHECK_EQ(stat_path("/o/d", &status), 0);
    CHECK_EQ(status.st_mode & 07777, 0700);

    // A few changes, within the journal: applied one by one, without forgetting the rest.
    CHECK_EQ(stat_path("/a/b/c/f", &status), 0);
    uint64_t flushes = stats().flushes;
    child = fork();
    if (!child) {
        kernel_dcache_forked();
        _exit(unlink_at("/o/e/f3", 0) != 0);
    }
    CHECK_EQ(waitpid(child, &wstatus, 0), child);
    CHECK_EQ(stat_path("/o/e/f3", &status), -LINUX_ENOENT);
    CHECK_EQ(stats().flushes, flushes);
}

// The policy for a host directory someone outside the instance changes.
static void test_external(int policy) {
    LinuxStatX86_64 status;
    char from[600], to[600];
    CHECK_EQ(make_dir("/x", 0755), 0);
    CHECK_EQ(make_dir("/x/d", 0755), 0);
    CHECK_EQ(make_file("/x/d/f"), 0);
    CHECK_EQ(stat_path("/x/d/f", &status), 0);
    // Outside: the directory goes, and another, empty one takes its name.
    host_path(from, sizeof(from), "/x/d");
    host_path(to, sizeof(to), "/x/moved");
    CHECK_EQ(rename(from, to), 0);
    CHECK_EQ(mkdir(from, 0755), 0);
    if (policy == KERNEL_FS_CACHE_REVALIDATE) {
        CHECK_EQ(stat_path("/x/d/f", &status), -LINUX_ENOENT);
        CHECK_EQ(stat_path("/x/moved/f", &status), 0);
    } else {
        // Trusted: the walk still goes through the directory it knows (where the file now is).
        CHECK_EQ(stat_path("/x/d/f", &status), 0);
    }
    // A directory made outside: REVALIDATE keeps no negative entries; a trusted walk goes by its
    // negative one. (The last component of a path is always the host's to answer.)
    CHECK_EQ(stat_path("/x/later/f", &status), -LINUX_ENOENT);
    host_path(from, sizeof(from), "/x/later");
    CHECK_EQ(mkdir(from, 0755), 0);
    host_path(from, sizeof(from), "/x/later/f");
    FILE *file = fopen(from, "w");
    CHECK(file != NULL);
    CHECK(!file || fclose(file) == 0);
    CHECK_EQ(stat_path("/x/later", &status), 0);
    CHECK_EQ(stat_path("/x/later/f", &status), policy == KERNEL_FS_CACHE_REVALIDATE ? 0 : -LINUX_ENOENT);
}

// ---- Threads ------------------------------------------------------------------------------------
//
// Walkers hold the file state for reading (KSYS_LOCK_PATH), as the dispatcher has open, stat,
// getdents and close run, and do so beside each other: each opens, lists and closes directories
// and stats their files, all of which stay; all of them list one shared open directory, whose
// entries each come out once in all. A changer, holding it for writing (KSYS_LOCK_FD), makes and
// removes a directory the walkers stat meanwhile, so that entries go while lookups find them.
enum { THREAD_DIRS = 8, THREAD_FILES = 6, WALKERS = 4, THREAD_ROUNDS = 40, CHURN = 200 };

typedef struct {
    uint64_t path, status, records; // guest memory of the walker's own
    int shared_listed, failures;
} Walker;

static int64_t meanwhile_result;
static void drop_race_dir(void) { kernel_dcache_flush(journal); }
// Makes the name, and resolves another path: that reads the report from the journal, which will not
// tell of the name again.
static void make_race_directory(void) {
    LinuxStatX86_64 status;
    meanwhile_result = make_dir("/race/late", 0755);
    CHECK_EQ(stat_path("/race/f", &status), 0);
}

// What another thread changes between a lookup's answer and what the walk does with it.
static void test_changes_during_lookup(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(make_dir("/race", 0755), 0);
    CHECK_EQ(make_file("/race/f"), 0);
    // The entry the walk found leaves the cache while the walk looks its directory up again for a
    // node: a stat of the directory itself keeps no node.
    kernel_dcache_flush(journal);
    CHECK_EQ(stat_path("/race", &status), 0);
    meanwhile = drop_race_dir;
    meanwhile_name = "race";
    CHECK_EQ(stat_path("/race/f", &status), 0);
    CHECK(!meanwhile);
    // A directory made after the file system said there is none: that answer is not kept.
    meanwhile = make_race_directory;
    meanwhile_name = "late";
    CHECK_EQ(stat_path("/race/late/x", &status), -LINUX_ENOENT);
    CHECK(!meanwhile);
    CHECK_EQ(meanwhile_result, 0);
    CHECK_EQ(make_file("/race/late/x"), 0);
    CHECK_EQ(stat_path("/race/late/x", &status), 0);
}

static int64_t shared_dir;
static int walkers_done; // atomic

static int64_t operation_as(KernelTask *self, KernelLockClass cls, KernelFileCall op, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3) {
    kernel_lock_acquire(self, cls);
    const uint64_t args[6] = {a0, a1, a2, a3, 0, 0};
    int64_t result = kernel_files_operation(&files, &memory, op, args);
    kernel_lock_release(self);
    return result;
}

// How many records getdents wrote in `length` bytes at `records`.
static int count_records(uint64_t records, int64_t length) {
    int count = 0;
    for (int64_t offset = 0; offset < length; ++count) {
        uint16_t size;
        memcpy(&size, (const unsigned char *)host(records) + offset + 16, 2);
        offset += size;
    }
    return count;
}

static void *walk_thread(void *argument) {
    Walker *walker = argument;
    KernelTask self = {.process = &test.process};
    kernel_current = &self;
    char *path = host(walker->path);
    for (int round = 0; round < THREAD_ROUNDS; ++round) {
        // The shared directory, a little at a time: its position is the open file's.
        int64_t length = operation_as(&self, KSYS_LOCK_PATH, KFILE_GETDENTS, (uint64_t)shared_dir, walker->records,
                                      64, 0);
        if (length > 0) walker->shared_listed += count_records(walker->records, length);
        else if (length < 0) ++walker->failures;
        for (int d = 0; d < THREAD_DIRS; ++d) {
            snprintf(path, 64, "/t/d%d", d);
            int64_t fd = operation_as(&self, KSYS_LOCK_PATH, KFILE_OPENAT, CWD, walker->path,
                                      KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
            if (fd < 0) {
                ++walker->failures;
                continue;
            }
            int listed = 0;
            while ((length = operation_as(&self, KSYS_LOCK_PATH, KFILE_GETDENTS, (uint64_t)fd, walker->records, 4096,
                                          0)) > 0)
                listed += count_records(walker->records, length);
            if (listed != THREAD_FILES + 2) ++walker->failures;
            if (operation_as(&self, KSYS_LOCK_PATH, KFILE_FSTAT, (uint64_t)fd, walker->status, 0, 0)) ++walker->failures;
            for (int f = 0; f < THREAD_FILES; ++f) {
                snprintf(path, 64, "/t/d%d/f%d", d, f);
                if (operation_as(&self, KSYS_LOCK_PATH, KFILE_STATAT, CWD, walker->path, walker->status, 0))
                    ++walker->failures;
            }
            snprintf(path, 64, "/t/churn/x");
            int64_t churn = operation_as(&self, KSYS_LOCK_PATH, KFILE_STATAT, CWD, walker->path, walker->status, 0);
            if (churn && churn != -LINUX_ENOENT) ++walker->failures;
            kernel_lock_acquire(&self, KSYS_LOCK_PATH);
            if (guest_fd_close_concurrent(&table, (int)fd)) ++walker->failures;
            kernel_lock_release(&self);
        }
    }
    kernel_current = NULL;
    return NULL;
}

static void *churn_thread(void *argument) {
    uint64_t path = (uint64_t)(uintptr_t)argument;
    KernelTask self = {.process = &test.process};
    kernel_current = &self;
    strcpy(host(path), "/t/churn/x");
    for (int i = 0; i < CHURN && !__atomic_load_n(&walkers_done, __ATOMIC_RELAXED); ++i) {
        int64_t made = operation_as(&self, KSYS_LOCK_FD, KFILE_MKDIRAT, CWD, path, 0755, 0);
        int64_t removed = operation_as(&self, KSYS_LOCK_FD, KFILE_UNLINKAT, CWD, path, KERNEL_AT_REMOVEDIR, 0);
        CHECK(!made && !removed);
    }
    kernel_current = NULL;
    return NULL;
}

static void test_threads(void) {
    CHECK_EQ(make_dir("/t", 0755), 0);
    CHECK_EQ(make_dir("/t/churn", 0755), 0);
    for (int d = 0; d < THREAD_DIRS; ++d) {
        char name[64];
        snprintf(name, sizeof(name), "/t/d%d", d);
        CHECK_EQ(make_dir(name, 0755), 0);
        for (int f = 0; f < THREAD_FILES; ++f) {
            snprintf(name, sizeof(name), "/t/d%d/f%d", d, f);
            CHECK_EQ(make_file(name), 0);
        }
    }
    shared_dir = open_path("/t", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(shared_dir >= 0);
    kernel_locks_init(&test.process.locks);
    Walker walkers[WALKERS];
    pthread_t threads[WALKERS + 1];
    for (int i = 0; i < WALKERS; ++i) {
        walkers[i] = (Walker){.path = guest_alloc(64), .status = guest_alloc(sizeof(LinuxStatX86_64)),
                              .records = guest_alloc(4096)};
        CHECK_EQ(pthread_create(&threads[i], NULL, walk_thread, &walkers[i]), 0);
    }
    CHECK_EQ(pthread_create(&threads[WALKERS], NULL, churn_thread, (void *)(uintptr_t)guest_alloc(64)), 0);
    int shared = 0;
    for (int i = 0; i < WALKERS; ++i) {
        pthread_join(threads[i], NULL);
        CHECK_EQ(walkers[i].failures, 0);
        shared += walkers[i].shared_listed;
    }
    __atomic_store_n(&walkers_done, 1, __ATOMIC_RELAXED);
    pthread_join(threads[WALKERS], NULL);
    // ".", "..", churn and the directories, each once.
    CHECK_EQ(shared, 2 + 1 + THREAD_DIRS);
    close_fd(shared_dir);
    kernel_current = &test.task;
}

int main(int argc, char **argv) {
    if (argc > 1) {
        // The external-change test under REVALIDATE, in a process of its own (a fresh cache).
        setup(KERNEL_FS_CACHE_REVALIDATE);
        test_external(KERNEL_FS_CACHE_REVALIDATE);
        return check_result();
    }
    pid_t child = fork();
    if (!child) execl(argv[0], argv[0], "revalidate", (char *)NULL), _exit(127);
    setup(KERNEL_FS_CACHE_TRUST);
    test_hits();
    test_rename_unlink();
    test_negative();
    test_permissions();
    test_confinement_and_loops();
    test_mounts();
    test_other_process();
    test_external(KERNEL_FS_CACHE_TRUST);
    test_changes_during_lookup();
    test_threads();
    int status;
    CHECK_EQ(waitpid(child, &status, 0), child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char command[400];
    snprintf(command, sizeof(command), "rm -rf '%s'", host_root);
    if (system(command)) fprintf(stderr, "could not remove %s\n", host_root);
    return check_result();
}
