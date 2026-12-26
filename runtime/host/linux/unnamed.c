// Unnamed host files on Linux (core/host_unnamed.h): the host's own O_TMPFILE, which keeps
// I_LINKABLE as the guest's Linux would, and links what a descriptor is through its magic link.

#include "core/host_unnamed.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

int host_unnamed_create(int64_t dir, uint64_t kflags, uint32_t mode, int64_t *file) {
    int flags = host_open_flags(kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_DIRECTORY));
    if (flags < 0) return -LINUX_EOPNOTSUPP;
    int fd = openat((int)dir, ".", flags | O_TMPFILE, (mode_t)(mode & HOST_FILE_PERMISSIONS));
    if (fd < 0) return failure();
    *file = fd;
    return 0;
}

int host_unnamed_link(int64_t file, int64_t dir, const char *name) {
    char source[48];
    snprintf(source, sizeof(source), "/proc/thread-self/fd/%d", (int)file);
    return linkat(AT_FDCWD, source, (int)dir, name, AT_SYMLINK_FOLLOW) ? failure() : 0;
}

int host_unnamed_staged(int64_t file) {
    (void)file;
    return 0;
}

void host_unnamed_release(int64_t file) { (void)file; }
