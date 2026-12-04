#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *message) {
    if (condition) return;
    fprintf(stderr, "%s (errno=%d)\n", message, errno);
    exit(1);
}

static void expect_error(long result, int error, const char *operation) {
    int actual = errno;
    if (result == -1 && actual == error) return;
    fprintf(stderr, "%s: result=%ld, errno=%d, expected errno=%d\n",
            operation, result, actual, error);
    exit(1);
}

static void write_file(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    require(fd >= 0, path);
    size_t length = strlen(value);
    require(write(fd, value, length) == (ssize_t)length, path);
    require(close(fd) == 0, path);
}

static void expect_contents(const char *path, const char *value) {
    char buffer[64];
    int fd = open(path, O_RDONLY);
    require(fd >= 0, path);
    ssize_t length = read(fd, buffer, sizeof(buffer));
    require(length == (ssize_t)strlen(value) && !memcmp(buffer, value, (size_t)length), path);
    require(close(fd) == 0, path);
}

static void expect_link(const char *path, const char *target) {
    char buffer[4096];
    ssize_t length = readlink(path, buffer, sizeof(buffer));
    require(length == (ssize_t)strlen(target) && !memcmp(buffer, target, (size_t)length), path);
}

static void expect_directory(const char *path) {
    struct stat st;
    require(lstat(path, &st) == 0 && S_ISDIR(st.st_mode), path);
}

static void expect_absent(const char *path) {
    struct stat st;
    expect_error(lstat(path, &st), ENOENT, path);
}

static long rename_noreplace(const char *source, const char *target) {
    return syscall(SYS_renameat2, AT_FDCWD, source, AT_FDCWD, target, RENAME_NOREPLACE);
}

static void check_trailing_slashes(void) {
    write_file("file", "keep file");
    require(symlink("file", "file-link") == 0, "create file link");
    expect_error(unlink("file-link//"), ENOTDIR, "unlink file link with slash");
    expect_contents("file", "keep file");
    expect_link("file-link", "file");

    require(mkdir("dir", 0700) == 0, "create directory");
    require(symlink("dir", "dir-link") == 0, "create directory link");
    expect_error(unlink("dir-link/"), ENOTDIR, "unlink directory link with slash");
    expect_error(rmdir("dir-link/"), ENOTDIR, "rmdir directory link with slash");
    expect_error(rename("dir-link/", "moved"), ENOTDIR, "rename directory link with slash");
    expect_directory("dir");
    expect_link("dir-link", "dir");
    expect_absent("moved");

    require(mkdir("source-dir", 0700) == 0, "create source directory");
    expect_error(rename("source-dir", "dir-link/"), ENOTDIR, "rename onto directory link with slash");
    expect_directory("source-dir");
    expect_directory("dir");
    expect_link("dir-link", "dir");
    expect_error(rename("file", "missing-dir/"), ENOTDIR, "rename file to missing path with slash");
    expect_absent("missing-dir");
    expect_contents("file", "keep file");

    expect_error(unlink("dir/"), EISDIR, "unlink real directory with slash");
    require(mkdir("dir/child", 0700) == 0, "create nested directory");
    require(rename("dir-link/child/", "dir-link/renamed/") == 0, "rename through a parent link");
    expect_absent("dir/child");
    expect_directory("dir/renamed");
    require(rmdir("dir-link/renamed/") == 0, "rmdir real directory through a parent link");
    expect_absent("dir/renamed");
    require(unlink("file-link") == 0, "unlink link without slash");
    expect_absent("file-link");
    expect_contents("file", "keep file");
    puts("trailing slash mutations passed");
}

static void check_noreplace(void) {
    write_file("source", "source contents");
    write_file("existing", "existing contents");
    expect_error(rename_noreplace("source", "existing"), EEXIST, "no-replace onto existing file");
    expect_contents("source", "source contents");
    expect_contents("existing", "existing contents");
    expect_error(rename_noreplace("source", "source"), EEXIST, "no-replace onto the same name");

    require(symlink("absent-target", "dangling") == 0, "create dangling destination");
    expect_error(rename_noreplace("source", "dangling"), EEXIST, "no-replace onto dangling link");
    expect_contents("source", "source contents");
    expect_link("dangling", "absent-target");
    expect_absent("absent-target");

    require(rename_noreplace("source", "new-name") == 0, "no-replace onto a free name");
    expect_absent("source");
    expect_contents("new-name", "source contents");
    expect_contents("existing", "existing contents");
    puts("no-replace rename passed");
}

