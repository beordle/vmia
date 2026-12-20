// Guest program for tests/linux/run.sh and runtime/tools/wine_smoke.sh: credentials, file
// ownership and permission checks (runtime/refactor/15-credentials.md). Built as a static musl
// x86-64 executable. Each mode prints "ok NAME" or "FAIL NAME: ..." and exits 0 when all pass.
//
//   cred root DIR        as the default identity (root): set*id transitions, capget and capset,
//                        prctl's capability options, setgroups, and, in DIR (which must exist
//                        and be empty), EACCES for a plain user, the sticky bit and kill
//   cred user UID GID DIR
//                        as --user UID:GID (DIR is made if missing): the ids and no capabilities, the files it makes are
//                        its own, it cannot chown them to another user, nor setuid
//   cred chown FILE UID GID
//                        chown FILE (made if missing) to UID:GID, and check stat says so
//   cred owner FILE UID GID MODE
//                        check that stat says FILE is UID:GID with permission bits MODE (octal):
//                        what an earlier run's chown left, or an image's tar header gave
//   cred chmod FILE MODE chmod FILE to MODE (octal)
//   cred chown-refused FILE
//                        a chown to another owner fails with EPERM (a file system that cannot
//                        record owners), and a chmod still works
//   cred setuid-exec DIR SECURE
//                        make DIR/prog set-user-ID to uid 1234, then run it as uid 2000: with
//                        SECURE 1 it runs as euid 1234 with AT_SECURE (--allow-setuid); with 0,
//                        as euid 2000
//   cred whoami          print "uid=U euid=E suid=S gid=G egid=EG secure=A"
//   cred unreadable FILE as a plain user, opening FILE (root's, mode 0600) fails with EACCES
//   cred owner-cache FILE UID GID
//                        the owner cache (runtime/core/fd/owner.h): FILE (made) is seen with the owner
//                        another process of the instance gives it, at once, in a record old
//                        enough to be trusted and in one just written; then, once FILE.ready
//                        exists, the owner UID:GID that a writer outside the instance puts in
//                        its attribute (cred set-owner-attribute, run natively) is seen
//   cred set-owner-attribute FILE UID GID
//                        run natively: waits for FILE.ready, then writes the owner attribute
//                        user.vmia.owner of FILE as UID:GID itself
//   cred fcaps DIR HONORED MOUNT
//                        file capabilities (security.capability), as root, in DIR (MOUNT "none"), or
//                        in a tmpfs mounted on DIR (MOUNT "tmpfs", or "tmpfs-nosuid" with MS_NOSUID):
//                        setxattr's checks of a value and of CAP_SETFCAP, the revision 3 rootid, and
//                        what a non-root user's execve of a copy of this program gets (CapPrm,
//                        CapEff and AT_SECURE): with HONORED 1 the file's capabilities (Linux on a
//                        mount without nosuid; vmia with --allow-setuid), with 0 none (nosuid;
//                        vmia without --allow-setuid). Then that a write, a truncation and a chown
//                        remove them, and that a write by a user without CAP_FSETID removes the
//                        set-user-ID bit. DIR/fcaps-data keeps capabilities after (MOUNT "none")
//   cred capstatus       print "prm=P eff=E secure=A", the capability sets in hex (from
//                        /proc/self/status) and AT_SECURE
//   cred xattr DIR CAPS  extended attributes of DIR/attributes (made) and of a symbolic link to it:
//                        the descriptor calls (f*xattr), the path calls and the l* calls, with
//                        user.* names, values of 3000 and 60000 bytes (what the file system takes),
//                        a list longer than 4096 bytes, and, with CAPS 1 (the host lets this user set
//                        it: root), security.capability. Prints the same natively and under vmia
//   cred acl DIR         as root: a tmpfs mounted on DIR keeps POSIX ACLs: set, get, the mode they
//                        give, a named user's access, chmod, a default ACL's inheritance
//   cred filecaps DIR    as root, with --allow-setuid under vmia: file capabilities
//                        (security.capability) on DIR/host (a host directory, made) and on tmpfs
//                        mounts on DIR/tmpfs and DIR/nosuid: the values setxattr takes (revisions 2
//                        and 3; EINVAL for others), what getxattr reads back, EPERM without
//                        CAP_SETFCAP, chown and truncate (and, on tmpfs, write) dropping them, and
//                        what an exec by uid 2000 gains: the permitted set, effective by the file's
//                        bit, AT_SECURE; nothing on a nosuid mount or under no_new_privs
//   cred capsof          print "prm=P eff=E secure=A" (hexadecimal capability sets)
//   cred devnode DIR     as root: a tmpfs mounted on DIR (an empty directory) holds device nodes:
//                        mknod of 1:3 and 1:5 reports the number, opens /dev/null's and
//                        /dev/zero's driver, a number no driver has is ENXIO, a nodev mount opens
//                        none (EACCES), and without CAP_MKNOD mknod is EPERM but for the
//                        whiteout 0:0

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/fsuid.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s (errno %d)\n", name, detail, errno);
        ++failures;
    }
    fflush(stdout);
}

static int finish(void) {
    if (!failures) printf("PASSED\n");
    return failures ? 1 : 0;
}

// ---- Capabilities, as the system calls take them -------------------------------------------------

enum { CAP_V3 = 0x20080522, CAP_CHOWN = 0, CAP_DAC_OVERRIDE = 1, CAP_FSETID = 4, CAP_KILL = 5, CAP_SETUID = 7, CAP_NET_RAW = 13,
       CAP_SYS_NICE = 23, CAP_SETFCAP = 31 };

typedef struct {
    uint32_t version;
    int pid;
} CapHeader;

typedef struct {
    uint32_t effective, permitted, inheritable;
} CapData;

typedef struct {
    uint64_t effective, permitted, inheritable;
} Caps;

static int get_caps(int pid, Caps *out) {
    CapHeader header = {CAP_V3, pid};
    CapData data[2];
    if (syscall(SYS_capget, &header, data)) return -1;
    out->effective = data[0].effective | (uint64_t)data[1].effective << 32;
    out->permitted = data[0].permitted | (uint64_t)data[1].permitted << 32;
    out->inheritable = data[0].inheritable | (uint64_t)data[1].inheritable << 32;
    return 0;
}

static int set_caps(const Caps *caps) {
    CapHeader header = {CAP_V3, 0};
    CapData data[2] = {{(uint32_t)caps->effective, (uint32_t)caps->permitted, (uint32_t)caps->inheritable},
                       {(uint32_t)(caps->effective >> 32), (uint32_t)(caps->permitted >> 32),
                        (uint32_t)(caps->inheritable >> 32)}};
    return (int)syscall(SYS_capset, &header, data);
}

#define BIT(cap) (UINT64_C(1) << (cap))
// Root's capabilities: every one under vmia, what the host gives where the checks run on Linux.
static uint64_t full;
#define FULL full

// Runs `child` in a new process and reports `name` from its exit status (0: it passed).
static void in_child(const char *name, int (*child)(const char *), const char *argument) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) _exit(child(argument));
    int status = 0;
    int ok = pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    char detail[64];
    snprintf(detail, sizeof(detail), "child status 0x%x", status);
    report(name, ok, detail);
}

static int ids_are(uid_t r, uid_t e, uid_t s) {
    uid_t a, b, c;
    return !getresuid(&a, &b, &c) && a == r && b == e && c == s;
}

static int gids_are(gid_t r, gid_t e, gid_t s) {
    gid_t a, b, c;
    return !getresgid(&a, &b, &c) && a == r && b == e && c == s;
}

// ---- root ------------------------------------------------------------------------------------------

static int child_setresuid(const char *unused) {
    (void)unused;
    // Root keeps its saved uid: it may go back.
    if (setresuid(1000, 1000, 0) || !ids_are(1000, 1000, 0)) return 1;
    // The effective set goes with euid 0; the saved uid 0 keeps the permitted one.
    Caps caps;
    if (get_caps(0, &caps) || caps.effective || caps.permitted != FULL) return 2;
    // euid 0 again brings the effective set back.
    if (seteuid(0) || !ids_are(1000, 0, 0)) return 3;
    if (get_caps(0, &caps) || caps.effective != FULL) return 4;
    // Leaving every 0 behind drops the permitted set too.
    if (setresuid(1000, 1000, 1000) || get_caps(0, &caps) || caps.permitted) return 5;
    return 0;
}

static int child_keepcaps(const char *unused) {
    (void)unused;
    if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) || prctl(PR_GET_KEEPCAPS, 0, 0, 0, 0) != 1) return 1;
    if (setresuid(1000, 1000, 1000)) return 2;
    Caps caps;
    if (get_caps(0, &caps) || caps.effective || caps.permitted != FULL) return 3;
    // Effective from permitted, as capset allows.
    caps.effective = BIT(CAP_SETUID);
    if (set_caps(&caps) || get_caps(0, &caps) || caps.effective != BIT(CAP_SETUID)) return 4;
    // CAP_SETUID lets a plain user become anyone.
    if (setuid(4321) || !ids_are(4321, 4321, 4321)) return 5;
    return 0;
}

static int child_setuid_drops(const char *unused) {
    (void)unused;
    if (setgroups(0, NULL) || setgid(1000) || !gids_are(1000, 1000, 1000)) return 1;
    if (setuid(1000) || !ids_are(1000, 1000, 1000)) return 2;
    errno = 0;
    if (setuid(0) != -1 || errno != EPERM) return 3;
    if (setgid(0) != -1 || errno != EPERM) return 4;
    if (setgroups(0, NULL) != -1 || errno != EPERM) return 5;
    // setreuid swaps within the ids it has.
    if (setreuid(-1, 1000)) return 6;
    Caps caps;
    if (get_caps(0, &caps) || caps.effective || caps.permitted) return 7;
    if (getuid() != 1000 || geteuid() != 1000 || getgid() != 1000 || getegid() != 1000) return 8;
    return 0;
}

