// Guest program for tests/linux/run.sh: the proc file system's mount options hidepid= and gid=
// (runtime/refactor/15-credentials.md, section 28). Built as a static musl x86-64 executable; run
// as root, natively first (the oracle) and then under vmia. Prints "ok NAME" or "FAIL NAME: ..."
// and, when all pass, PASSED.
//
//   procmount mount DIR  in a mount namespace of its own: mount -t proc on DIR (an empty directory)
//                        with hidepid=2,gid=3009, then remounts with hidepid=1, 0 and ptraceable,gid=0;
//                        each time /proc/self/mounts and mountinfo show the options, and a user (uid
//                        1000) sees root's process, another of its own uid, and itself, as Linux's
//                        rules say: stat of DIR/PID, open of DIR/PID and of DIR/PID/status, and
//                        whether DIR lists PID; a member of the gid= group sees all. Options Linux
//                        does not take are EINVAL
//   procmount builtin    the same rules in the /proc the process starts with, after mount -o
//                        remount,hidepid=2,gid=3009 /proc, and back to hidepid=0 (run under vmia
//                        only: natively that would remount the host's /proc)

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { USER = 1000, GROUP = 3009 };
static const gid_t NONE = (gid_t)-1; // no supplementary group

static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s\n", name, detail);
        ++failures;
    }
    fflush(stdout);
}

static const char *code(int result) {
    if (result >= 0) return "OK";
    switch (errno) {
    case ENOENT: return "ENOENT";
    case EPERM: return "EPERM";
    case EACCES: return "EACCES";
    default: return "other";
    }
}

static int listed(const char *dir, pid_t pid) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    char name[16];
    snprintf(name, sizeof(name), "%d", (int)pid);
    int found = 0;
    for (struct dirent *e; (e = readdir(d));) found |= !strcmp(e->d_name, name);
    closedir(d);
    return found;
}

// What this process sees of `pid` in the proc at `dir`: "stat=.. dir=.. status=.. listed=N".
static void sees(const char *dir, pid_t pid, char *out, size_t size) {
    char path[512], status[512];
    snprintf(path, sizeof(path), "%s/%d", dir, (int)pid);
    snprintf(status, sizeof(status), "%s/%d/status", dir, (int)pid);
    struct stat st;
    errno = 0;
    const char *stat_code = code(stat(path, &st));
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    const char *dir_code = code(fd);
    if (fd >= 0) close(fd);
    fd = open(status, O_RDONLY);
    const char *status_code = code(fd);
    if (fd >= 0) close(fd);
    snprintf(out, size, "stat=%s dir=%s status=%s listed=%d", stat_code, dir_code, status_code, listed(dir, pid));
}

// What user USER (with supplementary group `group`, unless NONE) sees of `pid`.
static void user_sees(const char *dir, pid_t pid, gid_t group, char *out, size_t size) {
    int pipes[2];
    if (pipe(pipes)) {
        snprintf(out, size, "pipe failed");
        return;
    }
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        close(pipes[0]);
        char line[256] = "drop failed";
        if (!setgroups(group != NONE, &group) && !setresgid(USER, USER, USER) && !setresuid(USER, USER, USER))
            sees(dir, pid, line, sizeof(line));
        (void)!write(pipes[1], line, strlen(line));
        _exit(0);
    }
    close(pipes[1]);
    ssize_t got = child > 0 ? read(pipes[0], out, size - 1) : -1;
    out[got > 0 ? got : 0] = 0;
    close(pipes[0]);
    waitpid(child, NULL, 0);
}

static void expect_sees(const char *name, const char *dir, pid_t pid, gid_t group, const char *want) {
    char got[256], detail[600];
    user_sees(dir, pid, group, got, sizeof(got));
    snprintf(detail, sizeof(detail), "saw \"%s\", expected \"%s\"", got, want);
    report(name, !strcmp(got, want), detail);
}

// A process that waits to be killed: root's, or (`user`) USER's, dumpable.
static pid_t sleeper(int user) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (user && (setgroups(0, NULL) || setresgid(USER, USER, USER) || setresuid(USER, USER, USER))) _exit(1);
        if (user) prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
        for (;;) pause();
    }
    return pid;
}

