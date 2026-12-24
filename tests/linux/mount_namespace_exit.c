// Mount namespaces of processes that ended go with them (Linux: exit_task_namespaces puts the
// last reference), and one a live process is still in stays.
//
// A process whose parent ended keeps the namespace it was born in: its mount (a tmpfs on a
// directory of its own) is still there after 300 more processes each made a namespace of their
// own and ended, more than an instance has room for at once. A forked child's namespace holds what
// its parent's did once more, not in the parent's stead: a bind of a tmpfs directory, made in a
// namespace whose process then forks children that make namespaces of their own and fork again (as
// zygote's children do on Android), keeps its directory (a child that gave back its parent's hold
// freed the directory under its name, and the next file took its place). Needs root
// (CAP_SYS_ADMIN); natively a root in a container without it skips (77). Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

    pid_t many = fork();
    if (many == 0) {
        char base[] = "/tmp/mntns-many-XXXXXX", path[96];
        if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) || !mkdtemp(base)) _exit(2);
        snprintf(path, sizeof(path), "%s/a", base);
        if (mount("none", base, "tmpfs", 0, NULL) || mkdir(path, 0755)) _exit(3);
        snprintf(path, sizeof(path), "%s/b", base);
        if (mkdir(path, 0755)) _exit(3);
        for (int i = 0; i < 24; ++i) {
            snprintf(path, sizeof(path), "%s/a/%d", base, i);
            if (mkdir(path, 0755) || mount("none", path, "tmpfs", 0, NULL)) {
                printf("FAIL: mount %d: %s\n", i, strerror(errno));
                _exit(4);
            }
        }
        char from[96], to[96];
        snprintf(from, sizeof(from), "%s/a", base);
        snprintf(to, sizeof(to), "%s/b", base);
        if (mount(from, to, NULL, MS_BIND | MS_REC, NULL)) {
            printf("FAIL: recursive bind of 24 mounts: %s\n", strerror(errno));
            _exit(5);
        }
        struct statfs inner;
        snprintf(path, sizeof(path), "%s/b/23", base);
        int found = statfs(path, &inner) == 0 && inner.f_type == TMPFS_MAGIC;
        umount2(base, MNT_DETACH);
        rmdir(base);
        _exit(found ? 0 : 6);
    }
    if (many < 0 || waitpid(many, &status, 0) != many || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL: a namespace of 49 mounts (status %#x)\n", status);
        return 1;
    }

    pid_t binder = fork();
    if (binder == 0) {
        char base[] = "/tmp/mntns-bind-XXXXXX", source[96], target[96], file[96];
        if (!mkdtemp(base) || mount("none", base, "tmpfs", 0, NULL)) _exit(2);
        snprintf(source, sizeof(source), "%s/user", base);
        snprintf(target, sizeof(target), "%s/self", base);
        if (mkdir(source, 0755) || mkdir(target, 0755) || unshare(CLONE_NEWNS) ||
            mount("none", "/", NULL, MS_REC | MS_SLAVE, NULL) || mount(source, target, NULL, MS_BIND, NULL))
            _exit(3);
        for (int i = 0; i < 8; ++i) {
            pid_t child = fork();
            if (child == 0) {
                if (unshare(CLONE_NEWNS)) _exit(1);
                pid_t grandchild = fork();
                if (grandchild == 0) _exit(0);
                _exit(grandchild > 0 && waitpid(grandchild, NULL, 0) == grandchild ? 0 : 1);
            }
            if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) _exit(4);
        }
        for (int i = 0; i < 64; ++i) {
            snprintf(file, sizeof(file), "%s/f%d", base, i);
            int fd = open(file, O_CREAT | O_RDWR, 0644);
            if (fd < 0 || close(fd)) _exit(5);
        }
        struct stat kept;
        int ok = stat(source, &kept) == 0 && S_ISDIR(kept.st_mode);
        umount2(target, MNT_DETACH);
        umount2(base, MNT_DETACH);
        rmdir(base);
        _exit(ok ? 0 : 6);
    }
    if (binder < 0 || waitpid(binder, &status, 0) != binder || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL: a bound directory after its namespace's children forked (status %#x)\n", status);
        return 1;
    }
    printf("PASSED\n");
    return 0;
}
