// Control groups as Linux's kernel/cgroup: the "cgroup" (v1), "cgroup2" and "cpuset" file systems
// Android's init mounts (/dev/cpuset, /dev/stune, /acct, /sys/fs/cgroup) and libprocessgroup
// drives: mkdir makes a cgroup, a write of a pid to cgroup.procs moves the process (all its
// threads), cgroup.procs lists the live processes and tasks the live threads (an exited process,
// reaped or not, is in none), rmdir is EBUSY while a cgroup has members or children, a v1 mount of
// the same controllers is the same hierarchy and one of a controller bound elsewhere EBUSY, and
// cpuset's cpus and mems follow cpuset's rules (ENOSPC for a move into a cpuset without either,
// EINVAL beyond the top cpuset's, EACCES beyond the parent's, EBUSY under a child's, ENOSPC to
// empty one with members). libprocessgroup's
// killProcessGroup is the loop at the end: read cgroup.procs, kill each, until it is empty; and
// kill_group runs it as init does, on a service whose processes die together, within its window.
// Needs root (mount). With "strict" every mount must succeed; without it a section the host refuses
// to mount is SKIPPED. Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

static char base[64];
static int strict; // "strict": every hierarchy must mount (vmia); else a host may refuse one

// Whether the section that mounts at `dir` goes on: its mount failed with what a host may say
// (no permission, a controller bound to the v2 hierarchy, no v1) only when not strict.
static int mounted(const char *dir, int error) {
    if (!error) return 1;
    if (strict || (error != -EPERM && error != -EBUSY && error != -ENODEV)) {
        fprintf(stderr, "mount at %s: %s\n", dir, strerror(-error));
        exit(1);
    }
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", base, dir);
    rmdir(p);
    printf("SKIPPED %s: the host refused the mount (%s)\n", dir, strerror(-error));
    return 0;
}

static void path(char *out, const char *dir, const char *name) {
    snprintf(out, 256, "%s/%s%s%s", base, dir, *name ? "/" : "", name);
}

static int put(const char *dir, const char *name, const char *text) {
    char p[256];
    path(p, dir, name);
    int fd = open(p, O_WRONLY);
    if (fd < 0) return -errno;
    ssize_t n = write(fd, text, strlen(text));
    int error = n < 0 ? -errno : 0;
    close(fd);
    return error;
}

static int put_int(const char *dir, const char *name, long value) {
    char text[32];
    snprintf(text, sizeof(text), "%ld\n", value);
    return put(dir, name, text);
}

// The whole file: a host's root cgroup lists every thread of the machine, more than a page.
static char *get(const char *dir, const char *name) {
    static char text[1 << 20];
    char p[256];
    path(p, dir, name);
    int fd = open(p, O_RDONLY);
    CHECK(fd >= 0);
    size_t length = 0;
    ssize_t n;
    while ((n = read(fd, text + length, sizeof(text) - 1 - length)) > 0) length += (size_t)n;
    CHECK(n == 0);
    text[length] = 0;
    close(fd);
    return text;
}

// Whether `id` is a line of the file.
static int listed(const char *dir, const char *name, long id) {
    char *text = get(dir, name), *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (atol(line) == id) return 1;
    return 0;
}

static int lines(const char *dir, const char *name) {
    int count = 0;
    for (const char *c = get(dir, name); *c; ++c) count += *c == '\n';
    return count;
}

static int exists(const char *dir, const char *name) {
    char p[256];
    struct stat st;
    path(p, dir, name);
    return stat(p, &st) == 0;
}

static void make(const char *dir) {
    char p[256];
    path(p, dir, "");
    CHECK(mkdir(p, 0755) == 0);
}

static int remove_dir(const char *dir) {
    char p[256];
    path(p, dir, "");
    return rmdir(p) ? -errno : 0;
}

static int mount_at(const char *dir, const char *type, const char *options) {
    char p[256];
    path(p, dir, "");
    mkdir(p, 0755);
    return mount("none", p, type, 0, options) ? -errno : 0;
}

static void unmount_at(const char *dir) {
    char p[256];
    path(p, dir, "");
    CHECK(umount(p) == 0);
    CHECK(rmdir(p) == 0);
}

static void *wait_forever(void *arg) {
    (void)arg;
    for (;;) pause();
    return NULL;
}

// A child that waits until killed, with a second thread.
static pid_t waiter(void) {
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pthread_t thread;
        pthread_create(&thread, NULL, wait_forever, NULL);
        write(ready[1], "x", 1);
        for (;;) pause();
    }
    char c;
    CHECK(read(ready[0], &c, 1) == 1);
    close(ready[0]);
    close(ready[1]);
    return child;
}