static void check_dot_components(void) {
    require(mkdir("walk", 0700) == 0, "create path fixture");
    require(mkdir("walk/tree", 0700) == 0, "create tree");
    require(mkdir("walk/tree/nested", 0700) == 0, "create nested directory");
    write_file("walk/wanted", "outer file");
    write_file("walk/tree/wanted", "tree file");
    require(symlink("wanted", "walk/to-file") == 0, "link to a regular file");
    require(symlink("absent", "walk/dangling") == 0, "link to a missing file");
    require(symlink("loop", "walk/loop") == 0, "create link loop");
    require(symlink("tree/nested", "walk/jump") == 0, "link to a directory");
    require(symlink("../wanted", "walk/tree/via-up") == 0, "link target starting at parent");
    require(symlink("jump/../wanted", "walk/via-jump") == 0, "link target with parent traversal");
    require(symlink("absent/../wanted", "walk/via-missing") == 0, "link target through a missing entry");
    require(symlink("to-file/../wanted", "walk/via-file") == 0, "link target through a regular file");

    expect_error(open("walk/absent/../wanted", O_RDONLY), ENOENT, "missing prefix before parent");
    expect_error(open("walk/absent/child/../wanted", O_RDONLY), ENOENT, "missing ancestor before parent");
    expect_error(open("walk/wanted/../wanted", O_RDONLY), ENOTDIR, "regular file before parent");
    expect_error(open("walk/to-file/../wanted", O_RDONLY), ENOTDIR, "linked regular file before parent");
    expect_error(open("walk/dangling/../wanted", O_RDONLY), ENOENT, "dangling link before parent");
    expect_error(open("walk/loop/../wanted", O_RDONLY), ELOOP, "link loop before parent");
    expect_error(open("/etc/passwd/absent/../passwd", O_RDONLY), ENOTDIR, "regular packed ancestor before parent");
    expect_error(open("walk/via-missing", O_RDONLY), ENOENT, "missing prefix in link target");
    expect_error(open("walk/via-file", O_RDONLY), ENOTDIR, "regular file in link target");
    expect_error(open("walk/wanted/./../wanted", O_RDONLY), ENOTDIR, "regular file before dot");
    expect_contents("walk/tree/../wanted", "outer file");
    expect_contents("./walk/wanted", "outer file");
    expect_contents("walk/tree/via-up", "outer file");
    expect_contents("walk/jump/../wanted", "tree file");
    expect_contents("walk/jump//../..//wanted", "outer file");
    expect_contents("walk/via-jump", "tree file");

    int dir = open("walk", O_RDONLY | O_DIRECTORY);
    require(dir >= 0, "open directory descriptor");
    expect_error(openat(dir, "absent/../wanted", O_RDONLY), ENOENT, "missing prefix relative to dirfd");
    expect_error(openat(dir, "to-file/../wanted", O_RDONLY), ENOTDIR, "linked file relative to dirfd");
    struct stat st;
    require(fstatat(dir, "tree/nested/../../to-file", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISLNK(st.st_mode), "preserve final no-follow");
    require(close(dir) == 0, "close directory descriptor");
    dir = open("/etc", O_RDONLY | O_DIRECTORY);
    require(dir >= 0, "open packed directory descriptor");
    int file = openat(dir, "../etc/passwd", O_RDONLY);
    require(file >= 0, "leave a packed directory with a leading parent");
    require(close(file) == 0 && close(dir) == 0, "close packed descriptors");

    expect_error(open("walk/absent/../new-file", O_WRONLY | O_CREAT, 0600), ENOENT, "create through missing prefix");
    expect_error(unlink("walk/absent/../wanted"), ENOENT, "unlink through missing prefix");
    expect_error(rename("walk/wanted", "walk/to-file/../new-name"), ENOTDIR, "rename through linked file");
    expect_error(rename("walk/tree/nested/..", "walk/new-name"), EBUSY, "rename terminal parent");
    expect_error(rmdir("walk/tree/nested/.."), ENOTEMPTY, "remove terminal parent");
    expect_contents("walk/wanted", "outer file");
    expect_contents("walk/tree/wanted", "tree file");
    expect_absent("walk/new-file");
    expect_absent("walk/new-name");
    expect_directory("walk/tree/nested");
    puts("dot components passed");
}

static void expect_fd_link(int fd, const char *target) {
    char buffer[64];
    memset(buffer, '@', sizeof(buffer));
    size_t length = strlen(target);
    require(length < sizeof(buffer), "link fits fixture buffer");
    require(readlinkat(fd, "", buffer, sizeof(buffer)) == (ssize_t)length &&
            !memcmp(buffer, target, length) && buffer[length] == '@', "read original link by fd");
    memset(buffer, '@', sizeof(buffer));
    require(readlinkat(fd, "", buffer, 3) == 3 && !memcmp(buffer, target, 3) && buffer[3] == '@',
            "truncate link without adding a terminator");
}

static void check_opath_link(const char *directory) {
    int dir = open(directory, O_RDONLY | O_DIRECTORY);
    require(dir >= 0, directory);
    const int status = O_PATH | O_NOFOLLOW;
    expect_error(openat(dir, "link", O_RDONLY | O_NOFOLLOW), ELOOP, "ordinary no-follow rejects a link");
    expect_error(openat(dir, "link", status | O_DIRECTORY), ENOTDIR, "directory-only no-follow rejects a link");
    int fd = openat(dir, "link", status | O_CLOEXEC | O_WRONLY | O_NONBLOCK | O_CREAT | O_EXCL | O_TRUNC, 0600);
    require(fd >= 0, "open symlink through O_PATH");
    require(fcntl(fd, F_GETFL) == status, "F_GETFL returns the exact O_PATH status");
    require(fcntl(fd, F_GETFD) == FD_CLOEXEC, "close-on-exec stays a descriptor flag");
    expect_error(fcntl(fd, F_SETFL, O_NONBLOCK), EBADF, "O_PATH status cannot be changed");
    struct stat st;
    require(fstat(fd, &st) == 0 && S_ISLNK(st.st_mode), "descriptor identifies a link");
    char buffer[32];
    expect_error(read(fd, buffer, sizeof(buffer)), EBADF, "O_PATH descriptor cannot read data");
    expect_error(pread(fd, buffer, sizeof(buffer), 0), EBADF, "O_PATH descriptor cannot pread data");
    expect_error(lseek(fd, 0, SEEK_SET), EBADF, "O_PATH descriptor cannot seek");
    expect_error(syscall(SYS_readlinkat, fd, "", buffer, 0), EINVAL, "zero-sized link syscall");
    expect_error(readlinkat(-1, "", buffer, sizeof(buffer)), EBADF, "invalid descriptor");
    expect_error(readlinkat(AT_FDCWD, "", buffer, sizeof(buffer)), ENOENT, "empty path at current directory");

    int regular = openat(dir, "regular", status);
    require(regular >= 0 && fcntl(regular, F_GETFL) == status, "O_PATH regular-file status");
    expect_error(readlinkat(regular, "", buffer, sizeof(buffer)), ENOENT, "regular file is not a link");
    require(close(regular) == 0, "close regular descriptor");
    int path_dir = openat(dir, "./", O_PATH);
    require(path_dir >= 0 && fcntl(path_dir, F_GETFL) == O_PATH, "directory slash is not a status flag");
    require(close(path_dir) == 0, "close path directory");

    expect_fd_link(fd, "missing/target");
    int copy = dup(fd);
    require(copy >= 0 && fcntl(copy, F_GETFL) == status && fcntl(copy, F_GETFD) == 0, "duplicate link descriptor");
    require(renameat(dir, "link", dir, "moved-link") == 0, "rename open link");
    require(symlinkat("replacement", dir, "link") == 0, "replace the old name");
    require(unlinkat(dir, "moved-link", 0) == 0, "unlink original link");
    require(symlinkat("reused", dir, "moved-link") == 0, "reuse the removed name");
    expect_fd_link(fd, "missing/target");
    expect_fd_link(copy, "missing/target");
    int replacement = openat(dir, "link", status);
    require(replacement >= 0, "open replacement link");
    expect_fd_link(replacement, "replacement");
    require(close(replacement) == 0, "close replacement descriptor");

    pid_t child = (pid_t)syscall(SYS_clone, SIGCHLD, 0L, 0L, 0L, 0L);
    require(child >= 0, "fork with open link descriptors");
    if (!child) {
        require(fcntl(copy, F_GETFL) == status, "inherited O_PATH status");
        expect_fd_link(copy, "missing/target");
        _exit(0);
    }
    int child_status;
    require(waitpid(child, &child_status, 0) == child && WIFEXITED(child_status) && !WEXITSTATUS(child_status),
            "child read the original link");
    require(close(copy) == 0 && close(fd) == 0 && close(dir) == 0, "close O_PATH fixture descriptors");
}

static void check_tmp_opath_link(char *directory) {
    require(mkdtemp(directory) != NULL, "create isolated tmpfs directory");
    char path[64];
    int length = snprintf(path, sizeof(path), "%s/link", directory);
    require(length > 0 && (size_t)length < sizeof(path), "build tmpfs link path");
    require(symlink("missing/target", path) == 0, "create tmpfs link");

    const int status = O_PATH | O_NOFOLLOW;
    int fd = open(path, status | O_CLOEXEC | O_WRONLY | O_NONBLOCK);
    require(fd >= 0, "open tmpfs link by O_PATH");
    expect_fd_link(fd, "missing/target");
    require(fcntl(fd, F_GETFL) == status, "tmpfs F_GETFL retains no-follow");
    require(fcntl(fd, F_GETFD) == FD_CLOEXEC, "tmpfs close-on-exec is a descriptor flag");
    expect_error(fcntl(fd, F_SETFL, O_NONBLOCK), EBADF, "tmpfs O_PATH status is immutable");
    char buffer[16] = {0};
    expect_error(read(fd, buffer, sizeof(buffer)), EBADF, "tmpfs O_PATH cannot read data");
    expect_error(pread(fd, buffer, sizeof(buffer), 0), EBADF, "tmpfs O_PATH cannot pread data");
    expect_error(write(fd, buffer, sizeof(buffer)), EBADF, "tmpfs O_PATH cannot write data");
    expect_error(lseek(fd, 0, SEEK_SET), EBADF, "tmpfs O_PATH cannot seek");
    expect_error(ftruncate(fd, 0), EBADF, "tmpfs O_PATH cannot truncate data");
    expect_error(syscall(SYS_getdents64, fd, buffer, sizeof(buffer)), EBADF, "tmpfs O_PATH cannot read directory entries");
    expect_error(open(path, O_RDONLY | O_NOFOLLOW), ELOOP, "tmpfs no-follow without O_PATH rejects a link");
    expect_error(open(path, status | O_DIRECTORY), ENOTDIR, "tmpfs link is not a directory");
    struct stat st;
    require(fstat(fd, &st) == 0 && S_ISLNK(st.st_mode), "tmpfs descriptor identifies a link");

    int copy = dup(fd);
    require(copy >= 0 && fcntl(copy, F_GETFL) == status, "duplicate tmpfs descriptor");
    require(unlink(path) == 0 && symlink("replacement", path) == 0, "reuse tmpfs link name");
    expect_fd_link(copy, "missing/target");
    int replacement = open(path, status);
    require(replacement >= 0, "open tmpfs replacement link");
    expect_fd_link(replacement, "replacement");
    require(close(replacement) == 0 && close(copy) == 0 && close(fd) == 0, "close tmpfs descriptors");
    require(unlink(path) == 0 && rmdir(directory) == 0, "remove tmpfs fixtures");
}

static void tmp_fixture_path(char *out, size_t capacity, const char *directory, const char *leaf) {
    int length = snprintf(out, capacity, "%s/%s", directory, leaf);
    require(length > 0 && (size_t)length < capacity, "build tmpfs fixture path");
}

static void check_tmp_link_opens(char *directory, const char *packed) {
    require(mkdtemp(directory) != NULL, "create tmpfs link-open directory");
    char link[96], target[96], child[96], nested[96], directory_link[96], linked_child[96];
    tmp_fixture_path(link, sizeof(link), directory, "link");
    tmp_fixture_path(target, sizeof(target), directory, "target");
    tmp_fixture_path(nested, sizeof(nested), directory, "nested");
    tmp_fixture_path(child, sizeof(child), nested, "child");
    tmp_fixture_path(directory_link, sizeof(directory_link), directory, "directory-link");
    tmp_fixture_path(linked_child, sizeof(linked_child), directory_link, "child");

    write_file(target, "original");
    require(symlink("target", link) == 0, "create relative file link");
    expect_contents(link, "original");
    int fd = open(link, O_WRONLY | O_TRUNC);
    require(fd >= 0 && write(fd, "changed", 7) == 7 && close(fd) == 0, "truncate and write through link");
    expect_contents(target, "changed");
    expect_link(link, "target");
    fd = open(link, O_WRONLY | O_APPEND);
    require(fd >= 0 && write(fd, "!", 1) == 1 && close(fd) == 0, "append through link");
    expect_contents(target, "changed!");
    expect_link(link, "target");

    require(unlink(target) == 0, "make the file link dangling");
    expect_error(open(link, O_RDONLY), ENOENT, "ordinary open of a dangling link");
    expect_error(open(link, O_CREAT | O_EXCL | O_WRONLY, 0600), EEXIST, "exclusive create rejects a link");
    fd = open(link, O_CREAT | O_WRONLY, 0600);
    require(fd >= 0 && write(fd, "new", 3) == 3 && close(fd) == 0, "create dangling link target");
    expect_contents(target, "new");
    expect_link(link, "target");

    require(mkdir(nested, 0700) == 0, "create directory link target");
    write_file(child, "nested contents");
    require(symlink("nested", directory_link) == 0, "create directory link");
    expect_contents(linked_child, "nested contents");
    fd = open(linked_child, O_RDONLY | O_NOFOLLOW);
    require(fd >= 0 && close(fd) == 0, "O_NOFOLLOW still follows an intermediate link");
    fd = open(directory_link, O_RDONLY | O_DIRECTORY);
    require(fd >= 0 && close(fd) == 0, "directory open follows a link");

    require(unlink(link) == 0 && symlink("link", link) == 0, "create tmpfs link loop");
    expect_error(open(link, O_RDONLY), ELOOP, "ordinary open detects a link loop");
    require(unlink(link) == 0, "remove loop");

    char packed_file[4096];
    tmp_fixture_path(packed_file, sizeof(packed_file), packed, "regular");
    require(symlink(packed_file, link) == 0, "create an absolute link out of tmpfs");
    expect_contents(link, "ordinary");
    expect_link(link, packed_file);
    require(unlink(link) == 0 && unlink(directory_link) == 0 && unlink(child) == 0 &&
                rmdir(nested) == 0 && unlink(target) == 0 && rmdir(directory) == 0, "remove link-open fixtures");
}

static void expect_same_stat(const char *path, const char *target) {
    struct stat st, expected;
    require(stat(path, &st) == 0, path);
    require(stat(target, &expected) == 0 && st.st_dev == expected.st_dev &&
                st.st_ino == expected.st_ino && st.st_mode == expected.st_mode &&
                st.st_size == expected.st_size, "stat identifies the target");
}

static void check_tmp_link_metadata(char *directory, const char *packed) {
    require(mkdtemp(directory) != NULL, "create tmpfs metadata directory");
    char nested[96], alias[96], second[96], file[96], leaf[96], dead[96], loop[96], outside[96];
    char through_leaf[96], through_file[96], through_dead[96], through_loop[96], through_outside[96];
    tmp_fixture_path(nested, sizeof(nested), directory, "nested");
    tmp_fixture_path(alias, sizeof(alias), directory, "alias");
    tmp_fixture_path(second, sizeof(second), directory, "second");
    tmp_fixture_path(file, sizeof(file), nested, "file");
    tmp_fixture_path(leaf, sizeof(leaf), nested, "leaf");
    tmp_fixture_path(dead, sizeof(dead), nested, "dead");
    tmp_fixture_path(loop, sizeof(loop), directory, "loop");
    tmp_fixture_path(outside, sizeof(outside), directory, "outside");
    tmp_fixture_path(through_leaf, sizeof(through_leaf), second, "leaf");
    tmp_fixture_path(through_file, sizeof(through_file), second, "file");
    tmp_fixture_path(through_dead, sizeof(through_dead), second, "dead");
    tmp_fixture_path(through_loop, sizeof(through_loop), loop, "leaf");
    tmp_fixture_path(through_outside, sizeof(through_outside), outside, "link");

    require(mkdir(nested, 0700) == 0, "create metadata target directory");
    write_file(file, "metadata target");
    require(symlink("nested", alias) == 0 && symlink("alias", second) == 0, "create directory link chain");
    require(symlink("file", leaf) == 0 && symlink("missing", dead) == 0, "create metadata leaf links");
    require(symlink("loop", loop) == 0, "create metadata link loop");
    require(symlink(packed, outside) == 0, "create a directory link out of tmpfs");

    struct stat st, expected;
    char buffer[96];
    expect_same_stat(second, nested);
    expect_same_stat(through_leaf, file);
    require(lstat(through_leaf, &st) == 0 && S_ISLNK(st.st_mode) &&
                lstat(leaf, &expected) == 0 && st.st_ino == expected.st_ino, "lstat leaves the final link intact");
    require(lstat(second, &st) == 0 && S_ISLNK(st.st_mode), "lstat preserves a directory link");
    require(lstat(through_file, &st) == 0 && S_ISREG(st.st_mode), "lstat follows intermediate links");
    require(access(through_leaf, R_OK | W_OK) == 0, "access follows intermediate and final links");
    expect_error(access(through_leaf, X_OK), EACCES, "access checks target permissions");
    require(syscall(SYS_faccessat2, AT_FDCWD, through_leaf, X_OK, AT_SYMLINK_NOFOLLOW) == 0,
            "faccessat2 honours final no-follow");
    expect_link(second, "alias");
    expect_link(through_leaf, "file");
    expect_error(readlink(through_file, buffer, sizeof(buffer)), EINVAL, "readlink on a regular leaf");
    require(lstat(through_outside, &st) == 0 && S_ISLNK(st.st_mode), "lstat follows a link out of tmpfs");
    expect_link(through_outside, "replacement");

    require(lstat(through_dead, &st) == 0 && S_ISLNK(st.st_mode), "lstat finds the dangling link");
    expect_link(through_dead, "missing");
    expect_error(stat(through_dead, &st), ENOENT, "stat follows the dangling link");
    expect_error(access(through_dead, F_OK), ENOENT, "access follows the dangling link");
    expect_link(loop, "loop");
    expect_error(stat(loop, &st), ELOOP, "stat follows the final loop");
    expect_error(access(loop, F_OK), ELOOP, "access follows the final loop");
    expect_error(lstat(through_loop, &st), ELOOP, "lstat follows an intermediate loop");
    expect_error(readlink(through_loop, buffer, sizeof(buffer)), ELOOP, "readlink follows an intermediate loop");

    char slash[128];
    tmp_fixture_path(slash, sizeof(slash), second, "");
    require(lstat(slash, &st) == 0 && S_ISDIR(st.st_mode) && access(slash, X_OK) == 0,
            "trailing slash follows the final directory link");
    expect_error(readlink(slash, buffer, sizeof(buffer)), EINVAL, "readlink with directory slash");
    tmp_fixture_path(slash, sizeof(slash), through_leaf, "");
    expect_error(lstat(slash, &st), ENOTDIR, "lstat requires a directory after a slash");
    expect_error(access(slash, F_OK), ENOTDIR, "access requires a directory after a slash");
    expect_error(readlink(slash, buffer, sizeof(buffer)), ENOTDIR, "readlink requires a directory after a slash");
    tmp_fixture_path(slash, sizeof(slash), through_dead, "");
    expect_error(readlink(slash, buffer, sizeof(buffer)), ENOENT, "readlink with dangling link slash");

    const char *files[] = {file, leaf, dead, alias, second, loop, outside};
    for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i)
        require(unlink(files[i]) == 0, "remove metadata fixture");
    require(rmdir(nested) == 0 && rmdir(directory) == 0, "remove metadata directories");
}

