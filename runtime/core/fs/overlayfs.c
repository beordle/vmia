// overlayfs (overlayfs.h): layers of file systems stacked into one.
//
// Paths: every layer holds the overlay's tree at its root, so the overlay's path of a file is its
// path in each layer. A directory node of the overlay is that path (handle 0 for the root,
// otherwise an owned string), and an open directory is an OverlayDir that lists the merged names.
// Other files open as their layer's own open files.

#include "overlayfs.h"
#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"
#include "../fd_events.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MODE_TYPE = 0170000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_DIRECTORY = 0040000,
    MODE_CHARACTER = 0020000,
    OVERLAY_MAGIC = 0x794c7630, // OVERLAYFS_SUPER_MAGIC
    COPY_CHUNK = 64 * 1024,
    LISTING_CHUNK = 8192,
};

static const char WHITEOUT_PREFIX[] = ".wh.";
static const char OPAQUE_NAME[] = ".wh..wh..opq";
static uint32_t next_device = 0x80; // st_dev minors of overlays, after tmpfs's

static int is_type(const KernelStat *status, uint32_t type) { return (status->mode & MODE_TYPE) == type; }
static int is_directory(const KernelStat *status) { return is_type(status, MODE_DIRECTORY); }
static unsigned bit(unsigned layer) { return 1u << layer; }

static int reserved(const char *name) { return !strncmp(name, WHITEOUT_PREFIX, sizeof(WHITEOUT_PREFIX) - 1); }

// Linux overlayfs's own whiteout: a character device 0:0.
static int whiteout_device(const KernelStat *status) {
    return is_type(status, MODE_CHARACTER) && !status->rdev_major && !status->rdev_minor;
}

// ---- Paths --------------------------------------------------------------------------------------

// `base`, "/" unless it is "", and `name`, into `out` of KERNEL_PATH_MAX bytes.
static int join(char *out, const char *base, const char *name) {
    int length = snprintf(out, KERNEL_PATH_MAX, "%s%s%s", base, *base ? "/" : "", name);
    return length < 0 || length >= KERNEL_PATH_MAX ? -LINUX_ENAMETOOLONG : 0;
}

static const char *node_path(KernelFsNode node) { return node.handle ? (const char *)node.handle : ""; }

// The overlay's path of `path` below directory `dir`.
static int full_path(KernelFsNode dir, const char *path, char *out) {
    return *path ? join(out, node_path(dir), path) : join(out, "", node_path(dir));
}

// The directory part of `path` ("" at the top) and its last component.
static void split(const char *path, char *parent, const char **name) {
    const char *slash = strrchr(path, '/');
    size_t length = slash ? (size_t)(slash - path) : 0;
    memcpy(parent, path, length);
    parent[length] = 0;
    *name = slash ? slash + 1 : path;
}

// ---- Asking the layers ----------------------------------------------------------------------------

static const KernelFsLayer *layer_of(const KernelOverlayFs *fs, unsigned layer) { return &fs->layers[layer]; }
static const KernelFsLayer *upper(const KernelOverlayFs *fs) { return &fs->layers[0]; }

static int lstat_in(const KernelOverlayFs *fs, unsigned layer, const char *path, KernelStat *out) {
    const KernelFsLayer *at = layer_of(fs, layer);
    return at->ops->stat ? at->ops->stat(at->fs, at->root, path, 1, out) : -LINUX_ENOENT;
}

// Whether `layer` has a file named `name` (a reserved name) in directory `dir`.
static int has_marker(const KernelOverlayFs *fs, unsigned layer, const char *dir, const char *name) {
    char path[KERNEL_PATH_MAX];
    KernelStat status;
    return !join(path, dir, name) && !lstat_in(fs, layer, path, &status);
}

static int has_whiteout(const KernelOverlayFs *fs, unsigned layer, const char *dir, const char *name) {
    char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
    snprintf(marker, sizeof(marker), "%s%s", WHITEOUT_PREFIX, name);
    return has_marker(fs, layer, dir, marker);
}

static int is_opaque(const KernelOverlayFs *fs, unsigned layer, const char *dir) {
    return has_marker(fs, layer, dir, OPAQUE_NAME);
}

static int open_in(const KernelOverlayFs *fs, unsigned layer, const char *path, uint64_t kflags, uint32_t mode,
                   KernelOpened *out) {
    const KernelFsLayer *at = layer_of(fs, layer);
    *out = (KernelOpened){0};
    return at->ops->open ? at->ops->open(at->fs, at->root, path, kflags, mode, out) : -LINUX_EPERM;
}

// Makes an empty file `name` in directory `dir` of the upper layer; one that exists already will do.
static int make_marker(const KernelOverlayFs *fs, const char *dir, const char *name) {
    char path[KERNEL_PATH_MAX];
    int error = join(path, dir, name);
    KernelOpened opened;
    if (!error) error = open_in(fs, 0, path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644, &opened);
    if (!error) kernel_opened_release(&opened);
    return error == -LINUX_EEXIST ? 0 : error;
}

static int make_whiteout(const KernelOverlayFs *fs, const char *dir, const char *name) {
    char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
    snprintf(marker, sizeof(marker), "%s%s", WHITEOUT_PREFIX, name);
    return make_marker(fs, dir, marker);
}

static int unlink_upper(const KernelOverlayFs *fs, const char *path, int directory) {
    const KernelFsLayer *at = upper(fs);
    return at->ops->unlink ? at->ops->unlink(at->fs, at->root, path, directory) : -LINUX_EPERM;
}

static int rename_upper(const KernelOverlayFs *fs, const char *from, const char *to, unsigned flags) {
    const KernelFsLayer *at = upper(fs);
    return at->ops->rename ? at->ops->rename(at->fs, at->root, from, at->root, to, flags) : -LINUX_EPERM;
}

