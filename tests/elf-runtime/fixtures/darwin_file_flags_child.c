#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __mac_syscall(const char *policy, int call, void *request);

static int verify_other_process(int parent, int directory) {
    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) {
        struct stat status;
        // Another guest process sees the protection before dropping its own privileges.
        if (fstatat(parent, "marked", &status, AT_SYMLINK_NOFOLLOW) || !(status.st_flags & SF_NOUNLINK) ||
            unlinkat(parent, "marked", AT_REMOVEDIR) != -1 || errno != EPERM ||
            seteuid(501) || fchflags(directory, 0) != -1 || errno != EPERM) _exit(1);
        _exit(0);
    }
    int status;
    return waitpid(child, &status, 0) != child || status != 0;
}

int main(void) {
    char path[] = "/vmia-nounlink.XXXXXX";
    if (!mkdtemp(path)) return 1;
    int parent = open(path, O_SEARCH | O_CLOEXEC);
    if (parent < 0 || mkdirat(parent, "marked", 0755) || mkdirat(parent, "other", 0755)) return 2;
    int directory = openat(parent, "marked", O_SEARCH | O_CLOEXEC);
    struct stat status;
    struct { uint64_t fd; const char *label; } request = {directory, "folders"};
    if (__mac_syscall("Sandbox", 0x105, &request) != -1 || errno != EPERM) return 6;
    if (directory < 0 || fchflags(directory, SF_NOUNLINK) || fstat(directory, &status) ||
        !(status.st_flags & SF_NOUNLINK)) return 3;
    if (renameat(parent, "marked", parent, "renamed") != -1 || errno != EPERM ||
        renameat(parent, "other", parent, "marked") != -1 || errno != EPERM ||
        verify_other_process(parent, directory)) return 4;
    if (fchflags(directory, 0) || fstat(directory, &status) || (status.st_flags & SF_NOUNLINK) ||
        renameat(parent, "marked", parent, "renamed") || unlinkat(parent, "renamed", AT_REMOVEDIR) ||
        unlinkat(parent, "other", AT_REMOVEDIR) || close(directory) || close(parent) ||
        unlinkat(AT_FDCWD, path, AT_REMOVEDIR)) return 5;
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