static void check_tmp_link_mutations(char *directory) {
    char cwd[4096];
    require(getcwd(cwd, sizeof(cwd)) && mkdtemp(directory) && chdir(directory) == 0,
            "enter isolated tmpfs mutation directory");
    require(mkdir("left", 0700) == 0 && mkdir("right", 0700) == 0, "create mutation targets");
    require(symlink("left", "from") == 0 && symlink("right", "to") == 0 &&
                symlink("from", "indirect") == 0, "create intermediate directory links");
    write_file("keep", "keep the link target");
    require(symlink("../keep", "left/file-link") == 0 &&
                symlink("../right", "left/dir-link") == 0 &&
                symlink("missing", "left/dangling") == 0, "create final mutation links");

    require(mkdir("indirect/new/", 0700) == 0, "mkdir through a chain of parent links");
    expect_directory("left/new");
    expect_error(mkdir("from/dir-link/", 0700), EEXIST, "mkdir sees the final directory link");
    expect_error(mkdir("from/dangling/", 0700), EEXIST, "mkdir sees the final dangling link");
    expect_error(mkdir("from/dangling/child", 0700), ENOENT, "mkdir follows an intermediate dangling link");
    expect_error(mkdir("from/file-link/child", 0700), ENOTDIR, "mkdir follows an intermediate file link");
    expect_absent("left/missing");
    expect_error(unlink("indirect/new/"), EISDIR, "unlink leaves a real directory in place");
    expect_error(unlink("from/file-link/"), ENOTDIR, "unlink with slash leaves the final link in place");
    expect_error(rmdir("from/dir-link/"), ENOTDIR, "rmdir with slash leaves the final link in place");
    expect_error(rename("from/dir-link/", "to/moved"), ENOTDIR, "rename leaves a slashed source link in place");
    expect_error(rename("from/new/", "from/dir-link/"), ENOTDIR, "rename leaves a slashed destination link in place");
    expect_link("left/dir-link", "../right");
    expect_link("left/file-link", "../keep");
    expect_directory("right");
    expect_absent("right/moved");

    expect_error(rename("from/new", "from/file-link"), ENOTDIR, "directory cannot replace a link");
    expect_error(rename("from/file-link", "from/new"), EISDIR, "link cannot replace a directory");
    expect_error(rename("left", "indirect/new/inside"), EINVAL, "cannot move a directory into its descendant");
    expect_directory("left/new");
    expect_link("left/file-link", "../keep");
    require(rename("indirect/new/", "to/moved/") == 0, "rename a directory through two parent links");
    expect_absent("left/new");
    expect_directory("right/moved");
    require(rmdir("to/moved/") == 0, "rmdir through a parent link");
    expect_absent("right/moved");

    require(symlink("../keep", "right/overwrite") == 0, "create replacement destination link");
    expect_error(rename_noreplace("from/file-link", "to/overwrite"), EEXIST, "no-replace sees the destination link");
    expect_link("left/file-link", "../keep");
    expect_link("right/overwrite", "../keep");
    require(rename("from/dangling", "to/overwrite") == 0, "rename replaces the final link itself");
    expect_absent("left/dangling");
    expect_link("right/overwrite", "missing");
    require(rename("indirect/file-link", "to/moved-link") == 0, "rename moves the final link itself");
    expect_absent("left/file-link");
    expect_link("right/moved-link", "../keep");
    require(unlink("to/moved-link") == 0 && unlink("to/overwrite") == 0 &&
                unlink("from/dir-link") == 0, "unlink removes final links through directory links");
    expect_absent("right/moved-link");
    expect_absent("right/overwrite");
    expect_absent("left/dir-link");
    expect_contents("keep", "keep the link target");
    expect_directory("right");
    require(unlink("keep") == 0 && unlink("indirect") == 0 &&
                unlink("from") == 0 && unlink("to") == 0 &&
                rmdir("left") == 0 && rmdir("right") == 0, "remove tmpfs mutation fixtures");
    require(chdir(cwd) == 0 && rmdir(directory) == 0, "leave the tmpfs mutation directory");
}

