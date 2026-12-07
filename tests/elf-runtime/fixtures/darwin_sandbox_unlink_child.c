#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(__APPLE__)

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int create_file(int directory, const char *name) {
    int file = openat(directory, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    return file < 0 || close(file);
}

static int install_policy(const char *directory) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;
    char source[2048];
    int length = snprintf(source, sizeof(source),
        "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
        "(deny file-write-unlink (subpath \"%s/blocked\"))", directory);
    if (length < 0 || (size_t)length >= sizeof(source)) return 1;
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    return result;
}

int main(void) {
    char scratch[] = "/tmp/vmia-unlink.XXXXXX";
    if (!mkdtemp(scratch) || chdir(scratch)) return 1;
    int parent = open(".", O_DIRECTORY | O_CLOEXEC);
    char directory[1024];
    if (parent < 0 || fcntl(parent, F_GETPATH, directory) || mkdir("blocked", 0700)) return 2;
    int blocked = openat(parent, "blocked", O_DIRECTORY | O_CLOEXEC);
    if (blocked < 0 || mkdirat(blocked, "empty-dir", 0700) || create_file(blocked, "keep") ||
        create_file(parent, "source") || create_file(parent, "delete") || symlink("blocked/keep", "alias") ||
        symlink("blocked", "alias-dir")) return 3;

    if (install_policy(directory)) return 4;
    if (unlinkat(blocked, "keep", 0) != -1 || errno != EPERM ||
        unlink("alias-dir/keep") != -1 || errno != EPERM ||
        rmdir("blocked/empty-dir") != -1 || errno != EPERM ||
        unlinkat(blocked, "missing", 0) != -1 || errno != ENOENT ||
        unlink("delete") || unlink("alias") || access("blocked/keep", F_OK)) return 5;

    struct stat original, unchanged;
    if (fstatat(blocked, "keep", &original, 0) ||
        renameat(blocked, "keep", parent, "escape") != -1 || errno != EPERM ||
        rename("blocked/keep", "blocked/keep") != -1 || errno != EPERM ||
        renameat(parent, "source", blocked, "keep") != -1 || errno != EPERM ||
        renameatx_np(parent, "source", blocked, "keep", RENAME_SWAP) != -1 || errno != EPERM ||
        renameatx_np(parent, "source", blocked, "keep", RENAME_EXCL) != -1 || errno != EEXIST ||
        fstatat(blocked, "keep", &unchanged, 0) || unchanged.st_ino != original.st_ino) return 6;
    if (renameatx_np(parent, "source", blocked, "missing", RENAME_EXCL) ||
        create_file(parent, "source") || renameat(parent, "source", blocked, "new") ||
        fstatat(blocked, "new", &unchanged, 0)) return 7;

#ifdef VMIA_MIXED_EXEC
    // The shared process policy still applies after replacing a Mach-O with a Linux ELF.
    pid_t child = fork();
    if (!child) {
        execl("/unlink-linux", "unlink-linux", "blocked/keep", (char *)NULL);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status || access("blocked/keep", F_OK)) return 8;
#endif

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}

#else

int main(int argc, char **argv) {
    return argc != 2 || unlink(argv[1]) != -1 || errno != EPERM;
}

#endif
