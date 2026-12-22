/* open() takes its descriptor before it looks at the path (Linux's get_unused_fd_flags, then
   do_filp_open): at RLIMIT_NOFILE it fails with EMFILE and makes nothing, whatever O_CREAT asks.
   Wine's server makes a temporary file for each anonymous mapping (mkstemps: O_CREAT|O_EXCL) and
   removes its name once it has it open: when EMFILE left the file made, each such failure left an
   empty file behind. Self-checking; the native kernel is its oracle. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed;

static void expect_emfile(const char *what, int fd, int error, const char *made) {
    struct stat status;
    int exists = made && stat(made, &status) == 0;
    if (fd >= 0 || error != EMFILE || exists) {
        printf("%s: fd %d errno %d (%s), %s\n", what, fd, fd < 0 ? error : 0, fd < 0 ? strerror(error) : "",
               exists ? "the file was made" : "no file");
        failed = 1;
    }
    if (fd >= 0) close(fd);
    if (exists) unlink(made);
}

int main(void) {
    char dir[] = "/tmp/emfile_create.XXXXXX";
    if (!mkdtemp(dir)) return perror("mkdtemp"), 1;
    if (chdir(dir)) return perror("chdir"), 1;
    struct rlimit limit = {64, 64};
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = 64;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit"), 1;
    int filled = 0, last = -1;
    for (int fd; (fd = open("/dev/null", O_RDONLY)) >= 0; filled++) last = fd;
    if (errno != EMFILE || filled < 32) return printf("filling the table: %d, %s\n", filled, strerror(errno)), 1;

    errno = 0;
    int fd = open("made-excl", O_RDWR | O_CREAT | O_EXCL, 0600);
    expect_emfile("open(O_CREAT|O_EXCL)", fd, errno, "made-excl");
    errno = 0;
    fd = open("made-creat", O_RDWR | O_CREAT | O_TRUNC, 0600);
    expect_emfile("open(O_CREAT|O_TRUNC)", fd, errno, "made-creat");
    errno = 0;
    fd = openat(AT_FDCWD, "made-at", O_WRONLY | O_CREAT, 0600);
    expect_emfile("openat(O_CREAT)", fd, errno, "made-at");
    // The descriptor comes first: EMFILE, not ENOENT, for a name that is not there.
    errno = 0;
    fd = open("missing/name", O_RDONLY);
    expect_emfile("open(missing)", fd, errno, NULL);
    errno = 0;
    fd = open(".", O_TMPFILE | O_RDWR, 0600);
    if (!(fd < 0 && errno == EOPNOTSUPP)) expect_emfile("open(O_TMPFILE)", fd, errno, NULL);
    // The flags come before the descriptor (build_open_flags): O_TMPFILE read-only is EINVAL.
    errno = 0;
    fd = open(".", O_TMPFILE | O_RDONLY, 0600);
    if (fd >= 0 || errno != EINVAL) {
        printf("open(O_TMPFILE|O_RDONLY): fd %d errno %d (%s), not EINVAL\n", fd, errno, strerror(errno));
        failed = 1;
        if (fd >= 0) close(fd);
    }

    // One descriptor free: the open makes its file.
    close(last);
    fd = open("made-last", O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) printf("open with one descriptor free: %s\n", strerror(errno)), failed = 1;
    else close(fd);
    unlink("made-last");
    if (chdir("/") || rmdir(dir)) printf("%s: not empty: %s\n", dir, strerror(errno)), failed = 1;
    if (failed) return 1;
    printf("emfile_create ok\n");
    return 0;
}
