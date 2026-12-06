#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { STACK_SIZE = 64 * 1024 };

typedef struct {
    char file[64];
    const char *cwd;
    int fd;
    int removed;
    int shared;
} Files;

static int lists_fd(const char *directory, int fd) {
    char name[32];
    snprintf(name, sizeof(name), "%d", fd);
    DIR *dir = opendir(directory);
    assert(dir);
    int found = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (!strcmp(entry->d_name, name)) found = 1;
    assert(closedir(dir) == 0);
    return found;
}

static void expect_link(const char *name, const char *target) {
    char path[4096];
    ssize_t count = readlink(name, path, sizeof(path));
    if (count < 0) perror(name);
    assert(count == (ssize_t)strlen(target) && !memcmp(path, target, (size_t)count));
}

static void check_fd(const Files *files, int fd) {
    char link[64], info[64], contents[256];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    snprintf(info, sizeof(info), "/proc/self/fdinfo/%d", fd);
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    expect_link(link, files->file);
    int reader = open(info, O_RDONLY);
    assert(reader >= 0);
    ssize_t count = read(reader, contents, sizeof(contents) - 1);
    assert(count > 0 && close(reader) == 0);
    contents[count] = 0;
    assert(strstr(contents, "pos:\t3\n"));
    const char *flags = strstr(contents, "flags:\t");
    assert(flags && (strtoul(flags + strlen("flags:\t"), NULL, 8) & O_CLOEXEC));
    assert(lists_fd("/proc/self/fd", fd) && lists_fd("/proc/self/fdinfo", fd));
}

static int inspect(void *argument) {
    const Files *files = argument;
    int alias = fcntl(files->fd, F_DUPFD_CLOEXEC, 128);
    assert(alias >= 128 && close(files->removed) == 0);
    if (files->shared) check_fd(files, alias);
    assert(chdir(files->cwd) == 0);
    expect_link("/proc/self/cwd", files->cwd);
    if (!files->shared) check_fd(files, alias);
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", files->removed);
    struct stat status;
    assert(lstat(link, &status) == -1 && errno == ENOENT);
    assert(!lists_fd("/proc/self/fd", files->removed) && !lists_fd("/proc/self/fdinfo", files->removed));
    assert(close(alias) == 0);
    return 19;
}

int main(int argc, char **argv) {
    assert(argc == 1 || (argc == 2 && !strcmp(argv[1], "shared")));
    char initial[4096], scratch[] = "/tmp/vmia-inline-procfs-XXXXXX";
    assert(getcwd(initial, sizeof(initial)) && mkdtemp(scratch));
    Files files = {.cwd = scratch, .shared = argc == 2};
    snprintf(files.file, sizeof(files.file), "%s/file-XXXXXX", scratch);
    files.fd = mkstemp(files.file);
    assert(files.fd >= 0 && write(files.fd, "abc", 3) == 3);
    files.removed = fcntl(files.fd, F_DUPFD_CLOEXEC, 64);
    assert(files.removed >= 64);
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    int flags = CLONE_VM | CLONE_VFORK | SIGCHLD;
    if (files.shared) flags |= CLONE_FILES;
    pid_t child = clone(inspect, (char *)stack + STACK_SIZE, flags, &files);
    if (child < 0) perror(files.shared ? "clone with CLONE_FILES" : "clone with private files");
    assert(child > 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 19);
    expect_link("/proc/self/cwd", initial);
    if (files.shared) assert(fcntl(files.removed, F_GETFD) == -1 && errno == EBADF);
    else {
        check_fd(&files, files.removed);
        assert(close(files.removed) == 0);
    }
    assert(close(files.fd) == 0 && unlink(files.file) == 0 && rmdir(scratch) == 0 && munmap(stack, STACK_SIZE) == 0);
    puts(files.shared ? "procfs follows shared FD slots and private cwd in a clone child"
                      : "procfs follows private FD slots and cwd in a clone child");
    return 0;
}
