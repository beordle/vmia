#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static void expect_unlocked(int fd, int command, struct flock query) {
    struct flock original = query;
    require(!fcntl(fd, command, &query), "query without conflicting lock");
    if (query.l_pid != original.l_pid)
        fprintf(stderr, "query changed input l_pid from %d to %d\n", original.l_pid, query.l_pid);
    require(query.l_type == F_UNLCK && query.l_whence == original.l_whence && query.l_start == original.l_start &&
            query.l_len == original.l_len && query.l_pid == original.l_pid, "unlocked result preserves input fields");
}

static void check_output_permissions(int fd) {
    long page = sysconf(_SC_PAGESIZE);
    require(page > 0, "lookup page size");
    char *memory = mmap(NULL, (size_t)page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(memory != MAP_FAILED, "map query pages");
    struct flock *query = (struct flock *)(memory + page - offsetof(struct flock, l_start));
    *query = (struct flock){.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_len = 1, .l_pid = 37};
    require(!mprotect(memory + page, (size_t)page, PROT_READ), "protect tail of query");
    require(fcntl(fd, F_GETLK, query) == -1 && errno == EFAULT, "full query needs writable output");
    require(!munmap(memory, (size_t)page * 2), "unmap query pages");
}

static void check_conflict(int fd, struct flock query) {
    pid_t parent = getpid();
    pid_t child = fork();
    require(child >= 0, "fork query observer");
    if (!child) {
        expect_unlocked(fd, F_GETLK, query);
        query.l_type = F_WRLCK;
        require(!fcntl(fd, F_GETLK, &query), "query conflicting lock");
        require(query.l_type == F_RDLCK && query.l_whence == SEEK_SET && query.l_start == 22 &&
                query.l_len == 17 && query.l_pid == parent, "conflict reports normalized range and guest owner");
        _exit(0);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "child query checks");
}

static void check_file(const char *directory) {
    char path[128];
    snprintf(path, sizeof(path), "%s/vmia-lock-query.XXXXXX", directory);
    int fd = mkstemp(path);
    require(fd >= 0, "create query file");
    require(!unlink(path), "unlink query file");
    require(!ftruncate(fd, 256) && lseek(fd, 17, SEEK_SET) == 17, "set file size and position");
    struct flock relative = {.l_type = F_RDLCK, .l_whence = SEEK_CUR, .l_start = 5,
                             .l_len = 17, .l_pid = 0x12345678};
    expect_unlocked(fd, F_GETLK, relative);
    expect_unlocked(fd, F_OFD_GETLK,
                    (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = -16, .l_len = -4});
    require(!fcntl(fd, F_SETLK, &relative), "lock relative range");
    check_conflict(fd, relative);
    check_output_permissions(fd);
    require(!close(fd), "close query file");
}

int main(void) {
    check_file("/tmp");
    check_file("/dev/shm");
    puts("record lock queries preserved input fields and reported conflicting owners");
    return 0;
}