// ---- Lookup -------------------------------------------------------------------------------------

// What a path names. A directory merges the layers in `merge`, whose bottom one is
// `bottom_layer` with inode number `bottom_ino`.
typedef struct {
    int layer;         // the topmost layer that has it; -1 when it is missing
    KernelStat status; // its status there
    unsigned merge;
    unsigned bottom_layer;
    uint64_t bottom_ino;
    int below;         // a layer under `layer` has the name too: removing it needs a whiteout
} Found;

// The layers below `layer` that `merge` holds.
static int lower_in(unsigned merge, unsigned layer) { return (merge >> (layer + 1)) != 0; }

// Looks for `name`, whose path is `path`, in directory `dir` that merges `merge`.
static int find_in(const KernelOverlayFs *fs, unsigned merge, const char *dir, const char *name, const char *path,
                   Found *out) {
    *out = (Found){.layer = -1};
    int merging = 0;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        if (!(merge & bit(layer))) continue;
        int more = lower_in(merge, layer);
        KernelStat status;
        int error = lstat_in(fs, layer, path, &status);
        if (!error && whiteout_device(&status)) break;
        if (error) {
            if (error != -LINUX_ENOENT && error != -LINUX_ENOTDIR) return error;
            if (more && has_whiteout(fs, layer, dir, name)) break;
            continue;
        }
        if (out->layer < 0) {
            out->layer = (int)layer;
            out->status = status;
            merging = is_directory(&status);
        } else {
            out->below = 1;
            if (!merging || !is_directory(&status)) break;
        }
        if (merging) {
            out->merge |= bit(layer);
            out->bottom_layer = layer;
            out->bottom_ino = status.ino;
            if (more && is_opaque(fs, layer, path)) merging = 0;
        }
    }
    return 0;
}

// The root: every layer's, down to the first opaque one.
static int find_root(const KernelOverlayFs *fs, Found *out) {
    *out = (Found){.layer = 0};
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        KernelStat status;
        int error = lstat_in(fs, layer, "", &status);
        if (error) return error;
        if (!layer) out->status = status;
        out->merge |= bit(layer);
        out->bottom_layer = layer;
        out->bottom_ino = status.ino;
        if (layer + 1 < fs->count && is_opaque(fs, layer, "")) break;
    }
    return 0;
}

// What `path` names. Every component before the last must be a directory; the last may be
// missing (layer -1). Reserved names are missing.
static int lookup(const KernelOverlayFs *fs, const char *path, Found *out) {
    int error = find_root(fs, out);
    char dir[KERNEL_PATH_MAX] = "", prefix[KERNEL_PATH_MAX] = "";
    for (const char *cursor = path; !error && *cursor;) {
        size_t length = strcspn(cursor, "/");
        char name[KERNEL_NAME_MAX + 1];
        if (length > KERNEL_NAME_MAX) return -LINUX_ENAMETOOLONG;
        memcpy(name, cursor, length);
        name[length] = 0;
        cursor += length + (cursor[length] == '/');
        if (out->layer < 0) return -LINUX_ENOENT;
        if (!is_directory(&out->status)) return -LINUX_ENOTDIR;
        strcpy(dir, prefix);
        if ((error = join(prefix, dir, name))) return error;
        unsigned merge = out->merge;
        if (reserved(name)) *out = (Found){.layer = -1};
        else error = find_in(fs, merge, dir, name, prefix, out);
    }
    return error;
}

// A stat of what `found` names, as the overlay shows it.
static void fill_stat(const KernelOverlayFs *fs, const Found *found, KernelStat *out) {
    *out = found->status;
    if (!is_directory(out)) return;
    out->dev = out->dev_minor = fs->device;
    out->dev_major = 0;
    out->ino = (uint64_t)found->bottom_layer << 56 | (found->bottom_ino & ((UINT64_C(1) << 56) - 1));
}

// ---- Listing directories ------------------------------------------------------------------------

typedef struct {
    char *name;
    uint64_t ino;
    uint8_t type;
    uint8_t layer;
    uint8_t whiteout; // hides the name in the layers below
} Entry;

typedef struct {
    Entry *entries;
    size_t count, capacity;
} Listing;

static void listing_free(Listing *listing) {
    for (size_t index = 0; index < listing->count; ++index) free(listing->entries[index].name);
    free(listing->entries);
    *listing = (Listing){0};
}

