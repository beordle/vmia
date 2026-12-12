#include "core/host_preflight.h"
#include "snapshot_lazy.h"
#include "preflight.h"
#include "core/snapshot/preflight.h"

#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

int preflight_read_file(const char *path, int (*visit)(const SnapshotSource *, void *), void *context) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    SnapshotSource source;
    PosixSnapshotFileSource backing;
    int rc = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !posix_snapshot_source_file_init(&source, &backing, fd))
        rc = visit(&source, context);
    close(fd);
    return rc;
}

int preflight_directory(const char *path, DirectoryCase *behavior) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    *behavior = CASE_UNKNOWN;
#ifdef _PC_CASE_SENSITIVE
    long sensitive = fpathconf(fd, _PC_CASE_SENSITIVE);
    if (sensitive >= 0) *behavior = sensitive ? CASE_SENSITIVE : CASE_INSENSITIVE;
#elif defined(__linux__) && defined(FS_CASEFOLD_FL)
    int flags = 0;
    if (!ioctl(fd, FS_IOC_GETFLAGS, &flags) && (flags & FS_CASEFOLD_FL)) *behavior = CASE_INSENSITIVE;
#endif
    close(fd);
    return 0;
}

// Keeping the original fd open only prevents pathname substitution, not in-place writes.
// Clone into an unlinked private file, falling back to a bounded copy across filesystems.
static int copy_contents(int input, int output, off_t size) {
#ifdef FICLONE
    if (!ioctl(output, FICLONE, input)) return 0;
#endif
    unsigned char buf[65536];
    while (size > 0) {
        ssize_t n = read(input, buf, size < (off_t)sizeof(buf) ? (size_t)size : sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        for (ssize_t at = 0; at < n;) {
            ssize_t written = write(output, buf + at, (size_t)(n - at));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return -1;
            at += written;
        }
        size -= n;
    }
    return 0;
}

static int pin_file(const char *path) {
    int input = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    if (input < 0) return -1;
    char tmp[] = "/tmp/vmia-pin.XXXXXX";
    int output = -1, reader = -1, ok = 0;
    struct stat before, after, a, b;
    if (fstat(input, &before) || !S_ISREG(before.st_mode) || before.st_size <= 0) goto done;
    output = mkstemp(tmp);
    if (output < 0) goto done;
    reader = open(tmp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (unlink(tmp) || reader < 0 || fstat(reader, &a) || fstat(output, &b) ||
        a.st_dev != b.st_dev || a.st_ino != b.st_ino || a.st_nlink) goto done;
    if (copy_contents(input, output, before.st_size) || fstat(reader, &a) || a.st_size != before.st_size ||
        fstat(input, &after) || before.st_size != after.st_size) goto done;
#ifdef __APPLE__
    ok = before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec &&
         before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    ok = before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
done:
    close(input);
    if (output >= 0 && close(output)) ok = 0;
    if (!ok && reader >= 0) close(reader);
    return ok ? reader : -1;
}

const char *posix_handoff_open(const char *root, const char *restore, int ro, const char *digest,
                               int *pack, int *image) {
    int profile = restore && getenv("VMIA_HANDOFF_PROFILE");
    struct timespec start = {0}, pinned = {0}, checked = {0};
    if (profile) clock_gettime(CLOCK_MONOTONIC, &start);
    *image = -1;
    *pack = pin_file(root);
    if (*pack < 0) return "cannot pin local root pack";
    if (!restore) return NULL;
    *image = pin_file(restore);
    if (profile) clock_gettime(CLOCK_MONOTONIC, &pinned);
    SnapshotSource src, target;
    PosixSnapshotFileSource s, t;
    const char *error = "cannot pin local snapshot";
    if (*image >= 0 && !posix_snapshot_source_file_init(&src, &s, *image) &&
        !posix_snapshot_source_file_init(&target, &t, *pack))
        error = snapshot_handoff_check(&src, &target, ro, digest);
    if (profile) {
        clock_gettime(CLOCK_MONOTONIC, &checked);
        fprintf(stderr, "handoff check {\"pin_ms\":%.2f,\"check_ms\":%.2f}\n",
                (pinned.tv_sec - start.tv_sec) * 1000.0 + (pinned.tv_nsec - start.tv_nsec) / 1e6,
                (checked.tv_sec - pinned.tv_sec) * 1000.0 + (checked.tv_nsec - pinned.tv_nsec) / 1e6);
    }
    if (error) {
        close(*pack);
        if (*image >= 0) close(*image);
        *pack = *image = -1;
    }
    return error;
}
