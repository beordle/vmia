// The directory entry cache (core/fs/dcache.h) under path resolution (core/fd/files.c) of a host
// directory (host/posix/dir_fs.c): a walk the cache knows asks the host nothing; what the guest
// changes (rename, unlink, create, chmod) shows at once, in this process and, through the
// instance's journal, in a forked one; negative entries; ".." stays in the root; symbolic link
// loops; mount crossings; and the policies for a directory someone outside changes (TRUST keeps
// its entries, REVALIDATE sees the change).

#include "core/fs/dcache.h"
#include "dir_fs.h"
#include "fs/kernfs.h"
#include "guest_calls.h"
#include "core/instance/instance.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char host_root[256];
static DirFs root_fs;
static KernelTmpFs tmp_fs;
static KernelDcacheJournal *journal;
static Instance instance;
static KernelProcess process;
static KernelTask task;

static void host_path(char *out, size_t cap, const char *inside) { snprintf(out, cap, "%s%s", host_root, inside); }

static void setup(int policy) {
    guest_calls_init();
    char template[] = "/tmp/dcache.XXXXXX";
    CHECK(mkdtemp(template) != NULL);
    snprintf(host_root, sizeof(host_root), "%s", template);
    CHECK_EQ(dir_fs_init(&root_fs, host_root, NULL), 0);
    root_fs.cache = policy;
    CHECK(kernel_files_mount(&files, "/", &dir_fs_ops, &root_fs, dir_fs_root(&root_fs), 0) != NULL);
    CHECK_EQ(kernel_tmpfs_init(&tmp_fs), 0);
    // The journal lives in memory a forked child shares, as KernelInstanceShared does.
    journal = mmap(NULL, sizeof(*journal), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(journal != MAP_FAILED);
    instance = (Instance){.dcache = journal};
    process = (KernelProcess){.instance = &instance};
    task = (KernelTask){.process = &process};
    kernel_current = &task;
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
    CHECK_EQ(make_dir("/p", 0755), 0);
    CHECK_EQ(make_dir("/p/q", 0755), 0);
    CHECK_EQ(make_file("/p/q/f"), 0);
    KernelCredentials user = kernel_cred_make(1000, 1000);
    task.cred = user;
    task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), 0);
    task.has_cred = 0;
    CHECK_EQ(call(GUEST_FCHMODAT, CWD, guest_string("/p/q"), 0700, 0, 0), 0);
    task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), -LINUX_EACCES);
    task.has_cred = 0;
    // fchmod of an open directory, which names no entry.
    int64_t fd = open_path("/p/q", KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(fd >= 0);
    CHECK_EQ(call(GUEST_FCHMOD, (uint64_t)fd, 0755, 0, 0, 0), 0);
    close_fd(fd);
    task.has_cred = 1;
    CHECK_EQ(stat_path("/p/q/f", &status), 0);
    task.has_cred = 0;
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
    if (file) fclose(file);
    CHECK_EQ(stat_path("/x/later", &status), 0);
    CHECK_EQ(stat_path("/x/later/f", &status), policy == KERNEL_FS_CACHE_REVALIDATE ? 0 : -LINUX_ENOENT);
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
    int status;
    CHECK_EQ(waitpid(child, &status, 0), child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char command[400];
    snprintf(command, sizeof(command), "rm -rf '%s'", host_root);
    if (system(command)) fprintf(stderr, "could not remove %s\n", host_root);
    return check_result();
}