static int listing_add(Listing *listing, const char *name, uint64_t ino, uint8_t type, unsigned layer, int whiteout) {
    if (listing->count == listing->capacity) {
        size_t capacity = listing->capacity ? listing->capacity * 2 : 32;
        Entry *entries = realloc(listing->entries, capacity * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        listing->entries = entries;
        listing->capacity = capacity;
    }
    char *copy = strdup(name);
    if (!copy) return -LINUX_ENOMEM;
    listing->entries[listing->count++] = (Entry){copy, ino, type, (uint8_t)layer, (uint8_t)whiteout};
    return 0;
}

// Every name in directory `path` of `layer`, raw: reserved names too, and no "." or "..".
static int read_layer(const KernelOverlayFs *fs, unsigned layer, const char *path, Listing *out) {
    KernelOpened opened;
    int error = open_in(fs, layer, path, KOPEN_RDONLY | KOPEN_DIRECTORY, 0, &opened);
    if (error) return error;
    const GuestFdResource *resource = kernel_opened_resource(&opened);
    unsigned char *buffer = malloc(LISTING_CHUNK);
    if (!buffer) error = -LINUX_ENOMEM;
    else if (!resource->ops || !resource->ops->getdents) error = -LINUX_ENOTDIR;
    while (!error) {
        int64_t length = resource->ops->getdents(resource->metadata, buffer, LISTING_CHUNK);
        if (length <= 0) {
            error = (int)length;
            break;
        }
        for (int64_t offset = 0; !error && offset < length;) {
            const unsigned char *record = buffer + offset;
            uint64_t ino;
            uint16_t size;
            memcpy(&ino, record, sizeof(ino));
            memcpy(&size, record + 16, sizeof(size));
            const char *name = (const char *)record + 19;
            offset += size;
            if (!size) error = -LINUX_EIO;
            else if (strcmp(name, ".") && strcmp(name, ".."))
                error = listing_add(out, name, ino, record[18], layer, 0);
        }
    }
    free(buffer);
    kernel_opened_release(&opened);
    return error;
}

static int by_name_then_layer(const void *left, const void *right) {
    const Entry *a = left, *b = right;
    int order = strcmp(a->name, b->name);
    if (!order) order = (int)a->layer - (int)b->layer;
    return order ? order : (int)a->whiteout - (int)b->whiteout;
}

// The merged names of directory `path`, whose layers are `merge`: each name once, the topmost
// layer's, without the names whiteouts hide and without reserved names.
static int list_merged(const KernelOverlayFs *fs, const char *path, unsigned merge, Listing *out) {
    *out = (Listing){0};
    int error = 0;
    for (unsigned layer = 0; !error && layer < fs->count; ++layer) {
        if (!(merge & bit(layer))) continue;
        size_t first = out->count;
        error = read_layer(fs, layer, path, out);
        for (size_t index = first; !error && index < out->count; ++index) {
            Entry *entry = &out->entries[index];
            if (reserved(entry->name)) {
                // A whiteout names what it hides; the opaque marker hides nothing by name.
                int opaque = !strcmp(entry->name, OPAQUE_NAME);
                memmove(entry->name, entry->name + sizeof(WHITEOUT_PREFIX) - 1,
                        strlen(entry->name) - sizeof(WHITEOUT_PREFIX) + 2);
                entry->whiteout = 1;
                if (opaque) entry->name[0] = 0;
            } else if (entry->type == KERNEL_DT_CHR) {
                char child[KERNEL_PATH_MAX];
                KernelStat status;
                entry->whiteout = !join(child, path, entry->name) && !lstat_in(fs, layer, child, &status) &&
                                  whiteout_device(&status);
            } else if (entry->type != KERNEL_DT_DIR) {
                continue; // a file's d_ino is its stat's (fill_stat)
            }
            if (!entry->whiteout) entry->ino = (uint64_t)layer << 56 | (entry->ino & ((UINT64_C(1) << 56) - 1));
        }
    }
    if (error) {
        listing_free(out);
        return error;
    }
    qsort(out->entries, out->count, sizeof(*out->entries), by_name_then_layer);
    size_t kept = 0;
    for (size_t index = 0; index < out->count;) {
        size_t next = index + 1;
        while (next < out->count && !strcmp(out->entries[next].name, out->entries[index].name)) ++next;
        Entry top = out->entries[index];
        // A directory that layers below have too merges them: its d_ino is the bottom one's, as
        // stat gives it (fill_stat).
        for (size_t other = index + 1; other < next; ++other) {
            const Entry *below = &out->entries[other];
            if (top.type != KERNEL_DT_DIR || below->whiteout || below->type != KERNEL_DT_DIR) break;
            top.ino = below->ino;
        }
        for (size_t other = index + 1; other < next; ++other) free(out->entries[other].name);
        if (top.whiteout || !top.name[0]) free(top.name);
        else out->entries[kept++] = top;
        index = next;
    }
    out->count = kept;
    return 0;
}

// Removes the reserved files from directory `path` of the upper layer, so that it can be removed
// or replaced once the overlay shows it empty.
static int clear_markers(const KernelOverlayFs *fs, const char *path) {
    Listing raw = {0};
    int error = read_layer(fs, 0, path, &raw);
    for (size_t index = 0; !error && index < raw.count; ++index) {
        char child[KERNEL_PATH_MAX];
        if (!reserved(raw.entries[index].name)) continue;
        error = join(child, path, raw.entries[index].name);
        if (!error) error = unlink_upper(fs, child, 0);
    }
    listing_free(&raw);
    return error;
}

// Whether the overlay shows directory `found` (at `path`) empty: ENOTEMPTY when it is not.
static int check_empty(const KernelOverlayFs *fs, const char *path, const Found *found) {
    Listing listing;
    int error = list_merged(fs, path, found->merge, &listing);
    if (!error && listing.count) error = -LINUX_ENOTEMPTY;
    if (!error || error == -LINUX_ENOTEMPTY) listing_free(&listing);
    return error;
}

// ---- Copy-up ------------------------------------------------------------------------------------

// Copies regular file `path` of `layer` to `to` in the upper layer, the first `size` bytes of it.
static int copy_data(const KernelOverlayFs *fs, unsigned layer, const char *path, const char *to, int64_t size) {
    KernelOpened source, target;
    int error = open_in(fs, 0, to, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0600, &target);
    if (error) return error;
    if (!size) {
        kernel_opened_release(&target);
        return 0;
    }
    if ((error = open_in(fs, layer, path, KOPEN_RDONLY, 0, &source))) {
        kernel_opened_release(&target);
        return error;
    }
    const GuestFdResource *in = kernel_opened_resource(&source), *out = kernel_opened_resource(&target);
    unsigned char *buffer = malloc(COPY_CHUNK);
    if (!buffer) error = -LINUX_ENOMEM;
    else if (!in->ops || !in->ops->pread || !out->ops || !out->ops->pwrite) error = -LINUX_EIO;
    for (int64_t done = 0; !error && done < size;) {
        size_t chunk = size - done < COPY_CHUNK ? (size_t)(size - done) : COPY_CHUNK;
        int64_t count = in->ops->pread(in->metadata, buffer, chunk, done);
        if (count <= 0) {
            error = (int)count; // a file shorter than it was: what it has is copied
            break;
        }
        for (int64_t written = 0; !error && written < count;) {
            int64_t result =
                out->ops->pwrite(out->metadata, buffer + written, (size_t)(count - written), done + written);
            if (result <= 0) error = result ? (int)result : -LINUX_EIO;
            else written += result;
        }
        done += count;
    }
    free(buffer);
    kernel_opened_release(&source);
    kernel_opened_release(&target);
    return error;
}

// Gives `path` of the upper layer the owner, mode and times of `status`. An upper layer that
// cannot record an owner leaves the copy the standard user's (refactor/15-credentials.md).
static int copy_attributes(const KernelOverlayFs *fs, const char *path, const KernelStat *status) {
    const KernelFsLayer *at = upper(fs);
    int error = 0;
    if (!is_type(status, MODE_LINK) && at->ops->chmod)
        error = at->ops->chmod(at->fs, at->root, path, status->mode & 07777, 1);
    KernelStat copy;
    if (!error && at->ops->chown && !at->ops->stat(at->fs, at->root, path, 1, &copy) &&
        (copy.uid != status->uid || copy.gid != status->gid || (copy.mode & 07777) != (status->mode & 07777)))
        (void)at->ops->chown(at->fs, at->root, path, status->uid, status->gid, status->mode & 07777, 1);
    KernelTimespec times[2] = {status->atime, status->mtime};
    if (!error && at->ops->utimens) error = at->ops->utimens(at->fs, at->root, path, times, 1);
    return error == -LINUX_EOPNOTSUPP ? 0 : error;
}

// Makes the copy of what `found` names at `path` as `to` in the upper layer: EEXIST, with nothing
// made, when `to` is taken. A regular file keeps its data unless `truncate`; a link has `target`.
static int make_copy(const KernelOverlayFs *fs, const char *path, const Found *found, const char *target,
                     int truncate, const char *to) {
    const KernelFsLayer *at = upper(fs);
    const KernelStat *status = &found->status;
    switch (status->mode & MODE_TYPE) {
    case MODE_REGULAR:
        return copy_data(fs, (unsigned)found->layer, path, to, truncate ? 0 : status->size);
    case MODE_LINK:
        return at->ops->symlink ? at->ops->symlink(at->fs, target, at->root, to) : -LINUX_EPERM;
    default:
        // FIFOs and sockets; devices cannot be made (mknod is EPERM for them).
        return at->ops->mknod ? at->ops->mknod(at->fs, at->root, to, status->mode, 0) : -LINUX_EPERM;
    }
}

// Copies what `found` names at `path` (not in the upper layer, whose directory above it is) up.
// A regular file keeps its data unless `truncate`.
static int copy_object(KernelOverlayFs *fs, const char *path, const Found *found, int truncate) {
    const KernelFsLayer *at = upper(fs);
    const KernelStat *status = &found->status;
    if (is_directory(status)) {
        int error = at->ops->mkdir ? at->ops->mkdir(at->fs, at->root, path, status->mode & 07777) : -LINUX_EPERM;
        if (error == -LINUX_EEXIST) return 0; // another process sharing the upper layer was first
        return error ? error : copy_attributes(fs, path, status);
    }
    char target[KERNEL_PATH_MAX] = "";
    if (is_type(status, MODE_LINK)) {
        const KernelFsLayer *source = layer_of(fs, (unsigned)found->layer);
        int64_t length = source->ops->readlink
                             ? source->ops->readlink(source->fs, source->root, path, target, sizeof(target) - 1)
                             : -LINUX_EINVAL;
        if (length < 0) return (int)length;
        target[length] = 0;
    }
    // The copy is made under a hidden name in the same directory, then renamed into place. The
    // name whites out only a reserved name; a process sharing the upper layer may hold one.
    char dir[KERNEL_PATH_MAX], temporary[KERNEL_PATH_MAX], name[64];
    const char *last;
    split(path, dir, &last);
    int error;
    for (unsigned tries = 0;; ++tries) {
        snprintf(name, sizeof(name), "%s%s.copy.%llu", WHITEOUT_PREFIX, WHITEOUT_PREFIX,
                 (unsigned long long)++fs->copies);
        if ((error = join(temporary, dir, name))) return error;
        error = make_copy(fs, path, found, target, truncate, temporary);
        if (error != -LINUX_EEXIST) break;
        if (tries == 64) return -LINUX_EEXIST;
    }
    if (!error) error = copy_attributes(fs, temporary, status);
    if (!error) {
        error = rename_upper(fs, temporary, path, KERNEL_RENAME_NOREPLACE);
        if (error == -LINUX_EINVAL) error = rename_upper(fs, temporary, path, 0);
        // Another copy-up was first: its copy stands.
        if (error == -LINUX_EEXIST) error = 1;
    }
    if (error) unlink_upper(fs, temporary, 0);
    return error > 0 ? 0 : error;
}

// Makes sure `path`, which exists, is in the upper layer, with every directory above it.
static int copy_up(KernelOverlayFs *fs, const char *path, int truncate) {
    Found found;
    int error = lookup(fs, path, &found);
    if (error) return error;
    if (found.layer < 0) return -LINUX_ENOENT;
    if (!found.layer) return 0;
    char dir[KERNEL_PATH_MAX];
    const char *name;
    split(path, dir, &name);
    if (*dir && (error = copy_up(fs, dir, 0))) return error;
    return copy_object(fs, path, &found, truncate);
}

// Readies the upper layer for a new name at `path`, which the overlay does not show: its directory
// is copied up, and a whiteout there removed. Sets *covered when there was one, which may hide a
// directory of a lower layer that a new directory must not merge with.
static int prepare_new(KernelOverlayFs *fs, const char *path, int *covered) {
    char dir[KERNEL_PATH_MAX];
    const char *name;
    split(path, dir, &name);
    *covered = 0;
    if (reserved(name)) return -LINUX_EINVAL;
    int error = *dir ? copy_up(fs, dir, 0) : 0;
    if (error) return error;
    KernelStat status;
    if (!lstat_in(fs, 0, path, &status) && whiteout_device(&status)) {
        if ((error = unlink_upper(fs, path, 0))) return error;
        *covered = 1;
    }
    if (has_whiteout(fs, 0, dir, name)) {
        char marker[KERNEL_PATH_MAX], file[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
        snprintf(file, sizeof(file), "%s%s", WHITEOUT_PREFIX, name);
        if ((error = join(marker, dir, file)) || (error = unlink_upper(fs, marker, 0))) return error;
        *covered = 1;
    }
    return 0;
}

// After `path` left the upper layer: a whiteout, when a lower layer may still show the name.
static int hide_below(const KernelOverlayFs *fs, const char *path, const Found *found) {
    if (!found->layer && !found->below) return 0;
    char dir[KERNEL_PATH_MAX];
    const char *name;
    split(path, dir, &name);
    return make_whiteout(fs, dir, name);
}

// ---- Open directories ---------------------------------------------------------------------------

typedef struct {
    KernelOverlayFs *fs;
    char *path;
    KernelStat status; // as it was opened, for once it is removed
    KernelMutex lock;
    Listing listing;   // taken at the first getdents, and again after a rewind
    int listed;
    int64_t position;  // 0 is ".", 1 is "..", 2 + i is listing entry i
    unsigned open_flags;
} OverlayDir;

static const KernelFileOps directory_ops;

static int directory_stat(void *object, KernelStat *out) {
    OverlayDir *dir = object;
    Found found;
    if (lookup(dir->fs, dir->path, &found) || found.layer < 0 || !is_directory(&found.status)) {
        *out = dir->status;
        out->nlink = 0;
        return 0;
    }
    fill_stat(dir->fs, &found, out);
    return 0;
}

static int64_t directory_getdents(void *object, void *buffer, size_t capacity) {
    OverlayDir *dir = object;
    if (dir->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    kernel_mutex_lock(&dir->lock);
    int error = 0;
    if (!dir->listed) {
        Found found;
        error = lookup(dir->fs, dir->path, &found);
        if (!error && (found.layer < 0 || !is_directory(&found.status))) error = -LINUX_ENOENT;
        if (!error) error = list_merged(dir->fs, dir->path, found.merge, &dir->listing);
        dir->listed = !error;
    }
    size_t written = 0, record = 1;
    while (!error && record) {
        int64_t position = dir->position;
        if (position < 2) {
            KernelStat status;
            directory_stat(dir, &status);
            record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, status.ino, position + 1,
                                     KERNEL_DT_DIR, position ? ".." : ".");
        } else if ((uint64_t)(position - 2) < dir->listing.count) {
            const Entry *entry = &dir->listing.entries[position - 2];
            record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, entry->ino, position + 1,
                                     entry->type, entry->name);
        } else {
            break;
        }
        if (record) dir->position = position + 1;
        written += record;
    }
    kernel_mutex_unlock(&dir->lock);
    if (error) return error;
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

static int64_t directory_lseek(void *object, int64_t offset, int whence) {
    OverlayDir *dir = object;
    if (dir->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    kernel_mutex_lock(&dir->lock);
    int64_t next = whence == 0 ? offset : whence == 1 ? dir->position + offset : -1;
    if (next >= 0) {
        dir->position = next;
        if (!next && dir->listed) {
            // rewinddir: the next getdents lists the directory as it is then.
            listing_free(&dir->listing);
            dir->listed = 0;
        }
    }
    kernel_mutex_unlock(&dir->lock);
    return next >= 0 ? next : -LINUX_EINVAL;
}

static int64_t directory_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)object, (void)buffer, (void)length, (void)open_flags;
    return -LINUX_EISDIR;
}

static uint32_t directory_poll_mask(void *object) {
    (void)object;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int directory_statfs(void *object, KernelStatfs *out);
static int directory_chmod(void *object, uint32_t mode);
static int directory_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode);
static int directory_utimens(void *object, const KernelTimespec times[2]);

static int directory_fsync(void *object, int data_only) {
    (void)object, (void)data_only;
    return 0;
}

static int directory_get_flags(void *object) { return (int)((OverlayDir *)object)->open_flags; }

static int directory_set_flags(void *object, unsigned flags) {
    OverlayDir *dir = object;
    dir->open_flags = (dir->open_flags & ~(unsigned)KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static void directory_close(void *object) {
    OverlayDir *dir = object;
    listing_free(&dir->listing);
    kernel_mutex_destroy(&dir->lock);
    free(dir->path);
    free(dir);
}

static const KernelFileOps directory_ops = {
    .scope = KSCOPE_PROCESS,
    .read = directory_read,
    .lseek = directory_lseek,
    .getdents = directory_getdents,
    .poll_mask = directory_poll_mask,
    .get_flags = directory_get_flags,
    .set_flags = directory_set_flags,
    .stat = directory_stat,
    .statfs = directory_statfs,
    .fsync = directory_fsync,
    .chmod = directory_chmod,
    .chown = directory_chown,
    .utimens = directory_utimens,
    .close = directory_close,
};

static OverlayDir *own_directory(const KernelOverlayFs *fs, const GuestFdResource *resource) {
    if (resource->ops != &directory_ops) return NULL;
    OverlayDir *dir = resource->metadata;
    return dir->fs == fs ? dir : NULL;
}

static int open_directory(KernelOverlayFs *fs, const char *path, const Found *found, uint64_t kflags,
                          KernelOpened *out) {
    OverlayDir *dir = calloc(1, sizeof(*dir));
    if (!dir || !(dir->path = strdup(path))) {
        free(dir);
        return -LINUX_ENOMEM;
    }
    dir->fs = fs;
    fill_stat(fs, found, &dir->status);
    dir->open_flags = (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)) | KOPEN_DIRECTORY;
    kernel_mutex_init(&dir->lock);
    *out = (KernelOpened){.resource = {.metadata = dir, .kind = GUEST_FILE_KERNEL, .ops = &directory_ops}};
    return 0;
}

// ---- KernelFsOps --------------------------------------------------------------------------------

// The overlay's path of (dir, path) into `full`, and what it names into `found`.
static int resolve(KernelOverlayFs *fs, KernelFsNode dir, const char *path, char *full, Found *found) {
    int error = full_path(dir, path, full);
    return error ? error : lookup(fs, full, found);
}

// Like resolve, for a path that must name something.
static int resolve_existing(KernelOverlayFs *fs, KernelFsNode dir, const char *path, char *full, Found *found) {
    int error = resolve(fs, dir, path, full, found);
    return error ? error : found->layer < 0 ? -LINUX_ENOENT : 0;
}

static int overlay_open(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                        KernelOpened *out) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    *out = (KernelOpened){0};
    int error = resolve(fs, node, path, full, &found);
    if (error) return error;
    int create = (kflags & KOPEN_CREAT) != 0;
    if (found.layer < 0) {
        if (!create) return -LINUX_ENOENT;
        if (kflags & KOPEN_DIRECTORY) return -LINUX_EINVAL;
        int covered;
        if ((error = prepare_new(fs, full, &covered))) return error;
        return open_in(fs, 0, full, kflags, mode, out);
    }
    if (create && (kflags & KOPEN_EXCL)) return -LINUX_EEXIST;
    const KernelStat *status = &found.status;
    int path_only = (kflags & KOPEN_PATH) != 0;
    unsigned access = kflags & KOPEN_ACCMODE;
    // core/ checked that the caller may (core/sys_file.c, "Permissions").
    if (is_directory(status)) {
        if (!path_only && (access != KOPEN_RDONLY || create)) return -LINUX_EISDIR;
        return open_directory(fs, full, &found, kflags, out);
    }
    if ((kflags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
    int truncates = (kflags & KOPEN_TRUNC) && is_type(status, MODE_REGULAR);
    if (found.layer && !path_only && (access != KOPEN_RDONLY || truncates) && is_type(status, MODE_REGULAR)) {
        // A change: the file is copied up. Devices and FIFOs open where they are, as on Linux.
        if ((error = copy_up(fs, full, truncates))) return error;
        found.layer = 0;
    }
    return open_in(fs, (unsigned)found.layer, full, kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), mode, out);
}

static int overlay_tmpfile(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                           KernelOpened *out) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    if (error) return error;
    if (!is_directory(&found.status)) return -LINUX_ENOTDIR;
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->tmpfile) return -LINUX_EOPNOTSUPP;
    if ((error = copy_up(fs, full, 0))) return error;
    return at->ops->tmpfile(at->fs, at->root, full, kflags, mode, out);
}