static void check_tmp_link_mount_boundary(void) {
    char tmp[] = "/tmp/vmia-mount-XXXXXX", shm[] = "/dev/shm/vmia-mount-XXXXXX";
    require(mkdtemp(tmp) && mkdtemp(shm), "create mount boundary fixtures");
    char alias[96], through[96], child[96], moved[96], other[96], missing_parent[96], host[96];
    tmp_fixture_path(alias, sizeof(alias), tmp, "alias");
    tmp_fixture_path(through, sizeof(through), alias, "child");
    tmp_fixture_path(child, sizeof(child), shm, "child");
    tmp_fixture_path(moved, sizeof(moved), shm, "moved");
    tmp_fixture_path(other, sizeof(other), tmp, "other");
    tmp_fixture_path(missing_parent, sizeof(missing_parent), other, "leaf");
    require(symlink(shm, alias) == 0, "create a parent link into the other tmpfs");
    require(mkdir(through, 0700) == 0, "mkdir crosses to the resolved mount");
    expect_directory(child);
    expect_error(rename(through, other), EXDEV, "rename checks mounts after following parents");
    expect_error(rename(through, missing_parent), ENOENT, "rename checks for a missing destination parent");
    expect_error(rename(missing_parent, through), ENOENT, "rename checks for a missing source parent");
    expect_directory(child);
    expect_absent(other);
    require(rename(through, moved) == 0, "both resolved rename paths are on the same mount");
    expect_absent(child);
    require(rmdir(moved) == 0, "remove moved directory");
    require(symlink(tmp, "tmp-mutation-entry") == 0, "create an external parent link into tmpfs");
    require(mkdir("tmp-mutation-entry/host", 0700) == 0, "mkdir enters tmpfs through an external link");
    tmp_fixture_path(host, sizeof(host), tmp, "host");
    expect_directory(host);
    require(rmdir("tmp-mutation-entry/host") == 0 && unlink("tmp-mutation-entry") == 0,
            "remove the external tmpfs entry fixtures");
    expect_absent(host);
    require(unlink(alias) == 0 && rmdir(tmp) == 0 && rmdir(shm) == 0, "remove mount boundary fixtures");
}

