// copy_file_range, sendfile and posix_fadvise as Linux answers them, in a directory of its own made
// below argv[1] (and removed after: /tmp is shared, and another run's files are not this one's): what
// each call returns (or its errno), where the offsets and positions end, and what the files hold.
// run.sh runs it natively and under the worker and compares the two outputs line by line.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/sendfile.h>
#include <unistd.h>

static char directory[512];

static const char *at(const char *name) {
    static char paths[4][600];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, sizeof(paths[0]), "%s/%s", directory, name);
    return path;
}

static int make(const char *name, const char *text) {
    int fd = open(at(name), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0 && write(fd, text, strlen(text)) != (ssize_t)strlen(text)) return -1;
    if (fd >= 0) lseek(fd, 0, SEEK_SET);
    return fd;
}

static void result(const char *what, long value) {
    if (value < 0) printf("%s: -1 %s\n", what, strerrorname_np(errno));
    else printf("%s: %ld\n", what, value);
}

static void holds(const char *name) {
    char text[128] = {0};
    int fd = open(at(name), O_RDONLY);
    if (fd < 0 || read(fd, text, sizeof(text) - 1) < 0) strcpy(text, "?");
    if (fd >= 0) close(fd);
    printf("%s holds '%s'\n", name, text);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    snprintf(directory, sizeof(directory), "%s/copy.XXXXXX", argv[1]);
    if (!mkdtemp(directory)) return 1;
    int in = make("in", "0123456789"), out = make("out", "");
    if (in < 0 || out < 0) return 1;

    result("copy at positions", copy_file_range(in, NULL, out, NULL, 4, 0));
    result("in position", lseek(in, 0, SEEK_CUR));
    result("out position", lseek(out, 0, SEEK_CUR));
    loff_t in_offset = 6, out_offset = 1;
    result("copy at offsets", copy_file_range(in, &in_offset, out, &out_offset, 100, 0));
    printf("offsets now %lld %lld\n", (long long)in_offset, (long long)out_offset);
    holds("out");
    in_offset = 10;
    result("copy at the end", copy_file_range(in, &in_offset, out, NULL, 4, 0));
    result("copy nothing", copy_file_range(in, NULL, out, NULL, 0, 0));
    result("flags", copy_file_range(in, NULL, out, NULL, 4, 1));
    in_offset = -1;
    result("negative offset", copy_file_range(in, &in_offset, out, NULL, 4, 0));
    int read_only = open(at("in"), O_RDONLY), appending = open(at("out"), O_WRONLY | O_APPEND);
    result("to read-only", copy_file_range(in, NULL, read_only, NULL, 4, 0));
    result("to appending", copy_file_range(in, NULL, appending, NULL, 4, 0));
    int dir = open(directory, O_RDONLY | O_DIRECTORY);
    result("from a directory", copy_file_range(dir, NULL, out, NULL, 4, 0));
    int pipes[2];
    if (pipe(pipes)) return 1;
    result("to a pipe", copy_file_range(in, NULL, pipes[1], NULL, 4, 0));
    result("bad descriptor", copy_file_range(99, NULL, out, NULL, 4, 0));
    in_offset = 0, out_offset = 3;
    result("overlapping", copy_file_range(in, &in_offset, in, &out_offset, 5, 0));
    in_offset = 5, out_offset = 0;
    result("beside each other", copy_file_range(in, &in_offset, in, &out_offset, 5, 0));
    holds("in");

    int source = make("source", "sendfile!"), target = make("target", "");
    result("sendfile at position", sendfile(target, source, NULL, 4));
    result("source position", lseek(source, 0, SEEK_CUR));
    off_t offset = 4;
    result("sendfile at offset", sendfile(target, source, &offset, 100));
    printf("offset now %lld\n", (long long)offset);
    result("source position", lseek(source, 0, SEEK_CUR));
    holds("target");
    offset = 0;
    result("sendfile to a pipe", sendfile(pipes[1], source, &offset, 9));
    char piped[16] = {0};
    result("pipe read", read(pipes[0], piped, sizeof(piped) - 1));
    printf("piped '%s'\n", piped);
    result("sendfile from a pipe", sendfile(target, pipes[0], NULL, 4));
    result("sendfile to appending", sendfile(appending, source, NULL, 4));

    // posix_fadvise returns the error itself.
    printf("fadvise: %s\n", strerrorname_np(posix_fadvise(in, 0, 100, POSIX_FADV_SEQUENTIAL)) ?: "0");
    printf("fadvise bad advice: %s\n", strerrorname_np(posix_fadvise(in, 0, 100, 9)) ?: "0");
    printf("fadvise negative length: %s\n", strerrorname_np(posix_fadvise(in, 0, -1, 0)) ?: "0");
    printf("fadvise pipe: %s\n", strerrorname_np(posix_fadvise(pipes[0], 0, 0, 0)) ?: "0");
    printf("fadvise bad descriptor: %s\n", strerrorname_np(posix_fadvise(99, 0, 0, 0)) ?: "0");
    static const char *const names[] = {"in", "out", "source", "target"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) unlink(at(names[i]));
    rmdir(directory);
    return 0;
}