static int overlay_stat(void *instance, KernelFsNode node, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow; // core/ follows links (core/fs.h); the overlay has no magic ones
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    if (!error) fill_stat(fs, &found, out);
    return error;
}

static int statfs_upper(const KernelOverlayFs *fs, KernelStatfs *out) {
    const KernelFsLayer *at = upper(fs);
    int error = at->ops->statfs ? at->ops->statfs(at->fs, at->root, "", out) : 0;
    if (!error) out->f_type = OVERLAY_MAGIC;
    return error;
}

static int overlay_statfs(void *instance, KernelFsNode node, const char *path, KernelStatfs *out) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    return error ? error : statfs_upper(fs, out);
}

static int64_t overlay_readlink(void *instance, KernelFsNode node, const char *path, char *out, size_t cap) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    if (error) return error;
    if (!is_type(&found.status, MODE_LINK)) return -LINUX_EINVAL;
    const KernelFsLayer *at = layer_of(fs, (unsigned)found.layer);
    return at->ops->readlink ? at->ops->readlink(at->fs, at->root, full, out, cap) : -LINUX_EINVAL;
}

static int overlay_mkdir(void *instance, KernelFsNode node, const char *path, uint32_t mode) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve(fs, node, path, full, &found), covered;
    if (error) return error;
    if (found.layer >= 0) return -LINUX_EEXIST;
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->mkdir) return -LINUX_EPERM;
    if ((error = prepare_new(fs, full, &covered))) return error;
    if ((error = at->ops->mkdir(at->fs, at->root, full, mode))) return error;
    // Where a whiteout was, the new directory must not show what a lower layer has there.
    return covered ? make_marker(fs, full, OPAQUE_NAME) : 0;
}