// A change of identity leaves the process not dumpable, its /proc directory's files root's and its
// fd directory (0500) closed to its new uid by mode. Linux's proc_fd_permission still lets a
// process into its own fd directory (bionic's linker reads /proc/self/fd/N for a library's path
// after zygote and surfaceflinger have changed uid), but not into another process's.
static int child_own_fds_after_setuid(const char *unused) {
    (void)unused;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 1;
    char path[64], target[256];
    if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) return 2;
    if (prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 0) return 3;
    struct stat status;
    if (stat("/proc/self/fd", &status) || status.st_uid != 0 || (status.st_mode & 0777) != 0500) return 4;
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    ssize_t length = readlink(path, target, sizeof(target) - 1);
    if (length <= 0) return 5;
    target[length] = 0;
    if (strcmp(target, "/")) return 6;
    DIR *own = opendir("/proc/self/fd");
    if (!own) return 7;
    closedir(own);
    snprintf(path, sizeof(path), "/proc/%d/fd/0", (int)getppid());
    errno = 0;
    if (readlink(path, target, sizeof(target)) != -1 || errno != EACCES) return 8;
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)getppid());
    errno = 0;
    if (opendir(path) || errno != EACCES) return 9;
    return 0;
}

static int child_fsuid(const char *unused) {
    (void)unused;
    // setfsuid returns the old id, and a file-system id of 0 brings the file capabilities back.
    if (setresuid(1000, 1000, 0)) return 1;
    if (setfsuid(0) != 1000) return 2;
    if ((int)setfsuid(-1) != 0) return 3; // the call that only asks
    if (setfsuid(1000) != 0) return 4;
    if (setfsgid(-1) != 0) return 5;
    return 0;
}

static int child_capset(const char *unused) {
    (void)unused;
    Caps caps;
    if (get_caps(0, &caps) || caps.effective != FULL || caps.permitted != FULL || caps.inheritable) return 1;
    // Drop CAP_NET_RAW from effective, then raise it again from permitted.
    caps.effective &= ~BIT(CAP_NET_RAW);
    if (set_caps(&caps) || get_caps(0, &caps) || (caps.effective & BIT(CAP_NET_RAW))) return 2;
    caps.effective |= BIT(CAP_NET_RAW);
    if (set_caps(&caps) || get_caps(0, &caps) || !(caps.effective & BIT(CAP_NET_RAW))) return 3;
    // Drop it from permitted: it cannot come back.
    caps.effective &= ~BIT(CAP_NET_RAW);
    caps.permitted &= ~BIT(CAP_NET_RAW);
    if (set_caps(&caps)) return 4;
    caps.permitted |= BIT(CAP_NET_RAW);
    errno = 0;
    if (set_caps(&caps) != -1 || errno != EPERM) return 5;
    // Effective beyond permitted is refused too.
    get_caps(0, &caps);
    caps.effective |= BIT(CAP_NET_RAW);
    if (set_caps(&caps) != -1 || errno != EPERM) return 6;
    // Another process's sets can be read; an unknown version is answered with version 3.
    Caps parent;
    if (get_caps(getppid(), &parent) || parent.effective != FULL) return 7;
    CapHeader header = {0x12345678, 0};
    if (syscall(SYS_capget, &header, NULL) != 0 || header.version != CAP_V3) return 8;
    return 0;
}

static int child_bounding(const char *unused) {
    (void)unused;
    if (prctl(PR_CAPBSET_READ, CAP_NET_RAW, 0, 0, 0) != 1) return 1;
    if (prctl(PR_CAPBSET_DROP, CAP_NET_RAW, 0, 0, 0)) return 2;
    if (prctl(PR_CAPBSET_READ, CAP_NET_RAW, 0, 0, 0) != 0) return 3;
    errno = 0;
    if (prctl(PR_CAPBSET_READ, 99, 0, 0, 0) != -1 || errno != EINVAL) return 4;
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 0) return 5;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) return 6;
    return 0;
}

static int child_groups(const char *unused) {
    (void)unused;
    gid_t groups[3] = {30, 10, 20}, back[8];
    if (setgroups(3, groups)) return 1;
    int count = getgroups(8, back);
    if (count != 3 || getgroups(0, NULL) != 3) return 2;
    int seen = 0;
    for (int i = 0; i < count; ++i) seen |= back[i] == 10 ? 1 : back[i] == 20 ? 2 : back[i] == 30 ? 4 : 8;
    if (seen != 7) return 3;
    errno = 0;
    if (getgroups(1, back) != -1 || errno != EINVAL) return 4;
    return 0;
}

static char dir[512];

static void path_in(char *out, size_t size, const char *name) { snprintf(out, size, "%s/%s", dir, name); }

// As uid 1000: a file of root's with mode 0600 cannot be read or written, one of mode 0644 read.
static int child_eacces(const char *unused) {
    (void)unused;
    char secret[600], open_file[600], subdir[600], inside[600];
    path_in(secret, sizeof(secret), "secret");
    path_in(open_file, sizeof(open_file), "public");
    path_in(subdir, sizeof(subdir), "closed");
    path_in(inside, sizeof(inside), "closed/file");
    if (setgroups(0, NULL) || setgid(1000) || setuid(1000)) return 1;
    errno = 0;
    if (open(secret, O_RDONLY) != -1 || errno != EACCES) return 2;
    if (open(secret, O_WRONLY) != -1 || errno != EACCES) return 3;
    int fd = open(open_file, O_RDONLY);
    if (fd < 0) return 4;
    close(fd);
    if (open(open_file, O_WRONLY) != -1 || errno != EACCES) return 5;
    if (access(secret, R_OK) != -1 || errno != EACCES) return 6;
    if (access(open_file, R_OK)) return 7;
    // A directory without search permission hides what it holds.
    struct stat status;
    if (stat(inside, &status) != -1 || errno != EACCES) return 8;
    // Nor can it make a file in a directory it may not write.
    char made[600];
    path_in(made, sizeof(made), "closed-dir-file");
    if (chmod(dir, 0755) != -1 || errno != EPERM) return 9; // not its directory
    if (chown(open_file, 1000, 1000) != -1 || errno != EPERM) return 10;
    if (unlink(open_file) != -1 || errno != EACCES) return 11;
    // An entry that is there already: EEXIST before the directory's write permission (mkdir -p
    // of a path through directories it cannot write, as initdb does).
    if (mkdir(subdir, 0755) != -1 || errno != EEXIST) return 12;
    if (mkdir(made, 0755) != -1 || errno != EACCES) return 13;
    return 0;
}

// The sticky bit: uid 1000 makes a file in a world-writable sticky directory; uid 1001 may not
// remove or rename it, uid 1000 may.
static int child_sticky_owner(const char *path) {
    if (setuid(1000)) return 1;
    int fd = open(path, O_CREAT | O_WRONLY | O_EXCL, 0644);
    if (fd < 0) return 2;
    close(fd);
    struct stat status;
    if (stat(path, &status) || status.st_uid != 1000) return 3;
    return 0;
}

static int child_sticky_other(const char *path) {
    if (setuid(1001)) return 1;
    errno = 0;
    if (unlink(path) != -1 || errno != EPERM) return 2;
    char moved[600];
    snprintf(moved, sizeof(moved), "%s-moved", path);
    if (rename(path, moved) != -1 || errno != EPERM) return 3;
    // Its own file it may remove.
    char own[600];
    snprintf(own, sizeof(own), "%s-other", path);
    int fd = open(own, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) return 4;
    close(fd);
    if (unlink(own)) return 5;
    return 0;
}

static int child_sticky_remove(const char *path) {
    if (setuid(1000)) return 1;
    return unlink(path) ? 2 : 0;
}

// kill: uid 1000 may not signal a process of root's, but may its own.
static int child_kill(const char *unused) {
    (void)unused;
    pid_t parent = getppid();
    if (setuid(1000)) return 1;
    errno = 0;
    if (kill(parent, 0) != -1 || errno != EPERM) return 2;
    if (kill(getpid(), 0)) return 3;
    pid_t sibling = fork();
    if (sibling == 0) {
        pause();
        _exit(0);
    }
    if (sibling < 0 || kill(sibling, SIGKILL)) return 4;
    int status;
    if (waitpid(sibling, &status, 0) != sibling || !WIFSIGNALED(status)) return 5;
    return 0;
}

// A new file takes the creator's ids, a set-group-ID directory's group.
static int child_new_owner(const char *unused) {
    (void)unused;
    char setgid_dir[600], made[600], sub[600];
    path_in(setgid_dir, sizeof(setgid_dir), "group-dir");
    path_in(made, sizeof(made), "group-dir/made");
    path_in(sub, sizeof(sub), "group-dir/sub");
    if (setgroups(0, NULL) || setresgid(2000, 2000, 2000) || setresuid(2000, 2000, 2000)) return 1;
    int fd = open(made, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) return 2;
    struct stat status;
    if (fstat(fd, &status) || status.st_uid != 2000 || status.st_gid != 555) return 3;
    close(fd);
    if (mkdir(sub, 0755) || stat(sub, &status) || status.st_gid != 555 || !(status.st_mode & S_ISGID)) return 4;
    return 0;
}

// A change of size, and in /dev/shm (tmpfs) a write, by a caller without CAP_FSETID takes
// S_ISUID, and S_ISGID where group execute is set; with it, both stay (Linux's
// file_remove_privs and ATTR_KILL_SUID). `where` holds the file; `writes` whether writes are
// checked too: on a host's file vmia leaves a write to the host's own rule.
static int mode_is(int fd, mode_t mode) {
    struct stat status;
    return !fstat(fd, &status) && (status.st_mode & 07777) == mode;
}

