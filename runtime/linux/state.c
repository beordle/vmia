#define _GNU_SOURCE
#include "state.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int make_host_directory(void *context, const char *path) {
    (void)context;
    return mkdir(path, 0700) && errno != EEXIST ? -errno : 0;
}

static int make_directory(const char *path) {
    if (!mkdir(path, 0700) || errno == EEXIST) return 0;
    if (errno != ENOENT) return -errno;
    int error = kernel_vfs_ensure_parents(path, make_host_directory, NULL);
    return error ? error : make_host_directory(NULL, path);
}

int linux_state_init(LinuxState *state) {
    *state = (LinuxState){.root = -1, .whiteouts = -1, .directories = {-1, -1}};
    const char *path = getenv("VMIA_HOME");
    const char *suffix = "";
    if (!path || !*path) {
        path = getenv("XDG_DATA_HOME");
        suffix = "/vmia";
        if (!path || !*path) {
            path = getenv("HOME");
            suffix = "/.local/share/vmia";
        }
    }
    if (!path || !*path) return 0;
    char cwd[KERNEL_VFS_PATH_MAX] = "/";
    if (*path != '/' && !getcwd(cwd, sizeof(cwd))) return -errno;
    int error = kernel_vfs_normalize(cwd, path, state->path, sizeof(state->path), NULL);
    if (error) return error;
    size_t size = strlen(state->path);
    if (strlen(suffix) >= sizeof(state->path) - size) return -ENAMETOOLONG;
    strcpy(state->path + size, suffix);
    return 0;
}

static enum LinuxStateLayer state_layer(const char *path, const char **relative) {
    if (!strncmp(path, "/root", 5) && (!path[5] || path[5] == '/')) {
        *relative = path[5] ? path + 6 : ".";
        return LINUX_STATE_HOME;
    }
    *relative = path[1] ? path + 1 : ".";
    return LINUX_STATE_PACKAGES;
}

static const int directory_flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

static int state_root(LinuxState *state, int create) {
    if (state->root >= 0) return state->root;
    if (!state->path[0]) return -ENOENT;
    int fd = open(state->path, directory_flags);
    if (fd < 0 && errno == ENOENT && create) {
        int error = make_directory(state->path);
        if (error) return error;
        fd = open(state->path, directory_flags);
    }
    return fd < 0 ? -errno : (state->root = fd);
}

static int directory_at(int parent, const char *name, int create) {
    int fd = openat(parent, name, directory_flags);
    if (fd < 0 && errno == ENOENT && create) {
        if (mkdirat(parent, name, 0700) && errno != EEXIST) return -errno;
        fd = openat(parent, name, directory_flags);
    }
    return fd < 0 ? -errno : fd;
}

static int layer_fd(LinuxState *state, enum LinuxStateLayer layer, int create) {
    if (state->directories[layer] >= 0) return state->directories[layer];
    int root = state_root(state, create);
    if (root < 0) return root;
    const char *name = layer == LINUX_STATE_HOME ? "home" : "packages";
    int fd = directory_at(root, name, create);
    return fd < 0 ? fd : (state->directories[layer] = fd);
}

static int whiteout_directory(LinuxState *state, int create) {
    if (state->whiteouts >= 0) return state->whiteouts;
    int root = state_root(state, create);
    if (root < 0) return root;
    int fd = directory_at(root, "whiteouts", create);
    return fd < 0 ? fd : (state->whiteouts = fd);
}

int linux_state_has_whiteouts(LinuxState *state) {
    int fd = whiteout_directory(state, 0);
    return fd >= 0 ? 1 : fd == -ENOENT ? 0 : fd;
}

int linux_state_lock_whiteouts(LinuxState *state) {
    int dir = whiteout_directory(state, 1);
    if (dir < 0) return dir;
    int fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    while (flock(fd, LOCK_EX)) {
        if (errno == EINTR) continue;
        int error = -errno;
        close(fd);
        return error;
    }
    return fd;
}

static int linux_whiteout_access(void *context, const char *key, KernelWhiteoutAction action) {
    LinuxState *state = context;
    int create = action == KERNEL_WHITEOUT_RECORD;
    int root = whiteout_directory(state, create);
    if (root < 0) return root == -ENOENT && !create ? 0 : root;
    int parent = root;
    const char *leaf = key + 1;
    for (const char *slash; (slash = strchr(leaf, '/'));) {
        char name[KERNEL_WHITEOUT_NAME];
        size_t count = (size_t)(slash - leaf);
        memcpy(name, leaf, count);
        name[count] = 0;
        int next = directory_at(parent, name, create);
        if (parent != root) close(parent);
        if (next < 0) return next == -ENOENT && !create ? 0 : next;
        parent = next;
        leaf = slash + 1;
    }
    int result;
    if (action == KERNEL_WHITEOUT_PROBE) {
        struct stat st;
        result = !fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) ? 1 : errno == ENOENT ? 0 : -errno;
    } else if (create) {
        int fd = openat(parent, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        result = fd >= 0 ? 1 : errno == EEXIST ? 0 : -errno;
        if (fd >= 0) close(fd);
    } else {
        result = unlinkat(parent, leaf, 0) && errno != ENOENT ? -errno : 0;
    }
    if (parent != root) close(parent);
    return result;
}