static void expect_hardlink(const char *first, const char *second, mode_t type, nlink_t links) {
    struct stat a, b;
    require(lstat(first, &a) == 0 && lstat(second, &b) == 0 &&
                a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
                (a.st_mode & S_IFMT) == type && (b.st_mode & S_IFMT) == type &&
                a.st_nlink == links && b.st_nlink == links, "hard links share inode, type and link count");
}

static void check_tmp_links(char *directory) {
    char cwd[4096], absolute[96];
    require(getcwd(cwd, sizeof(cwd)) && mkdtemp(directory) && chdir(directory) == 0,
            "enter isolated link test directory");
    require(mkdir("left", 0700) == 0 && mkdir("right", 0700) == 0, "create directories for link test");
    require(symlink("left", "from") == 0 && symlink("right", "to") == 0, "create intermediate links");
    write_file("left/file", "one inode");
    tmp_fixture_path(absolute, sizeof(absolute), directory, "left/file");
    require(symlink(absolute, "from/absolute") == 0, "create an absolute symlink through a parent link");
    expect_link("left/absolute", absolute);
    expect_error(symlink("file", "to/new/"), ENOENT, "symlink rejects a missing destination with slash");
    expect_error(symlink("file", "from/absolute/"), EEXIST, "symlink sees the existing destination with slash");
    expect_error(symlink("", "to/empty"), ENOENT, "symlink rejects an empty target");

    int src = open("left", O_RDONLY | O_DIRECTORY), dst = open("right", O_RDONLY | O_DIRECTORY);
    require(src >= 0 && dst >= 0, "open linkat directory descriptors");
    require(rename("right", "renamed") == 0 && linkat(src, "file", dst, "via-dirfd", 0) == 0,
            "linkat uses the open directory after a rename");
    expect_hardlink("left/file", "renamed/via-dirfd", S_IFREG, 2);
    require(unlink("renamed/via-dirfd") == 0 && rename("renamed", "right") == 0, "restore linkat test directory");
    const char *raw = "../left//./file";
    require(symlinkat(raw, dst, "raw") == 0, "symlinkat preserves a relative target through a dirfd");
    expect_link("right/raw", raw);
    require(link("from/absolute", "to/copy") == 0, "link follows parents and preserves the final symlink");
    expect_link("right/copy", absolute);
    require(linkat(dst, "raw", src, "raw-copy", 0) == 0, "linkat without follow links the symlink inode");
    expect_link("left/raw-copy", raw);
    expect_hardlink("left/absolute", "right/copy", S_IFLNK, 2);
    expect_hardlink("right/raw", "left/raw-copy", S_IFLNK, 2);
    require(linkat(AT_FDCWD, "from/absolute", dst, "followed", AT_SYMLINK_FOLLOW) == 0,
            "linkat follows an absolute guest symlink through a parent link");
    require(linkat(dst, "raw", src, "relative", AT_SYMLINK_FOLLOW) == 0,
            "linkat follows a relative symlink from its source directory");
    expect_hardlink("left/file", "right/followed", S_IFREG, 3);
    expect_hardlink("left/file", "left/relative", S_IFREG, 3);
    require(rename("from/file", "to/followed") == 0, "renaming between aliases of the same inode is a no-op");
    expect_hardlink("left/file", "right/followed", S_IFREG, 3);

    require(symlink("missing", "from/dangling") == 0, "create dangling source");
    require(linkat(src, "dangling", dst, "dangling-copy", 0) == 0, "hard link a dangling symlink inode");
    expect_hardlink("left/dangling", "right/dangling-copy", S_IFLNK, 2);
    expect_error(linkat(src, "dangling", dst, "unmade", AT_SYMLINK_FOLLOW), ENOENT, "following a dangling source");
    expect_error(link("from/absolute/", "to/unmade"), ENOTDIR, "source slash requires a directory");
    expect_error(link("from/", "to/unmade"), EPERM, "hard links to directories are rejected");
    expect_error(link("from/file", "to/unmade/"), ENOENT, "link rejects a missing destination with slash");
    expect_error(link("from/file", "right/copy/"), EEXIST, "link sees the existing slashed destination");
    expect_error(linkat(src, "file", dst, "unmade", AT_SYMLINK_NOFOLLOW), EINVAL, "linkat rejects invalid flags");
    expect_absent("right/unmade");
    expect_absent("right/new");

    int held = open("from/file", O_RDONLY);
    struct stat st;
    require(held >= 0 && unlink("from/file") == 0 && fstat(held, &st) == 0 && st.st_nlink == 2,
            "unlinking the first name preserves the inode and updates open descriptors");
    write_file("from/file", "independent");
    int writer = open("to/followed", O_WRONLY | O_TRUNC);
    require(writer >= 0 && write(writer, "shared", 6) == 6 && close(writer) == 0, "write through a hard link");
    expect_contents("from/relative", "shared");
    expect_contents("from/file", "independent");
    write_file("to/replacement", "replacement");
    require(rename("to/replacement", "from/relative") == 0 && fstat(held, &st) == 0 && st.st_nlink == 1,
            "rename drops only the replaced hard link");
    expect_contents("from/relative", "replacement");
    require(unlink("to/followed") == 0 && fstat(held, &st) == 0 && st.st_nlink == 0,
            "the open inode lives past its last name");
    char data[6];
    require(read(held, data, sizeof(data)) == (ssize_t)sizeof(data) && !memcmp(data, "shared", sizeof(data)),
            "read the unlinked inode through its descriptor");
    require(close(held) == 0 && close(src) == 0 && close(dst) == 0, "close link test descriptors");

    const char *entries[] = {"left/file", "left/relative", "left/absolute", "right/copy", "right/raw", "left/raw-copy",
                             "left/dangling", "right/dangling-copy", "from", "to"};
    for (size_t i = 0; i < sizeof(entries) / sizeof(*entries); ++i)
        require(unlink(entries[i]) == 0, "remove link test entries");
    require(rmdir("left") == 0 && rmdir("right") == 0 && chdir(cwd) == 0 && rmdir(directory) == 0,
            "remove link test directories");
}

static void check_link_mounts(void) {
    char tmp[] = "/tmp/vmia-link-mount-XXXXXX", shm[] = "/dev/shm/vmia-link-mount-XXXXXX";
    require(mkdtemp(tmp) && mkdtemp(shm), "create mounts for hard link tests");
    char file[96], symlink_path[96], local[96], shared[96], other[96];
    tmp_fixture_path(file, sizeof(file), shm, "file");
    tmp_fixture_path(symlink_path, sizeof(symlink_path), tmp, "symlink");
    tmp_fixture_path(local, sizeof(local), tmp, "local");
    tmp_fixture_path(shared, sizeof(shared), shm, "shared");
    tmp_fixture_path(other, sizeof(other), tmp, "other");
    write_file(file, "cross mount source");
    require(symlink(file, symlink_path) == 0 && link(symlink_path, local) == 0,
            "a symlink inode belongs to its own mount");
    expect_hardlink(symlink_path, local, S_IFLNK, 2);
    expect_error(linkat(AT_FDCWD, symlink_path, AT_FDCWD, shared, 0), EXDEV, "nofollow uses the symlink mount");
    expect_error(linkat(AT_FDCWD, symlink_path, AT_FDCWD, local, AT_SYMLINK_FOLLOW), EEXIST,
                 "hard links never replace an existing name across mounts");
    expect_error(linkat(AT_FDCWD, symlink_path, AT_FDCWD, other, AT_SYMLINK_FOLLOW), EXDEV,
                 "follow uses the target mount");
    require(linkat(AT_FDCWD, symlink_path, AT_FDCWD, shared, AT_SYMLINK_FOLLOW) == 0,
            "follow can link onto the target mount");
    expect_hardlink(file, shared, S_IFREG, 2);
    require(unlink(symlink_path) == 0 && unlink(local) == 0 && unlink(file) == 0 && unlink(shared) == 0 &&
                rmdir(tmp) == 0 && rmdir(shm) == 0, "remove link mount fixtures");
}

