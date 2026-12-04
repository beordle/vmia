// POSIX shared memory on the instance's /dev/shm (refactor/03-files.md, "tmpfs"), as LTP's IPC
// library uses it: shm_open with O_EXCL, ftruncate and mmap(MAP_SHARED), and the mapping shared
// with fork children and with processes that open the object by its name. Every check holds on the
// host kernel too (run.sh runs it there first). Prints one line per check and "PASSED".
//
// Output goes straight to descriptor 1 (dprintf), so that no stdio buffer is copied by fork.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SIZE = 3 * 4096, TMPFS_MAGIC = 0x01021994 };

static int failures;

static void check(int ok, const char *what) {
    dprintf(1, "%s %s\n", ok ? "ok" : "FAILED", what);
    failures += !ok;
}

// Waits for child `pid` and returns its exit status, -1 for a signal.
static int reap(pid_t pid) {
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static char name[64];

static void test_open(void) {
    struct statfs fs;
    check(!statfs("/dev/shm", &fs) && fs.f_type == TMPFS_MAGIC, "/dev/shm is a tmpfs");
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    check(fd >= 0, "shm_open O_CREAT|O_EXCL");
    check(shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600) < 0 && errno == EEXIST, "a second O_EXCL is EEXIST");
    char path[96];
    snprintf(path, sizeof(path), "/dev/shm%s", name);
    int again = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    check(again < 0 && errno == EEXIST, "open of the same path with O_EXCL is EEXIST");
    struct stat status;
    check(!ftruncate(fd, SIZE) && !fstat(fd, &status) && status.st_size == SIZE, "ftruncate sizes the object");
    close(fd);
}

// A mapping made before fork is the child's too: what either writes, the other reads, through the
// mapping and through read and write.
static void test_fork(void) {
    int fd = shm_open(name, O_RDWR, 0);
    char *map = fd < 0 ? MAP_FAILED : mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(map != MAP_FAILED, "mmap MAP_SHARED of the object");
    if (map == MAP_FAILED) return;
    strcpy(map, "parent");
    char buffer[16] = {0};
    check(pread(fd, buffer, 6, 0) == 6 && !memcmp(buffer, "parent", 6), "read sees a write through the mapping");
    check(pwrite(fd, "written", 7, 4096) == 7 && !memcmp(map + 4096, "written", 7), "the mapping sees a write");
    pid_t pid = fork();
    if (!pid) {
        int ok = !strcmp(map, "parent");
        strcpy(map + 8192, "child");
        ok &= pwrite(fd, "C", 1, 0) == 1;
        _exit(ok ? 0 : 1);
    }
    check(reap(pid) == 0, "the fork child sees the parent's bytes");
    check(!strcmp(map + 8192, "child") && map[0] == 'C', "the parent sees the child's writes");
    munmap(map, SIZE);
    close(fd);
}

// A process that opens the object by name after it was made (here a fork child that maps it
// itself) shares the bytes, and so does an exec'd program.
static void test_by_name(const char *self) {
    pid_t pid = fork();
    if (!pid) {
        int fd = shm_open(name, O_RDWR, 0);
        char *map = fd < 0 ? MAP_FAILED : mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) _exit(2);
        strcpy(map + 100, "by name");
        _exit(0);
    }
    int fd = shm_open(name, O_RDWR, 0);
    char *map = fd < 0 ? MAP_FAILED : mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(reap(pid) == 0 && map != MAP_FAILED && !strcmp(map + 100, "by name"), "a child that opens by name shares it");
    pid = fork();
    if (!pid) {
        execl("/proc/self/exe", self, "exec", name, (char *)NULL);
        _exit(3);
    }
    check(reap(pid) == 0 && map != MAP_FAILED && !strcmp(map + 200, "exec'd"), "an exec'd program shares it");
    if (map != MAP_FAILED) munmap(map, SIZE);
    if (fd >= 0) close(fd);
}

// Unlinking keeps the bytes of what is mapped and open; the name is free again.
static void test_unlink(void) {
    int fd = shm_open(name, O_RDWR, 0);
    char *map = fd < 0 ? MAP_FAILED : mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(!shm_unlink(name), "shm_unlink");
    check(shm_open(name, O_RDWR, 0) < 0 && errno == ENOENT, "the name is gone");
    struct stat status;
    check(map != MAP_FAILED && !fstat(fd, &status) && status.st_nlink == 0 && map[0] == 'C', "the mapping lasts");
    if (map != MAP_FAILED) {
        close(fd);
        strcpy(map + 300, "after close");
        pid_t pid = fork();
        if (!pid) _exit(strcmp(map + 300, "after close") ? 1 : 0);
        check(reap(pid) == 0, "unlinked, closed and still shared with a fork child");
        munmap(map, SIZE);
    }
    int fresh = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    check(fresh >= 0, "the name can be made again");
    struct stat empty;
    check(fresh >= 0 && !fstat(fresh, &empty) && empty.st_size == 0, "a new object is empty");
    if (fresh >= 0) close(fresh);
    shm_unlink(name);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "exec")) {
        int fd = shm_open(argv[2], O_RDWR, 0);
        char *map = fd < 0 ? MAP_FAILED : mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED || strcmp(map + 100, "by name")) return 1;
        strcpy(map + 200, "exec'd");
        return 0;
    }
    snprintf(name, sizeof(name), "/vmia-shm-%d", (int)getpid());
    test_open();
    test_fork();
    test_by_name(argv[0]);
    test_unlink();
    if (!failures) dprintf(1, "PASSED\n");
    return failures ? 1 : 0;
}