static int overlay_mknod(void *instance, KernelFsNode node, const char *path, uint32_t mode, uint64_t device) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve(fs, node, path, full, &found), covered;
    if (error) return error;
    if (found.layer >= 0) return -LINUX_EEXIST;
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->mknod) return -LINUX_EPERM;
    if ((error = prepare_new(fs, full, &covered))) return error;
    return at->ops->mknod(at->fs, at->root, full, mode, device);
}

static int overlay_symlink(void *instance, const char *target, KernelFsNode node, const char *path) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve(fs, node, path, full, &found), covered;
    if (error) return error;
    if (found.layer >= 0) return -LINUX_EEXIST;
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->symlink) return -LINUX_EPERM;
    if ((error = prepare_new(fs, full, &covered))) return error;
    return at->ops->symlink(at->fs, target, at->root, full);
}

static int overlay_unlink(void *instance, KernelFsNode node, const char *path, int remove_directory) {
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    if (error) return error;
    if (!*full) return remove_directory ? -LINUX_EBUSY : -LINUX_EISDIR;
    int directory = is_directory(&found.status);
    if (remove_directory && !directory) return -LINUX_ENOTDIR;
    if (!remove_directory && directory) return -LINUX_EISDIR;
    if (directory && (error = check_empty(fs, full, &found))) return error;
    char dir[KERNEL_PATH_MAX];
    const char *name;
    split(full, dir, &name);
    if (*dir && (error = copy_up(fs, dir, 0))) return error;
    if (!found.layer) {
        if (directory && (error = clear_markers(fs, full))) return error;
        if ((error = unlink_upper(fs, full, directory))) return error;
    }
    return hide_below(fs, full, &found);
}