static int remove_privs_in(const char *where, int writes) {
    char file[600];
    snprintf(file, sizeof(file), "%s/privs", where);
    unlink(file);
    int fd = open(file, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return 1;
    Caps caps;
    if (get_caps(0, &caps)) return 2;
    caps.effective &= ~BIT(CAP_FSETID);
    if (set_caps(&caps)) return 3;
    if (fchmod(fd, 06755) || ftruncate(fd, 10) || !mode_is(fd, 0755)) return 4;
    if (fchmod(fd, 06745) || ftruncate(fd, 5) || !mode_is(fd, 02745)) return 5; // no group execute
    if (fchmod(fd, 04755) || truncate(file, 1) || !mode_is(fd, 0755)) return 6;
    if (writes && (fchmod(fd, 06755) || write(fd, "x", 1) != 1 || !mode_is(fd, 0755))) return 7;
    caps.effective |= BIT(CAP_FSETID);
    if (set_caps(&caps)) return 8;
    if (fchmod(fd, 06755) || ftruncate(fd, 3) || !mode_is(fd, 06755)) return 9;
    if (writes && (write(fd, "y", 1) != 1 || !mode_is(fd, 06755))) return 10;
    close(fd);
    return unlink(file) ? 11 : 0;
}

static int child_remove_privs(const char *where) { return remove_privs_in(where, 0); }
static int child_remove_privs_tmpfs(const char *unused) {
    (void)unused;
    return remove_privs_in("/dev/shm", 1);
}

static int run_root(const char *where) {
    snprintf(dir, sizeof(dir), "%s", where);
    report("root-ids", getuid() == 0 && geteuid() == 0 && getgid() == 0 && getegid() == 0 && ids_are(0, 0, 0),
           "not root");
    Caps caps;
    int got = !get_caps(0, &caps);
    full = caps.permitted;
    uint64_t needed = BIT(CAP_CHOWN) | BIT(CAP_DAC_OVERRIDE) | BIT(CAP_KILL) | BIT(CAP_SETUID) | BIT(CAP_NET_RAW);
    report("root-caps", got && caps.effective == full && (full & needed) == needed && !caps.inheritable,
           "capabilities");
    report("root-auxv", getauxval(AT_UID) == 0 && getauxval(AT_EUID) == 0 && getauxval(AT_SECURE) == 0, "auxv");
    in_child("setresuid", child_setresuid, NULL);
    in_child("keepcaps", child_keepcaps, NULL);
    in_child("setuid-drops", child_setuid_drops, NULL);
    in_child("setfsuid", child_fsuid, NULL);
    in_child("own-fds-after-setuid", child_own_fds_after_setuid, NULL);
    in_child("capset", child_capset, NULL);
    in_child("bounding-set", child_bounding, NULL);
    in_child("setgroups", child_groups, NULL);

    // Files of root's for a plain user to fail on.
    char secret[600], open_file[600], closed[600], inside[600];
    path_in(secret, sizeof(secret), "secret");
    path_in(open_file, sizeof(open_file), "public");
    path_in(closed, sizeof(closed), "closed");
    path_in(inside, sizeof(inside), "closed/file");
    int fd = open(secret, O_CREAT | O_WRONLY, 0600);
    int made = fd >= 0 && write(fd, "secret\n", 7) == 7 && !close(fd);
    fd = open(open_file, O_CREAT | O_WRONLY, 0644);
    made = made && fd >= 0 && !close(fd) && !mkdir(closed, 0700) && (fd = open(inside, O_CREAT | O_WRONLY, 0644)) >= 0 &&
           !close(fd) && !chmod(dir, 0755);
    report("root-files", made, "cannot make the test files");
    // Root reads a file whatever its mode, but executes only one someone may execute.
    fd = open(secret, O_RDONLY);
    report("root-reads", fd >= 0 && !chmod(secret, 0) && (close(fd), (fd = open(secret, O_RDWR)) >= 0), "root refused");
    if (fd >= 0) close(fd);
    report("root-exec-bits", access(secret, X_OK) == -1 && errno == EACCES && !chmod(secret, 0600), "access X_OK");
    in_child("eacces", child_eacces, NULL);
    in_child("remove-privs", child_remove_privs, dir);
    in_child("remove-privs-tmpfs", child_remove_privs_tmpfs, NULL);

    char sticky[600], victim[600];
    path_in(sticky, sizeof(sticky), "sticky");
    path_in(victim, sizeof(victim), "sticky/file");
    report("sticky-dir", !mkdir(sticky, 0777) && !chmod(sticky, 01777), "mkdir");
    in_child("sticky-create", child_sticky_owner, victim);
    in_child("sticky-refused", child_sticky_other, victim);
    in_child("sticky-owner-removes", child_sticky_remove, victim);
    in_child("kill-permission", child_kill, NULL);

    char group_dir[600];
    path_in(group_dir, sizeof(group_dir), "group-dir");
    report("setgid-dir", !mkdir(group_dir, 0777) && !chown(group_dir, 0, 555) && !chmod(group_dir, 02777),
           "mkdir, chown or chmod");
    in_child("new-owner", child_new_owner, NULL);

    // chown by root: any owner; a set-user-ID bit goes.
    struct stat status;
    report("chown-root", !chown(open_file, 1234, 5678) && !stat(open_file, &status) && status.st_uid == 1234 &&
                             status.st_gid == 5678, "chown or stat");
    report("chown-clears-setuid", !chmod(open_file, 04755) && !stat(open_file, &status) && (status.st_mode & 04000) &&
                                      !chown(open_file, 1234, -1) && !stat(open_file, &status) &&
                                      !(status.st_mode & 04000), "set-user-ID bit");
    report("lchown-link", !symlink("public", victim) && !lchown(victim, 1234, 1234), "lchown of a link");
    // fchownat(2) itself: musl's chown takes chown(2), glibc's and coreutils' take this one.
    report("fchownat-root",
           !syscall(SYS_fchownat, AT_FDCWD, open_file, 4321, 8765, 0) && !stat(open_file, &status) &&
               status.st_uid == 4321 && status.st_gid == 8765,
           "fchownat or stat");

    // Set-user-ID, set-group-ID and sticky bits as a file is made and changed. Under vmia they are
    // the guest's, kept in the owner record, never on the host file (run.sh looks for host set-ID
    // bits afterwards); the host may refuse them (systemd's RestrictSUIDSGID=yes).
    char special[600], special_dir[600];
    path_in(special, sizeof(special), "special");
    path_in(special_dir, sizeof(special_dir), "special-dir");
    mode_t mask = umask(0);
    fd = open(special, O_CREAT | O_EXCL | O_WRONLY, 06755);
    report("setid-create", fd >= 0 && !fstat(fd, &status) && (status.st_mode & 07777) == 06755, "open");
    report("setid-fchmod",
           fd >= 0 && !fchmod(fd, 0711) && !fstat(fd, &status) && (status.st_mode & 07777) == 0711 &&
               !fchmod(fd, 04711) && !stat(special, &status) && (status.st_mode & 07777) == 04711,
           "fchmod");
    // fchown drops set-user-ID, and set-group-ID of a group-executable file, root's too.
    report("setid-fchown",
           fd >= 0 && !fchmod(fd, 06755) && !fchown(fd, 1234, 1234) && !fstat(fd, &status) && status.st_uid == 1234 &&
               (status.st_mode & 07777) == 0755,
           "fchown");
    if (fd >= 0) close(fd);
    report("setid-chmod",
           !chmod(special, 02755) && !stat(special, &status) && (status.st_mode & 07777) == 02755 &&
               !chmod(special, 01755) && !stat(special, &status) && (status.st_mode & 07777) == 01755 &&
               !chmod(special, 0755) && !stat(special, &status) && (status.st_mode & 07777) == 0755,
           "chmod");
    // mkdir keeps the sticky bit of its mode, not the set-ID bits (a set-group-ID directory's own
    // come from its parent: new-owner).
    report("setid-mkdir", !mkdir(special_dir, 07755) && !stat(special_dir, &status) &&
                              (status.st_mode & 07777) == 01755, "mkdir");
    umask(mask);
    return finish();
}

// ---- user ------------------------------------------------------------------------------------------

static int run_user(uid_t uid, gid_t gid, const char *where) {
    mkdir(where, 0755); // made here where no shell can (the wine smoke's /tmp)
    report("user-ids", ids_are(uid, uid, uid) && gids_are(gid, gid, gid), "ids");
    Caps caps;
    report("user-caps", !get_caps(0, &caps) && !caps.effective && !caps.permitted, "capabilities");
    report("user-auxv", getauxval(AT_UID) == uid && getauxval(AT_GID) == gid && !getauxval(AT_SECURE), "auxv");
    char file[600];
    snprintf(file, sizeof(file), "%s/user-file", where);
    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    struct stat status;
    report("user-owns-new", fd >= 0 && !fstat(fd, &status) && status.st_uid == uid && status.st_gid == gid, "owner");
    if (fd >= 0) close(fd);
    errno = 0;
    report("user-chown-refused", chown(file, 0, 0) == -1 && errno == EPERM, "chown to root");
    report("user-chmod-own", !chmod(file, 0600), "chmod");
    report("user-setuid-refused", setuid(0) == -1 && errno == EPERM, "setuid(0)");
    report("user-kill-self", !kill(getpid(), 0), "kill");
    return finish();
}

// ---- Across runs ------------------------------------------------------------------------------------

static int run_chown(const char *file, uid_t uid, gid_t gid) {
    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    struct stat status;
    report("chown", fd >= 0 && !chown(file, uid, gid) && !stat(file, &status) && status.st_uid == uid &&
                        status.st_gid == gid, "chown or stat");
    return finish();
}

static int run_owner(const char *file, uid_t uid, gid_t gid, unsigned mode) {
    struct stat status;
    int found = !lstat(file, &status);
    char detail[128];
    snprintf(detail, sizeof(detail), "%u:%u mode %o", found ? (unsigned)status.st_uid : 0,
             found ? (unsigned)status.st_gid : 0, found ? (unsigned)(status.st_mode & 07777) : 0);
    report("owner", found && status.st_uid == uid && status.st_gid == gid && (status.st_mode & 07777) == mode, detail);
    return finish();
}

static int run_chmod(const char *file, unsigned mode) {
    report("chmod", !chmod(file, mode), file);
    return finish();
}

static int run_chown_refused(const char *file) {
    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    errno = 0;
    report("chown-refused", fd >= 0 && chown(file, 1234, 1234) == -1 && errno == EPERM, "chown");
    struct stat status;
    report("chown-same-owner", !chown(file, getuid(), getgid()), "chown to the owner it has");
    // chmod still reaches the bits the host keeps: all of 0777 on Linux, only the write bits (the
    // read-only attribute) on Windows.
    errno = 0;
    report("chmod-still", !chmod(file, 0444) && !stat(file, &status) && !(status.st_mode & 0222) &&
                              !chmod(file, 0640) && !stat(file, &status) && (status.st_mode & 0200),
           "chmod");
    return finish();
}

static int owner_is(const char *file, uid_t uid, gid_t gid) {
    struct stat status;
    return !lstat(file, &status) && status.st_uid == uid && status.st_gid == gid;
}

static void pause_ms(long ms) {
    struct timespec delay = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&delay, NULL);
}

