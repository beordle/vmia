#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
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
    char parent[64];
    char child[64];
    int parent_dir;
    int changed[2];
    int checked[2];
} SharedFs;

static void expect_cwd(const char *expected) {
    char path[4096];
    assert(getcwd(path, sizeof(path)) && strcmp(path, expected) == 0);
}

static void expect_exit(pid_t child, int code) {
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static void *sibling(void *argument) {
    SharedFs *fs = argument;
    char byte;
    assert(read(fs->changed[0], &byte, 1) == 1);
    expect_cwd(fs->child);
    assert(fcntl(fs->parent_dir, F_GETFD) >= 0);
    assert(umask(0027) == 0077);
    assert(fchdir(fs->parent_dir) == 0);
    assert(write(fs->checked[1], "x", 1) == 1);
    return NULL;
}

static int share_fs(void *argument) {
    SharedFs *fs = argument;
    expect_cwd(fs->parent);
    assert(close(fs->parent_dir) == 0);
    int dir = open(fs->child, O_RDONLY | O_DIRECTORY);
    assert(dir >= 0 && fchdir(dir) == 0 && close(dir) == 0);
    assert(umask(0077) == 0022);
    char byte;
    assert(write(fs->changed[1], "x", 1) == 1);
    assert(read(fs->checked[0], &byte, 1) == 1);
    expect_cwd(fs->parent);
    assert(umask(0077) == 0027);
    return 19;
}

static int fork_from_shared_fs(void *argument) {
    SharedFs *fs = argument;
    assert(chdir(fs->child) == 0 && umask(0077) == 0022);
    pid_t child = fork();
    if (child < 0) perror("fork from CLONE_FS child");
    assert(child >= 0);
    if (!child) {
        expect_cwd(fs->child);
        assert(umask(0027) == 0077);
        assert(chdir(fs->parent) == 0);
        _exit(23);
    }
    expect_exit(child, 23);
    expect_cwd(fs->child);
    assert(umask(0077) == 0077);
    return 19;
}

int main(int argc, char **argv) {
    assert(argc == 1 || (argc == 2 && !strcmp(argv[1], "fork")));
    char scratch[] = "/tmp/vmia-clone-fs-XXXXXX";
    assert(mkdtemp(scratch));
    SharedFs fs;
    snprintf(fs.parent, sizeof(fs.parent), "%s", scratch);
    snprintf(fs.child, sizeof(fs.child), "%s/child", scratch);
    int original_dir = open(".", O_RDONLY | O_DIRECTORY);
    assert(original_dir >= 0 && mkdir(fs.child, 0700) == 0 && chdir(fs.parent) == 0);
    fs.parent_dir = open(".", O_RDONLY | O_DIRECTORY);
    assert(fs.parent_dir >= 0);
    mode_t original_mask = umask(0022);
    void *stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack != MAP_FAILED);
    pthread_t thread;
    if (argc == 1) {
        assert(pipe(fs.changed) == 0 && pipe(fs.checked) == 0);
        assert(pthread_create(&thread, NULL, sibling, &fs) == 0);
    }
    pid_t child = clone(argc == 1 ? share_fs : fork_from_shared_fs, (char *)stack + STACK_SIZE,
                        CLONE_VM | CLONE_VFORK | CLONE_FS | SIGCHLD, &fs);
    if (child < 0) perror("clone with CLONE_FS");
    assert(child > 0);
    expect_exit(child, 19);
    if (argc == 1) {
        assert(pthread_join(thread, NULL) == 0);
        assert(close(fs.changed[0]) == 0 && close(fs.changed[1]) == 0);
        assert(close(fs.checked[0]) == 0 && close(fs.checked[1]) == 0);
    }
    expect_cwd(argc == 1 ? fs.parent : fs.child);
    assert(umask(original_mask) == 0077);
    assert(close(fs.parent_dir) == 0 && fchdir(original_dir) == 0 && close(original_dir) == 0);
    assert(rmdir(fs.child) == 0 && rmdir(fs.parent) == 0 && munmap(stack, STACK_SIZE) == 0);
    puts(argc == 1 ? "CLONE_FS shares cwd and umask with private FD slots"
                   : "fork copies cwd and umask from the active CLONE_FS context");
    return 0;
}
