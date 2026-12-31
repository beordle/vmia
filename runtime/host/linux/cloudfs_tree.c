// The working files of a cloudfs volume (cloudfs_tree.h).

#include "host/linux/cloudfs_tree.h"
#include "core/linux_errno.h"
#include "host/posix/errno_map.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

static const char *name_of(const char *path) { return *path ? path : "."; }

uint64_t cloudfs_charge(uint32_t mode, uint64_t size) {
    uint64_t blocks = S_ISREG(mode) ? size / CLOUDFS_BLOCK + (size % CLOUDFS_BLOCK != 0) : 0;
    return (blocks + 1) * CLOUDFS_BLOCK;
}

// ---- Reading -------------------------------------------------------------------------------------

// The host refuses its user what the user's own file does not let it (a guest's file of mode 0): the
// owner's bits are lent to the file while it is read. Returns whether they were.
static int lend(int root, const char *path, uint32_t mode, uint32_t needed) {
    if (S_ISLNK(mode) || (mode & needed) == needed || !geteuid()) return 0;
    return !fchmodat(root, name_of(path), (mode & 07777) | needed, 0);
}

static void take_back(int root, const char *path, uint32_t mode) {
    if (fchmodat(root, name_of(path), mode & 07777, 0)) return; // it was just changed so
}

// The user attributes of a file, one after another: the name with its NUL, four bytes of size, the value.
// vmia's own are among them (the guest's owner, core/fd/owner.h).
static int read_attributes(int root, const char *path, CloudfsFile *file) {
    if (!S_ISREG(file->mode) && !S_ISDIR(file->mode)) return 0;
    char name[PATH_MAX + 48];
    snprintf(name, sizeof(name), "/proc/self/fd/%d/%s", root, path);
    char names[4096];
    ssize_t listed = llistxattr(name, names, sizeof(names));
    if (listed <= 0) return listed < 0 && errno != EOPNOTSUPP ? failure() : 0;
    for (const char *at = names; at < names + listed; at += strlen(at) + 1) {
        if (strncmp(at, "user.", 5)) continue;
        ssize_t size = lgetxattr(name, at, NULL, 0);
        if (size < 0) return failure();
        size_t label = strlen(at) + 1, start = file->attribute_bytes;
        unsigned char *bytes = realloc(file->attributes, start + label + 4 + (size_t)size + 1);
        if (!bytes) return -LINUX_ENOMEM;
        file->attributes = bytes;
        memcpy(bytes + start, at, label);
        for (int i = 0; i < 4; ++i) bytes[start + label + (size_t)i] = (unsigned char)((size_t)size >> (8 * i));
        if (lgetxattr(name, at, bytes + start + label + 4, (size_t)size + 1) != size) return -LINUX_EIO;
        file->attribute_bytes = (uint32_t)(start + label + 4 + (size_t)size);
    }
    return 0;
}

static void forget(CloudfsFile *file) {
    free(file->attributes);
    free(file->target);
    *file = (CloudfsFile){0};
}