// Whether the line of /proc/self/FILE that names mount point `dir` contains `want`.
static int mount_line_has(const char *file, const char *dir, const char *want, char *line, size_t size) {
    char path[64], needle[512];
    snprintf(path, sizeof(path), "/proc/self/%s", file);
    snprintf(needle, sizeof(needle), " %s ", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int found = 0;
    line[0] = 0;
    while (!found && fgets(line, (int)size, f)) found = strstr(line, needle) && strstr(line, want);
    fclose(f);
    return found;
}

static void expect_options(const char *name, const char *dir, const char *mounts, const char *mountinfo) {
    char line[1024], detail[1200];
    snprintf(detail, sizeof(detail), "no line for %s with \"%s\"", dir, mounts);
    report(name, mount_line_has("mounts", dir, mounts, line, sizeof(line)), detail);
    snprintf(detail, sizeof(detail), "no mountinfo line for %s with \"%s\"", dir, mountinfo);
    report(name, mount_line_has("mountinfo", dir, mountinfo, line, sizeof(line)), detail);
}

static int einval(int result) { return result == -1 && errno == EINVAL; }

static int run_checks(const char *dir, int builtin) {
    pid_t root = sleeper(0), mine = sleeper(1);
    if (root <= 0 || mine <= 0) return 2;
    usleep(100000); // the user's sleeper has dropped its privileges
    char name[64];
    const char *tag = builtin ? "builtin" : "mount";

    // hidepid=2 (invisible), gid=3009.
    snprintf(name, sizeof(name), "%s-invisible-options", tag);
    if (builtin) {
        report("builtin-remount", !mount("proc", dir, NULL, MS_REMOUNT, "hidepid=2,gid=3009"), strerror(errno));
        expect_options(name, dir, ",gid=3009,hidepid=invisible 0 0", "- proc proc rw,gid=3009,hidepid=invisible");
    } else {
        report("mount-proc", !mount("proc", dir, "proc", 0, "hidepid=2,gid=3009"), strerror(errno));
        expect_options(name, dir, ",gid=3009,hidepid=invisible", "- proc proc rw,gid=3009,hidepid=invisible");
    }
    snprintf(name, sizeof(name), "%s-invisible-root", tag);
    expect_sees(name, dir, root, NONE, "stat=ENOENT dir=ENOENT status=ENOENT listed=0");
    snprintf(name, sizeof(name), "%s-invisible-own", tag);
    expect_sees(name, dir, mine, NONE, "stat=OK dir=OK status=OK listed=1");
    snprintf(name, sizeof(name), "%s-invisible-group", tag);
    expect_sees(name, dir, root, GROUP, "stat=OK dir=OK status=OK listed=1");

    // hidepid=1 (noaccess): there, but not what is in it. gid= stays.
    snprintf(name, sizeof(name), "%s-noaccess-options", tag);
    report(name, !mount("proc", dir, NULL, MS_REMOUNT, "hidepid=1"), strerror(errno));
    expect_options(name, dir, "gid=3009,hidepid=noaccess", "- proc proc rw,gid=3009,hidepid=noaccess");
    snprintf(name, sizeof(name), "%s-noaccess-root", tag);
    expect_sees(name, dir, root, NONE, "stat=OK dir=EPERM status=EPERM listed=1");
    snprintf(name, sizeof(name), "%s-noaccess-group", tag);
    expect_sees(name, dir, root, GROUP, "stat=OK dir=OK status=OK listed=1");

    // hidepid=0: everything.
    snprintf(name, sizeof(name), "%s-off", tag);
    report(name, !mount("proc", dir, NULL, MS_REMOUNT, "hidepid=off"), strerror(errno));
    expect_sees(name, dir, root, NONE, "stat=OK dir=OK status=OK listed=1");

    // ptraceable, and gid 0 again (not shown): only what the user may ptrace, its group or not.
    snprintf(name, sizeof(name), "%s-ptraceable-options", tag);
    report(name, !mount("proc", dir, NULL, MS_REMOUNT, "hidepid=ptraceable,gid=0"), strerror(errno));
    expect_options(name, dir, ",hidepid=ptraceable 0 0", "- proc proc rw,hidepid=ptraceable");
    snprintf(name, sizeof(name), "%s-ptraceable-root", tag);
    expect_sees(name, dir, root, NONE, "stat=ENOENT dir=ENOENT status=ENOENT listed=0");
    snprintf(name, sizeof(name), "%s-ptraceable-group", tag);
    expect_sees(name, dir, root, 0, "stat=ENOENT dir=ENOENT status=ENOENT listed=0");
    snprintf(name, sizeof(name), "%s-ptraceable-own", tag);
    expect_sees(name, dir, mine, NONE, "stat=OK dir=OK status=OK listed=1");

    // What Linux does not take.
    snprintf(name, sizeof(name), "%s-bad-options", tag);
    report(name,
           einval(mount("proc", dir, NULL, MS_REMOUNT, "hidepid=3")) &&
               einval(mount("proc", dir, NULL, MS_REMOUNT, "hidepid=never")) &&
               einval(mount("proc", dir, NULL, MS_REMOUNT, "gid=abc")) &&
               einval(mount("proc", dir, NULL, MS_REMOUNT, "nosuchoption=1")),
           "a bad option was taken");
    snprintf(name, sizeof(name), "%s-bad-kept", tag);
    expect_options(name, dir, "hidepid=ptraceable", "- proc proc rw,hidepid=ptraceable");
    if (builtin) {
        report("builtin-restore", !mount("proc", dir, NULL, MS_REMOUNT, "hidepid=0"), strerror(errno));
        expect_sees("builtin-restored", dir, root, NONE, "stat=OK dir=OK status=OK listed=1");
    } else {
        report("mount-bad-new", einval(mount("proc", dir, "proc", 0, "hidepid=4x")), "mount with hidepid=4x");
        report("mount-umount", !umount(dir), strerror(errno));
    }
    kill(root, SIGKILL);
    kill(mine, SIGKILL);
    waitpid(root, NULL, 0);
    waitpid(mine, NULL, 0);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "mount")) {
        // A mount namespace of its own, whose mounts reach no other.
        if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
            printf("FAIL mount-namespace: %s\n", strerror(errno));
            return 1;
        }
        if (run_checks(argv[2], 0)) return 2;
    } else if (argc == 2 && !strcmp(argv[1], "builtin")) {
        if (run_checks("/proc", 1)) return 2;
    } else {
        fprintf(stderr, "usage: see tests/linux/procmount.c\n");
        return 2;
    }
    if (!failures) printf("PASSED\n");
    return failures ? 1 : 0;
}