// A child process chowns `file`; the parent, whose cache knows the old owner, must see the new.
static int chown_in_child(const char *file, uid_t uid, gid_t gid) {
    pid_t child = fork();
    if (!child) _exit(chown(file, uid, gid) ? 1 : 0);
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status);
}

static int run_owner_cache(const char *file, uid_t uid, gid_t gid) {
    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    report("owner-cache-made", fd >= 0 && !chown(file, 100, 100), "open or chown");
    // Older than the racy window: the next stats answer from the cache.
    pause_ms(200);
    report("owner-cache-old", owner_is(file, 100, 100) && owner_is(file, 100, 100), "stat");
    report("owner-cache-child", chown_in_child(file, 200, 200) && owner_is(file, 200, 200), "child's chown not seen");
    // A record just written (racy), changed again at once by another process.
    report("owner-cache-racy", owner_is(file, 200, 200) && chown_in_child(file, 300, 300) && owner_is(file, 300, 300),
           "second chown not seen");
    pause_ms(200);
    report("owner-cache-old-again", owner_is(file, 300, 300) && owner_is(file, 300, 300), "stat");
    // A writer outside the instance.
    char ready[4096];
    snprintf(ready, sizeof(ready), "%s.ready", file);
    fd = open(ready, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    int seen = 0;
    for (int tries = 0; tries < 1000 && !seen; ++tries) {
        seen = owner_is(file, uid, gid);
        if (!seen) pause_ms(10);
    }
    report("owner-cache-outside", seen, "the outside writer's owner not seen");
    return finish();
}

// Natively: the owner attribute as core/fd/owner.h encodes it (version 1, the host's permission bits).
static int run_set_owner_attribute(const char *file, uint32_t uid, uint32_t gid) {
    char ready[4096];
    snprintf(ready, sizeof(ready), "%s.ready", file);
    struct stat status;
    for (int tries = 0; tries < 3000 && stat(ready, &status); ++tries) pause_ms(10);
    unsigned char record[16] = {1};
    for (int i = 0; i < 4; ++i) {
        record[4 + i] = (unsigned char)(uid >> (8 * i));
        record[8 + i] = (unsigned char)(gid >> (8 * i));
    }
    report("set-owner-attribute", !setxattr(file, "user.vmia.owner", record, sizeof(record), 0), "setxattr");
    return finish();
}

// ---- Extended attributes ------------------------------------------------------------------------

static int list_has(const char *list, ssize_t size, const char *name) {
    for (ssize_t at = 0; at < size; at += (ssize_t)strlen(list + at) + 1)
        if (!strcmp(list + at, name)) return 1;
    return 0;
}

static int value_is(ssize_t got, const char *value, const char *want, size_t size) {
    return got == (ssize_t)size && !memcmp(value, want, size);
}

// A value of `size` bytes set on `fd` and read back by descriptor and by path, then removed; "taken"
// or "refused" says which the file system did (ext4 takes no value larger than a block).
static void xattr_value(int fd, const char *file, const char *name, size_t size) {
    char *want = malloc(size), *got = malloc(size + 1);
    if (!want || !got) exit(3);
    for (size_t i = 0; i < size; ++i) want[i] = (char)('a' + i % 23);
    char test[64];
    if (fsetxattr(fd, name, want, size, 0)) {
        snprintf(test, sizeof(test), "xattr-%zu-refused", size);
        report(test, errno == ENOSPC || errno == E2BIG, "fsetxattr");
    } else {
        snprintf(test, sizeof(test), "xattr-%zu-taken", size);
        report(test, fgetxattr(fd, name, NULL, 0) == (ssize_t)size &&
                         value_is(fgetxattr(fd, name, got, size + 1), got, want, size) &&
                         value_is(getxattr(file, name, got, size), got, want, size) &&
                         fgetxattr(fd, name, got, size - 1) < 0 && errno == ERANGE,
               "read back");
        report("xattr-value-removed", !fremovexattr(fd, name), "fremovexattr");
    }
    // The same through the path.
    if (setxattr(file, name, want, size, 0)) {
        snprintf(test, sizeof(test), "xattr-path-%zu-refused", size);
        report(test, errno == ENOSPC || errno == E2BIG, "setxattr");
    } else {
        snprintf(test, sizeof(test), "xattr-path-%zu-taken", size);
        report(test, value_is(fgetxattr(fd, name, got, size), got, want, size), "read back");
        report("xattr-path-value-removed", !removexattr(file, name), "removexattr");
    }
    free(want);
    free(got);
}

static int run_xattr(const char *where, int caps) {
    char file[600], link[600], value[256];
    snprintf(file, sizeof(file), "%s/attributes", where);
    snprintf(link, sizeof(link), "%s/attributes.link", where);
    unlink(file);
    unlink(link);
    int fd = open(file, O_CREAT | O_RDWR | O_EXCL, 0644);
    report("xattr-made", fd >= 0 && !symlink("attributes", link), "open");
    if (fd < 0) return finish();
    static char list[65536];
    ssize_t got;

    // On a descriptor.
    report("xattr-fd-set", !fsetxattr(fd, "user.fd", "one", 3, 0), "fsetxattr");
    report("xattr-fd-create-exists", fsetxattr(fd, "user.fd", "two", 3, XATTR_CREATE) < 0 && errno == EEXIST,
           "XATTR_CREATE");
    report("xattr-fd-replace-missing", fsetxattr(fd, "user.none", "x", 1, XATTR_REPLACE) < 0 && errno == ENODATA,
           "XATTR_REPLACE");
    report("xattr-fd-replace", !fsetxattr(fd, "user.fd", "three", 5, XATTR_REPLACE), "XATTR_REPLACE");
    report("xattr-fd-get", value_is(fgetxattr(fd, "user.fd", value, sizeof(value)), value, "three", 5), "fgetxattr");
    report("xattr-fd-size", fgetxattr(fd, "user.fd", NULL, 0) == 5, "fgetxattr size");
    report("xattr-fd-erange", fgetxattr(fd, "user.fd", value, 2) < 0 && errno == ERANGE, "fgetxattr small");
    report("xattr-fd-missing", fgetxattr(fd, "user.none", value, sizeof(value)) < 0 && errno == ENODATA,
           "fgetxattr missing");
    report("xattr-fd-empty", !fsetxattr(fd, "user.empty", "", 0, 0) && fgetxattr(fd, "user.empty", value, 1) == 0,
           "empty value");
    got = flistxattr(fd, list, sizeof(list));
    report("xattr-fd-list", got > 0 && list_has(list, got, "user.fd") && list_has(list, got, "user.empty"), "flistxattr");
    report("xattr-fd-list-size", flistxattr(fd, NULL, 0) == got, "flistxattr size");
    report("xattr-fd-list-erange", flistxattr(fd, list, 1) < 0 && errno == ERANGE, "flistxattr small");
    report("xattr-fd-remove", !fremovexattr(fd, "user.fd") && !fremovexattr(fd, "user.empty") &&
                                  fgetxattr(fd, "user.fd", value, sizeof(value)) < 0 && errno == ENODATA,
           "fremovexattr");
    report("xattr-fd-remove-missing", fremovexattr(fd, "user.fd") < 0 && errno == ENODATA, "fremovexattr missing");
    report("xattr-fd-bad-namespace", fsetxattr(fd, "nonamespace", "x", 1, 0) < 0 && errno == EOPNOTSUPP,
           "no namespace");

    // By path, through the link and on the link itself.
    report("xattr-path-set", !setxattr(file, "user.path", "two", 3, 0), "setxattr");
    report("xattr-path-get", value_is(getxattr(file, "user.path", value, sizeof(value)), value, "two", 3), "getxattr");
    report("xattr-path-fd-sees", value_is(fgetxattr(fd, "user.path", value, sizeof(value)), value, "two", 3),
           "fgetxattr");
    got = listxattr(file, list, sizeof(list));
    report("xattr-path-list", got > 0 && list_has(list, got, "user.path"), "listxattr");
    report("xattr-follow-get", value_is(getxattr(link, "user.path", value, sizeof(value)), value, "two", 3),
           "getxattr through the link");
    report("xattr-follow-set", !setxattr(link, "user.via", "v", 1, 0) &&
                                   value_is(getxattr(file, "user.via", value, sizeof(value)), value, "v", 1),
           "setxattr through the link");
    got = listxattr(link, list, sizeof(list));
    report("xattr-follow-list", got > 0 && list_has(list, got, "user.via"), "listxattr through the link");
    report("xattr-follow-remove", !removexattr(link, "user.via") && getxattr(file, "user.via", value, 1) < 0 &&
                                      errno == ENODATA,
           "removexattr through the link");
    report("xattr-link-get", lgetxattr(link, "user.path", value, sizeof(value)) < 0 && errno == ENODATA,
           "lgetxattr of the link");
    report("xattr-link-set", lsetxattr(link, "user.link", "x", 1, 0) < 0 && errno == EPERM, "lsetxattr of the link");
    got = llistxattr(link, list, sizeof(list));
    report("xattr-link-list", got >= 0 && !list_has(list, got, "user.path"), "llistxattr of the link");
    report("xattr-link-remove", lremovexattr(link, "user.path") < 0 && (errno == ENODATA || errno == EPERM),
           "lremovexattr of the link");
    report("xattr-lpath-file", !lsetxattr(file, "user.l", "l", 1, 0) &&
                                   value_is(lgetxattr(file, "user.l", value, sizeof(value)), value, "l", 1) &&
                                   !lremovexattr(file, "user.l"),
           "l* calls on the file");
    report("xattr-path-remove", !removexattr(file, "user.path"), "removexattr");
    char missing[700];
    snprintf(missing, sizeof(missing), "%s/missing", where);
    report("xattr-path-enoent", getxattr(missing, "user.path", value, sizeof(value)) < 0 && errno == ENOENT,
           "getxattr of no file");

    // Values larger than one message, and a long list.
    xattr_value(fd, file, "user.mid", 3000);
    xattr_value(fd, file, "user.big", 60000);
    char name[64];
    int set = 0;
    for (; set < 200; ++set) {
        snprintf(name, sizeof(name), "user.a-rather-long-attribute-name-%03d", set);
        if (fsetxattr(fd, name, "", 0, 0)) break;
    }
    got = flistxattr(fd, list, sizeof(list));
    int listed = got > 0;
    for (int i = 0; listed && i < set; ++i) {
        snprintf(name, sizeof(name), "user.a-rather-long-attribute-name-%03d", i);
        listed = list_has(list, got, name);
    }
    report(set == 200 ? "xattr-long-list-taken" : "xattr-long-list-refused",
           listed && (set == 200 || errno == ENOSPC || errno == E2BIG), "flistxattr");
    report("xattr-long-list-size", flistxattr(fd, NULL, 0) == got && listxattr(file, NULL, 0) == got &&
                                       listxattr(file, list, sizeof(list)) == got,
           "list sizes");
    for (int i = 0; i < set; ++i) {
        snprintf(name, sizeof(name), "user.a-rather-long-attribute-name-%03d", i);
        if (fremovexattr(fd, name)) report("xattr-long-list-removed", 0, name);
    }

    // A file capability (VFS_CAP_REVISION_2, CAP_NET_RAW effective and permitted), as setcap writes it.
    if (caps) {
        uint32_t cap[5] = {0x02000001, BIT(CAP_NET_RAW), 0, 0, 0};
        uint32_t back[8] = {0};
        report("xattr-cap-fd-set", !fsetxattr(fd, "security.capability", cap, sizeof(cap), 0), "fsetxattr");
        report("xattr-cap-fd-get", value_is(fgetxattr(fd, "security.capability", back, sizeof(back)), (char *)back,
                                            (const char *)cap, sizeof(cap)),
               "fgetxattr");
        got = flistxattr(fd, list, sizeof(list));
        report("xattr-cap-listed", got > 0 && list_has(list, got, "security.capability"), "flistxattr");
        report("xattr-cap-fd-remove", !fremovexattr(fd, "security.capability"), "fremovexattr");
        report("xattr-cap-path-set", !setxattr(file, "security.capability", cap, sizeof(cap), 0), "setxattr");
        report("xattr-cap-path-get", value_is(getxattr(link, "security.capability", back, sizeof(back)),
                                              (char *)back, (const char *)cap, sizeof(cap)),
               "getxattr");
        report("xattr-cap-path-remove", !removexattr(file, "security.capability") &&
                                            fgetxattr(fd, "security.capability", back, sizeof(back)) < 0 &&
                                            errno == ENODATA,
               "removexattr");
        report("xattr-cap-bad", fsetxattr(fd, "security.capability", cap, 3, 0) < 0 && errno == EINVAL,
               "a short capability");
    }
    close(fd);
    return finish();
}

static int run_whoami(void) {
    uid_t r, e, s;
    gid_t g, eg, sg;
    getresuid(&r, &e, &s);
    getresgid(&g, &eg, &sg);
    printf("uid=%u euid=%u suid=%u gid=%u egid=%u secure=%lu\n", (unsigned)r, (unsigned)e, (unsigned)s, (unsigned)g,
           (unsigned)eg, getauxval(AT_SECURE));
    return 0;
}

// Copies this program to `to`.
static int copy_self(const char *to) {
    int in = open("/proc/self/exe", O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    char buffer[65536];
    ssize_t got;
    int ok = in >= 0 && out >= 0;
    while (ok && (got = read(in, buffer, sizeof(buffer))) > 0) ok = write(out, buffer, (size_t)got) == got;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return ok ? 0 : -1;
}

static int run_setuid_exec(const char *where, int secure) {
    char program[600];
    snprintf(program, sizeof(program), "%s/setuid-prog", where);
    report("setuid-made", !copy_self(program) && !chown(program, 1234, 1234) && !chmod(program, 04755), "copy");
    int pipe_fds[2];
    if (pipe(pipe_fds)) return 1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipe_fds[1], 1);
        if (setgroups(0, NULL) || setgid(2000) || setuid(2000)) _exit(9);
        execl(program, program, "whoami", (char *)NULL);
        _exit(8);
    }
    close(pipe_fds[1]);
    char line[200] = "";
    ssize_t got = read(pipe_fds[0], line, sizeof(line) - 1);
    if (got > 0) line[got] = 0;
    int status = 0;
    waitpid(pid, &status, 0);
    char expected[200];
    snprintf(expected, sizeof(expected), "uid=2000 euid=%d suid=%d gid=2000 egid=2000 secure=%d\n",
             secure ? 1234 : 2000, secure ? 1234 : 2000, secure);
    report(secure ? "setuid-exec-on" : "setuid-exec-off", WIFEXITED(status) && !WEXITSTATUS(status) &&
           !strcmp(line, expected), line);
    // no_new_privs keeps the bits from counting.
    if (secure) {
        fflush(stdout);
        if (pipe(pipe_fds)) return 1;
        pid = fork();
        if (pid == 0) {
            dup2(pipe_fds[1], 1);
            if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || setgroups(0, NULL) || setgid(2000) || setuid(2000)) _exit(9);
            execl(program, program, "whoami", (char *)NULL);
            _exit(8);
        }
        close(pipe_fds[1]);
        got = read(pipe_fds[0], line, sizeof(line) - 1);
        line[got > 0 ? got : 0] = 0;
        waitpid(pid, &status, 0);
        report("setuid-exec-no-new-privs",
               !strcmp(line, "uid=2000 euid=2000 suid=2000 gid=2000 egid=2000 secure=0\n"), line);
    }
    return finish();
}