int cloudfs_tree_refresh(int root, CloudfsEntry *entry) {
    struct stat status;
    if (fstatat(root, name_of(entry->path), &status, AT_SYMLINK_NOFOLLOW)) return failure();
    forget(&entry->file);
    entry->inode = status.st_ino;
    entry->links = status.st_nlink;
    CloudfsFile *file = &entry->file;
    file->mode = status.st_mode;
    file->size = S_ISREG(status.st_mode) ? (uint64_t)status.st_size : 0;
    file->modified = status.st_mtim.tv_sec;
    file->modified_ns = (uint32_t)status.st_mtim.tv_nsec;
    if (S_ISLNK(status.st_mode)) {
        file->target = calloc(1, (size_t)status.st_size + 1);
        if (!file->target) return -LINUX_ENOMEM;
        return readlinkat(root, entry->path, file->target, (size_t)status.st_size) < 0 ? failure() : 0;
    }
    int lent = lend(root, entry->path, file->mode, 0400);
    int error = read_attributes(root, entry->path, file);
    if (lent) take_back(root, entry->path, file->mode);
    return error;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

// The names in directory `path`, in order; -errno.
static int list_names(int root, const char *path, char ***out, size_t *count) {
    *out = NULL;
    *count = 0;
    int fd = openat(root, name_of(path), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *directory = fd < 0 ? NULL : fdopendir(fd);
    if (!directory) {
        int error = failure();
        if (fd >= 0) close(fd);
        return error;
    }
    int error = 0;
    size_t capacity = 0;
    for (struct dirent *entry; !error && (entry = readdir(directory));) {
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..") || !strncmp(name, ".vu~", 4)) continue;
        if (*count == capacity) {
            capacity = capacity ? capacity * 2 : 32;
            char **names = realloc(*out, capacity * sizeof(*names));
            if (!names) error = -LINUX_ENOMEM;
            else *out = names;
        }
        if (!error && !((*out)[*count] = strdup(name))) error = -LINUX_ENOMEM;
        if (!error) ++*count;
    }
    closedir(directory);
    if (*count) qsort(*out, *count, sizeof(**out), by_name);
    return error;
}

static int scan(CloudfsTree *tree, int root, char *path) {
    if (tree->count == tree->capacity) {
        size_t capacity = tree->capacity ? tree->capacity * 2 : 64;
        CloudfsEntry *entries = realloc(tree->entries, capacity * sizeof(*entries));
        if (!entries) {
            free(path);
            return -LINUX_ENOMEM;
        }
        tree->entries = entries;
        tree->capacity = capacity;
    }
    CloudfsEntry *entry = &tree->entries[tree->count++];
    *entry = (CloudfsEntry){.path = path};
    int error = cloudfs_tree_refresh(root, entry);
    uint32_t mode = entry->file.mode;
    if (error || !S_ISDIR(mode)) return error;
    char **names;
    size_t count;
    int lent = lend(root, path, mode, 0500);
    error = list_names(root, path, &names, &count);
    for (size_t i = 0; i < count; ++i) {
        size_t length = strlen(path) + strlen(names[i]) + 2;
        char *below = error ? NULL : malloc(length);
        if (!error && !below) error = -LINUX_ENOMEM;
        if (!error) {
            snprintf(below, length, "%s%s%s", path, *path ? "/" : "", names[i]);
            error = scan(tree, root, below); // takes `below`
        }
        free(names[i]);
    }
    free(names);
    if (lent) take_back(root, path, mode);
    return error;
}

int cloudfs_tree_scan(CloudfsTree *tree, int root) {
    *tree = (CloudfsTree){0};
    char *path = calloc(1, 1);
    int error = path ? scan(tree, root, path) : -LINUX_ENOMEM;
    if (error) cloudfs_tree_free(tree);
    return error;
}

void cloudfs_tree_free(CloudfsTree *tree) {
    for (size_t i = 0; i < tree->count; ++i) {
        free(tree->entries[i].path);
        forget(&tree->entries[i].file);
    }
    free(tree->entries);
    *tree = (CloudfsTree){0};
}

uint64_t cloudfs_tree_charge(const CloudfsTree *tree, CloudfsAbsent *absent) {
    uint64_t sum = 0;
    for (size_t i = 0; i < tree->count; ++i) {
        const CloudfsEntry *entry = &tree->entries[i];
        int first = 1;
        if (entry->links > 1 && !S_ISDIR(entry->file.mode)) // hard links are few
            for (size_t j = 0; first && j < i; ++j) first = tree->entries[j].inode != entry->inode;
        if (first) sum += cloudfs_charge(entry->file.mode, entry->file.size) - cloudfs_absent_bytes(absent, entry->inode, entry->file.size);
    }
    return sum;
}

// Opens `path`, lending what it and the directories on its way lack, from `at` in it on.
static int open_lending(int root, const char *path, int access, size_t at) {
    char prefix[PATH_MAX];
    const char *slash = strchr(path + at, '/');
    size_t length = slash ? (size_t)(slash - path) : strlen(path);
    struct stat status;
    if (length >= sizeof(prefix)) return -LINUX_ENAMETOOLONG;
    memcpy(prefix, path, length);
    prefix[length] = 0;
    if (fstatat(root, prefix, &status, AT_SYMLINK_NOFOLLOW)) return failure();
    int lent = lend(root, prefix, status.st_mode, slash ? 0100 : access == O_RDONLY ? 0400 : 0600);
    int fd = slash ? open_lending(root, path, access, length + 1) : openat(root, path, access | O_NOFOLLOW | O_CLOEXEC);
    if (!slash && fd < 0) fd = failure();
    if (lent) take_back(root, prefix, status.st_mode);
    return fd;
}

int cloudfs_tree_open(int root, const char *path, int access) {
    int fd = openat(root, path, access | O_NOFOLLOW | O_CLOEXEC);
    return fd >= 0 ? fd : errno == EACCES ? open_lending(root, path, access, 0) : failure();
}

// ---- Making --------------------------------------------------------------------------------------

// What puts the version's blocks into the files that were made for them.
typedef struct {
    const CloudfsImage *image;
    int root;
    const char **names; // of each file
    size_t file;        // that is open as `fd`, when that is not negative
    int fd;
} Filling;

// A tag is a block of a file: files are fewer than 2^24 (the names of one index), blocks than 2^40.
enum { TAG_BLOCK_BITS = 40 };

static int fill_one(void *context, uint64_t tag, const unsigned char *block) {
    Filling *filling = context;
    size_t file = (size_t)(tag >> TAG_BLOCK_BITS);
    if (filling->fd < 0 || file != filling->file) {
        if (filling->fd >= 0) close(filling->fd);
        filling->file = file;
        filling->fd = openat(filling->root, filling->names[file], O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
        if (filling->fd < 0) return failure();
    }
    // No further than the file goes.
    uint64_t at = (tag & ((UINT64_C(1) << TAG_BLOCK_BITS) - 1)) * CLOUDFS_BLOCK, left = filling->image->files[file].size - at;
    size_t size = left < CLOUDFS_BLOCK ? (size_t)left : CLOUDFS_BLOCK;
    errno = ENOSPC;
    return pwrite(filling->fd, block, size, (off_t)at) == (ssize_t)size ? 0 : failure();
}

typedef struct {
    CloudfsWanted *blocks;
    size_t count, capacity;
} WantedBlocks;

// Adds the blocks of one piece of file `index`. Holes stay holes.
static int want_piece(WantedBlocks *wanted, const CloudfsImage *image, size_t index, uint64_t piece) {
    enum { BLOCKS = CLOUDFS_PIECE / CLOUDFS_BLOCK };
    const CloudfsFile *file = &image->files[index];
    if (wanted->capacity - wanted->count < BLOCKS) {
        size_t capacity = wanted->capacity * 2 + BLOCKS;
        CloudfsWanted *blocks = realloc(wanted->blocks, capacity * sizeof(*blocks));
        if (!blocks) return -LINUX_ENOMEM;
        wanted->blocks = blocks;
        wanted->capacity = capacity;
    }
    for (uint64_t block = piece * BLOCKS; block < file->block_count && block < (piece + 1) * BLOCKS; ++block)
        if (file->places[block].pack)
            wanted->blocks[wanted->count++] = (CloudfsWanted){file->places[block], (uint64_t)index << TAG_BLOCK_BITS | block};
    return 0;
}

static int by_age(const void *a, const void *b) {
    const CloudfsFile *left = *(CloudfsFile *const *)a, *right = *(CloudfsFile *const *)b;
    return left->modified > right->modified ? -1 : left->modified < right->modified;
}

static uint64_t inode_of(int root, const char *path) {
    struct stat status;
    return fstatat(root, path, &status, AT_SYMLINK_NOFOLLOW) ? 0 : status.st_ino;
}

// The files, which are made, have holes for bytes. Marks them absent, and brings the first `most` bytes.
static int fill(const CloudfsRemote *remote, int root, const char **names, CloudfsAbsent *absent, uint64_t most) {
    const CloudfsImage *image = &remote->image;
    const CloudfsFile **files = malloc((image->file_count + 1) * sizeof(*files));
    WantedBlocks wanted = {0};
    size_t count = 0;
    int error = files ? 0 : -LINUX_ENOMEM;
    for (size_t i = 0; !error && i < image->file_count; ++i)
        if (S_ISREG(image->files[i].mode) && names[i] && image->files[i].block_count) files[count++] = &image->files[i];
    if (count) qsort(files, count, sizeof(*files), by_age);
    uint64_t taken = 0;
    for (size_t i = 0; !error && i < count; ++i) {
        const CloudfsFile *file = files[i];
        const size_t index = (size_t)(file - image->files);
        const uint64_t pieces = (file->block_count - 1) / (CLOUDFS_PIECE / CLOUDFS_BLOCK) + 1;
        const uint64_t inode = inode_of(root, names[index]);
        if (!inode || index >> (64 - TAG_BLOCK_BITS) || file->block_count >> TAG_BLOCK_BITS) error = -LINUX_EIO;
        for (uint64_t piece = 0; !error && piece < pieces; ++piece) {
            const uint64_t left = file->size - piece * CLOUDFS_PIECE, size = left < CLOUDFS_PIECE ? left : CLOUDFS_PIECE;
            const int now = (!piece || piece == pieces - 1) && taken + size <= most;
            // One the map has no room for is brought now, too.
            if (!now && !cloudfs_absent_mark(absent, inode, file->id, piece)) continue;
            taken += size;
            error = want_piece(&wanted, image, index, piece);
        }
    }
    Filling filling = {.image = image, .root = root, .names = names, .fd = -1};
    if (!error) error = cloudfs_remote_read(remote, wanted.blocks, wanted.count, fill_one, &filling);
    if (filling.fd >= 0) close(filling.fd);
    free(wanted.blocks);
    free(files);
    return error;
}

static int restore_attributes(int root, const char *path, const CloudfsFile *file) {
    if (!file->attribute_bytes) return 0; // and there is no array
    char name[PATH_MAX + 48];
    snprintf(name, sizeof(name), "/proc/self/fd/%d/%s", root, path);
    const unsigned char *at = file->attributes, *end = at + file->attribute_bytes;
    while (at < end) {
        size_t label = strnlen((const char *)at, (size_t)(end - at)) + 1;
        if (label + 4 > (size_t)(end - at) || strncmp((const char *)at, "user.", 5)) return -LINUX_EIO;
        const unsigned char *size_at = at + label;
        size_t size = (size_t)size_at[0] | (size_t)size_at[1] << 8 | (size_t)size_at[2] << 16 | (size_t)size_at[3] << 24;
        if (size > (size_t)(end - size_at) - 4) return -LINUX_EIO;
        if (lsetxattr(name, (const char *)at, size_at + 4, size, 0)) return failure();
        at = size_at + 4 + size;
    }
    return 0;
}

// Everything but a name's own existence: after what is in a directory is made, whose times that changes.
static int finish(int root, const char *path, const CloudfsFile *file) {
    int error = restore_attributes(root, path, file);
    if (!error && !S_ISLNK(file->mode) && fchmodat(root, name_of(path), file->mode & 07777, 0)) error = failure();
    const struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {file->modified, (long)file->modified_ns}};
    if (!error && utimensat(root, name_of(path), times, AT_SYMLINK_NOFOLLOW)) error = failure();
    return error;
}

static int make(int root, const char *path, const CloudfsFile *file) {
    if (S_ISDIR(file->mode)) return *path && mkdirat(root, path, 0700) ? failure() : 0;
    if (S_ISLNK(file->mode)) return symlinkat(file->target ? file->target : "", root, path) ? failure() : 0;
    if (!S_ISREG(file->mode)) return mknodat(root, path, (file->mode & S_IFMT) | 0600, 0) ? failure() : 0;
    int fd = openat(root, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return failure();
    int error = ftruncate(fd, (off_t)file->size) ? failure() : 0;
    close(fd);
    return error;
}

int cloudfs_tree_restore(const CloudfsRemote *remote, int root, CloudfsAbsent *absent, uint64_t most) {
    const CloudfsImage *image = &remote->image;
    // The first name of each file, by its place among them.
    const char **first = calloc(image->file_count + 1, sizeof(*first));
    int error = first ? 0 : -LINUX_ENOMEM;
    for (size_t i = 0; !error && i < image->name_count; ++i) {
        const CloudfsName *name = &image->names[i];
        const CloudfsFile *file = cloudfs_image_file(image, name->file); // apply_names saw to it
        const char **made = &first[file - image->files];
        if (*made) {
            if (linkat(root, *made, root, name->path, 0)) error = failure();
        } else {
            error = make(root, name->path, file);
            *made = name->path;
        }
    }
    if (!error) error = fill(remote, root, first, absent, most);
    // From the last to the first: a directory after what is in it.
    for (size_t i = image->name_count; !error && i-- > 0;) {
        const CloudfsFile *file = cloudfs_image_file(image, image->names[i].file);
        if (first[file - image->files] == image->names[i].path) error = finish(root, image->names[i].path, file);
    }
    free(first);
    return error;
}
