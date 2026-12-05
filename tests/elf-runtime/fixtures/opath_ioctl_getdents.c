#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int check(int passed, const char *operation) {
    if (passed) return 0;
    fprintf(stderr, "%s failed (errno %d)\n", operation, errno);
    return 1;
}

static int check_path_ioctls(int fd) {
    int enabled = 1;
    int failed = check(ioctl(fd, FIONBIO, &enabled) == -1 && errno == EBADF, "FIONBIO on path FD");
    failed |= check(ioctl(fd, FIONBIO, (void *)NULL) == -1 && errno == EBADF, "path FD before ioctl pointer");
    failed |= check(ioctl(fd, FIOCLEX, 0) == -1 && errno == EBADF, "FIOCLEX on path FD");
    failed |= check(fcntl(fd, F_GETFD) == 0, "path FD flag after FIOCLEX");
    failed |= check(!fcntl(fd, F_SETFD, FD_CLOEXEC), "allowed fcntl on path FD");
    failed |= check(ioctl(fd, FIONCLEX, 0) == -1 && errno == EBADF, "FIONCLEX on path FD");
    failed |= check(fcntl(fd, F_GETFD) == FD_CLOEXEC, "path FD flag after FIONCLEX");
    failed |= check(ioctl(fd, 0, 0) == -1 && errno == EBADF, "unknown ioctl on path FD");
    return failed;
}

static int check_path_dirents(int fd) {
    char buffer[256];
    int failed = check(syscall(SYS_getdents64, fd, buffer, sizeof(buffer)) == -1 && errno == EBADF,
                       "getdents64 on path FD");
#ifdef SYS_getdents
    failed |= check(syscall(SYS_getdents, fd, buffer, sizeof(buffer)) == -1 && errno == EBADF,
                    "getdents on path FD");
#endif
    failed |= check(syscall(SYS_getdents64, fd, (void *)NULL, sizeof(buffer)) == -1 && errno == EBADF,
                    "path FD before directory output pointer");
    return failed;
}

int main(void) {
    char file[] = "/dev/shm/vmia-path-ioctl.XXXXXX";
    int regular = mkstemp(file);
    if (check(regular >= 0, "open file")) return 1;
    int path_file = open(file, O_PATH);
    int path_device = open("/dev/null", O_PATH);
    int path_dir = open("/dev/shm", O_PATH | O_DIRECTORY);
    int directory = open("/dev/shm", O_RDONLY | O_DIRECTORY);
    if (check(path_file >= 0 && path_device >= 0 && path_dir >= 0 && directory >= 0, "open paths and directory"))
        return 1;

    int failed = check_path_ioctls(path_device);
    failed |= check_path_ioctls(path_file);
    failed |= check_path_dirents(path_file);
    failed |= check_path_dirents(path_dir);

    struct stat st;
    char byte;
    failed |= check(!fstat(path_device, &st) && S_ISCHR(st.st_mode), "stat path to character device");
    failed |= check(fcntl(path_device, F_GETFL) == O_PATH, "devfs preserves O_PATH");
    failed |= check(read(path_device, &byte, 1) == -1 && errno == EBADF, "read on device path FD");
    failed |= check(!fstat(path_file, &st) && S_ISREG(st.st_mode), "stat path to file");
    failed |= check(!fstat(path_dir, &st) && S_ISDIR(st.st_mode), "stat path to directory");
    failed |= check(!fstatat(path_dir, file + sizeof("/dev/shm/") - 1, &st, 0) && S_ISREG(st.st_mode),
                    "lookup relative to path FD");
    char buffer[256];
    failed |= check(syscall(SYS_getdents64, regular, buffer, sizeof(buffer)) == -1 && errno == ENOTDIR,
                    "getdents64 on an opened regular file");
    failed |= check(syscall(SYS_getdents64, directory, buffer, sizeof(buffer)) > 0, "read opened directory");
    int enabled = 1;
    failed |= check(!ioctl(regular, FIONBIO, &enabled), "FIONBIO on an opened regular file");
    int flags = fcntl(regular, F_GETFL);
    failed |= check(flags >= 0 && (flags & O_NONBLOCK), "FIONBIO set O_NONBLOCK");
    failed |= check(!ioctl(regular, FIOCLEX, 0) && fcntl(regular, F_GETFD) == FD_CLOEXEC &&
                    !ioctl(regular, FIONCLEX, 0) && fcntl(regular, F_GETFD) == 0,
                    "ioctl descriptor flags on an opened regular file");
    failed |= check(!close(directory) && !close(path_dir) && !close(path_device) &&
                    !close(path_file) && !close(regular) && !unlink(file), "close file and directory");
    if (failed) return 1;
    puts("O_PATH kept path operations and rejected ioctl and getdents");
    return 0;
}