static void check_link_creation(void) {
    char tmp[] = "/tmp/vmia-links-XXXXXX", shm[] = "/dev/shm/vmia-links-XXXXXX";
    check_tmp_links(tmp);
    check_tmp_links(shm);
    check_link_mounts();
    puts("tmpfs symlink and hardlink creation passed");
}

static long rename_exchange(const char *first, const char *second) {
    return syscall(SYS_renameat2, AT_FDCWD, first, AT_FDCWD, second, RENAME_EXCHANGE);
}

static void check_tmp_exchange(char *directory) {
    char cwd[4096];
    require(getcwd(cwd, sizeof(cwd)) && mkdtemp(directory) && chdir(directory) == 0,
            "enter isolated rename exchange directory");
    require(mkdir("left", 0700) == 0 && mkdir("right", 0700) == 0, "create exchange directories");
    require(symlink("left", "from") == 0 && symlink("right", "to") == 0, "create exchange parent links");
    write_file("keep", "link target contents");
    write_file("left/entry", "original file");
    require(symlink("../keep", "right/entry") == 0, "create final exchange link");

    int held = open("left/entry", O_RDONLY);
    struct stat file, link, st;
    require(held >= 0 && fstat(held, &file) == 0 && lstat("right/entry", &link) == 0,
            "record exchange inode identities");
    require(rename_exchange("from/entry", "to/entry") == 0, "exchange a file and symlink through parent links");
    require(lstat("left/entry", &st) == 0 && S_ISLNK(st.st_mode) && st.st_ino == link.st_ino,
            "exchange moves the symlink inode");
    require(lstat("right/entry", &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == file.st_ino,
            "exchange preserves the file inode");
    expect_link("left/entry", "../keep");
    expect_contents("right/entry", "original file");
    expect_contents("keep", "link target contents");
    char bytes[13];
    require(read(held, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes) && !memcmp(bytes, "original file", sizeof(bytes)),
            "open descriptors survive an exchange");
    require(close(held) == 0, "close exchange descriptor");

    expect_error(rename_exchange("from/entry", "to/missing"), ENOENT, "exchange requires a destination");
    expect_error(rename_exchange("from/missing", "to/entry"), ENOENT, "exchange requires a source");
    expect_error(rename_exchange("to/entry", "from/entry/"), ENOTDIR, "exchange refuses a slashed symlink");
    expect_error(syscall(SYS_renameat2, AT_FDCWD, "from/entry", AT_FDCWD, "to/entry",
                         RENAME_NOREPLACE | RENAME_EXCHANGE), EINVAL, "exchange rejects conflicting flags");
    expect_link("left/entry", "../keep");
    expect_contents("right/entry", "original file");
    expect_absent("right/missing");
    require(rename_exchange("left/entry", "from/entry") == 0, "exchange with the same entry is a no-op");
    expect_link("left/entry", "../keep");

    require(mkdir("left/tree", 0700) == 0 && mkdir("left/tree/child", 0700) == 0, "create nonempty subtree");
    write_file("left/tree/child/data", "subtree data");
    require(rename_exchange("from/entry", "from/tree/") == 0, "exchange a symlink with a nonempty directory");
    expect_directory("left/entry");
    expect_contents("left/entry/child/data", "subtree data");
    expect_link("left/tree", "../keep");
    expect_error(rename_exchange("from/entry", "from/entry/child"), EINVAL, "exchange rejects moving into a descendant");
    expect_error(rename_exchange("from/entry/child", "from/entry"), EINVAL, "exchange rejects the reverse cycle");
    expect_contents("left/entry/child/data", "subtree data");
    expect_link("left/tree", "../keep");

    require(unlink("left/entry/child/data") == 0 && rmdir("left/entry/child") == 0 &&
                rmdir("left/entry") == 0 && unlink("left/tree") == 0 &&
                unlink("right/entry") == 0 && unlink("keep") == 0 &&
                unlink("from") == 0 && unlink("to") == 0 &&
                rmdir("left") == 0 && rmdir("right") == 0, "remove exchange fixtures");
    require(chdir(cwd) == 0 && rmdir(directory) == 0, "leave rename exchange directory");
}

static void expect_directory_entry(const char *path, const char *name, int type) {
    DIR *dir = opendir(path);
    require(dir != NULL, path);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        require(!strcmp(entry->d_name, name) && entry->d_type == type, "directory lists the logical entry");
        ++count;
    }
    require(count == 1 && closedir(dir) == 0, "directory has exactly one logical entry");
}

static void check_exchange_directory_layout(void) {
    char directory[] = "./vmia-exchange-layout-XXXXXX", cwd[4096];
    require(getcwd(cwd, sizeof(cwd)) && mkdtemp(directory) && chdir(directory) == 0,
            "enter persistent namespace fixture");
    require(mkdir("a", 0700) == 0 && mkdir("b", 0700) == 0, "create namespace parents");
    write_file("a/alpha", "first contents");
    write_file("b/beta", "second contents");
    require(rename_exchange("a/alpha", "b/beta") == 0, "exchange differently named entries");
    expect_directory_entry("a", "alpha", DT_REG);
    expect_directory_entry("b", "beta", DT_REG);
    require(unlink("a/alpha") == 0 && rmdir("a") == 0 && mkdir("a", 0700) == 0,
            "remove and reuse the logical directory without deleting its exported entry");
    write_file("a/new", "fresh contents");
    require(rename("b", "moved") == 0, "rename a directory containing an exchanged entry");
    expect_absent("b");
    expect_directory_entry("a", "new", DT_REG);
    expect_directory_entry("moved", "beta", DT_REG);
    expect_contents("moved/beta", "first contents");
    expect_contents("a/new", "fresh contents");
    require(unlink("moved/beta") == 0 && rmdir("moved") == 0 &&
                unlink("a/new") == 0 && rmdir("a") == 0 && chdir(cwd) == 0 && rmdir(directory) == 0,
            "remove persistent namespace fixture");
}

static void check_exchange_mounts(void) {
    char tmp[] = "/tmp/vmia-exchange-XXXXXX", shm[] = "/dev/shm/vmia-exchange-XXXXXX";
    check_tmp_exchange(tmp);
    check_tmp_exchange(shm);
    char persistent[] = "./vmia-exchange-XXXXXX";
    check_tmp_exchange(persistent);
    check_exchange_directory_layout();
    char first[] = "/tmp/vmia-exchange-file-XXXXXX", second[] = "/dev/shm/vmia-exchange-file-XXXXXX";
    int a = mkstemp(first), b = mkstemp(second);
    require(a >= 0 && b >= 0 && write(a, "first", 5) == 5 && write(b, "second", 6) == 6 &&
                close(a) == 0 && close(b) == 0, "create cross-mount exchange pair");
    expect_error(rename_exchange(first, second), EXDEV, "exchange refuses different mounts");
    expect_contents(first, "first");
    expect_contents(second, "second");
    require(unlink(first) == 0 && unlink(second) == 0, "remove cross-mount fixtures");
    puts("rename exchange passed");
}

enum { EXCHANGE_FILE = DT_REG, EXCHANGE_LINK = DT_LNK, EXCHANGE_DIR = DT_DIR };
static const char *const exchange_parents[] = {"left", "middle", "right"};
static const char *const exchange_names[] = {"alpha", "shared", "omega"};
static const char exchange_data[] = "overlapping exchange file";
static const char exchange_target[] = "../missing//target";
static const char exchange_child[] = "overlapping exchange directory";