// A directory that only the upper layer has: one rename can move.
static int upper_only(const Found *found) { return !found->layer && found->merge == bit(0); }

static int overlay_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                          const char *to_path, unsigned flags) {
    KernelOverlayFs *fs = instance;
    char source[KERNEL_PATH_MAX], target[KERNEL_PATH_MAX];
    Found moved, replaced;
    int error = resolve_existing(fs, from, from_path, source, &moved);
    if (!error) error = resolve(fs, to, to_path, target, &replaced);
    if (error) return error;
    if (!*source || !*target) return -LINUX_EBUSY;
    char target_dir[KERNEL_PATH_MAX];
    const char *target_name;
    split(target, target_dir, &target_name);
    if (reserved(target_name)) return -LINUX_EINVAL;
    int exists = replaced.layer >= 0;
    if ((flags & KERNEL_RENAME_EXCHANGE) && !exists) return -LINUX_ENOENT;
    if ((flags & KERNEL_RENAME_NOREPLACE) && exists) return -LINUX_EEXIST;
    if (!strcmp(source, target)) return 0;
    size_t length = strlen(source);
    if (!strncmp(target, source, length) && target[length] == '/') return -LINUX_EINVAL; // below itself
    int moves_directory = is_directory(&moved.status), replaces_directory = exists && is_directory(&replaced.status);
    // Without redirects, a directory of a lower layer cannot move: EXDEV, and the caller copies.
    if (moves_directory && !upper_only(&moved)) return -LINUX_EXDEV;
    if (flags & KERNEL_RENAME_EXCHANGE) {
        if (replaces_directory && !upper_only(&replaced)) return -LINUX_EXDEV;
        if ((error = copy_up(fs, source, 0)) || (error = copy_up(fs, target, 0))) return error;
        return rename_upper(fs, source, target, KERNEL_RENAME_EXCHANGE);
    }
    if (exists) {
        if (moves_directory && !replaces_directory) return -LINUX_ENOTDIR;
        if (!moves_directory && replaces_directory) return -LINUX_EISDIR;
        if (replaces_directory && (error = check_empty(fs, target, &replaced))) return error;
    }
    if ((error = copy_up(fs, source, 0))) return error;
    int covered = 0;
    if (exists) {
        if ((error = *target_dir ? copy_up(fs, target_dir, 0) : 0)) return error;
        if (!replaced.layer && replaces_directory && (error = clear_markers(fs, target))) return error;
    } else if ((error = prepare_new(fs, target, &covered))) {
        return error;
    }
    // A directory taking a name a lower layer shows must hide what that layer has under it.
    if (moves_directory && (covered || (exists && (replaced.layer || replaced.below))) &&
        (error = make_marker(fs, source, OPAQUE_NAME)))
        return error;
    if ((error = rename_upper(fs, source, target, 0))) return error;
    return hide_below(fs, source, &moved);
}

