// Run natively on Linux first and on a Linux overlay or a writable Windows host mount.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "links:%d %s (%s)\n", __LINE__, #test, strerror(errno)); return 1; } } while (0)

int main(void) {
    CHECK(mkdir("sub", 0755) == 0);
    int fd = open("sub/file", O_WRONLY | O_CREAT | O_EXCL, 0644);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4 && !close(fd));
    CHECK(!symlink("sub", "dir"));
    CHECK(!symlink("dir/file", "ref"));
    struct stat st;
    CHECK(!lstat("ref", &st) && S_ISLNK(st.st_mode) && st.st_size == 8);
    CHECK(!stat("ref", &st) && S_ISREG(st.st_mode));
    CHECK(symlink("bad", "ref") == -1 && errno == EEXIST);
    char bytes[32] = {0};
    CHECK(readlink("ref", bytes, 3) == 3 && !memcmp(bytes, "dir", 3));
    CHECK(open("ref", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
    fd = open("ref", O_RDONLY);
    CHECK(fd >= 0 && read(fd, bytes, 4) == 4 && !memcmp(bytes, "data", 4) && !close(fd));
    CHECK(!rename("ref", "moved") && !unlink("dir"));
    CHECK(stat("moved", &st) == -1 && errno == ENOENT);
    CHECK(!symlink("moved", "dir"));
    CHECK(stat("dir", &st) == -1 && errno == ELOOP);
    DIR *dir = opendir(".");
    CHECK(dir);
    int links = 0;
    for (struct dirent *e; (e = readdir(dir));)
        if ((!strcmp(e->d_name, "dir") || !strcmp(e->d_name, "moved")) && e->d_type == DT_LNK) ++links;
    CHECK(!closedir(dir) && links == 2);
    CHECK(!unlink("dir") && !unlink("moved") && !unlink("sub/file") && !rmdir("sub"));
    puts("Guest symbolic links passed");
    return 0;
}