typedef struct {
    char parent[96], path[96];
} ExchangeEntry;

static void exchange_paths(int round, char root[32], ExchangeEntry entries[3]) {
    snprintf(root, 32, "exchange-round-%d", round);
    for (size_t i = 0; i < 3; ++i) {
        tmp_fixture_path(entries[i].parent, sizeof(entries[i].parent), root, exchange_parents[i]);
        tmp_fixture_path(entries[i].path, sizeof(entries[i].path), entries[i].parent, exchange_names[i]);
    }
}

static void init_overlap(const char *root, const ExchangeEntry entries[3]) {
    require(mkdir(root, 0700) == 0, "create exchange round");
    for (size_t i = 0; i < 3; ++i)
        require(mkdir(entries[i].parent, 0700) == 0, "create exchange parent");
    write_file(entries[0].path, exchange_data);
    require(symlink(exchange_target, entries[1].path) == 0, "create exchange symlink");
    require(mkdir(entries[2].path, 0700) == 0, "create exchange directory");
    char child[128];
    tmp_fixture_path(child, sizeof(child), entries[2].path, "data");
    write_file(child, exchange_child);
}

static unsigned overlap_contents(const ExchangeEntry entries[3]) {
    unsigned layout = 0;
    for (size_t i = 0; i < 3; ++i) {
        struct stat st;
        require(lstat(entries[i].path, &st) == 0, entries[i].path);
        unsigned type;
        if (S_ISREG(st.st_mode)) {
            type = EXCHANGE_FILE;
            expect_contents(entries[i].path, exchange_data);
        } else if (S_ISLNK(st.st_mode)) {
            type = EXCHANGE_LINK;
            expect_link(entries[i].path, exchange_target);
        } else {
            require(S_ISDIR(st.st_mode), "exchange retains an identifiable object");
            type = EXCHANGE_DIR;
            char child[128];
            tmp_fixture_path(child, sizeof(child), entries[i].path, "data");
            expect_contents(child, exchange_child);
        }
        expect_directory_entry(entries[i].parent, exchange_names[i], (int)type);
        layout = (layout << 4) | type;
    }
    return layout;
}

static unsigned exchange_layout(unsigned left, unsigned middle, unsigned right) {
    return (left << 8) | (middle << 4) | right;
}

static void overlap_worker(const ExchangeEntry entries[3], int right) {
    const unsigned initial = exchange_layout(EXCHANGE_FILE, EXCHANGE_LINK, EXCHANGE_DIR);
    const unsigned left_only = exchange_layout(EXCHANGE_LINK, EXCHANGE_FILE, EXCHANGE_DIR);
    require(overlap_contents(entries) == initial, "worker observes original names before the start barrier");
    puts("ready");
    require(fflush(stdout) == 0, "publish writer readiness");
    char command;
    require(read(STDIN_FILENO, &command, 1) == 1 && (command == 'g' || command == 'a'),
            "await exchange start");
    if (command == 'a')
        require(overlap_contents(entries) == left_only, "live reader reloads the committed exchange");
    require(rename_exchange(entries[right].path, entries[right + 1].path) == 0, "overlapping exchange succeeds");
    puts("done");
    require(fflush(stdout) == 0, "publish completed exchange");
}

static int check_overlapping_exchanges(int argc, char **argv) {
    int init = !strcmp(argv[1], "--exchange-init");
    int writer = !strcmp(argv[1], "--exchange-worker");
    require(argc == (init ? 3 : 4), "exchange fixture arguments");
    char *end;
    long rounds = strtol(argv[2], &end, 10);
    require(!*end && rounds > 0 && rounds <= 128, "exchange round count");
    const char *order = init ? "" : argv[3];
    for (int i = 0; i < rounds; ++i) {
        char root[32];
        ExchangeEntry entries[3];
        exchange_paths(i, root, entries);
        if (init) init_overlap(root, entries);
        else if (writer) {
            require(!strcmp(order, "left") || !strcmp(order, "right"), "exchange writer side");
            overlap_worker(entries, !strcmp(order, "right"));
        } else {
            unsigned left_first = exchange_layout(EXCHANGE_LINK, EXCHANGE_DIR, EXCHANGE_FILE);
            unsigned right_first = exchange_layout(EXCHANGE_DIR, EXCHANGE_FILE, EXCHANGE_LINK);
            unsigned right_only = exchange_layout(EXCHANGE_FILE, EXCHANGE_DIR, EXCHANGE_LINK);
            unsigned actual = overlap_contents(entries);
            if (!strcmp(order, "either"))
                require(actual == left_first || actual == right_first, "both overlapping exchanges survive");
            else if (!strcmp(order, "left-first"))
                require(actual == left_first, "committed exchange survives the next writer");
            else {
                require(!strcmp(order, "right-only"), "exchange verification order");
                require(actual == right_only, "uncommitted exchange leaves no result");
            }
        }
    }
    return 0;
}

static const char *const parent_files[] = {"identity", "alpha", "omega"};
static const char *const parent_contents[][3] = {
    {"original left directory", "left alpha contents", "left omega contents"},
    {"original right directory", "right alpha contents", "right omega contents"},
};

static void init_parent_exchange(const char *root, const char *const dirs[2]) {
    require(mkdir(root, 0700) == 0, "create parent exchange round");
    for (int side = 0; side < 2; ++side) {
        require(mkdir(dirs[side], 0700) == 0, "create parent exchange directory");
        for (size_t i = 0; i < 3; ++i) {
            char path[128];
            tmp_fixture_path(path, sizeof(path), dirs[side], parent_files[i]);
            write_file(path, parent_contents[side][i]);
        }
    }
}

static void read_parent_entry(int dirfd, const char *name, char out[64]) {
    int fd = openat(dirfd, name, O_RDONLY);
    require(fd >= 0, name);
    ssize_t length = read(fd, out, 64);
    require(length >= 0 && length < 64 && close(fd) == 0, "read entry through the opened directory");
    out[length] = 0;
}

static int check_parent_entries(int dirfd, int side) {
    char identity[64], alpha[64], omega[64];
    read_parent_entry(dirfd, "identity", identity);
    require(!strcmp(identity, parent_contents[side][0]), "dirfd retains its original directory identity");
    read_parent_entry(dirfd, "alpha", alpha);
    read_parent_entry(dirfd, "omega", omega);
    int swapped = !strcmp(alpha, parent_contents[side][2]);
    require(!strcmp(alpha, parent_contents[side][swapped ? 2 : 1]) &&
                !strcmp(omega, parent_contents[side][swapped ? 1 : 2]), "directory retains both child contents");
    return swapped;
}

static void check_exchange_names(int fd, const char *const *names, size_t count, int type) {
    int copy = dup(fd);
    require(copy >= 0, "duplicate directory for enumeration");
    DIR *dir = fdopendir(copy);
    require(dir != NULL, "enumerate directory after exchange");
    unsigned seen = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        unsigned bit = 0;
        for (size_t i = 0; i < count; ++i)
            if (!strcmp(entry->d_name, names[i])) bit = 1u << i;
        require(bit && !(seen & bit) && entry->d_type == type, "enumeration exposes only the expected names");
        seen |= bit;
    }
    require(seen == (1u << count) - 1 && closedir(dir) == 0, "enumeration lists every expected name");
}

typedef enum {
    PARENT_EXCHANGE_NORMAL,
    PARENT_EXCHANGE_INTERRUPTED_BEFORE,
    PARENT_EXCHANGE_INTERRUPTED_AFTER,
} ParentExchangePhase;

static int parent_exchange_uses_dirfd(int round) {
    return round >= 2 && (round % 2) != 0;
}

