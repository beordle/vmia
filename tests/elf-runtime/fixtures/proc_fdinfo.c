// An fdinfo file observes the current descriptor in its slot without keeping it open.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int listed(const char *name) {
    DIR *directory = opendir("/proc/self/fdinfo");
    if (!directory) return 0;
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(directory))) {
        if (!strcmp(entry->d_name, name)) {
            found = entry->d_type == DT_REG;
            break;
        }
    }
    closedir(directory);
    return found;
}

static int check_info(int info, int target, unsigned required, unsigned forbidden) {
    struct stat status;
    if (fstat(target, &status) < 0) return fail("fstat target");
    char text[256];
    ssize_t size = read(info, text, sizeof(text) - 1);
    if (size < 0) return fail("read fdinfo");
    text[size] = 0;
    printf("fdinfo for %d\n%s", target, text);
    unsigned flags;
    unsigned long long inode;
    int mount;
    const char *flag_line = strstr(text, "flags:\t");
    const char *inode_line = strstr(text, "ino:\t");
    const char *mount_line = strstr(text, "mnt_id:\t");
    if (strncmp(text, "pos:\t0\n", 7) || !flag_line || sscanf(flag_line, "flags:\t%o", &flags) != 1 ||
        !inode_line || sscanf(inode_line, "ino:\t%llu", &inode) != 1 || inode != status.st_ino ||
        !mount_line || sscanf(mount_line, "mnt_id:\t%d", &mount) != 1 || mount <= 0 ||
        (flags & O_ACCMODE) != O_WRONLY || (flags & required) != required || (flags & forbidden))
        return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 1 && argc != 2) return 2;
    int original[2], replacement[2];
    if (pipe2(original, O_CLOEXEC) || pipe2(replacement, O_CLOEXEC)) return fail("pipe2");
    char name[24], path[64];
    snprintf(name, sizeof(name), "%d", original[1]);
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", name);
    if (!listed(name)) return fail("list fdinfo");
    struct stat info_stat;
    if (lstat(path, &info_stat) || !S_ISREG(info_stat.st_mode) || (info_stat.st_mode & 0777) != 0444 ||
        info_stat.st_size != 0)
        return fail("lstat fdinfo");
    int reader = open(path, O_RDONLY), unread = open(path, O_RDONLY);
    if (reader < 0 || unread < 0) return fail("open fdinfo");
    if (fstat(reader, &info_stat) || (info_stat.st_mode & 0777) != 0444) return fail("fstat fdinfo");
    if (argc == 2) {
        puts("ready: unread fdinfo");
        fflush(stdout);
        while (access(argv[1], F_OK)) usleep(10000);
    }

    // The first read sees a flag set after open, including the original FD's CLOEXEC.
    if (fcntl(original[1], F_SETFL, O_NONBLOCK) || check_info(reader, original[1], O_NONBLOCK | O_CLOEXEC, 0))
        return 1;
    if (close(original[1])) return fail("close original writer");
    char byte;
    if (read(unread, &byte, 1) != -1 || errno != ENOENT) return fail("read fdinfo without a live source");
    if (lstat(path, &info_stat) != -1 || errno != ENOENT) return fail("lookup fdinfo without a live source");
    if (read(original[0], &byte, 1) != 0) return fail("EOF with fdinfo open");

    // Reusing the source slot gives an existing unread fdinfo a different inode and flags.
    if (dup2(replacement[1], original[1]) != original[1]) return fail("reuse descriptor slot");
    if (check_info(unread, original[1], 0, O_NONBLOCK | O_CLOEXEC)) return 1;
    puts("fdinfo observed the reused slot and did not hold the old writer");
    return 0;
}
