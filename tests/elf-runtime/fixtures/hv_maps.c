#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

extern char __ehdr_start[];
static char bss[32768] __attribute__((aligned(4096)));

static void verify(void *address, const struct stat *file, unsigned long at, const char *perms, const char *name) {
    FILE *maps = fopen("/proc/self/maps", "r");
    assert(maps);
    char line[8192], mode[5];
    unsigned long start, end, offset, inode;
    unsigned maj, min;
    while (fgets(line, sizeof(line), maps)) {
        assert(sscanf(line, "%lx-%lx %4s %lx %x:%x %lu", &start, &end, mode, &offset, &maj, &min, &inode) == 7);
        if ((unsigned long)address < start || (unsigned long)address >= end) continue;
        if (inode != file->st_ino || maj != major(file->st_dev) || min != minor(file->st_dev) ||
            offset != at || (perms && strcmp(perms, mode)) || (name && !strstr(line, name))) {
            fprintf(stderr, "expected %s %lx %x:%x %lu %s, got %s", perms ? perms : "*", at, major(file->st_dev),
                    minor(file->st_dev), (unsigned long)file->st_ino, name ? name : "", line);
            assert(0);
        }
        fclose(maps);
        return;
    }
    assert(0);
}

static void renamed_file(size_t page) {
    const char *old = "/dev/shm/maps-old", *next = "/dev/shm/maps-new";
    int fd = open(old, O_CREAT | O_EXCL | O_RDWR, 0600);
    struct stat st;
    assert(fd >= 0 && !ftruncate(fd, 4 * page) && !fstat(fd, &st) && st.st_ino);
    char *p = mmap(NULL, 2 * page, PROT_READ, MAP_PRIVATE, fd, 0);
    assert(p != MAP_FAILED);
    assert(mmap(p + page, page, PROT_READ, MAP_FIXED | MAP_PRIVATE, fd, 3 * page) == p + page);
    assert(!close(fd) && !rename(old, next));
    verify(p, &st, 0, "r--p", next);
    verify(p + page, &st, 3 * page, "r--p", next);
    assert(!unlink(next));
    verify(p, &st, 0, "r--p", "/dev/shm/maps-new (deleted)");
    assert(!munmap(p, 2 * page));
}

int main(void) {
    size_t page = sysconf(_SC_PAGESIZE);
    renamed_file(page);
    int fd = open("/hv_maps", O_RDONLY);
    struct stat exe, tmp, empty = {0};
    assert(fd >= 0 && !fstat(fd, &exe) && exe.st_ino && (size_t)exe.st_size >= 4 * page);
    verify(__ehdr_start, &exe, 0, NULL, "/hv_maps");
    verify(bss + 2 * page, &empty, 0, "rw-p", NULL);
    char *p = mmap(NULL, 3 * page, PROT_READ, MAP_PRIVATE, fd, page);
    assert(p != MAP_FAILED && !close(fd));
    int other = memfd_create("maps\nprobe", 0);
    assert(other == fd && !ftruncate(other, 4 * page) && !fstat(other, &tmp) && tmp.st_ino);
    verify(p, &exe, page, "r--p", "/hv_maps");
    assert(!mprotect(p + page, page, PROT_NONE));
    verify(p + page, &exe, 2 * page, "---p", "/hv_maps");
    verify(p + 2 * page, &exe, 3 * page, "r--p", "/hv_maps");
    assert(mmap(p + page, page, PROT_READ, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == p + page);
    verify(p + page, &empty, 0, "r--p", NULL);
    assert(!munmap(p, 2 * page));
    char *shared = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, other, page);
    assert(shared != MAP_FAILED && !close(other));
    assert(!munmap(shared, page));
    verify(shared + page, &tmp, 2 * page, "rw-s", "/memfd:maps\\012probe (deleted)");
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        verify(p + 2 * page, &exe, 3 * page, "r--p", "/hv_maps");
        verify(shared + page, &tmp, 2 * page, "rw-s", "/memfd:maps\\012probe (deleted)");
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
    char *target = mmap(NULL, page, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(target != MAP_FAILED);
    assert(mremap(p + 2 * page, page, page, MREMAP_FIXED | MREMAP_MAYMOVE, target) == target);
    verify(target, &exe, 3 * page, "r--p", "/hv_maps");
    assert(!munmap(shared + page, page) && !munmap(target, page));
    return 0;
}