static void verify_parent_exchange(const char *root, const char *const dirs[2], int round,
                                   const int *held, ParentExchangePhase phase) {
    int parents_swapped = phase != PARENT_EXCHANGE_INTERRUPTED_BEFORE;
    int swapped[2];
    for (int side = 0; side < 2; ++side) {
        // Read the held dirfd first in a live worker. The pathname now names
        // the other parent after publication.
        int held_swapped = held ? check_parent_entries(held[side], side) : -1;
        int fd = open(dirs[side ^ parents_swapped], O_RDONLY | O_DIRECTORY);
        require(fd >= 0, "open the expected name of the original directory");
        if (held) {
            struct stat opened, reopened;
            require(fstat(held[side], &opened) == 0 && fstat(fd, &reopened) == 0 &&
                        opened.st_dev == reopened.st_dev && opened.st_ino == reopened.st_ino,
                    "held dirfd and expected pathname identify the same directory inode");
        }
        swapped[side] = check_parent_entries(fd, side);
        require(!held || held_swapped == swapped[side], "dirfd and expected pathname expose the same child contents");
        check_exchange_names(fd, parent_files, 3, DT_REG);
        require(close(fd) == 0, "close reopened parent");
    }
    const char *const names[] = {"left", "right"};
    int fd = open(root, O_RDONLY | O_DIRECTORY);
    require(fd >= 0, "open the directory containing both parents");
    check_exchange_names(fd, names, 2, DT_DIR);
    require(close(fd) == 0, "close the directory containing both parents");
    if (phase != PARENT_EXCHANGE_NORMAL) {
        require(swapped[0] && !swapped[1], "recovery preserves the child exchange in the original left directory only");
        return;
    }
    require(swapped[0] != swapped[1], "parent and child swaps both survive");
    if (round == 0)
        require(swapped[1], "parent-first path exchange targets the new left directory");
    if (round == 1 || parent_exchange_uses_dirfd(round))
        require(swapped[0], "child-first or dirfd exchange targets the original left directory");
}

static void parent_exchange_worker(const char *root, const char *const dirs[2], int round,
                                   int child_writer, ParentExchangePhase phase) {
    int held[2];
    for (int side = 0; side < 2; ++side) {
        held[side] = open(dirs[side], O_RDONLY | O_DIRECTORY);
        require(held[side] >= 0 && !check_parent_entries(held[side], side), "open original parents before exchange");
    }
    puts("ready");
    require(fflush(stdout) == 0, "publish parent exchange readiness");
    char command;
    require(read(STDIN_FILENO, &command, 1) == 1 && command == 'g', "await parent exchange start");
    if (!child_writer) {
        require(rename_exchange(dirs[0], dirs[1]) == 0, "exchange parent directories");
    } else if (phase != PARENT_EXCHANGE_NORMAL || parent_exchange_uses_dirfd(round)) {
        // In recovery this is the first namespace operation after the writer
        // exits. The held fd must still resolve to the original directory.
        require(syscall(SYS_renameat2, held[0], "alpha", held[0], "omega", RENAME_EXCHANGE) == 0,
                "exchange children relative to the held dirfd");
    } else {
        char alpha[128], omega[128];
        tmp_fixture_path(alpha, sizeof(alpha), dirs[0], "alpha");
        tmp_fixture_path(omega, sizeof(omega), dirs[0], "omega");
        require(rename_exchange(alpha, omega) == 0, "exchange children by pathname");
    }
    puts("done");
    require(fflush(stdout) == 0, "publish completed parent or child exchange");
    require(read(STDIN_FILENO, &command, 1) == 1 && command == 'v', "await both exchanges before verifying dirfds");
    verify_parent_exchange(root, dirs, round, held, phase);
    require(close(held[0]) == 0 && close(held[1]) == 0, "close held parents after verification");
    puts("checked");
    require(fflush(stdout) == 0, "publish dirfd verification");
}

static int check_parent_exchanges(int argc, char **argv) {
    int init = !strcmp(argv[1], "--parent-exchange-init");
    int writer = !strcmp(argv[1], "--parent-exchange-worker");
    int required = writer ? 4 : 3;
    require(argc == required || argc == required + 1, "parent exchange fixture arguments");
    ParentExchangePhase phase = PARENT_EXCHANGE_NORMAL;
    if (argc > required) {
        require(!strcmp(argv[required], "before") || !strcmp(argv[required], "after"), "interruption phase");
        phase = !strcmp(argv[required], "before") ? PARENT_EXCHANGE_INTERRUPTED_BEFORE : PARENT_EXCHANGE_INTERRUPTED_AFTER;
    }
    char *end;
    long rounds = strtol(argv[2], &end, 10);
    require(!*end && (phase == PARENT_EXCHANGE_NORMAL ? rounds >= 3 && rounds <= 130 : rounds == 1),
            "parent exchange round count");
    int child_writer = writer && !strcmp(argv[3], "right");
    require(!writer || child_writer || !strcmp(argv[3], "left"), "parent or child exchange writer");
    for (int i = 0; i < rounds; ++i) {
        char root[32], left[96], right[96];
        snprintf(root, sizeof(root), "parent-round-%d", i);
        tmp_fixture_path(left, sizeof(left), root, "left");
        tmp_fixture_path(right, sizeof(right), root, "right");
        const char *const dirs[] = {left, right};
        if (init) init_parent_exchange(root, dirs);
        else if (writer) parent_exchange_worker(root, dirs, i, child_writer, phase);
        else verify_parent_exchange(root, dirs, i, NULL, phase);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && (!strcmp(argv[1], "--exchange-init") ||
        !strcmp(argv[1], "--exchange-worker") || !strcmp(argv[1], "--exchange-verify")))
        return check_overlapping_exchanges(argc, argv);
    if (argc > 1 && (!strcmp(argv[1], "--parent-exchange-init") ||
        !strcmp(argv[1], "--parent-exchange-worker") || !strcmp(argv[1], "--parent-exchange-verify")))
        return check_parent_exchanges(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--links")) {
        check_link_creation();
        return 0;
    }
    check_trailing_slashes();
    check_noreplace();
    check_dot_components();
    const char *packed = argc > 1 ? argv[1] : "/vmia_vfs_links";
    check_opath_link(packed);
    puts("packed O_PATH links passed");
    require(mkdir("opath", 0700) == 0, "create persistent link directory");
    require(symlink("missing/target", "opath/link") == 0, "create persistent link");
    write_file("opath/regular", "ordinary");
    check_opath_link("opath");
    puts("persistent O_PATH links passed");
    char tmp[] = "/tmp/vmia-vfs-XXXXXX", shm[] = "/dev/shm/vmia-vfs-XXXXXX";
    check_tmp_opath_link(tmp);
    check_tmp_opath_link(shm);
    puts("tmpfs O_PATH links passed");
    char tmp_open[] = "/tmp/vmia-open-XXXXXX", shm_open[] = "/dev/shm/vmia-open-XXXXXX";
    check_tmp_link_opens(tmp_open, packed);
    check_tmp_link_opens(shm_open, packed);
    puts("tmpfs link opens passed");
    char tmp_metadata[] = "/tmp/vmia-metadata-XXXXXX", shm_metadata[] = "/dev/shm/vmia-metadata-XXXXXX";
    check_tmp_link_metadata(tmp_metadata, packed);
    check_tmp_link_metadata(shm_metadata, packed);
    puts("tmpfs link metadata passed");
    char tmp_mutations[] = "/tmp/vmia-mutations-XXXXXX", shm_mutations[] = "/dev/shm/vmia-mutations-XXXXXX";
    check_tmp_link_mutations(tmp_mutations);
    check_tmp_link_mutations(shm_mutations);
    check_tmp_link_mount_boundary();
    puts("tmpfs link mutations passed");
    check_link_creation();
    check_exchange_mounts();
    return 0;
}
