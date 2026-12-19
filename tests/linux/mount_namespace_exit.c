// Mount namespaces of processes that ended go with them (Linux: exit_task_namespaces puts the
// last reference), and one a live process is still in stays.
//
// A process whose parent ended keeps the namespace it was born in: its mount (a tmpfs on a
// directory of its own) is still there after 300 more processes each made a namespace of their
// own and ended, more than an instance has room for at once. Needs root (CAP_SYS_ADMIN); natively
// a root in a container without it skips (77). Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define TMPFS_MAGIC 0x01021994

int main(void) {
    pid_t probe = fork();
    if (probe == 0) _exit(unshare(CLONE_NEWNS) ? (errno == EPERM ? 77 : 1) : 0);
    int status;
    if (probe < 0 || waitpid(probe, &status, 0) != probe || !WIFEXITED(status)) return 1;
    if (WEXITSTATUS(status) == 77) {
        printf("skip: no mount namespace of its own (needs CAP_SYS_ADMIN)\n");
        return 77;
    }
    char dir[] = "/tmp/mntns-exit-XXXXXX";
    if (!mkdtemp(dir)) {
        printf("FAIL: mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) return 1; // the keeper comes back to us
    int go[2], ready[2];
    if (pipe(go) || pipe(ready)) return 1;
    pid_t middle = fork();
    if (middle == 0) {
        // A namespace of its own, a mount in it, and a child left in it alone.
        if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
            mount("none", dir, "tmpfs", 0, NULL))
            _exit(2);
        pid_t keeper = fork();
        if (keeper < 0) _exit(3);
        if (keeper == 0) {
            char byte = 0;
            struct statfs fs;
            if (write(ready[1], &byte, 1) != 1 || read(go[0], &byte, 1) != 1) _exit(4);
            _exit(statfs(dir, &fs) == 0 && fs.f_type == TMPFS_MAGIC ? 0 : 5);
        }
        _exit(0);
    }
    char byte;
    if (read(ready[0], &byte, 1) != 1 || waitpid(middle, &status, 0) != middle || !WIFEXITED(status) ||
        WEXITSTATUS(status)) {
        printf("FAIL: the process that made the kept namespace\n");
        return 1;
    }
    for (int i = 0; i < 300; ++i) {
        pid_t pid = fork();
        if (pid == 0) _exit(unshare(CLONE_NEWNS) ? 1 : 0);
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
            printf("FAIL: namespace %d of a process that ends: no room\n", i);
            return 1;
        }
    }
    // The keeper, ours now, finds its mount still there.
    if (write(go[1], &byte, 1) != 1) return 1;
    pid_t keeper = wait(&status);
    if (keeper < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL: the keeper's namespace lost its mount (status %#x)\n", status);
        return 1;
    }
    struct statfs fs;
    if (statfs(dir, &fs) == 0 && fs.f_type == TMPFS_MAGIC) {
        printf("FAIL: the keeper's mount shows in this namespace\n");
        return 1;
    }
    rmdir(dir);
    printf("PASSED\n");
    return 0;
}
