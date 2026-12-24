// copy_file_range, sendfile, splice, tee and posix_fadvise as Linux answers them, in a directory of its own made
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
#include <sys/socket.h>
#include <sys/wait.h>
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

static void drain(const char *what, int fd) {
    char text[64] = {0};
    long got = read(fd, text, sizeof(text) - 1);
    if (got < 0) printf("%s: -1 %s\n", what, strerrorname_np(errno));
    else printf("%s: '%s'\n", what, text);
}

// splice and tee between files, pipes and sockets: what each returns, what moved, what stayed.
static void splices(void) {
    int in = make("splice-in", "splice and tee"), out = make("splice-out", "");
    int a[2], b[2];
    if (in < 0 || out < 0 || pipe(a) || pipe(b)) return;
    loff_t offset = 7;
    result("file to pipe at offset", splice(in, &offset, a[1], NULL, 3, 0));
    printf("offset now %lld\n", (long long)offset);
    result("file to pipe at position", splice(in, NULL, a[1], NULL, 6, 0));
    result("in position", lseek(in, 0, SEEK_CUR));
    result("tee", tee(a[0], b[1], 100, 0));
    drain("tee'd copy", b[0]);
    result("pipe to pipe", splice(a[0], NULL, b[1], NULL, 4, 0));
    drain("moved", b[0]);
    offset = 2;
    result("pipe to file at offset", splice(a[0], NULL, out, &offset, 100, 0));
    printf("offset now %lld\n", (long long)offset);
    holds("splice-out");
    result("empty pipe, nonblocking", splice(a[0], NULL, out, NULL, 4, SPLICE_F_NONBLOCK));
    result("tee empty, nonblocking", tee(a[0], b[1], 4, SPLICE_F_NONBLOCK));
    close(a[1]);
    result("pipe at its end", splice(a[0], NULL, out, NULL, 4, 0));
    if (pipe(a)) return;
    result("nothing", splice(in, NULL, a[1], NULL, 0, 0));
    result("unknown flag", splice(in, NULL, a[1], NULL, 4, 0x100));
    offset = 0;
    result("offset of a pipe", splice(in, NULL, a[1], &offset, 4, 0));
    result("two files", splice(in, NULL, out, NULL, 4, 0));
    result("one pipe both ends", splice(a[0], NULL, a[1], NULL, 4, 0));
    result("from a write end", splice(a[1], NULL, out, NULL, 4, 0));
    result("tee of a file", tee(in, a[1], 4, 0));
    offset = 0x7ffffffffffffffeLL;
    if (write(a[1], "xyz", 3) != 3) return;
    result("past the largest offset", splice(a[0], NULL, out, &offset, 3, 0));
    int appending = open(at("splice-out"), O_WRONLY | O_APPEND);
    result("to appending", splice(a[0], NULL, appending, NULL, 3, 0));
    close(appending);
    drain("still in the pipe", a[0]);

    // A relay as Go's io.Copy makes one: socket to pipe to socket, nonblocking, the target's buffer
    // small, so that writes come up short and what did not go stays in the pipe.
    int from[2], to[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, from) ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, to))
        return;
    int small = 4096;
    setsockopt(to[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    enum { TOTAL = 256 * 1024 };
    static unsigned char sent[TOTAL], got[TOTAL];
    for (int i = 0; i < TOTAL; ++i) sent[i] = (unsigned char)(i * 7 + i / 251);
    long written = 0, relayed = 0, received = 0, rounds = 0, in_pipe = 0;
    while (received < TOTAL && rounds++ < 1000000) {
        if (written < TOTAL) {
            long n = write(from[1], sent + written, TOTAL - written);
            if (n > 0) written += n;
        }
        long n = splice(from[0], NULL, b[1], NULL, 65536, SPLICE_F_NONBLOCK | SPLICE_F_MOVE);
        if (n > 0) in_pipe += n;
        n = splice(b[0], NULL, to[0], NULL, 65536, SPLICE_F_NONBLOCK | SPLICE_F_MOVE);
        if (n > 0) in_pipe -= n, relayed += n;
        n = read(to[1], got + received, TOTAL - received);
        if (n > 0) received += n;
    }
    printf("relay: %ld bytes, intact %d\n", received, received == TOTAL && !memcmp(sent, got, TOTAL));
    for (int i = 0; i < 2; ++i) close(from[i]), close(to[i]), close(a[i]), close(b[i]);
    close(in), close(out);
    unlink(at("splice-in")), unlink(at("splice-out"));
}

// One read of a pipe takes all it holds up to the count asked, beyond 64 KiB too where
// F_SETPIPE_SZ made it larger (Linux's pipe_read).
static void pipe_read_whole(void) {
    enum { HELD = 300000 };
    static unsigned char bytes[2 * HELD];
    int p[2];
    if (pipe(p)) return;
    long grown = fcntl(p[1], F_SETPIPE_SZ, 1 << 20);
    long written = write(p[1], bytes, HELD);
    printf("large pipe: %d, wrote %ld, one read takes %ld\n", grown >= HELD, written, (long)read(p[0], bytes, sizeof(bytes)));
    close(p[0]), close(p[1]);
}

// tee beside a reader of the same pipe: each tee copies one run of what the pipe holds at that
// moment, so what it puts in its target follows the stream without a gap, however the reader takes
// bytes from the source meanwhile (Linux's link_pipe holds both pipes). A writer and a reader of
// the source are other processes.
static void tee_beside_reader(void) {
    enum { TOTAL = 16 << 20, WAY = 251 };
    int a[2], b[2];
    if (pipe(a) || pipe(b)) return;
    fcntl(a[0], F_SETPIPE_SZ, 1 << 20);
    fcntl(b[0], F_SETPIPE_SZ, 1 << 20);
    pid_t writer = fork();
    if (writer == 0) {
        static unsigned char chunk[WAY * 64];
        for (size_t i = 0; i < sizeof(chunk); ++i) chunk[i] = (unsigned char)(i % WAY);
        for (long sent = 0; sent < TOTAL; sent += (long)sizeof(chunk))
            if (write(a[1], chunk, sizeof(chunk)) != (ssize_t)sizeof(chunk)) _exit(1);
        _exit(0);
    }
    pid_t reader = fork();
    if (reader == 0) {
        close(a[1]);
        static unsigned char sink[61];
        while (read(a[0], sink, sizeof(sink)) > 0) {}
        _exit(0);
    }
    close(a[1]);
    static unsigned char copied[1 << 20];
    long tees = 0, gaps = 0;
    for (;;) {
        long n = tee(a[0], b[1], sizeof(copied), 0);
        if (n <= 0) break;
        ++tees;
        long r = 0;
        for (long got; r < n && (got = read(b[0], copied + r, (size_t)(n - r))) > 0;) r += got;
        if (r != n) break;
        for (long i = 1; i < n; ++i)
            if (copied[i] != (copied[i - 1] + 1) % WAY) ++gaps;
    }
    waitpid(writer, NULL, 0);
    waitpid(reader, NULL, 0);
    printf("tee beside a reader: %s\n", tees && !gaps ? "every run follows the stream" : "a run skips bytes");
    close(a[0]), close(b[0]), close(b[1]);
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

    splices();
    pipe_read_whole();
    tee_beside_reader();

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