int linux_state_hidden(LinuxState *state, const char *path) {
    KernelWhiteouts whiteouts = {.context = state, .access = linux_whiteout_access};
    return kernel_vfs_whiteout(&whiteouts, path, KERNEL_WHITEOUT_PROBE);
}

int linux_state_whiteout(LinuxState *state, const char *path) {
    KernelWhiteouts whiteouts = {.context = state, .access = linux_whiteout_access};
    return kernel_vfs_whiteout(&whiteouts, path, KERNEL_WHITEOUT_RECORD);
}

void linux_state_cancel_whiteout(LinuxState *state, const char *path) {
    KernelWhiteouts whiteouts = {.context = state, .access = linux_whiteout_access};
    (void)kernel_vfs_whiteout(&whiteouts, path, KERNEL_WHITEOUT_CANCEL);
}

static int open_beneath(int fd, const char *path, int flags, unsigned mode) {
    struct open_how how = {.flags = (unsigned)flags | O_CLOEXEC, .mode = mode,
                           .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
    int result = (int)syscall(SYS_openat2, fd, path, &how, sizeof(how));
    return result < 0 ? -errno : result;
}

int linux_state_open(LinuxState *state, const char *path, int flags, unsigned mode) {
    const char *relative;
    enum LinuxStateLayer layer = state_layer(path, &relative);
    int fd = layer_fd(state, layer, (flags & O_CREAT) != 0);
    return fd < 0 ? fd : open_beneath(fd, relative, flags, mode);
}

static int upper_entry(LinuxState *state, const char *path, unsigned *mode, char *link, size_t capacity) {
    int fd = linux_state_open(state, path, O_PATH | O_NOFOLLOW, 0);
    if (fd < 0) return fd;
    struct stat st;
    int error = fstat(fd, &st) ? -errno : 0;
    if (!error) {
        *mode = st.st_mode;
        if (S_ISLNK(st.st_mode) && link) {
            ssize_t len = readlinkat(fd, "", link, capacity);
            if (len < 0) error = -errno;
            else if ((size_t)len == capacity) error = -ENAMETOOLONG;
            else link[len] = 0;
        }
    }
    close(fd);
    return error;
}

static unsigned lower_mode(const VmTarEntry *entry) {
    if (!entry) return 0;
    unsigned type = entry->type == VM_TAR_DIR ? S_IFDIR : entry->type == VM_TAR_SYMLINK ? S_IFLNK : S_IFREG;
    return type | entry->mode;
}

typedef struct {
    LinuxState *state;
    const VmTar *tar;
    int whiteouts;
} PathLookup;

static int lookup_path_mode(PathLookup *lookup, const char *path, unsigned *mode, char *target, size_t capacity) {
    int error = upper_entry(lookup->state, path, mode, target, capacity);
    if (error != -ENOENT) return error;
    const VmTarEntry *entry = vmia_tar_find(lookup->tar, path + 1);
    if (!entry) return -ENOENT;
    if (lookup->whiteouts) {
        KernelWhiteouts whiteouts = {.context = lookup->state, .access = linux_whiteout_access};
        int hidden = kernel_vfs_whiteout_hidden(&whiteouts, path);
        if (hidden) return hidden < 0 ? hidden : -ENOENT;
    }
    *mode = lower_mode(entry);
    if (target && S_ISLNK(*mode)) {
        size_t size = strlen(entry->link);
        if (size >= capacity) return -ENAMETOOLONG;
        memcpy(target, entry->link, size + 1);
    }
    return 0;
}

static int may_be_link(void *context, const char *path, const char *name, size_t size) {
    (void)context; (void)name; (void)size;
    // The virtual dispatcher interprets /proc magic links and descriptor names.
    return strncmp(path, "/proc/", 6) != 0;
}

static int64_t read_path_link(void *context, const char *path, char *target, size_t capacity) {
    PathLookup *lookup = context;
    int64_t result = kernel_vfs_try_readlink(lookup->state->vfs, path, target, capacity);
    if (result != KERNEL_VFS_PASSTHROUGH) return result;
    unsigned mode;
    int error = lookup_path_mode(lookup, path, &mode, target, capacity);
    if (error) return error;
    return S_ISLNK(mode) ? (int64_t)strlen(target) : -EINVAL;
}

static int check_path_directory(void *context, const char *path) {
    PathLookup *lookup = context;
    KernelStat stat;
    int64_t result = kernel_vfs_try_stat(lookup->state->vfs, path, 0, &stat);
    if (result != KERNEL_VFS_PASSTHROUGH)
        return result ? (int)result : S_ISDIR(stat.mode) ? 0 : -ENOTDIR;
    unsigned mode;
    int error = lookup_path_mode(lookup, path, &mode, NULL, 0);
    return error ? error : S_ISDIR(mode) ? 0 : -ENOTDIR;
}

static int resolve_path_links(LinuxState *state, const VmTar *tar, int whiteouts, const char *cwd,
                              const char *path, int nofollow, char *out, int *dir_required) {
    PathLookup lookup = {.state = state, .tar = tar, .whiteouts = whiteouts};
    KernelLinkResolver resolver = {.context = &lookup, .may_link = may_be_link,
                                   .readlink = read_path_link, .check_directory = check_path_directory};
    return kernel_vfs_resolve_links(&resolver, cwd, path, nofollow, out, KERNEL_VFS_PATH_MAX, dir_required);
}

int linux_state_follow_links(LinuxState *state, const VmTar *tar, const char *path, int nofollow,
                             char *out, int *dir_required) {
    int whiteouts = linux_state_has_whiteouts(state);
    if (whiteouts < 0) return whiteouts;
    return resolve_path_links(state, tar, whiteouts, "/", path, nofollow, out, dir_required);
}

int linux_state_normalize_path(LinuxState *state, const VmTar *tar, const char *cwd, const char *path,
                               LinuxPathMode mode, char *out, int *dir_required) {
    if (mode == LINUX_PATH_NORMAL && !kernel_vfs_needs_dot_lookup(path))
        return kernel_vfs_normalize(cwd, path, out, KERNEL_VFS_PATH_MAX, dir_required);
    size_t length = strlen(path);
    if (length >= KERNEL_VFS_PATH_MAX) return -ENAMETOOLONG;
    int trailing_slash = path[length - 1] == '/';
    char trimmed[KERNEL_VFS_PATH_MAX];
    if (trailing_slash && (mode == LINUX_PATH_NORMAL || mode == LINUX_PATH_PARENTS)) {
        // The caller decides whether to follow the leaf. Keep the slash requirement separately.
        while (length > 1 && path[length - 1] == '/') --length;
        memcpy(trimmed, path, length);
        trimmed[length] = 0;
        path = trimmed;
    }
    int whiteouts = linux_state_has_whiteouts(state);
    if (whiteouts < 0) return whiteouts;
    int directory;
    int error = resolve_path_links(state, tar, whiteouts, cwd, path, mode != LINUX_PATH_FOLLOW, out, &directory);
    if (!error && dir_required) *dir_required = trailing_slash || directory;
    return error;
}

int linux_state_resolve(LinuxState *state, const VmTar *tar, const char *path, int nofollow, LinuxPath *out) {
    char scratch[KERNEL_VFS_PATH_MAX];
    strcpy(scratch, path);
    int whiteouts = linux_state_has_whiteouts(state);
    if (whiteouts < 0) return whiteouts;
    for (unsigned links = 0; links <= 40; ++links) {
        int lower_visible = 1;
        char *end = scratch + 1;
        for (;;) {
            end = strchr(end, '/');
            if (end) *end = 0;
            unsigned mode = 0;
            char target[KERNEL_VFS_PATH_MAX];
            int error = upper_entry(state, scratch, &mode, target, sizeof(target));
            if (error && error != -ENOENT) return error;
            const VmTarEntry *lower = lower_visible ? vmia_tar_find(tar, scratch + 1) : NULL;
            if (lower && whiteouts) {
                int hidden = linux_state_hidden(state, scratch);
                if (hidden < 0) return hidden;
                if (hidden) {
                    lower = NULL;
                    lower_visible = 0;
                }
            }
            if (error) {
                mode = lower_mode(lower);
                if (S_ISLNK(mode)) strcpy(target, lower->link);
            }
            if (S_ISLNK(mode) && (end || !nofollow)) {
                char *last = strrchr(scratch, '/');
                *last = 0;
                char next[KERNEL_VFS_PATH_MAX];
                int size = snprintf(next, sizeof(next), "%s%s%s", target, end ? "/" : "", end ? end + 1 : "");
                if (size < 0 || (size_t)size >= sizeof(next)) return -ENAMETOOLONG;
                if (kernel_vfs_needs_dot_lookup(next)) {
                    int result = resolve_path_links(state, tar, whiteouts, "/", path, nofollow, scratch, NULL);
                    if (result) return result;
                    nofollow = 1;
                    break;
                }
                int result = kernel_vfs_normalize(*scratch ? scratch : "/", next, out->path, sizeof(out->path), NULL);
                if (result) return result;
                strcpy(scratch, out->path);
                break;
            }
            if (!end) {
                strcpy(out->path, scratch);
                out->upper = !error;
                out->masked = !lower_visible;
                out->lower = lower;
                out->mode = mode;
                return 0;
            }
            if (!mode) return -ENOENT;
            if (!S_ISDIR(mode)) return -ENOTDIR;
            *end++ = '/';
        }
    }
    return -ELOOP;
}

static int parent_path(const char *path, char *parent, const char **leaf) {
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) return -EBUSY;
    size_t bytes = slash == path ? 1 : (size_t)(slash - path);
    memcpy(parent, path, bytes);
    parent[bytes] = 0;
    *leaf = slash + 1;
    return 0;
}