static int overlay_link(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, int follow) {
    (void)follow; // core/ followed a link it was to follow
    KernelOverlayFs *fs = instance;
    char source[KERNEL_PATH_MAX], target[KERNEL_PATH_MAX];
    Found linked, existing;
    int error = resolve_existing(fs, from, from_path, source, &linked), covered;
    if (!error) error = resolve(fs, to, to_path, target, &existing);
    if (error) return error;
    if (is_directory(&linked.status)) return -LINUX_EPERM;
    if (existing.layer >= 0) return -LINUX_EEXIST;
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->link) return -LINUX_EPERM;
    if ((error = copy_up(fs, source, 0)) || (error = prepare_new(fs, target, &covered))) return error;
    return at->ops->link(at->fs, at->root, source, at->root, target, 0);
}

// chmod of `full`, copied up first.
static int change_mode(KernelOverlayFs *fs, const char *full, uint32_t mode) {
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->chmod) return -LINUX_EPERM;
    int error = copy_up(fs, full, 0);
    return error ? error : at->ops->chmod(at->fs, at->root, full, mode, 1);
}

// chown of `full`, copied up first.
static int change_owner(KernelOverlayFs *fs, const char *full, uint32_t uid, uint32_t gid, uint32_t mode) {
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->chown) return -LINUX_EPERM;
    int error = copy_up(fs, full, 0);
    return error ? error : at->ops->chown(at->fs, at->root, full, uid, gid, mode, 1);
}

