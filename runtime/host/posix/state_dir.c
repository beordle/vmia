// The state directory's files on a POSIX host (core/instance/launch.h, refactor/31-cli.md
// section 2.1): directories; a file written whole or not at all (a download, which core/fetch
// fetches: refactor/34-fetch.md); an image's files, written as the command line reads them from
// its archive, never through a symbolic link.

#include "core/instance/launch.h"

#include "core/fd/owner.h"
#include "core/linux_errno.h"
#include "host/posix/host_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// ~/.vmia: where a POSIX host's user keeps state, as a fact of the host (HOME), not a setting.
const char *instance_default_state_dir(char *buffer, size_t size) {
    const char *home = getenv("HOME");
    return home && *home == '/' && snprintf(buffer, size, "%s/.vmia", home) < (int)size ? buffer : NULL;
}

InstancePathKind instance_path_kind(const char *path) {
    struct stat status;
    if (stat(path, &status)) return INSTANCE_PATH_NONE;
    return S_ISDIR(status.st_mode) ? INSTANCE_PATH_DIRECTORY : INSTANCE_PATH_FILE;
}

int instance_make_guest_root(const char *path) {
    if (instance_make_directory(path)) return INSTANCE_FAILED;
    struct stat status;
    if (stat(path, &status) || ((status.st_mode & 07777) == 0700 && chmod(path, 0755))) {
        fprintf(stderr, "vmia: cannot open %s to the guest's users: %s\n", path, strerror(errno));
        return INSTANCE_FAILED;
    }
    return 0;
}

