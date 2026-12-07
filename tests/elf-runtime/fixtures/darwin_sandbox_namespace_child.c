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
    char source[4096];
    int length = snprintf(source, sizeof(source),
        "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
        "(deny file-write-unlink (subpath \"%s/blocked\")) "
        "(deny file-write-create (subpath \"%s/create-blocked\")) "
        "(deny file-write-create (require-all (subpath \"%s/typed\") (vnode-type REGULAR-FILE)))",
        directory, directory, directory);
    if (length < 0 || (size_t)length >= sizeof(source)) return 1;
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    return result;
}

static int verify_creation(int parent, int restricted) {
    int existing = openat(restricted, "keep", O_CREAT | O_WRONLY, 0600);
    if (existing < 0 || close(existing)) return 1;
    if (openat(restricted, "keep", O_CREAT | O_EXCL | O_WRONLY, 0600) != -1 || errno != EEXIST ||
        openat(restricted, "missing", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        open("create-alias/missing", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        mkdirat(restricted, "newdir", 0700) != -1 || errno != EPERM ||
        mkfifo("create-blocked/fifo", 0600) != -1 || errno != EPERM ||
        symlinkat("../source", restricted, "symlink") != -1 || errno != EPERM ||
        linkat(parent, "rename-source", restricted, "hardlink", 0) != -1 || errno != EPERM) return 1;
    struct stat original, unchanged;
    if (fstatat(restricted, "keep", &original, 0) ||
        renameat(parent, "rename-source", restricted, "missing") != -1 || errno != EPERM ||
        renameat(parent, "rename-source", restricted, "keep") != -1 || errno != EPERM ||
        renameatx_np(restricted, "keep", parent, "rename-source", RENAME_SWAP) != -1 || errno != EPERM ||
        fstatat(restricted, "keep", &unchanged, 0) || unchanged.st_ino != original.st_ino) return 1;

    // A real vnode-type rule denies regular files and permits direct creation of other types.
    if (open("typed/regular", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        mkdir("typed/directory", 0700) || symlink("directory", "typed/symlink") ||
        mkfifo("typed/fifo", 0600) || link("rename-source", "hardlink")) return 1;
    return access("create-blocked/missing", F_OK) != -1 || errno != ENOENT;
}

int main(void) {
    char scratch[] = "/tmp/vmia-namespace.XXXXXX";
    if (!mkdtemp(scratch) || chdir(scratch)) return 1;
    int parent = open(".", O_DIRECTORY | O_CLOEXEC);
    char directory[1024];
    if (parent < 0 || fcntl(parent, F_GETPATH, directory) || mkdir("blocked", 0700) ||
        mkdir("create-blocked", 0700) || mkdir("typed", 0700)) return 2;
    int blocked = openat(parent, "blocked", O_DIRECTORY | O_CLOEXEC);
    int restricted = openat(parent, "create-blocked", O_DIRECTORY | O_CLOEXEC);
    if (blocked < 0 || restricted < 0 || mkdirat(blocked, "empty-dir", 0700) || create_file(blocked, "keep") ||
        create_file(parent, "source") || create_file(parent, "delete") || symlink("blocked/keep", "alias") ||
        symlink("blocked", "alias-dir") || create_file(restricted, "keep") || create_file(parent, "rename-source") ||
        symlink("create-blocked", "create-alias")) return 3;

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
    if (verify_creation(parent, restricted)) return 8;

#ifdef VMIA_MIXED_EXEC
    // The shared process policy still applies after replacing a Mach-O with a Linux ELF.
    pid_t child = fork();
    if (!child) {
        execl("/namespace-linux", "namespace-linux", (char *)NULL);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status || access("blocked/keep", F_OK)) return 9;
#endif

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}

#else

int main(void) {
    return unlink("blocked/keep") != -1 || errno != EPERM ||
           open("create-blocked/linux-new", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM;
}

#endif