static int change_times(KernelOverlayFs *fs, const char *full, const KernelTimespec times[2]) {
    const KernelFsLayer *at = upper(fs);
    if (!at->ops->utimens) return -LINUX_EPERM;
    int error = copy_up(fs, full, 0);
    return error ? error : at->ops->utimens(at->fs, at->root, full, times, 1);
}

static int overlay_chmod(void *instance, KernelFsNode node, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    if (error) return error;
    if (is_type(&found.status, MODE_LINK)) return -LINUX_EOPNOTSUPP; // Linux has no mode for a link
    return change_mode(fs, full, mode);
}

static int overlay_chown(void *instance, KernelFsNode node, const char *path, uint32_t uid, uint32_t gid,
                         uint32_t mode, int nofollow) {
    (void)nofollow;
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    return error ? error : change_owner(fs, full, uid, gid, mode);
}

static int overlay_utimens(void *instance, KernelFsNode node, const char *path, const KernelTimespec times[2],
                           int nofollow) {
    (void)nofollow;
    KernelOverlayFs *fs = instance;
    char full[KERNEL_PATH_MAX];
    Found found;
    int error = resolve_existing(fs, node, path, full, &found);
    return error ? error : change_times(fs, full, times);
}

static int directory_statfs(void *object, KernelStatfs *out) { return statfs_upper(((OverlayDir *)object)->fs, out); }

static int directory_chmod(void *object, uint32_t mode) {
    OverlayDir *dir = object;
    return dir->open_flags & KOPEN_PATH ? -LINUX_EBADF : change_mode(dir->fs, dir->path, mode);
}

static int directory_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    OverlayDir *dir = object;
    return change_owner(dir->fs, dir->path, uid, gid, mode);
}

static int directory_utimens(void *object, const KernelTimespec times[2]) {
    OverlayDir *dir = object;
    return change_times(dir->fs, dir->path, times);
}

static int overlay_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    (void)instance;
    int length = snprintf(out, cap, "/%s", node_path(node));
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int overlay_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    KernelOverlayFs *fs = instance;
    OverlayDir *dir = own_directory(fs, resource);
    if (dir) {
        int length = snprintf(out, cap, "/%s", dir->path);
        return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
    }
    // A file is its layer's, at the same path.
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        const KernelFsLayer *at = layer_of(fs, layer);
        if (at->ops->describe_file && !at->ops->describe_file(at->fs, resource, out, cap)) return 0;
    }
    return -LINUX_ENOENT;
}

static int overlay_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    OverlayDir *dir = own_directory(instance, resource);
    if (!dir) return -LINUX_ENOTDIR;
    if (!*dir->path) {
        *out = (KernelFsNode){0};
        return 0;
    }
    char *path = strdup(dir->path);
    if (!path) return -LINUX_ENOMEM;
    *out = (KernelFsNode){.handle = (uintptr_t)path};
    return 0;
}

static void overlay_node_release(void *instance, KernelFsNode node) {
    (void)instance;
    free((void *)node.handle);
}

// An overlay is its layers: "overlay", and each layer's kind and identity, the upper one first.
// It may be bound anew where every layer may be (host directories, which the restoring worker is
// given). A layer that cannot be recorded, such as a tmpfs, whose files are in memory, makes the
// overlay one that cannot be either; the identity then says which layer, and why.
static int overlay_snapshot(void *instance, KernelFsSnapshot *out) {
    const KernelOverlayFs *fs = instance;
    strcpy(out->kind, "overlay");
    out->rebind = 1;
    size_t used = 0;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        const KernelFsLayer *at = layer_of(fs, layer);
        KernelFsSnapshot what = {0};
        int error = at->ops->snapshot ? at->ops->snapshot(at->fs, &what) : -LINUX_ENOTSUP;
        if (error) {
            snprintf(out->identity, sizeof(out->identity), "the overlay's %s layer is %.3500s", layer ? "lower" : "upper",
                     what.identity[0] ? what.identity : "a file system whose state cannot be recorded");
            return error;
        }
        out->rebind &= what.rebind != 0;
        int length = snprintf(out->identity + used, sizeof(out->identity) - used, "%s%s:%s", layer ? "," : "",
                              what.kind, what.identity);
        if (length < 0 || (size_t)length >= sizeof(out->identity) - used) return -LINUX_ENAMETOOLONG;
        used += (size_t)length;
    }
    return 0;
}

const KernelFsOps kernel_overlayfs_ops = {
    .open = overlay_open,
    .stat = overlay_stat,
    .statfs = overlay_statfs,
    .readlink = overlay_readlink,
    .mkdir = overlay_mkdir,
    .mknod = overlay_mknod,
    .unlink = overlay_unlink,
    .rename = overlay_rename,
    .link = overlay_link,
    .symlink = overlay_symlink,
    .chmod = overlay_chmod,
    .chown = overlay_chown,
    .utimens = overlay_utimens,
    .describe = overlay_describe,
    .node_of = overlay_node_of,
    .node_release = overlay_node_release,
    .describe_file = overlay_describe_file,
    .tmpfile = overlay_tmpfile,
    .snapshot = overlay_snapshot,
};

int kernel_overlayfs_init(KernelOverlayFs *fs, KernelFsLayer upper_layer, const KernelFsLayer *lowers,
                          unsigned lower_count) {
    if (!lower_count || lower_count >= KERNEL_OVERLAY_LAYERS_MAX) return -LINUX_EINVAL;
    *fs = (KernelOverlayFs){.count = lower_count + 1, .device = next_device++};
    fs->layers[0] = upper_layer;
    memcpy(&fs->layers[1], lowers, lower_count * sizeof(*lowers));
    return 0;
}

KernelFsNode kernel_overlayfs_root(const KernelOverlayFs *fs) {
    (void)fs;
    return (KernelFsNode){0};
}
