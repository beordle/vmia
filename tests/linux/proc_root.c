// /proc/PID/root, the magic link to the process's root directory, as Linux has it: readlink of a
// process's own gives "/" (the path is the reader's), it is a symbolic link to lstat and the root
// directory to stat, and a path through it is resolved as from the root, through the mount table:
// /proc/self/root/proc is the procfs mounted at /proc, not the root file system's directory there.
// Prints PASSED and exits 0 when all hold.
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL %s\n", what);
        ++failures;
    }
}

static int same(const char *a, const char *b) {
    struct stat x, y;
    return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

int main(void) {
    char link[256];
    ssize_t n = readlink("/proc/self/root", link, sizeof(link) - 1);
    check(n == 1 && link[0] == '/', "readlink /proc/self/root is /");
    struct stat status;
    check(!lstat("/proc/self/root", &status) && S_ISLNK(status.st_mode), "lstat: a symbolic link");
    check(!stat("/proc/self/root", &status) && S_ISDIR(status.st_mode), "stat: a directory");
    check(same("/proc/self/root", "/"), "the root directory");
    check(same("/proc/self/root/proc", "/proc"), "/proc through it is the mounted /proc");
    check(same("/proc/self/root/proc/self/root", "/"), "and again through that");
    check(access("/proc/self/root/proc/self/status", R_OK) == 0, "a file of the mounted /proc");
    char pid_link[64];
    snprintf(pid_link, sizeof(pid_link), "/proc/%d/root", (int)getpid());
    check(same(pid_link, "/"), "/proc/PID/root of its own");
    DIR *dir = opendir("/proc/self/root");
    int found = 0;
    for (struct dirent *e; dir && (e = readdir(dir));) found |= !strcmp(e->d_name, "proc");
    if (dir) closedir(dir);
    check(found, "listing it lists /");
    DIR *self = opendir("/proc/self");
    int listed = 0;
    for (struct dirent *e; self && (e = readdir(self));) listed |= !strcmp(e->d_name, "root") && e->d_type == DT_LNK;
    if (self) closedir(self);
    check(listed, "/proc/self lists root, a link");
    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}
