// A thread mounts and unmounts a tmpfs over and over while another opens files by a directory
// descriptor, plainly and with openat2's RESOLVE_BENEATH. An open lets go of the process's locks
// where it may wait (a FIFO's open, core/fd/files.h, KernelPath), and the mount table's entries
// move under it meanwhile: the open must find its mount again, not use where it was (the worker
// once let go of a node through another mount's file system and crashed). The host kernel runs it
// natively too (where a scoped lookup that a mount raced may answer EAGAIN). Prints PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile int done;
static char target[64];
static const char *failure;

static void *mounter(void *argument) {
    (void)argument;
    while (!done) {
        if (mount("tmpfs", target, "tmpfs", 0, "")) failure = "mount";
        else if (umount(target)) failure = "umount";
        if (failure) break;
    }
    return NULL;
}

int main(void) {
    char dir[] = "/tmp/mount-race-XXXXXX";
    strcpy(target, "/tmp/mount-race-tmpfs-XXXXXX");
    if (!mkdtemp(dir) || !mkdtemp(target)) return perror("mkdtemp"), 1;
    char path[128];
    snprintf(path, sizeof(path), "%s/sub", dir);
    if (mkdir(path, 0755)) return perror("mkdir"), 1;
    snprintf(path, sizeof(path), "%s/file", dir);
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) return perror("open"), 1;
    close(fd);
    int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) return perror("open dir"), 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, mounter, NULL)) return perror("pthread_create"), 1;
    struct {
        uint64_t flags, mode, resolve;
    } how = {O_RDONLY, 0, 0x08 /* RESOLVE_BENEATH */};
    int error = 0;
    for (int i = 0; i < 5000 && !failure && !error; ++i) {
        fd = openat(dirfd, "sub/../file", O_RDONLY);
        if (fd < 0) error = errno;
        else close(fd);
        fd = (int)syscall(SYS_openat2, dirfd, "sub/../file", &how, sizeof(how));
        // Linux may answer EAGAIN: a mount changed the table while the scoped lookup ran.
        if (fd < 0 && errno != ENOSYS && errno != EAGAIN) error = errno;
        else if (fd >= 0) close(fd);
        fd = openat(dirfd, "made", O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0) error = errno;
        else close(fd);
    }
    done = 1;
    pthread_join(thread, NULL);
    unlinkat(dirfd, "made", 0);
    unlinkat(dirfd, "file", 0);
    unlinkat(dirfd, "sub", AT_REMOVEDIR);
    rmdir(dir);
    rmdir(target);
    if (failure) return printf("%s failed: %s\n", failure, strerror(errno)), 1;
    if (error) return printf("open failed: %s\n", strerror(error)), 1;
    puts("PASSED");
    return 0;
}
