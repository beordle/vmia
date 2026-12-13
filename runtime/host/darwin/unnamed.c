// Unnamed host files on macOS (core/host_unnamed.h). macOS cannot name a file whose names are gone,
// so an unnamed file keeps a staging name, in the host's temporary items of the directory's volume,
// as its safe saves do: the user's temporary directory (confstr _CS_DARWIN_USER_TEMP_DIR) when it is
// on that volume, else the volume's .TemporaryItems/folders.UID. The host clears both in its own time
// (after a crash, say); the description's last reference removes the name (host_unnamed_release),
// and a link is a hard link of it, so that the file the guest names is the one it has open.
//
// The staging name says what the file is: STAGING, then "l" for one that may be named (made without
// O_EXCL) or "x", then what makes it unique. A descriptor knows its path (F_GETPATH), so any process
// that has the file open, however it came by it, knows whether it is staged and whether it may be
// named.

#include "core/host_unnamed.h"
#include "host/posix/errno_map.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAGING "vmia-unnamed-"

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

// Directory `path` on device `device`, made (mode 0700, or `sticky` 01777) when it is not there.
static int on_device(const char *path, dev_t device, int make, int sticky) {
    struct stat status;
    if (make && mkdir(path, sticky ? 01777 : 0700) && errno != EEXIST) return 0;
    if (make && sticky) chmod(path, 01777); // the umask took the bits it wants
    return !stat(path, &status) && S_ISDIR(status.st_mode) && status.st_dev == device;
}

// Where the unnamed files of directory `dir` stage: *base, on its volume. -EOPNOTSUPP for none.
static int staging_directory(int dir, char base[PATH_MAX]) {
    struct stat status;
    if (fstat(dir, &status)) return failure();
    size_t length = confstr(_CS_DARWIN_USER_TEMP_DIR, base, PATH_MAX);
    if (length > 1 && length <= PATH_MAX && on_device(base, status.st_dev, 0, 0)) return 0;
    struct statfs volume;
    if (fstatfs(dir, &volume)) return failure();
    char items[PATH_MAX];
    snprintf(items, sizeof(items), "%s/.TemporaryItems", strcmp(volume.f_mntonname, "/") ? volume.f_mntonname : "");
    int written = snprintf(base, PATH_MAX, "%s/folders.%u", items, (unsigned)getuid());
    if (written <= 0 || written >= PATH_MAX) return -LINUX_EOPNOTSUPP;
    return on_device(items, status.st_dev, 1, 1) && on_device(base, status.st_dev, 1, 0) ? 0 : -LINUX_EOPNOTSUPP;
}

int host_unnamed_create(int64_t dir, uint64_t kflags, uint32_t mode, int64_t *file) {
    int flags = host_open_flags(kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_DIRECTORY));
    if (flags < 0) return -LINUX_EOPNOTSUPP;
    char base[PATH_MAX], path[PATH_MAX];
    int error = staging_directory((int)dir, base);
    for (int attempt = 0; !error; ++attempt) {
        snprintf(path, sizeof(path), "%s/" STAGING "%c%08x%08x", base, kflags & KOPEN_EXCL ? 'x' : 'l',
                 arc4random(), arc4random());
        int fd = open(path, flags | O_CREAT | O_EXCL, (mode_t)(mode & HOST_FILE_PERMISSIONS));
        if (fd >= 0) {
            *file = fd;
            return 0;
        }
        error = errno == EEXIST && attempt < 8 ? 0 : failure();
    }
    return error;
}

// The path `file` has, when it is still the file at that path: 0, or -ENOENT.
static int path_of(int file, char path[PATH_MAX]) {
    struct stat open, named;
    if (fcntl(file, F_GETPATH, path) < 0 || fstat(file, &open) || lstat(path, &named) ||
        open.st_dev != named.st_dev || open.st_ino != named.st_ino)
        return -LINUX_ENOENT;
    return 0;
}

// The kind of staging name `path` is ('l' or 'x'), or 0 for another path.
static char staging_kind(const char *path) {
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    return strncmp(name, STAGING, sizeof(STAGING) - 1) ? 0 : name[sizeof(STAGING) - 1];
}

int host_unnamed_link(int64_t file, int64_t dir, const char *name) {
    char path[PATH_MAX];
    int error = path_of((int)file, path);
    if (!error && staging_kind(path) == 'x') error = -LINUX_ENOENT; // O_EXCL: never named
    if (!error && linkat(AT_FDCWD, path, (int)dir, name, 0)) error = failure();
    // Named now, it is a file as any other (Linux's I_LINKABLE ends with the link): its staging name
    // goes.
    if (!error && staging_kind(path)) unlink(path);
    return error;
}

int host_unnamed_staged(int64_t file) {
    char path[PATH_MAX];
    return !path_of((int)file, path) && staging_kind(path);
}

void host_unnamed_release(int64_t file) {
    char path[PATH_MAX];
    if (!path_of((int)file, path) && staging_kind(path)) unlink(path);
}