typedef struct {
    LinuxState *state;
    const VmTar *tar;
} DirectoryContext;

static int ensure_directory(void *opaque, const char *path) {
    DirectoryContext *ctx = opaque;
    LinuxState *state = ctx->state;
    const char *relative;
    enum LinuxStateLayer layer = state_layer(path, &relative);
    int root = layer_fd(state, layer, 1);
    if (root < 0) return root;
    if (!strcmp(relative, ".")) return 0;
    int fd = linux_state_open(state, path, O_PATH | O_DIRECTORY, 0);
    if (fd >= 0) { close(fd); return 0; }
    if (fd != -ENOENT) return fd;
    int hidden = linux_state_hidden(state, path);
    if (hidden) return hidden < 0 ? hidden : -ENOENT;
    const VmTarEntry *entry = vmia_tar_find(ctx->tar, path + 1);
    if (!entry) return -ENOENT;
    if (entry->type != VM_TAR_DIR) return -ENOTDIR;
    const char *leaf;
    char parent[KERNEL_VFS_PATH_MAX];
    int error = parent_path(path, parent, &leaf);
    if (error) return error;
    fd = linux_state_open(state, parent, O_PATH | O_DIRECTORY, 0);
    if (fd < 0) return fd;
    error = mkdirat(fd, leaf, (entry->mode & 0777u) | 0700) && errno != EEXIST ? -errno : 0;
    close(fd);
    return error;
}