static void reap(pid_t child) {
    int status;
    CHECK(waitpid(child, &status, 0) == child);
}

// Whether /proc/`who`/cgroup has a line "ID:`controllers`:`path`" (Linux's proc_cgroup_show), its
// ID a hierarchy's (above 0 for v1, 0 for v2).
static int in_cgroup(const char *who, const char *controllers, const char *where) {
    char file[96], line[512];
    snprintf(file, sizeof(file), "/proc/%s/cgroup", who);
    FILE *in = fopen(file, "r");
    if (!in) return 0;
    int found = 0;
    while (!found && fgets(line, sizeof(line), in)) {
        char *colon = strchr(line, ':'), *second = colon ? strchr(colon + 1, ':') : NULL;
        if (!second) continue;
        long id = atol(line);
        *second = 0;
        line[strcspn(line, "\n")] = 0;
        second[1 + strcspn(second + 1, "\n")] = 0;
        found = !strcmp(colon + 1, controllers) && !strcmp(second + 1, where) && (*controllers ? id > 0 : id == 0);
    }
    fclose(in);
    return found;
}

static int pid_in_cgroup(long pid, const char *controllers, const char *where) {
    char who[32];
    snprintf(who, sizeof(who), "%ld", pid);
    return in_cgroup(who, controllers, where);
}

