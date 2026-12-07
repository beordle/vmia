#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#if defined(__APPLE__)

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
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
        "(deny file-write-create (require-all (subpath \"%s/typed\") (vnode-type REGULAR-FILE))) "
        "(deny file-write-data (subpath \"%s/write-blocked\"))",
        directory, directory, directory, directory);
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

static int verify_writes(int retained, int length) {
    const char *name = "write-blocked/keep";
    int reader = open(name, O_RDONLY);
    if (reader < 0 || close(reader) || access(name, R_OK) ||
        access(name, W_OK) != -1 || errno != EPERM ||
        open(name, O_RDWR) != -1 || errno != EPERM ||
        open(name, O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        open(name, O_CREAT | O_EXCL | O_WRONLY, 0600) != -1 || errno != EEXIST ||
        open("write-alias", O_WRONLY) != -1 || errno != EPERM ||
        open("write-blocked/missing", O_RDWR) != -1 || errno != ENOENT ||
        open("write-blocked", O_RDWR) != -1 || errno != EISDIR ||
        open(name, O_RDONLY | O_TRUNC) != -1 || errno != EPERM ||
        truncate(name, 0) != -1 || errno != EPERM) return 1;
    struct stat status;
    if (fstat(retained, &status) || status.st_size != length) return 2;
    int fresh = open("write-blocked/new", O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fresh < 0 || write(fresh, "n", 1) != 1 || close(fresh) ||
        pwrite(retained, "r", 1, 0) != 1 || ftruncate(retained, 2 * length)) return 3;
    char *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, retained, 0);
    if (mapping == MAP_FAILED || mapping[0] != 'r') return 4;
    mapping[0] = 'm';
    char byte = 0;
    if (munmap(mapping, length) || pread(retained, &byte, 1, 0) != 1 || byte != 'm') return 4;
    return 0;
}

int main(void) {
    char scratch[] = "/tmp/vmia-namespace.XXXXXX";
    if (!mkdtemp(scratch) || chdir(scratch)) return 1;
    int parent = open(".", O_DIRECTORY | O_CLOEXEC);
    char directory[1024];
    if (parent < 0 || fcntl(parent, F_GETPATH, directory) || mkdir("blocked", 0700) ||
        mkdir("create-blocked", 0700) || mkdir("typed", 0700) || mkdir("write-blocked", 0700)) return 2;
    int blocked = openat(parent, "blocked", O_DIRECTORY | O_CLOEXEC);
    int restricted = openat(parent, "create-blocked", O_DIRECTORY | O_CLOEXEC);
    if (blocked < 0 || restricted < 0 || mkdirat(blocked, "empty-dir", 0700) || create_file(blocked, "keep") ||
        create_file(parent, "source") || create_file(parent, "delete") || symlink("blocked/keep", "alias") ||
        symlink("blocked", "alias-dir") || create_file(restricted, "keep") || create_file(parent, "rename-source") ||
        symlink("create-blocked", "create-alias")) return 3;
    int retained = open("write-blocked/keep", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    int page = getpagesize();
    if (retained < 0 || ftruncate(retained, page) || symlink("write-blocked/keep", "write-alias")) return 3;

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
    int writes = verify_writes(retained, page);
    if (writes) return 10 + writes;
    if (close(retained)) return 15;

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
           open("create-blocked/linux-new", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
           open("write-blocked/keep", O_WRONLY) != -1 || errno != EPERM ||
           truncate("write-blocked/keep", 0) != -1 || errno != EPERM;
}

#endif