// ---- File capabilities ------------------------------------------------------------------------------

static unsigned long long status_hex(const char *key) {
    FILE *status = fopen("/proc/self/status", "r");
    char line[256];
    unsigned long long value = ~0ull;
    size_t length = strlen(key);
    while (status && fgets(line, sizeof(line), status))
        if (!strncmp(line, key, length) && line[length] == ':') value = strtoull(line + length + 1, NULL, 16);
    if (status) fclose(status);
    return value;
}

static int run_capstatus(void) {
    printf("prm=%llx eff=%llx secure=%lu\n", status_hex("CapPrm"), status_hex("CapEff"), getauxval(AT_SECURE));
    return 0;
}

enum { EXEC_AS_USER = 2000, NO_NEW_PRIVS = 1, DROP_SYS_NICE = 2 };

// Runs `program capstatus` as uid and gid 2000, without supplementary groups (`how`: NO_NEW_PRIVS,
// and DROP_SYS_NICE from the bounding set first). Its line in `line`; returns its exit status, or
// 100 + errno when execve failed.
static int exec_capstatus(const char *program, int how, char *line, size_t size) {
    int pipe_fds[2];
    line[0] = 0;
    if (pipe(pipe_fds)) return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipe_fds[1], 1);
        if ((how & DROP_SYS_NICE) && prctl(PR_CAPBSET_DROP, CAP_SYS_NICE, 0, 0, 0)) _exit(98);
        if (setgroups(0, NULL) || setgid(EXEC_AS_USER) || setuid(EXEC_AS_USER)) _exit(99);
        if ((how & NO_NEW_PRIVS) && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) _exit(97);
        execl(program, program, "capstatus", (char *)NULL);
        _exit(100 + errno);
    }
    close(pipe_fds[1]);
    ssize_t got = read(pipe_fds[0], line, size - 1);
    line[got > 0 ? got : 0] = 0;
    close(pipe_fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 200;
}

// Runs `child` as uid and gid 2000 (in_child's report).
static int as_user(void) { return setgroups(0, NULL) || setgid(EXEC_AS_USER) || setuid(EXEC_AS_USER) ? -1 : 0; }

static const char *fcaps_file;

static int child_fcaps_unprivileged(const char *value) {
    if (as_user()) return 9;
    unsigned char back[32];
    // Reading needs no privilege; writing needs CAP_SETFCAP, the file's owner or not.
    if (getxattr(fcaps_file, "security.capability", back, sizeof(back)) != 20) return 1;
    if (setxattr(fcaps_file, "security.capability", value, 20, 0) != -1 || errno != EPERM) return 2;
    if (removexattr(fcaps_file, "security.capability") != -1 || errno != EPERM) return 3;
    return 0;
}

static int child_fcaps_no_setfcap(const char *value) {
    Caps caps;
    if (get_caps(0, &caps)) return 9;
    caps.effective &= ~BIT(CAP_SETFCAP);
    if (set_caps(&caps)) return 8;
    if (setxattr(fcaps_file, "security.capability", value, 20, 0) != -1 || errno != EPERM) return 1;
    return 0;
}

static int child_fcaps_write(const char *unused) {
    (void)unused;
    if (as_user()) return 9;
    int fd = open(fcaps_file, O_WRONLY | O_APPEND);
    return fd >= 0 && write(fd, "", 1) == 1 && !close(fd) ? 0 : 1;
}

static int has_caps(const char *file) {
    unsigned char back[32];
    errno = 0;
    return getxattr(file, "security.capability", back, sizeof(back)) > 0 ? 1 : errno == ENODATA ? 0 : -1;
}