static void v1_named(void) {
    char options[64];
    snprintf(options, sizeof(options), "none,name=vmiatest%d", (int)getpid());
    if (!mounted("v1", mount_at("v1", "cgroup", options))) return;
    struct statfs fs;
    char p[256];
    path(p, "v1", "");
    CHECK(statfs(p, &fs) == 0 && fs.f_type == 0x27e0eb);
    CHECK(exists("v1", "cgroup.procs") && exists("v1", "tasks") && exists("v1", "notify_on_release"));
    CHECK(exists("v1", "release_agent") && exists("v1", "cgroup.sane_behavior"));
    CHECK(exists("v1", "cgroup.clone_children") && !exists("v1", "cpuset.cpus"));
    // Every process starts in the root.
    CHECK(listed("v1", "cgroup.procs", getpid()) && listed("v1", "tasks", getpid()));

    // The same name again is the same hierarchy; with other controllers it is EBUSY.
    CHECK(mount_at("v1b", "cgroup", options) == 0);
    make("v1/a");
    CHECK(exists("v1b", "a/cgroup.procs"));
    char busy[80];
    snprintf(busy, sizeof(busy), "cpu,name=vmiatest%d", (int)getpid());
    CHECK(mount_at("v1c", "cgroup", busy) == -EBUSY);
    path(p, "v1c", "");
    rmdir(p);
    CHECK(mount_at("v1c", "cgroup", "none,bogus_option") == -EINVAL);
    rmdir(p);
    unmount_at("v1b");

    // A move: the process with its threads; the root no longer lists it.
    pid_t child = waiter();
    CHECK(put_int("v1/a", "cgroup.procs", child) == 0);
    CHECK(listed("v1/a", "cgroup.procs", child) && !listed("v1", "cgroup.procs", child));
    CHECK(lines("v1/a", "cgroup.procs") == 1 && lines("v1/a", "tasks") == 2);
    // /proc/PID/cgroup: the hierarchy's line names it and the cgroup, for each of its threads.
    char named[40];
    snprintf(named, sizeof(named), "name=vmiatest%d", (int)getpid());
    CHECK(pid_in_cgroup(child, named, "/a") && pid_in_cgroup(getpid(), named, "/"));
    CHECK(put_int("v1/a", "cgroup.procs", 99999999) == -ESRCH);
    CHECK(put("v1/a", "cgroup.procs", "abc") == -EINVAL);

    // A fork's child is in its parent's cgroup.
    make("v1/b");
    CHECK(put_int("v1/b", "cgroup.procs", 0) == 0); // 0: the writer itself
    CHECK(listed("v1/b", "cgroup.procs", getpid()));
    pid_t grandchild = fork();
    if (!grandchild) {
        pause();
        _exit(0);
    }
    CHECK(listed("v1/b", "cgroup.procs", grandchild));
    CHECK(put_int("v1", "cgroup.procs", getpid()) == 0);
    CHECK(!listed("v1/b", "cgroup.procs", getpid()) && listed("v1/b", "cgroup.procs", grandchild));

    // tasks moves one thread.
    make("v1/c");
    char *threads = get("v1/a", "tasks");
    long second = 0;
    for (char *save = NULL, *line = strtok_r(threads, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (atol(line) != child) second = atol(line);
    CHECK(second > 0);
    CHECK(put_int("v1/c", "tasks", second) == 0);
    CHECK(listed("v1/c", "tasks", second) && listed("v1/c", "cgroup.procs", child));
    CHECK(listed("v1/a", "cgroup.procs", child) && lines("v1/a", "tasks") == 1);
    // A thread's own: /proc/TID/cgroup and /proc/PID/task/TID/cgroup (libprocessgroup reads the first).
    char task[64];
    snprintf(task, sizeof(task), "%ld/task/%ld", (long)child, second);
    CHECK(pid_in_cgroup(second, named, "/c") && in_cgroup(task, named, "/c") && pid_in_cgroup(child, named, "/a"));

    // rmdir: EBUSY with members or children; files are not removed.
    CHECK(remove_dir("v1/a") == -EBUSY);
    path(p, "v1/a", "tasks");
    CHECK(unlink(p) < 0);
    make("v1/a/sub");
    CHECK(exists("v1/a/sub", "cgroup.procs"));

    // libprocessgroup's killProcessGroup: kill what cgroup.procs lists until it is empty. An exited
    // process is in no cgroup, before its parent reaps it too.
    CHECK(put_int("v1/c", "cgroup.procs", child) == 0);
    CHECK(put_int("v1/c", "cgroup.procs", grandchild) == 0);
    CHECK(lines("v1/c", "cgroup.procs") == 2);
    for (int round = 0; lines("v1/c", "cgroup.procs") && round < 100; ++round) {
        char *text = get("v1/c", "cgroup.procs"), *save = NULL;
        for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
            kill((pid_t)atol(line), SIGKILL);
        usleep(10000);
    }
    CHECK(lines("v1/c", "cgroup.procs") == 0 && lines("v1/c", "tasks") == 0);
    CHECK(remove_dir("v1/c") == 0);
    reap(child);
    reap(grandchild);
    CHECK(remove_dir("v1/a") == -EBUSY); // its child
    CHECK(remove_dir("v1/a/sub") == 0 && remove_dir("v1/a") == 0 && remove_dir("v1/b") == 0);
    CHECK(!exists("v1", "a"));
    CHECK(remove_dir("v1") == -EBUSY); // the mount point
    unmount_at("v1");
}

// libprocessgroup's KillProcessGroup, as Android's init runs it when a service ends or stops: the
// service's processes are in uid_UID/pid_PID; it reads cgroup.procs, sends SIGKILL to each process
// group and process listed, and polls again every 5 ms, 40 times at most, until the file is empty,
// then removes the cgroup ("Successfully killed process cgroup ... in N ms"; else "Failed to kill
// process cgroup"). Here the service has threads and forked children that have threads too, and the
// whole group dies at once: a process whose parent dies with it must leave the file as well. Every
// round must empty within the window, and the cgroup go.
static void *kill_group_thread(void *arg) {
    (void)arg;
    for (;;) pause();
    return NULL;
}

static void with_threads(int count) {
    for (int i = 0; i < count; ++i) {
        pthread_t thread;
        CHECK(pthread_create(&thread, NULL, kill_group_thread, NULL) == 0);
    }
}

static int procs_of(const char *dir, pid_t *ids, int max) {
    char p[256];
    path(p, dir, "cgroup.procs");
    FILE *file = fopen(p, "re");
    if (!file) return errno == ENOENT ? 0 : -1;
    int count = 0, id;
    while (count < max && fscanf(file, "%d\n", &id) == 1) ids[count++] = id;
    fclose(file);
    return count;
}

static void kill_group(void) {
    char options[64];
    snprintf(options, sizeof(options), "none,name=vmiakill%d", (int)getpid());
    if (!mounted("kg", mount_at("kg", "cgroup", options))) return;
    make("kg/uid_0");
    for (int round = 0; round < 50; ++round) {
        char dir[64];
        snprintf(dir, sizeof(dir), "kg/uid_0/pid_%d", round);
        make(dir);
        int ready[2];
        CHECK(pipe(ready) == 0);
        pid_t service = fork();
        CHECK(service >= 0);
        if (!service) { // init's child: into its cgroup, a group of its own, then its children
            if (put_int(dir, "cgroup.procs", 0)) _exit(1);
            setpgid(0, 0);
            with_threads(2);
            for (int i = 0; i < 2; ++i)
                if (!fork()) {
                    with_threads(round % 4);
                    for (;;) pause();
                }
            write(ready[1], "x", 1);
            for (;;) pause();
        }
        char c;
        CHECK(read(ready[0], &c, 1) == 1);
        close(ready[0]);
        close(ready[1]);
        pid_t ids[64];
        CHECK(procs_of(dir, ids, 64) == 3);
        int count, retries = 40;
        while ((count = procs_of(dir, ids, 64)) > 0) {
            for (int i = 0; i < count; ++i) {
                if (getpgid(ids[i]) == ids[i]) kill(-ids[i], SIGKILL);
                kill(ids[i], SIGKILL);
            }
            if (retries-- <= 0) break;
            usleep(5000);
        }
        if (count) fprintf(stderr, "round %d: %d processes remain after the window\n", round, count);
        CHECK(count == 0);
        CHECK(remove_dir(dir) == 0);
        reap(service);
        while (waitpid(-1, NULL, WNOHANG) > 0) {} // its children, when this is their reaper (pid 1)
    }
    CHECK(remove_dir("kg/uid_0") == 0);
    unmount_at("kg");
}

static void v2(void) {
    if (!mounted("v2", mount_at("v2", "cgroup2", ""))) return;
    struct statfs fs;
    char p[256];
    path(p, "v2", "");
    CHECK(statfs(p, &fs) == 0 && fs.f_type == 0x63677270);
    CHECK(exists("v2", "cgroup.procs") && exists("v2", "cgroup.threads") && exists("v2", "cgroup.controllers"));
    CHECK(exists("v2", "cgroup.subtree_control") && !exists("v2", "tasks") && !exists("v2", "cgroup.events"));
    make("v2/vmiatest");
    CHECK(strcmp(get("v2/vmiatest", "cgroup.type"), "domain\n") == 0);
    CHECK(strcmp(get("v2/vmiatest", "cgroup.events"), "populated 0\nfrozen 0\n") == 0);
    pid_t child = waiter();
    CHECK(put_int("v2/vmiatest", "cgroup.procs", child) == 0);
    CHECK(lines("v2/vmiatest", "cgroup.procs") == 1 && lines("v2/vmiatest", "cgroup.threads") == 2);
    CHECK(pid_in_cgroup(child, "", "/vmiatest"));
    CHECK(strncmp(get("v2/vmiatest", "cgroup.events"), "populated 1\n", 12) == 0);
    CHECK(remove_dir("v2/vmiatest") == -EBUSY);
    CHECK(put("v2/vmiatest", "cgroup.subtree_control", "+nonesuch") == -EINVAL);
    CHECK(kill(child, SIGKILL) == 0);
    for (int i = 0; i < 100 && lines("v2/vmiatest", "cgroup.procs"); ++i) usleep(10000);
    // Linux lists an exiting task no more (PF_EXITING) a moment before it leaves its css_set.
    for (int i = 0; i < 100 && strncmp(get("v2/vmiatest", "cgroup.events"), "populated 0\n", 12); ++i) usleep(10000);
    CHECK(strncmp(get("v2/vmiatest", "cgroup.events"), "populated 0\n", 12) == 0);
    CHECK(remove_dir("v2/vmiatest") == 0);
    reap(child);
    unmount_at("v2");
}

// sched_getaffinity's mask of `pid`, as a 64-bit word.
static unsigned long affinity_of(pid_t pid) {
    unsigned long mask[16] = {0};
    CHECK(syscall(SYS_sched_getaffinity, pid, sizeof(mask), mask) > 0); // bytes for the possible CPUs
    return mask[0];
}

static int set_affinity(pid_t pid, unsigned long mask) {
    return syscall(SYS_sched_setaffinity, pid, sizeof(mask), &mask) ? -errno : 0;
}

// cpuset: Android's /dev/cpuset. Linux leaves the controller's files prefixed when cpuset is already
// bound to a hierarchy mounted without noprefix, as on a host that mounts it itself.
static void cpuset(void) {
    if (!mounted("cs", mount_at("cs", "cpuset", ""))) return;
    const char *cpus = exists("cs", "cpus") ? "cpus" : "cpuset.cpus";
    const char *mems = exists("cs", "cpus") ? "mems" : "cpuset.mems";
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    char all[32];
    if (online > 1) snprintf(all, sizeof(all), "0-%ld\n", online - 1);
    else snprintf(all, sizeof(all), "0\n");
    CHECK(strcmp(get("cs", cpus), all) == 0);
    CHECK(strcmp(get("cs", mems), "0\n") == 0);
    CHECK(put("cs", cpus, "0") == -EACCES); // the top cpuset's are the system's
    make("cs/vmiatest");
    // init's "chmod 0664 /dev/cpuset/foreground/tasks", "chown system system ...": bionic's
    // fchmodat(AT_SYMLINK_NOFOLLOW) goes through an O_PATH descriptor and /proc/self/fd/N.
    {
        char p[256], link[40];
        struct stat st;
        path(p, "cs/vmiatest", "tasks");
        int fd = open(p, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        CHECK(fd >= 0);
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        CHECK(chmod(link, 0664) == 0 && chown(p, 1000, 1000) == 0);
        CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0664 && st.st_uid == 1000 && st.st_gid == 1000);
        close(fd);
        path(p, "cs/vmiatest", "");
        CHECK(chmod(p, 0775) == 0 && stat(p, &st) == 0 && (st.st_mode & 07777) == 0775 && S_ISDIR(st.st_mode));
    }
    CHECK(strcmp(get("cs/vmiatest", cpus), "\n") == 0); // a new cpuset has none
    CHECK(put_int("cs/vmiatest", "cgroup.procs", getpid()) == -ENOSPC);
    char beyond[32];
    snprintf(beyond, sizeof(beyond), "%ld", online);
    CHECK(put("cs/vmiatest", cpus, beyond) == -ERANGE); // beyond the possible CPUs
    CHECK(put("cs/vmiatest", mems, "1") == -EINVAL);     // beyond the top cpuset's nodes
    CHECK(put("cs/vmiatest", cpus, "0") == 0 && put("cs/vmiatest", mems, "0") == 0);
    CHECK(strcmp(get("cs/vmiatest", cpus), "0\n") == 0);
    pid_t child = waiter();
    CHECK(put_int("cs/vmiatest", "cgroup.procs", child) == 0);
    // A member runs on its cpuset's CPUs (sched_getaffinity), and sched_setaffinity asks within them
    // (EINVAL for a mask that meets none of them). The mask asked for stays across a change of the
    // cpuset's cpus: within them when it meets them, else all of them (Linux 6.2's user_cpus_ptr).
    CHECK(affinity_of(child) == 1);
    if (online > 1) {
        CHECK(set_affinity(child, 2) == -EINVAL);
        CHECK(put("cs/vmiatest", cpus, "0-1") == 0);
        CHECK(affinity_of(child) == 3);
        CHECK(set_affinity(child, 2) == 0 && affinity_of(child) == 2);
        CHECK(put("cs/vmiatest", cpus, "0") == 0 && affinity_of(child) == 1);
        CHECK(put("cs/vmiatest", cpus, "0-1") == 0 && affinity_of(child) == 2);
        CHECK(put("cs/vmiatest", cpus, "0") == 0);
    }
    CHECK(set_affinity(99999999, 1) == -ESRCH);
    CHECK(put("cs/vmiatest", cpus, "\n") == -ENOSPC); // emptied under a member
    CHECK(put("cs/vmiatest", cpus, "") == 0);            // a write of nothing does nothing
    make("cs/vmiatest/inner");
    CHECK(put("cs/vmiatest/inner", cpus, "0") == 0);
    if (online > 1) CHECK(put("cs/vmiatest/inner", cpus, "1") == -EACCES); // beyond the parent's
    CHECK(put("cs/vmiatest", cpus, "0-1") == (online > 1 ? 0 : -EINVAL));
    if (online > 1) CHECK(put("cs/vmiatest/inner", cpus, "1") == 0);
    if (online > 1) CHECK(put("cs/vmiatest", cpus, "0") == -EBUSY); // a child's beyond it
    CHECK(remove_dir("cs/vmiatest/inner") == 0);
    CHECK(kill(child, SIGKILL) == 0);
    reap(child);
    CHECK(lines("cs/vmiatest", "cgroup.procs") == 0);
    CHECK(remove_dir("cs/vmiatest") == 0);
    unmount_at("cs");
}

int main(int argc, char **argv) {
    strict = argc > 1 && !strcmp(argv[1], "strict");
    if (geteuid() != 0) {
        printf("SKIPPED: needs root\n");
        return 0;
    }
    // Outside any cpuset of its own a thread runs on every CPU online.
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned long all = online >= 64 ? ~0UL : (1UL << online) - 1;
    CHECK((affinity_of(0) & all) == all);
    snprintf(base, sizeof(base), "/tmp/vmia-cgroup-%d", (int)getpid());
    CHECK(mkdir(base, 0755) == 0);
    v1_named();
    kill_group();
    v2();
    cpuset();
    CHECK(rmdir(base) == 0);
    printf("PASSED\n");
    return 0;
}