int linux_state_parent(LinuxState *state, const VmTar *tar, const char *path, int create, const char **leaf) {
    const char *relative;
    state_layer(path, &relative);
    if (!strcmp(relative, ".")) return -EBUSY;
    char parent[KERNEL_VFS_PATH_MAX];
    int error = parent_path(path, parent, leaf);
    if (error) return error;
    if (create) {
        DirectoryContext ctx = {state, tar};
        error = kernel_vfs_ensure_parents(path, ensure_directory, &ctx);
        if (!error && !strcmp(parent, "/")) error = ensure_directory(&ctx, parent);
        if (error) return error;
    }
    return linux_state_open(state, parent, O_PATH | O_DIRECTORY, 0);
}

static int copy_file(int parent, const char *leaf, const VmTarEntry *entry, int truncate) {
    uint64_t nonce;
    if (getrandom(&nonce, sizeof(nonce), 0) != sizeof(nonce)) return -EIO;
    char temporary[48];
    snprintf(temporary, sizeof(temporary), ".vmia-copy-%016llx", (unsigned long long)nonce);
    int fd = openat(parent, temporary, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -errno;
    int error = 0;
    for (size_t offset = 0; !truncate && offset < entry->size;) {
        ssize_t count = write(fd, entry->data + offset, entry->size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { error = count < 0 ? -errno : -EIO; break; }
        offset += (size_t)count;
    }
    if (!error && fchmod(fd, entry->mode & 0777)) error = -errno;
    if (close(fd) && !error) error = -errno;
    if (!error && linkat(parent, temporary, parent, leaf, 0) && errno != EEXIST) error = -errno;
    unlinkat(parent, temporary, 0);
    return error;
}

int linux_state_prepare(LinuxState *state, const VmTar *tar, const LinuxPath *path, int truncate) {
    if (path->upper) return 0;
    if (S_ISDIR(path->mode)) {
        DirectoryContext ctx = {state, tar};
        int error = kernel_vfs_ensure_parents(path->path, ensure_directory, &ctx);
        return error ? error : ensure_directory(&ctx, path->path);
    }
    const char *leaf;
    int parent = linux_state_parent(state, tar, path->path, 1, &leaf);
    if (parent < 0) return parent;
    int result = 0;
    if (S_ISREG(path->mode)) result = copy_file(parent, leaf, path->lower, truncate);
    else if (S_ISLNK(path->mode) && symlinkat(path->lower->link, parent, leaf) && errno != EEXIST) result = -errno;
    close(parent);
    return result;
}
