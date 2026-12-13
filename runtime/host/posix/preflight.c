#include "core/host_preflight.h"
#include "snapshot_lazy.h"
#include "preflight.h"
#include "handoff.h"
#include "core/snapshot/preflight.h"

#include <errno.h>
#include <stdlib.h>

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
                               int *pack, int *image, char pack_hash[65]) {
    pack_hash[0] = 0;
    *image = -1;
    *pack = pin_file(root);
    if (*pack < 0) return "cannot pin local root pack";
    if (!restore) return NULL;
    SnapshotSource src, target;
    PosixSnapshotFileSource s, t;
    const char *error = "cannot hash pinned root pack";
    if (posix_snapshot_source_file_init(&target, &t, *pack) || snapshot_pack_digest(&target, pack_hash)) goto fail;
    char cut[65];
    if (digest && !strcmp(digest, "-")) {
        error = "missing standby snapshot digest";
        if (handoff_wait_cut(pack_hash, cut)) goto fail;
        digest = cut;
    }
    *image = pin_file(restore);
    error = "cannot pin local snapshot";
    if (*image < 0 || posix_snapshot_source_file_init(&src, &s, *image)) goto fail;
    error = snapshot_handoff_check(&src, pack_hash, ro, digest);
    if (!error) return NULL;
fail:
    close(*pack);
    if (*image >= 0) close(*image);
    *pack = *image = -1;
    return error;
}
