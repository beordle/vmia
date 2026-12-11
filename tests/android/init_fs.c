#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/nsfs.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #x, errno); exit(1); } } while (0)

static int is_shared_mount(const char *path) {
    FILE *mountinfo = fopen("/proc/self/mountinfo", "r");
    CHECK(mountinfo);
    char pattern[160];
    snprintf(pattern, sizeof(pattern), " / %s ", path);
    int shared = -1;
    char *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, mountinfo) >= 0) {
        if (!strstr(line, pattern)) continue;
        const char *separator = strstr(line, " - ");
        const char *tag = strstr(line, " shared:");
        CHECK(separator);
        shared = tag && tag < separator;
        break;
    }
    free(line);
    fclose(mountinfo);
    CHECK(shared >= 0);
    return shared;
}

static void check_cpu_inventory(void) {
    cpu_set_t affinity;
    CHECK(!sched_getaffinity(0, sizeof(affinity), &affinity) && CPU_COUNT(&affinity) > 0);
    DIR *cpus = opendir("/sys/devices/system/cpu");
    CHECK(cpus);
    struct dirent *entry;
    int online_directories = 0;
    while ((entry = readdir(cpus))) {
        if (strncmp(entry->d_name, "cpu", 3) || entry->d_name[3] < '0' || entry->d_name[3] > '9') continue;
        char *end;
        unsigned long cpu = strtoul(entry->d_name + 3, &end, 10);
        if (*end || cpu >= CPU_SETSIZE || !CPU_ISSET((int)cpu, &affinity)) continue;
        struct stat status;
        CHECK(!fstatat(dirfd(cpus), entry->d_name, &status, 0) && S_ISDIR(status.st_mode));
        ++online_directories;
    }
    CHECK(!closedir(cpus) && online_directories == CPU_COUNT(&affinity));
}

int main(void) {
    check_cpu_inventory();
    int nsfd = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
    CHECK(nsfd >= 0 && ioctl(nsfd, NS_GET_NSTYPE) == CLONE_NEWNS);
    char ns_link[64] = {0};
    CHECK(readlink("/proc/self/ns/mnt", ns_link, sizeof(ns_link) - 1) > 0 && !strncmp(ns_link, "mnt:[", 5));
    CHECK(!close(nsfd));
    char mountpoint[] = "/dev/.vmia-mount-XXXXXX";
    CHECK(mkdtemp(mountpoint));
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/socket", mountpoint);
    int socket_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(socket_fd >= 0 && !bind(socket_fd, (struct sockaddr *)&address, sizeof(address)));
    int path_fd = open(address.sun_path, O_PATH | O_NOFOLLOW);
    CHECK(path_fd >= 0);
    CHECK(syscall(SYS_fchmod, path_fd, 0600) < 0 && errno == EBADF);
    char fd_name[64];
    snprintf(fd_name, sizeof(fd_name), "/proc/self/fd/%d", path_fd);
    CHECK(!syscall(SYS_fchmodat, AT_FDCWD, fd_name, 0666));
    struct stat socket_stat;
    CHECK(!stat(address.sun_path, &socket_stat) && S_ISSOCK(socket_stat.st_mode) && (socket_stat.st_mode & 0777) == 0666);
    CHECK(!close(path_fd) && !close(socket_fd) && !unlink(address.sun_path));
    const char value[] = "u:object_r:default_prop:s0";
    const char key[] = "security.selinux";
    char buf[128];
    char backing[128], alias[128];
    snprintf(backing, sizeof(backing), "%s/backing", mountpoint);
    snprintf(alias, sizeof(alias), "%s-alias", mountpoint);
    int backing_fd = open(backing, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(backing_fd >= 0);
    CHECK(!fsetxattr(backing_fd, key, value, sizeof(value), 0));
    CHECK(flistxattr(backing_fd, buf, sizeof(buf)) == sizeof(key) && !memcmp(buf, key, sizeof(key)));
    CHECK(!close(backing_fd));
    CHECK(!symlink(mountpoint, alias));
    CHECK(mount("none", alias, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0750,uid=1000,gid=1001") == 0);
    CHECK(access(backing, F_OK) < 0 && errno == ENOENT);
    struct stat st;
    struct statfs fs;
    CHECK(!stat(mountpoint, &st) && (st.st_mode & 0777) == 0750 && st.st_uid == 1000 && st.st_gid == 1001);
    CHECK(!statfs(mountpoint, &fs) && fs.f_type == 0x01021994);
    CHECK(!mount(NULL, mountpoint, NULL, MS_SHARED | MS_REC, NULL));
    CHECK(is_shared_mount(mountpoint));
    char nested[128];
    snprintf(nested, sizeof(nested), "%s/nested", mountpoint);
    CHECK(!mkdir(nested, 0700));
    CHECK(!mount("none", nested, "tmpfs", 0, NULL));
    CHECK(is_shared_mount(nested));
    CHECK(!mount(NULL, mountpoint, NULL, MS_PRIVATE | MS_REC, NULL));
    CHECK(!is_shared_mount(mountpoint) && !is_shared_mount(nested));
    CHECK(!umount2(nested, 0));
    CHECK(!rmdir(nested));
    char old_name[128], new_name[128];
    snprintf(old_name, sizeof(old_name), "%s/original", mountpoint);
    snprintf(new_name, sizeof(new_name), "%s/renamed", mountpoint);
    int fd = open(old_name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(!fsetxattr(fd, key, value, sizeof(value), XATTR_CREATE));
    CHECK(fsetxattr(fd, key, value, sizeof(value), XATTR_CREATE) < 0 && errno == EEXIST);
    CHECK(!rename(old_name, new_name));
    CHECK(getxattr(new_name, key, buf, sizeof(buf)) == sizeof(value) && !memcmp(buf, value, sizeof(value)));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(fgetxattr(fd, key, buf, sizeof(buf)) == sizeof(value) && !memcmp(buf, value, sizeof(value)));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!unlink(new_name));
    CHECK(fgetxattr(fd, key, NULL, 0) == sizeof(value));
    CHECK(!fremovexattr(fd, key));
    CHECK(fgetxattr(fd, key, NULL, 0) < 0 && errno == ENODATA);
    int dir = open(mountpoint, O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    CHECK(umount2(mountpoint, 0) < 0 && errno == EBUSY);
    CHECK(!umount2(mountpoint, MNT_DETACH));
    CHECK(!fstat(fd, &st) && S_ISREG(st.st_mode));
    int after_detach = openat(dir, "still-mounted", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(after_detach >= 0);
    CHECK(!close(after_detach));
    CHECK(!close(dir));
    CHECK(getxattr(backing, key, NULL, 0) == sizeof(value));
    CHECK(!close(fd));
    for (int i = 0; i < 32; ++i) {
        CHECK(!mount("none", mountpoint, "tmpfs", 0, NULL));
        CHECK(!umount2(mountpoint, MNT_DETACH));
    }
    CHECK(!mount("none", mountpoint, "tmpfs", 0, NULL));
    CHECK(!chdir(mountpoint));
    CHECK(umount2(mountpoint, 0) < 0 && errno == EBUSY);
    CHECK(!umount2(mountpoint, MNT_DETACH));
    CHECK(!mkdir("after-detach", 0700));
    CHECK(!chdir(".."));
    CHECK(!stat("after-detach", &st) && S_ISDIR(st.st_mode));
    CHECK(!chdir("/"));
    CHECK(!unlink(backing));
    CHECK(!unlink(alias));
    CHECK(!rmdir(mountpoint));
    puts("init filesystems: tmpfs and inode xattrs passed");
}
