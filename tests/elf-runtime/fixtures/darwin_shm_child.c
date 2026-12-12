#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Keep unrelated objects mapped across close and fork. Reopen them in
// the child in reverse order so descriptor reuse cannot hide aliasing.
static int distinct_objects(size_t page) {
    enum { COUNT = 24 };
    uint64_t *views[COUNT];
    char name[32];
    size_t size = 2 * page, last = size / sizeof(uint64_t) - 1;
    for (unsigned i = 0; i < COUNT; ++i) {
        snprintf(name, sizeof(name), "vmia-shm-%u", i);
        int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0 || ftruncate(fd, size)) return 1;
        views[i] = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (views[i] == MAP_FAILED || close(fd)) return 1;
        views[i][2] = 1 + i;
        views[i][last] = 100 + i;
    }
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        for (int i = COUNT - 1; i >= 0; --i) {
            snprintf(name, sizeof(name), "vmia-shm-%u", (unsigned)i);
            int fd = shm_open(name, O_RDONLY);
            if (fd < 0) _exit(1);
            const uint64_t *readback = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
            if (readback == MAP_FAILED || close(fd) || readback[2] != 1u + i ||
                readback[last] != 100u + i || munmap((void *)readback, size)) _exit(2);
            views[i][last] += 100;
        }
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status) return 1;
    for (unsigned i = 0; i < COUNT; ++i) {
        snprintf(name, sizeof(name), "vmia-shm-%u", i);
        if (shm_unlink(name) || views[i][2] != 1 + i || views[i][last] != 200 + i ||
            munmap(views[i], size)) return 1;
    }
    return 0;
}

static int peer(const char *name, size_t page) {
    int fd = shm_open(name, O_RDWR);
    if (fd < 0) return 1;
    uint8_t *mapping = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED || close(fd) || mapping[0] != 19) return 2;
    mapping[0] = 42;
    return munmap(mapping, page) != 0;
}

static int install_policy(void) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;
    static const char source[] =
        "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
        "(deny ipc-posix-shm*) "
        "(allow ipc-posix-shm-read* ipc-posix-shm-write-create ipc-posix-shm-write-data "
        "(ipc-posix-name \"com.apple.windowserver.watchdog\")) "
        "(allow ipc-posix-shm-read* (ipc-posix-name \"vmia-read-only\"))";
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    return result;
}

int main(int argc, char *argv[]) {
    size_t page = (size_t)getpagesize();
    if (argc == 2) return peer(argv[1], page);
    if (distinct_objects(page)) return 9;
    const char *name = "/vmia/shm";
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC ||
        shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600) != -1 || errno != EEXIST ||
        shm_open("vmia/shm", O_RDONLY) != -1 || errno != ENOENT ||
        mmap(NULL, page, PROT_READ, MAP_SHARED, fd, 0) != MAP_FAILED || errno != EINVAL) return 1;
    if (ftruncate(fd, 1) || ftruncate(fd, page) != -1 || errno != EINVAL ||
        mmap(NULL, page, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED || errno != EINVAL) return 2;
    struct stat status;
    if (fstat(fd, &status) || status.st_size != (off_t)page || status.st_mode != 0600) return 3;
    uint8_t *mapping = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED || close(fd)) return 4;
    mapping[0] = 19;
    pid_t child = fork();
    if (!child) {
        execl("/shm-child", "shm-child", name, (char *)NULL);
        _exit(127);
    }
    int waited;
    if (child < 0 || waitpid(child, &waited, 0) != child || waited || mapping[0] != 42 ||
        shm_unlink(name) || shm_open(name, O_RDONLY) != -1 || errno != ENOENT) return 5;
    fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, page)) return 6;
    uint8_t *replacement = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (replacement == MAP_FAILED || replacement[0] || mapping[0] != 42 ||
        munmap(replacement, page) || munmap(mapping, page)) return 6;
    int unsized = shm_open("vmia-unsized", O_CREAT | O_EXCL | O_RDWR, 0600);
    int reader = shm_open("vmia-read-only", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (unsized < 0 || reader < 0 || ftruncate(reader, page)) return 6;
    if (install_policy() ||
        fstat(fd, &status) != -1 || errno != EPERM ||
        mmap(NULL, page, PROT_READ, MAP_SHARED, fd, 0) != MAP_FAILED || errno != EPERM ||
        shm_open(name, O_RDONLY) != -1 || errno != EPERM ||
        shm_unlink(name) != -1 || errno != EPERM ||
        ftruncate(unsized, page) != -1 || errno != EPERM || close(unsized) ||
        shm_open("vmia-denied-create", O_CREAT | O_RDWR, 0600) != -1 || errno != EPERM || close(fd)) return 7;
    mapping = mmap(NULL, page, PROT_READ, MAP_SHARED, reader, 0);
    if (mapping == MAP_FAILED || mprotect(mapping, page, PROT_READ | PROT_WRITE) != -1 ||
        (errno != EACCES && errno != EPERM) || munmap(mapping, page) || close(reader)) return 7;
    const char *watchdog = "com.apple.windowserver.watchdog";
    fd = shm_open(watchdog, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, page) || shm_unlink(watchdog) != -1 || errno != EPERM) return 8;
    mapping = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED || mapping[0] || munmap(mapping, page) || close(fd)) return 8;

    static const char result[] = "Darwin child wrote this\n";
    return write(9, result, sizeof(result) - 1) != sizeof(result) - 1;
}
