#include <dlfcn.h>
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

static int verify_sandbox_flags(int parent, int blocked, int allowed, const char *path) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;

    char alias[128], source[512];
    snprintf(alias, sizeof(alias), "%s/alias", path);
    if (symlink("marked", alias)) return 1;
    snprintf(source, sizeof(source),
             "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
             "(deny file-write-flags (subpath \"%s/marked\"))", path);
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    if (result) return 1;

    int alias_fd = open(alias, O_SEARCH | O_CLOEXEC);
    struct stat status;
    if (alias_fd < 0 || fchflags(alias_fd, SF_NOUNLINK) != -1 || errno != EPERM ||
        fchflags(blocked, SF_NOUNLINK) != -1 || errno != EPERM || fstat(blocked, &status) ||
        status.st_flags & SF_NOUNLINK) return 1;
    if (fchflags(allowed, SF_NOUNLINK) || fstat(allowed, &status) || !(status.st_flags & SF_NOUNLINK) ||
        fchflags(allowed, 0) || renameat(parent, "other", blocked, "moved") ||
        fchflags(allowed, SF_NOUNLINK) != -1 || errno != EPERM || renameat(blocked, "moved", parent, "other"))
        return 1;
    return close(alias_fd) || unlinkat(parent, "alias", 0);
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
    if (fchflags(directory, 0) || fstat(directory, &status) || (status.st_flags & SF_NOUNLINK)) return 5;
    int allowed = openat(parent, "other", O_SEARCH | O_CLOEXEC);
    if (allowed < 0 || verify_sandbox_flags(parent, directory, allowed, path) || close(allowed)) return 7;
    if (renameat(parent, "marked", parent, "renamed") || unlinkat(parent, "renamed", AT_REMOVEDIR) ||
        unlinkat(parent, "other", AT_REMOVEDIR) || close(directory) || close(parent) ||
        unlinkat(AT_FDCWD, path, AT_REMOVEDIR)) return 5;
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