int instance_make_directory(const char *path) {
    char partial[4096];
    if (snprintf(partial, sizeof(partial), "%s", path) >= (int)sizeof(partial)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", path);
        return INSTANCE_FAILED;
    }
    // Each directory on the way, then the last.
    for (char *slash = partial + 1;; ++slash) {
        slash = strchr(slash, '/');
        if (slash) *slash = 0;
        if (*partial && mkdir(partial, 0700) && errno != EEXIST) {
            fprintf(stderr, "vmia: cannot make the directory %s: %s\n", partial, strerror(errno));
            return INSTANCE_FAILED;
        }
        if (!slash) break;
        *slash = '/';
    }
    struct stat status;
    if (stat(path, &status) || !S_ISDIR(status.st_mode)) {
        fprintf(stderr, "vmia: %s is not a directory\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}

// A name next to `path` for its contents while they are made: this process's own.
static int partial_name(const char *path, char *out, size_t size) {
    return snprintf(out, size, "%s.partial-%ld", path, (long)getpid()) < (int)size ? 0 : -1;
}

struct InstanceFile {
    int fd;
    char path[4096], partial[4096];
};

InstanceFile *instance_file_begin(const char *path) {
    InstanceFile *file = calloc(1, sizeof(*file));
    if (!file) {
        fputs("vmia: out of memory\n", stderr);
        return NULL;
    }
    if (snprintf(file->path, sizeof(file->path), "%s", path) >= (int)sizeof(file->path) ||
        partial_name(path, file->partial, sizeof(file->partial))) {
        fprintf(stderr, "vmia: %s: the path is too long\n", path);
        free(file);
        return NULL;
    }
    file->fd = open(file->partial, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file->fd < 0) {
        fprintf(stderr, "vmia: cannot write %s: %s\n", file->partial, strerror(errno));
        free(file);
        return NULL;
    }
    return file;
}

int instance_file_write(InstanceFile *file, const void *data, size_t size) {
    const char *bytes = data;
    while (size) {
        ssize_t written = write(file->fd, bytes, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            fprintf(stderr, "vmia: cannot write %s: %s\n", file->partial, written < 0 ? strerror(errno) : "no room");
            return INSTANCE_FAILED;
        }
        bytes += written;
        size -= (size_t)written;
    }
    return 0;
}

int instance_file_commit(InstanceFile *file) {
    int failed = close(file->fd) || rename(file->partial, file->path);
    if (failed) {
        fprintf(stderr, "vmia: cannot write %s: %s\n", file->path, strerror(errno));
        unlink(file->partial);
    }
    free(file);
    return failed ? INSTANCE_FAILED : 0;
}

void instance_file_abort(InstanceFile *file) {
    if (!file) return;
    close(file->fd);
    unlink(file->partial);
    free(file);
}

static int remove_one(const char *path, const struct stat *status, int kind, struct FTW *walk) {
    (void)status, (void)walk;
    // A directory the archive made read-only is emptied all the same.
    if (kind == FTW_DP) return rmdir(path);
    return unlink(path);
}

static int unlock_one(const char *path, const struct stat *status, int kind, struct FTW *walk) {
    (void)walk;
    if (kind == FTW_D) chmod(path, (status->st_mode & 07777) | 0700);
    return 0;
}

// Removes the directory `path` and what it holds, as far as it can.
static void remove_tree(const char *path) {
    nftw(path, unlock_one, 16, FTW_PHYS);
    nftw(path, remove_one, 16, FTW_DEPTH | FTW_PHYS);
}

// ---- An image's files (core/instance/launch.h) --------------------------------------------------

// A directory's mode and time, set once everything in it is written (a read-only one could not be
// written into).
typedef struct {
    char *path;
    uint32_t mode; // 07777, as the archive has it
    uint32_t uid, gid;
    int64_t mtime;
} Later;

struct InstanceTree {
    char *directory, *partial;
    int root;      // the partial directory, which every path is opened under
    int file;      // the file being written, or -1
    char *file_path;
    uint32_t file_mode; // 07777, as the archive has it
    uint32_t file_uid, file_gid;
    int64_t file_mtime;
    Later *later;
    size_t later_count, later_capacity;
};

static int tree_failed(const InstanceTree *tree, const char *what, const char *path, int error) {
    fprintf(stderr, "vmia: cannot %s %s in %s: %s\n", what, *path ? path : "/", tree->directory, strerror(error));
    return INSTANCE_FAILED;
}

// The directory that holds `path` (relative to the tree's root, made safe by the archive reader),
// opened without following a link, the directories on the way made when the archive has none of
// its own for them; and the last component in *leaf. The descriptor, or -1 with errno.
static int open_parent(InstanceTree *tree, char *path, const char **leaf) {
    int at = dup(tree->root);
    char *part = path;
    for (char *slash; at >= 0 && (slash = strchr(part, '/')); part = slash + 1) {
        *slash = 0;
        int next = openat(at, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && !mkdirat(at, part, 0755))
            next = openat(at, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = errno;
        *slash = '/';
        close(at);
        at = next;
        errno = error;
    }
    *leaf = part;
    return at;
}

// What is at `leaf` in `parent` goes, unless it is a directory and `keep_directory`.
static int clear(int parent, const char *leaf, int keep_directory) {
    struct stat status;
    if (fstatat(parent, leaf, &status, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(status.st_mode)) {
        if (keep_directory) return 1;
        errno = EISDIR; // tar does not replace a directory with something else either
        return -1;
    }
    return unlinkat(parent, leaf, 0);
}

// An image's files are root's unless the archive says otherwise: the owner, the group and the
// set-user-ID, set-group-ID and sticky bits that are not root's and plain go into the record every
// host directory keeps them in (core/fd/owner.h; refactor/15-credentials.md, section 4), written
// on the open file `fd` before its mode can forbid it. The host file keeps only the permission
// bits. A host file system without records keeps the files the standard user's, as before: tar
// run by a user who cannot chown unpacks the same way.
static int record_owner(const InstanceTree *tree, int fd, const char *path, uint32_t uid, uint32_t gid, uint32_t mode) {
    if (!uid && !gid && !(mode & KERNEL_OWNER_SPECIAL_BITS)) return 0;
    KernelOwner record = {.uid = uid, .gid = gid, .mode = mode & KERNEL_OWNER_SPECIAL_BITS};
    int error = host_owner_write_fd(fd, &record);
    if (!error || error == -LINUX_EPERM || error == -LINUX_EOPNOTSUPP) return 0;
    fprintf(stderr, "vmia: cannot record the owner of %s in %s: Linux error %d\n", *path ? path : "/", tree->directory,
            -error);
    return INSTANCE_FAILED;
}

static void times_of(int64_t mtime, struct timespec times[2]) {
    times[0] = (struct timespec){.tv_sec = (time_t)mtime};
    times[1] = times[0];
}

InstanceTree *instance_tree_begin(const char *directory) {
    InstanceTree *tree = calloc(1, sizeof(*tree));
    char partial[4096];
    if (!tree || partial_name(directory, partial, sizeof(partial))) {
        fprintf(stderr, "vmia: %s: %s\n", directory, tree ? "the path is too long" : "no memory");
        free(tree);
        return NULL;
    }
    tree->file = -1;
    tree->directory = strdup(directory);
    tree->partial = strdup(partial);
    remove_tree(partial); // what a vmia that was killed while it unpacked left
    if (!tree->directory || !tree->partial || mkdir(partial, 0700) ||
        (tree->root = open(partial, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
        fprintf(stderr, "vmia: cannot make the directory %s: %s\n", partial, strerror(errno));
        rmdir(partial);
        free(tree->directory);
        free(tree->partial);
        free(tree);
        return NULL;
    }
    return tree;
}

static int remember_directory(InstanceTree *tree, const TarEntry *entry) {
    if (tree->later_count == tree->later_capacity) {
        size_t capacity = tree->later_capacity ? tree->later_capacity * 2 : 256;
        Later *later = realloc(tree->later, capacity * sizeof(*later));
        if (!later) return tree_failed(tree, "make", entry->path, ENOMEM);
        tree->later = later;
        tree->later_capacity = capacity;
    }
    char *path = strdup(entry->path);
    if (!path) return tree_failed(tree, "make", entry->path, ENOMEM);
    tree->later[tree->later_count++] = (Later){path, entry->mode & 07777, entry->uid, entry->gid, entry->mtime};
    return 0;
}

// A directory the archive names again (or one made on the way to a file before its own entry):
// its last entry is the one that holds, as tar has it. The search runs only for those.
static int redo_directory(InstanceTree *tree, const TarEntry *entry) {
    for (size_t i = tree->later_count; i-- > 0;) {
        Later *later = &tree->later[i];
        if (strcmp(later->path, entry->path)) continue;
        later->mode = entry->mode & 07777;
        later->uid = entry->uid;
        later->gid = entry->gid;
        later->mtime = entry->mtime;
        return 0;
    }
    return remember_directory(tree, entry);
}

int instance_tree_add(InstanceTree *tree, const TarEntry *entry) {
    // The host file has the permission bits and the sticky bit (of /tmp), never set-user-ID or
    // set-group-ID: those, with the owner, are the record's (record_owner).
    uint32_t mode = entry->mode & 01777;
    if (entry->type == TAR_CHARACTER || entry->type == TAR_BLOCK) return 0;
    if (entry->type == TAR_DIRECTORY && !*entry->path) return remember_directory(tree, entry);
    char *path = strdup(entry->path);
    if (!path) return tree_failed(tree, "make", entry->path, ENOMEM);
    const char *leaf;
    int parent = open_parent(tree, path, &leaf);
    int status = 0;
    struct timespec times[2];
    times_of(entry->mtime, times);
    if (parent < 0) {
        status = tree_failed(tree, "make", entry->path, errno);
    } else if (entry->type == TAR_DIRECTORY) {
        int kept = clear(parent, leaf, 1);
        if (kept < 0 || (!kept && mkdirat(parent, leaf, 0700)))
            status = tree_failed(tree, "make the directory", entry->path, errno);
        else status = kept ? redo_directory(tree, entry) : remember_directory(tree, entry);
    } else if (clear(parent, leaf, 0)) {
        status = tree_failed(tree, "replace", entry->path, errno);
    } else if (entry->type == TAR_FILE) {
        tree->file = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (tree->file < 0) {
            status = tree_failed(tree, "make", entry->path, errno);
        } else {
            tree->file_path = path;
            tree->file_mode = entry->mode & 07777;
            tree->file_uid = entry->uid;
            tree->file_gid = entry->gid;
            tree->file_mtime = entry->mtime;
            path = NULL;
        }
    } else if (entry->type == TAR_SYMLINK) {
        if (symlinkat(entry->link, parent, leaf)) status = tree_failed(tree, "make the link", entry->path, errno);
        else utimensat(parent, leaf, times, AT_SYMLINK_NOFOLLOW);
    } else if (entry->type == TAR_HARDLINK) {
        // The file it names, found as safely; a link to a symbolic link is to the link itself.
        char *source = strdup(entry->link);
        const char *source_leaf;
        int source_parent = source ? open_parent(tree, source, &source_leaf) : -1;
        if (source_parent < 0 || linkat(source_parent, source_leaf, parent, leaf, 0))
            status = tree_failed(tree, "link", entry->path, source ? errno : ENOMEM);
        if (source_parent >= 0) close(source_parent);
        free(source);
    } else if (entry->type == TAR_FIFO) {
        if (mkfifoat(parent, leaf, mode)) status = tree_failed(tree, "make the fifo", entry->path, errno);
        else utimensat(parent, leaf, times, AT_SYMLINK_NOFOLLOW);
    }
    if (parent >= 0) close(parent);
    free(path);
    return status;
}

int instance_tree_write(InstanceTree *tree, const void *data, size_t size) {
    for (const char *bytes = data; size;) {
        ssize_t put = write(tree->file, bytes, size);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return tree_failed(tree, "write", tree->file_path, put < 0 ? errno : EIO);
        bytes += put;
        size -= (size_t)put;
    }
    return 0;
}

int instance_tree_end_file(InstanceTree *tree) {
    struct timespec times[2];
    times_of(tree->file_mtime, times);
    int status = 0;
    status = record_owner(tree, tree->file, tree->file_path, tree->file_uid, tree->file_gid, tree->file_mode);
    if (!status && (fchmod(tree->file, tree->file_mode & 01777) || futimens(tree->file, times)))
        status = tree_failed(tree, "finish", tree->file_path, errno);
    if (close(tree->file) && !status) status = tree_failed(tree, "write", tree->file_path, errno);
    tree->file = -1;
    free(tree->file_path);
    tree->file_path = NULL;
    return status;
}

static void free_tree(InstanceTree *tree) {
    if (tree->file >= 0) close(tree->file);
    if (tree->root >= 0) close(tree->root);
    for (size_t i = 0; i < tree->later_count; ++i) free(tree->later[i].path);
    free(tree->later);
    free(tree->file_path);
    free(tree->directory);
    free(tree->partial);
    free(tree);
}

int instance_tree_commit(InstanceTree *tree) {
    // The directories' modes and times, the deepest first: the archive lists a directory before
    // what it holds.
    int status = 0;
    for (size_t i = tree->later_count; !status && i-- > 0;) {
        Later *later = &tree->later[i];
        int directory;
        if (*later->path) {
            const char *leaf;
            int parent = open_parent(tree, later->path, &leaf);
            directory = parent < 0 ? -1 : openat(parent, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (parent >= 0) close(parent);
        } else {
            directory = dup(tree->root);
        }
        struct timespec times[2];
        times_of(later->mtime, times);
        if (directory < 0) status = tree_failed(tree, "finish the directory", later->path, errno);
        else status = record_owner(tree, directory, later->path, later->uid, later->gid, later->mode);
        if (!status && (fchmod(directory, later->mode & 01777) || futimens(directory, times)))
            status = tree_failed(tree, "finish the directory", later->path, errno);
        if (directory >= 0) close(directory);
    }
    // Another vmia may have put it in place first: then its is kept.
    if (!status && rename(tree->partial, tree->directory) && errno != EEXIST && errno != ENOTEMPTY) {
        fprintf(stderr, "vmia: cannot put %s in place: %s\n", tree->directory, strerror(errno));
        status = INSTANCE_FAILED;
    }
    remove_tree(tree->partial); // nothing there once it was renamed
    free_tree(tree);
    return status;
}

void instance_tree_abort(InstanceTree *tree) {
    remove_tree(tree->partial);
    free_tree(tree);
}

int instance_list_dir(const char *directory, void (*each)(const char *name, void *context), void *context) {
    DIR *dir = opendir(directory);
    if (!dir) {
        if (errno == ENOENT) return 0;
        fprintf(stderr, "vmia: cannot read %s: %s\n", directory, strerror(errno));
        return INSTANCE_FAILED;
    }
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        each(entry->d_name, context);
    }
    closedir(dir);
    return 0;
}

int instance_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st)) {
        if (errno == ENOENT) return 0;
        fprintf(stderr, "vmia: cannot stat %s: %s\n", path, strerror(errno));
        return INSTANCE_FAILED;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path)) {
            fprintf(stderr, "vmia: cannot remove %s: %s\n", path, strerror(errno));
            return INSTANCE_FAILED;
        }
        return 0;
    }
    remove_tree(path);
    if (!lstat(path, &st)) {
        fprintf(stderr, "vmia: cannot remove %s\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}