static int run_fcaps(const char *where, int honored, const char *mount_kind) {
    int mounted = strcmp(mount_kind, "none") != 0;
    if (mounted && mount("fcaps", where, "tmpfs", !strcmp(mount_kind, "tmpfs-nosuid") ? MS_NOSUID : 0, "mode=755")) {
        report("fcaps-mount", 0, mount_kind);
        return finish();
    }
    char program[600], data[600], line[200], want[200];
    snprintf(program, sizeof(program), "%s/fcaps-prog", where);
    snprintf(data, sizeof(data), "%s/fcaps-data", where);
    unlink(program);
    unlink(data);
    fcaps_file = program;
    const uint64_t granted = BIT(CAP_SYS_NICE) | BIT(CAP_NET_RAW);
    // Revision 2, effective; revision 2 without the effective bit; revision 3 with rootids 0 and 1000.
    uint32_t v2[5] = {0x02000001, (uint32_t)granted, 0, 0, 0}, v2_quiet[5] = {0x02000000, (uint32_t)granted, 0, 0, 0};
    uint32_t v3_root[6] = {0x03000001, (uint32_t)granted, 0, 0, 0, 0}, v3_other[6] = {0x03000001, (uint32_t)granted, 0, 0, 0, 1000};
    uint32_t v1[3] = {0x01000001, (uint32_t)granted, 0}, v4[5] = {0x04000001, (uint32_t)granted, 0, 0, 0};
    unsigned char back[64];
    int fd = open(data, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    report("fcaps-made", !copy_self(program) && fd >= 0 && write(fd, "data", 4) == 4 && !close(fd), "copy");

    // setxattr: what it takes, and what it gives back.
    report("fcaps-set", !setxattr(program, "security.capability", v2, sizeof(v2), 0), "setxattr");
    report("fcaps-get", getxattr(program, "security.capability", back, sizeof(back)) == 20 && !memcmp(back, v2, 20),
           "getxattr");
    report("fcaps-get-size", getxattr(program, "security.capability", NULL, 0) == 20, "getxattr size");
    report("fcaps-get-erange", getxattr(program, "security.capability", back, 19) < 0 && errno == ERANGE, "getxattr small");
    static char list[4096];
    ssize_t listed = listxattr(program, list, sizeof(list));
    report("fcaps-listed", listed > 0 && list_has(list, listed, "security.capability"), "listxattr");
    report("fcaps-bad-short", setxattr(program, "security.capability", v2, 3, 0) < 0 && errno == EINVAL, "3 bytes");
    report("fcaps-bad-v1", setxattr(program, "security.capability", v1, sizeof(v1), 0) < 0 && errno == EINVAL, "revision 1");
    uint32_t v2_long[6] = {v2[0], v2[1], 0, 0, 0, 0};
    report("fcaps-bad-size", setxattr(program, "security.capability", v2_long, sizeof(v2_long), 0) < 0 && errno == EINVAL,
           "revision 2 of 24 bytes");
    report("fcaps-bad-revision", setxattr(program, "security.capability", v4, sizeof(v4), 0) < 0 && errno == EINVAL,
           "revision 4");
    // Revision 3 with the initial namespace's root reads back as revision 2; another rootid as itself.
    report("fcaps-v3-root", !setxattr(program, "security.capability", v3_root, sizeof(v3_root), 0) &&
                                getxattr(program, "security.capability", back, sizeof(back)) == 20 && !memcmp(back, v2, 20),
           "revision 3, rootid 0");
    report("fcaps-v3-other", !setxattr(program, "security.capability", v3_other, sizeof(v3_other), 0) &&
                                 getxattr(program, "security.capability", back, sizeof(back)) == 24 &&
                                 !memcmp(back, v3_other, 24),
           "revision 3, rootid 1000");
    // Capabilities whose root is not this namespace's root count for no one.
    int status = exec_capstatus(program, 0, line, sizeof(line));
    report("fcaps-exec-other-root", !status && !strcmp(line, "prm=0 eff=0 secure=0\n"), line);

    // A user's execve of the file: its capabilities where they count.
    report("fcaps-set-again", !setxattr(program, "security.capability", v2, sizeof(v2), 0), "setxattr");
    status = exec_capstatus(program, 0, line, sizeof(line));
    if (honored) snprintf(want, sizeof(want), "prm=%llx eff=%llx secure=1\n", (unsigned long long)granted,
                          (unsigned long long)granted);
    else snprintf(want, sizeof(want), "prm=0 eff=0 secure=0\n");
    report(honored ? "fcaps-exec-honored" : "fcaps-exec-ignored", !status && !strcmp(line, want), line);
    // Without the effective bit: permitted, not effective, and secure all the same.
    report("fcaps-set-quiet", !setxattr(program, "security.capability", v2_quiet, sizeof(v2_quiet), 0), "setxattr");
    status = exec_capstatus(program, 0, line, sizeof(line));
    if (honored) snprintf(want, sizeof(want), "prm=%llx eff=0 secure=1\n", (unsigned long long)granted);
    report("fcaps-exec-not-effective", !status && !strcmp(line, want), line);
    // no_new_privs: nothing gained, but the effective bit still makes it a secure exec.
    report("fcaps-set-nnp", !setxattr(program, "security.capability", v2, sizeof(v2), 0), "setxattr");
    status = exec_capstatus(program, NO_NEW_PRIVS, line, sizeof(line));
    report("fcaps-exec-no-new-privs", !status && !strcmp(line, honored ? "prm=0 eff=0 secure=1\n" : want), line);
    // A capability the bounding set withholds from a program relying on its effective bit: no execve.
    status = exec_capstatus(program, DROP_SYS_NICE, line, sizeof(line));
    snprintf(want, sizeof(want), "status %d: %s", status, line);
    report("fcaps-exec-bounding", honored ? status == 100 + EPERM : !status && !strcmp(line, "prm=0 eff=0 secure=0\n"),
           want);

    // Who may set them: CAP_SETFCAP, not the file's owner.
    if (chown(program, EXEC_AS_USER, EXEC_AS_USER)) report("fcaps-chown", 0, "chown");
    report("fcaps-chown-removes", has_caps(program) == 0, "still there after chown");
    report("fcaps-set-owned", !setxattr(program, "security.capability", v2, sizeof(v2), 0), "setxattr");
    in_child("fcaps-unprivileged", child_fcaps_unprivileged, (const char *)v2);
    in_child("fcaps-no-setfcap", child_fcaps_no_setfcap, (const char *)v2);

    // A write removes them, a read does not; so do a truncation and an O_TRUNC open.
    fd = open(program, O_RDONLY);
    report("fcaps-read-keeps", fd >= 0 && read(fd, back, 16) == 16 && !close(fd) && has_caps(program) == 1, "read");
    in_child("fcaps-write", child_fcaps_write, NULL);
    report("fcaps-write-removes", has_caps(program) == 0, "still there after the owner's write");
    report("fcaps-set-root-write", !setxattr(program, "security.capability", v2, sizeof(v2), 0), "setxattr");
    fd = open(program, O_WRONLY | O_APPEND);
    report("fcaps-root-write-removes", fd >= 0 && write(fd, "", 1) == 1 && !close(fd) && has_caps(program) == 0,
           "still there after root's write");
    report("fcaps-set-data", !setxattr(data, "security.capability", v2, sizeof(v2), 0), "setxattr");
    fd = open(data, O_WRONLY);
    report("fcaps-ftruncate-removes", fd >= 0 && !ftruncate(fd, 2) && !close(fd) && has_caps(data) == 0, "ftruncate");
    report("fcaps-set-data-again", !setxattr(data, "security.capability", v2, sizeof(v2), 0), "setxattr");
    fd = open(data, O_WRONLY | O_TRUNC);
    report("fcaps-o-trunc-removes", fd >= 0 && !close(fd) && has_caps(data) == 0, "O_TRUNC");
    report("fcaps-remove", !setxattr(data, "security.capability", v2, sizeof(v2), 0) &&
                               !removexattr(data, "security.capability") && has_caps(data) == 0 &&
                               removexattr(data, "security.capability") < 0 && errno == ENODATA,
           "removexattr");

    // should_remove_suid: a write by a user without CAP_FSETID takes the set-user-ID bit; root's does not.
    struct stat st;
    report("fcaps-setuid-made", !chown(program, EXEC_AS_USER, EXEC_AS_USER) && !chmod(program, 04755), "chmod");
    fd = open(program, O_WRONLY | O_APPEND);
    report("fcaps-setuid-root-write-keeps", fd >= 0 && write(fd, "", 1) == 1 && !close(fd) && !stat(program, &st) &&
                                                (st.st_mode & 07777) == 04755,
           "root's write");
    in_child("fcaps-setuid-write", child_fcaps_write, NULL);
    report("fcaps-setuid-write-removes", !stat(program, &st) && (st.st_mode & 07777) == 0755, "the user's write");

    unlink(program);
    // In a host directory, a file that keeps its capabilities, for the host's side of the check (run.sh).
    if (mounted) unlink(data);
    else report("fcaps-kept", !setxattr(data, "security.capability", v2, sizeof(v2), 0), "setxattr");
    if (mounted && umount(where)) report("fcaps-umount", 0, where);
    return finish();
}

// ---- File capabilities -----------------------------------------------------------------------

enum { FCAP_V2 = 0x02000000, FCAP_V3 = 0x03000000, FCAP_EFFECTIVE = 1, NET_BIND = 10 };

static void put32(unsigned char *at, uint32_t value) {
    for (int i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

// A security.capability value: revision 2 (20 bytes) or 3 (24, with ROOTID).
static size_t fcap_value(unsigned char out[24], uint32_t revision, int effective, uint64_t permitted, uint32_t rootid) {
    memset(out, 0, 24);
    put32(out, revision | (effective ? FCAP_EFFECTIVE : 0));
    put32(out + 4, (uint32_t)permitted);
    put32(out + 12, (uint32_t)(permitted >> 32));
    if (revision == FCAP_V2) return 20;
    put32(out + 20, rootid);
    return 24;
}

static int run_capsof(void) {
    Caps caps;
    if (get_caps(0, &caps)) return 1;
    printf("prm=%llx eff=%llx secure=%lu\n", (unsigned long long)caps.permitted, (unsigned long long)caps.effective,
           getauxval(AT_SECURE));
    return 0;
}

// What `program` run by uid 2000 (no_new_privs with NNP) prints as capsof.
static void exec_capsof(const char *program, int nnp, char *line, size_t size) {
    int pipe_fds[2];
    line[0] = 0;
    if (pipe(pipe_fds)) return;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipe_fds[1], 1);
        if ((nnp && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) || setgroups(0, NULL) || setgid(2000) || setuid(2000))
            _exit(9);
        execl(program, program, "capsof", (char *)NULL);
        _exit(8);
    }
    close(pipe_fds[1]);
    ssize_t got = read(pipe_fds[0], line, size - 1);
    line[got > 0 ? got : 0] = 0;
    close(pipe_fds[0]);
    int status;
    waitpid(pid, &status, 0);
}

static int has_fcaps(const char *path) {
    unsigned char back[32];
    return getxattr(path, "security.capability", back, sizeof(back)) > 0;
}

// The checks on one directory; TMPFS says whether a write drops the capabilities (Linux's
// file_remove_privs, which vmia does on tmpfs and not on a host's file).
static void filecaps_in(const char *dir, const char *tag, int tmpfs, int nosuid) {
    char program[600], name[100], line[200];
    unsigned char value[24], back[32];
    snprintf(program, sizeof(program), "%s/prog", dir);
#define NAME(what) (snprintf(name, sizeof(name), "filecaps-%s-%s", tag, what), name)
    report(NAME("made"), !copy_self(program), "copy");
    // The revisions setxattr takes.
    errno = 0;
    report(NAME("short"), setxattr(program, "security.capability", value, 3, 0) < 0 && errno == EINVAL, "3 bytes");
    memset(value, 0, sizeof(value));
    put32(value, 0x01000000);
    errno = 0;
    report(NAME("v1"), setxattr(program, "security.capability", value, 12, 0) < 0 && errno == EINVAL, "revision 1");
    size_t size = fcap_value(value, FCAP_V2, 0, BIT(NET_BIND), 0);
    errno = 0;
    report(NAME("v2-wrong-size"), setxattr(program, "security.capability", value, 24, 0) < 0 && errno == EINVAL,
           "revision 2 in 24 bytes");
    // Revision 3 with root 0, set from the initial namespace, reads back as revision 2.
    size = fcap_value(value, FCAP_V3, 1, BIT(NET_BIND), 0);
    report(NAME("v3-set"), !setxattr(program, "security.capability", value, size, 0), "setxattr");
    ssize_t got = getxattr(program, "security.capability", back, sizeof(back));
    size = fcap_value(value, FCAP_V2, 1, BIT(NET_BIND), 0);
    report(NAME("v3-reads-v2"), got == (ssize_t)size && !memcmp(back, value, size), "getxattr");
    errno = 0;
    report(NAME("get-small"), getxattr(program, "security.capability", back, 4) < 0 && errno == ERANGE, "ERANGE");
    char list[4096];
    got = listxattr(program, list, sizeof(list));
    int listed = 0;
    for (ssize_t at = 0; at < got; at += (ssize_t)strlen(list + at) + 1)
        listed |= !strcmp(list + at, "security.capability");
    report(NAME("listed"), listed, "listxattr");
    // An exec by a plain user gains the permitted set, effective by the file's bit.
    exec_capsof(program, 0, line, sizeof(line));
    report(NAME("exec-effective"),
           !strcmp(line, nosuid ? "prm=0 eff=0 secure=0\n" : "prm=400 eff=400 secure=1\n"), line);
    // no_new_privs: nothing gained, yet the file's effective bit still makes it secure (Linux's
    // secureexec looks at the bit, not at what was granted).
    exec_capsof(program, 1, line, sizeof(line));
    report(NAME("exec-no-new-privs"), !strcmp(line, nosuid ? "prm=0 eff=0 secure=0\n" : "prm=0 eff=0 secure=1\n"), line);
    size = fcap_value(value, FCAP_V2, 0, BIT(NET_BIND), 0);
    report(NAME("replace"), !setxattr(program, "security.capability", value, size, XATTR_REPLACE), "XATTR_REPLACE");
    exec_capsof(program, 0, line, sizeof(line));
    report(NAME("exec-permitted"), !strcmp(line, nosuid ? "prm=0 eff=0 secure=0\n" : "prm=400 eff=0 secure=1\n"),
           line);
    // Without CAP_SETFCAP: EPERM, even on the caller's own file.
    report(NAME("chown-user"), !chown(program, 2000, 2000) && !has_fcaps(program), "chown drops them");
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        Caps caps;
        if (get_caps(0, &caps)) _exit(9);
        caps.effective &= ~BIT(31); // CAP_SETFCAP
        if (set_caps(&caps)) _exit(8);
        errno = 0;
        _exit(setxattr(program, "security.capability", value, size, 0) < 0 && errno == EPERM ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    report(NAME("no-setfcap"), WIFEXITED(status) && !WEXITSTATUS(status), "EPERM without CAP_SETFCAP");
    // chown, even to the same owner, and truncate drop them; a write on tmpfs.
    report(NAME("set-again"), !setxattr(program, "security.capability", value, size, 0), "setxattr");
    report(NAME("chown-same"), !chown(program, 2000, 2000) && !has_fcaps(program), "chown to the same owner");
    report(NAME("set-truncate"), !setxattr(program, "security.capability", value, size, 0) && !truncate(program, 100000) &&
                                     !has_fcaps(program),
           "truncate");
    if (tmpfs) {
        int fd = open(program, O_WRONLY);
        report(NAME("set-write"), fd >= 0 && !setxattr(program, "security.capability", value, size, 0) &&
                                      pwrite(fd, "x", 1, 0) == 1 && !has_fcaps(program),
               "write");
        if (fd >= 0) close(fd);
    }
    report(NAME("remove"), !setxattr(program, "security.capability", value, size, 0) &&
                               !removexattr(program, "security.capability") && !has_fcaps(program),
           "removexattr");
    errno = 0;
    report(NAME("remove-none"), removexattr(program, "security.capability") < 0 && errno == ENODATA, "ENODATA");
#undef NAME
}

static int run_filecaps(const char *where) {
    char host[512], tmp[512], nosuid[512];
    snprintf(host, sizeof(host), "%s/host", where);
    snprintf(tmp, sizeof(tmp), "%s/tmpfs", where);
    snprintf(nosuid, sizeof(nosuid), "%s/nosuid", where);
    report("filecaps-dirs", !mkdir(host, 0755) && !mkdir(tmp, 0755) && !mkdir(nosuid, 0755), "mkdir");
    report("filecaps-mount", !mount("tmpfs", tmp, "tmpfs", 0, "mode=755") &&
                                 !mount("tmpfs", nosuid, "tmpfs", MS_NOSUID, "mode=755"),
           "mount");
    filecaps_in(host, "host", 0, 0);
    filecaps_in(tmp, "tmpfs", 1, 0);
    filecaps_in(nosuid, "nosuid", 1, 1);
    report("filecaps-umount", !umount(tmp) && !umount(nosuid), "umount");
    return finish();
}

static int run_unreadable(const char *file) {
    if (getuid() == 0 && (setgroups(0, NULL) || setgid(1000) || setuid(1000))) return 1;
    errno = 0;
    report("unreadable", open(file, O_RDONLY) == -1 && errno == EACCES, file);
    return finish();
}

// ---- Device nodes ----------------------------------------------------------------------------

static int child_no_mknod(const char *dir) {
    Caps caps;
    if (get_caps(0, &caps)) return 1;
    caps.effective &= ~BIT(27); // CAP_MKNOD
    if (set_caps(&caps)) return 2;
    char path[512];
    snprintf(path, sizeof(path), "%s/denied", dir);
    if (mknod(path, S_IFCHR | 0666, makedev(1, 3)) != -1 || errno != EPERM) return 3;
    if (mknod(path, S_IFBLK | 0666, makedev(7, 0)) != -1 || errno != EPERM) return 4;
    // overlayfs's whiteout needs no capability.
    if (mknod(path, S_IFCHR | 0600, makedev(0, 0))) return 5;
    return unlink(path) ? 6 : 0;
}

static int run_devnode(const char *dir) {
    full = ~UINT64_C(0);
    umask(0);
    report("devnode-mount", !mount("none", dir, "tmpfs", 0, NULL), "mount tmpfs");
    char null_path[512], zero_path[512], none_path[512], block_path[512];
    snprintf(null_path, sizeof(null_path), "%s/null", dir);
    snprintf(zero_path, sizeof(zero_path), "%s/zero", dir);
    snprintf(none_path, sizeof(none_path), "%s/none", dir);
    snprintf(block_path, sizeof(block_path), "%s/block", dir);
    report("devnode-mknod-null", !mknod(null_path, S_IFCHR | 0666, makedev(1, 3)), "mknod 1:3");
    report("devnode-mknod-zero", !mknod(zero_path, S_IFCHR | 0640, makedev(1, 5)), "mknod 1:5");
    // Major 240 is for local, experimental use: nothing registers it.
    report("devnode-mknod-none", !mknod(none_path, S_IFCHR | 0666, makedev(240, 1234)), "mknod 240:1234");
    report("devnode-mknod-block", !mknod(block_path, S_IFBLK | 0600, makedev(240, 5)), "mknod b 240:5");
    struct stat st;
    report("devnode-stat", !stat(null_path, &st) && S_ISCHR(st.st_mode) && (st.st_mode & 07777) == 0666 &&
                               major(st.st_rdev) == 1 && minor(st.st_rdev) == 3, "stat 1:3");
    report("devnode-stat-large", !stat(none_path, &st) && major(st.st_rdev) == 240 && minor(st.st_rdev) == 1234,
           "stat 240:1234");
    report("devnode-stat-block", !stat(block_path, &st) && S_ISBLK(st.st_mode) && major(st.st_rdev) == 240 &&
                                     minor(st.st_rdev) == 5, "stat b 240:5");
    int fd = open(null_path, O_RDWR);
    char buffer[8] = "abcdefg";
    report("devnode-null", fd >= 0 && write(fd, buffer, 7) == 7 && read(fd, buffer, 7) == 0, "null's driver");
    if (fd >= 0) close(fd);
    fd = open(zero_path, O_RDONLY);
    report("devnode-zero", fd >= 0 && read(fd, buffer, 7) == 7 && !buffer[0] && !buffer[6], "zero's driver");
    if (fd >= 0) close(fd);
    report("devnode-unregistered", open(none_path, O_RDONLY) == -1 && errno == ENXIO, "240:1234 is ENXIO");
    report("devnode-unregistered-block", open(block_path, O_RDONLY) == -1 && errno == ENXIO, "b 240:5 is ENXIO");
    fd = open(none_path, O_PATH);
    report("devnode-path", fd >= 0, "O_PATH opens no driver");
    if (fd >= 0) close(fd);
    in_child("devnode-cap-mknod", child_no_mknod, dir);
    report("devnode-nodev", !mount(NULL, dir, NULL, MS_REMOUNT | MS_NODEV, NULL) &&
                                open(null_path, O_RDONLY) == -1 && errno == EACCES, "nodev: EACCES");
    report("devnode-nodev-stat", !stat(null_path, &st) && major(st.st_rdev) == 1, "stat on nodev");
    report("devnode-umount", !umount(dir), "umount");
    return finish();
}

// ---- POSIX ACLs -------------------------------------------------------------------------------

// An ACL's value as Linux encodes it (posix_acl_xattr_header): version 2, then tag, perm, id.
typedef struct {
    uint16_t tag, perm;
    uint32_t id;
} AclEntry;
enum { ACL_USER_OBJ = 1, ACL_USER = 2, ACL_GROUP_OBJ = 4, ACL_GROUP = 8, ACL_MASK = 0x10, ACL_OTHER = 0x20 };
#define ACL_NOBODY 0xffffffffu

static size_t acl_value(unsigned char *out, const AclEntry *entries, size_t count) {
    uint32_t version = 2;
    memcpy(out, &version, 4);
    memcpy(out + 4, entries, count * sizeof(*entries));
    return 4 + count * sizeof(*entries);
}

// uid 1000, which the access ACL names: it may read but not write; uid 1001 may not read.
static int child_acl_named(const char *file) {
    if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) return 1;
    int fd = open(file, O_RDONLY);
    if (fd < 0) return 2;
    close(fd);
    if (open(file, O_WRONLY) != -1 || errno != EACCES) return 3;
    if (access(file, R_OK) || access(file, W_OK) != -1) return 4;
    // Only the owner, or CAP_FOWNER, sets an ACL.
    unsigned char value[64];
    AclEntry minimal[] = {{ACL_USER_OBJ, 7, ACL_NOBODY}, {ACL_GROUP_OBJ, 0, ACL_NOBODY}, {ACL_OTHER, 0, ACL_NOBODY}};
    size_t size = acl_value(value, minimal, 3);
    if (setxattr(file, "system.posix_acl_access", value, size, 0) != -1 || errno != EPERM) return 5;
    return 0;
}

static int child_acl_other(const char *file) {
    if (setgroups(0, NULL) || setresgid(1001, 1001, 1001) || setresuid(1001, 1001, 1001)) return 1;
    return open(file, O_RDONLY) == -1 && errno == EACCES ? 0 : 2;
}

static int run_acl(const char *where) {
    full = ~UINT64_C(0);
    umask(022);
    report("acl-mount", !mount("none", where, "tmpfs", 0, "mode=0755"), "mount tmpfs");
    char file[600], sub[600], inner[700], innerdir[700];
    snprintf(file, sizeof(file), "%s/file", where);
    snprintf(sub, sizeof(sub), "%s/sub", where);
    snprintf(inner, sizeof(inner), "%s/sub/inner", where);
    snprintf(innerdir, sizeof(innerdir), "%s/sub/innerdir", where);
    int fd = open(file, O_CREAT | O_WRONLY, 0600);
    report("acl-create", fd >= 0, "create a file of mode 0600");
    if (fd >= 0) close(fd);

    // An access ACL that names uid 1000: the group class shows the mask.
    unsigned char value[128], back[128];
    AclEntry named[] = {{ACL_USER_OBJ, 6, ACL_NOBODY}, {ACL_USER, 4, 1000}, {ACL_GROUP_OBJ, 0, ACL_NOBODY},
                        {ACL_MASK, 4, ACL_NOBODY}, {ACL_OTHER, 0, ACL_NOBODY}};
    size_t size = acl_value(value, named, 5);
    report("acl-set", !setxattr(file, "system.posix_acl_access", value, size, 0), "set an access ACL");
    ssize_t got = getxattr(file, "system.posix_acl_access", back, sizeof(back));
    report("acl-get", got == (ssize_t)size && !memcmp(back, value, size), "the same value back");
    struct stat st;
    report("acl-mode", !stat(file, &st) && (st.st_mode & 0777) == 0640, "the mask is the group bits");
    char list[256];
    ssize_t listed = listxattr(file, list, sizeof(list));
    report("acl-list", list_has(list, listed, "system.posix_acl_access"), "listed");
    in_child("acl-named-user", child_acl_named, file);
    in_child("acl-other", child_acl_other, file);

    // chmod changes the owner's, the mask's and others' entries.
    report("acl-chmod", !chmod(file, 0604), "chmod 0604");
    got = getxattr(file, "system.posix_acl_access", back, sizeof(back));
    AclEntry *entries = (AclEntry *)(back + 4);
    report("acl-chmod-entries", got == (ssize_t)size && entries[0].perm == 6 && entries[1].perm == 4 &&
                                    entries[3].perm == 0 && entries[4].perm == 4, "USER_OBJ, MASK and OTHER");

    // A minimal ACL is the mode, and not kept.
    AclEntry minimal[] = {{ACL_USER_OBJ, 7, ACL_NOBODY}, {ACL_GROUP_OBJ, 5, ACL_NOBODY}, {ACL_OTHER, 1, ACL_NOBODY}};
    size = acl_value(value, minimal, 3);
    report("acl-minimal", !setxattr(file, "system.posix_acl_access", value, size, 0) && !stat(file, &st) &&
                              (st.st_mode & 0777) == 0751 &&
                              getxattr(file, "system.posix_acl_access", back, sizeof(back)) == -1 && errno == ENODATA,
           "folds to 0751");
    report("acl-remove-none", !removexattr(file, "system.posix_acl_access"), "removing none succeeds");

    // Values Linux refuses.
    uint32_t version = 1;
    memcpy(value, &version, 4);
    report("acl-version", setxattr(file, "system.posix_acl_access", value, 4 + 3 * sizeof(AclEntry), 0) == -1 &&
                              errno == EOPNOTSUPP, "version 1: EOPNOTSUPP");
    AclEntry no_mask[] = {{ACL_USER_OBJ, 7, ACL_NOBODY}, {ACL_USER, 4, 1000}, {ACL_GROUP_OBJ, 0, ACL_NOBODY},
                          {ACL_OTHER, 0, ACL_NOBODY}};
    size = acl_value(value, no_mask, 4);
    report("acl-no-mask", setxattr(file, "system.posix_acl_access", value, size, 0) == -1 && errno == EINVAL,
           "a named user without a mask: EINVAL");
    report("acl-default-file", setxattr(file, "system.posix_acl_default", value, size, 0) == -1 && errno == EACCES,
           "a default ACL on a file: EACCES");

    // A default ACL decides what a new file and directory get, umask aside.
    report("acl-mkdir", !mkdir(sub, 0755), "mkdir");
    AclEntry inherit[] = {{ACL_USER_OBJ, 7, ACL_NOBODY}, {ACL_USER, 7, 1000}, {ACL_GROUP_OBJ, 5, ACL_NOBODY},
                          {ACL_MASK, 7, ACL_NOBODY}, {ACL_OTHER, 7, ACL_NOBODY}};
    size = acl_value(value, inherit, 5);
    report("acl-default", !setxattr(sub, "system.posix_acl_default", value, size, 0), "set a default ACL");
    fd = open(inner, O_CREAT | O_WRONLY, 0666);
    report("acl-inherit-file", fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0666, "0666 despite umask 022");
    if (fd >= 0) close(fd);
    got = getxattr(inner, "system.posix_acl_access", back, sizeof(back));
    entries = (AclEntry *)(back + 4);
    report("acl-inherit-access", got == (ssize_t)size && entries[1].id == 1000 && entries[3].perm == 6,
           "the file's access ACL, masked by its mode");
    report("acl-inherit-no-default", getxattr(inner, "system.posix_acl_default", back, sizeof(back)) == -1 &&
                                         errno == ENODATA, "a file has no default ACL");
    report("acl-inherit-dir", !mkdir(innerdir, 0750) && !stat(innerdir, &st) && (st.st_mode & 0777) == 0750 &&
                                  getxattr(innerdir, "system.posix_acl_default", back, sizeof(back)) == (ssize_t)size &&
                                  !memcmp(back, value, size), "a directory keeps the default ACL");
    report("acl-umount", !umount(where), "umount");
    return finish();
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "root") && argc == 3) return run_root(argv[2]);
    if (!strcmp(mode, "user") && argc == 5)
        return run_user((uid_t)strtoul(argv[2], NULL, 10), (gid_t)strtoul(argv[3], NULL, 10), argv[4]);
    if (!strcmp(mode, "chown") && argc == 5)
        return run_chown(argv[2], (uid_t)strtoul(argv[3], NULL, 10), (gid_t)strtoul(argv[4], NULL, 10));
    if (!strcmp(mode, "owner") && argc == 6)
        return run_owner(argv[2], (uid_t)strtoul(argv[3], NULL, 10), (gid_t)strtoul(argv[4], NULL, 10),
                         (unsigned)strtoul(argv[5], NULL, 8));
    if (!strcmp(mode, "chmod") && argc == 4) return run_chmod(argv[2], (unsigned)strtoul(argv[3], NULL, 8));
    if (!strcmp(mode, "chown-refused") && argc == 3) return run_chown_refused(argv[2]);
    if (!strcmp(mode, "setuid-exec") && argc == 4) return run_setuid_exec(argv[2], atoi(argv[3]));
    if (!strcmp(mode, "whoami")) return run_whoami();
    if (!strcmp(mode, "capstatus")) return run_capstatus();
    if (!strcmp(mode, "fcaps") && argc == 5) return run_fcaps(argv[2], atoi(argv[3]), argv[4]);
    if (!strcmp(mode, "capsof")) return run_capsof();
    if (!strcmp(mode, "filecaps") && argc == 3) return run_filecaps(argv[2]);
    if (!strcmp(mode, "devnode") && argc == 3) return run_devnode(argv[2]);
    if (!strcmp(mode, "acl") && argc == 3) return run_acl(argv[2]);
    if (!strcmp(mode, "xattr") && argc == 4) return run_xattr(argv[2], atoi(argv[3]));
    if (!strcmp(mode, "unreadable") && argc == 3) return run_unreadable(argv[2]);
    if (!strcmp(mode, "owner-cache") && argc == 5)
        return run_owner_cache(argv[2], (uid_t)strtoul(argv[3], NULL, 10), (gid_t)strtoul(argv[4], NULL, 10));
    if (!strcmp(mode, "set-owner-attribute") && argc == 5)
        return run_set_owner_attribute(argv[2], (uint32_t)strtoul(argv[3], NULL, 10), (uint32_t)strtoul(argv[4], NULL, 10));
    fprintf(stderr, "usage: see tests/linux/cred.c\n");
    return 2;
}
