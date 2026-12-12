#include "core/host_preflight.h"
#include "snapshot_lazy.h"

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
