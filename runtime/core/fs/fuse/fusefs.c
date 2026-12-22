// A FUSE mount (core/fs/fuse/fusefs.h).
//
// Lookups. The daemon counts every LOOKUP (and every reply that carries an entry: CREATE, MKNOD,
// MKDIR, SYMLINK, LINK) against the node it names, until FORGET gives the count back. A process
// keeps what it looked up in its entry cache, each entry with the lookups it holds, for as long
// as the daemon's entry timeout allows; an entry that goes (evicted, invalidated, replaced) is
// forgotten. An open file takes one lookup of its own, moved from the cache entry it was opened
// through, and gives it back after RELEASE; so does a directory node that is a working directory
// or an openat dirfd. The cache is the process's own: a fork child that inherits a copy forgets
// nothing of it (the lookups are the parent's) and starts an empty one.
//
// Attributes. Each entry keeps the attributes of its node until the attribute timeout; stat asks
// again (GETATTR) once they expired, and a write, truncate or invalidation expires them.
//
// No page cache: every read and write is a request (refactor/12-fuse.md, section 6, "Caching").

#include "fusefs.h"
#include "conn.h"
#include "dev.h"
#include "../kernfs.h"
#include "../../linux_errno.h"
#include "core/fd/fd_events.h"
#include "../../host_sync.h"
#include "core/instance/instance.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    ROOT_ID = 1,          // FUSE_ROOT_ID
    CACHE_ENTRIES = 128,  // per mount and process
    WALK_DEPTH = 256,     // directories a walk keeps to go back up through ".."
    S_TYPE = 0170000u, S_DIR = 0040000u, S_REG = 0100000u, S_LNK = 0120000u,
    LINUX_FUSE_SUPER_MAGIC = 0x65735546,
};

typedef struct {
    uint64_t parent;  // 0: free
    uint64_t nodeid;
    uint64_t nlookup; // the lookups this entry holds
    uint64_t used;
    int64_t entry_deadline, attr_deadline; // monotonic ns
    FuseAttr attr;
    char name[KERNEL_NAME_MAX + 1];
} CacheEntry;

typedef struct FuseFs {
    KernelFuseConn conn;
    KernelFuseMountOptions options;
    GuestMachine machine; // the daemon's open flags are its architecture's
    uint32_t dev_minor;   // st_dev's minor: one per mount
    KernelMutex lock;     // what follows
    unsigned users;       // the mount, open files and directory nodes
    int32_t owner;        // the process whose lookups the cache holds
    uint32_t names;       // the connection's generations the cache was made under
    uint32_t attributes;
    uint64_t clock;
    FuseAttr root_attr;
    int64_t root_deadline;
    CacheEntry cache[CACHE_ENTRIES];
} FuseFs;

// A directory node (KernelFsNode.handle; 0 is the root): what a working directory or a dirfd
// holds, with one lookup of its own when `owner` is this process.
typedef struct {
    uint64_t nodeid;
    int32_t owner;
    char path[]; // inside the file system: "" for the root, else "a/b"
} FuseNode;

// A file system object goes when its last user does.
static void fs_ref(FuseFs *fs) {
    kernel_mutex_lock(&fs->lock);
    ++fs->users;
    kernel_mutex_unlock(&fs->lock);
}

static void fs_unref(FuseFs *fs) {
    kernel_mutex_lock(&fs->lock);
    unsigned left = --fs->users;
    kernel_mutex_unlock(&fs->lock);
    if (left) return;
    // The cache's lookups are given back with the mount: the daemon learns nothing more from
    // FORGETs that come after it, and the connection may be gone.
    kernel_mutex_destroy(&fs->lock);
    free(fs);
}

static int32_t self_pid(const FuseFs *fs) { return fs->conn.channels->table->self; }

static int64_t now_ns(void) { return kernel_clock_monotonic_ns(); }

static int64_t deadline(uint64_t seconds, uint32_t nsec) {
    if (seconds > (uint64_t)INT64_MAX / 1000000000 / 2) return INT64_MAX;
    return now_ns() + (int64_t)seconds * 1000000000 + nsec;
}

// Others than the user who mounted it may not use the mount, unless allow_other (as Linux,
// root included).
static int allowed(const FuseFs *fs) {
    return fs->options.allow_other || kernel_cred_current()->fsuid == fs->options.user_id ? 0 : -LINUX_EACCES;
}

// ---- Requests -----------------------------------------------------------------------------------

static int64_t request(FuseFs *fs, uint32_t opcode, uint64_t nodeid, const KernelChannelPart *parts, size_t count,
                       void *out, size_t capacity) {
    if (out) memset(out, 0, capacity);
    return kernel_fuse_request(&fs->conn, opcode, nodeid, parts, count, out, capacity);
}

static int64_t request_named(FuseFs *fs, uint32_t opcode, uint64_t nodeid, const void *body, size_t size,
                             const char *name, void *out, size_t capacity) {
    KernelChannelPart parts[2];
    size_t count = 0;
    if (size) parts[count++] = (KernelChannelPart){body, size};
    parts[count++] = (KernelChannelPart){name, strlen(name) + 1};
    return request(fs, opcode, nodeid, parts, count, out, capacity);
}

static uint32_t linux_open_flags(const FuseFs *fs, uint64_t kflags) {
    return (uint32_t)kernel_open_flags_to_arch(fs->machine, kflags & ~(uint64_t)(KOPEN_CLOEXEC | KOPEN_CREAT |
                                                                                    KOPEN_EXCL | KOPEN_NOCTTY));
}

static void forget_all(FuseFs *fs, const FuseForgetOne *forgets, size_t count) {
    for (size_t i = 0; i < count; ++i) kernel_fuse_forget(&fs->conn, forgets[i].nodeid, forgets[i].nlookup);
}

// ---- The entry cache ----------------------------------------------------------------------------

// Under the lock: brings the cache up to date with the connection. It is dropped when it is
// another process's (a fork child's copy) or when a name changed anywhere since it was made;
// its attributes expire when attributes changed. The entries this process holds go to `forgets`
// (CACHE_ENTRIES of them). Once the connection is aborted, nothing in it holds: *error is
// -ENOTCONN.
static size_t refresh_locked(FuseFs *fs, FuseForgetOne *forgets, int *error) {
    size_t count = 0;
    int32_t self = self_pid(fs);
    uint32_t names = 0, attributes = 0;
    *error = kernel_fuse_conn_generation(&fs->conn, &names, &attributes);
    if (*error) return 0;
    if (fs->owner == self && fs->names == names) {
        if (fs->attributes != attributes) {
            for (unsigned i = 0; i < CACHE_ENTRIES; ++i) fs->cache[i].attr_deadline = 0;
            fs->root_deadline = 0;
            fs->attributes = attributes;
        }
        return 0;
    }
    for (unsigned i = 0; i < CACHE_ENTRIES; ++i) {
        CacheEntry *entry = &fs->cache[i];
        if (entry->parent && fs->owner == self) forgets[count++] = (FuseForgetOne){entry->nodeid, entry->nlookup};
        entry->parent = 0;
    }
    fs->root_deadline = 0;
    fs->owner = self;
    fs->names = names;
    fs->attributes = attributes;
    return count;
}

static int refresh(FuseFs *fs) {
    FuseForgetOne forgets[CACHE_ENTRIES];
    int error;
    kernel_mutex_lock(&fs->lock);
    size_t count = refresh_locked(fs, forgets, &error);
    kernel_mutex_unlock(&fs->lock);
    forget_all(fs, forgets, count);
    return error;
}

// A request that succeeded changed names (1) or attributes (0): every process's cache hears of
// it, this one's at once.
static void changed(FuseFs *fs, int names) {
    kernel_fuse_conn_changed(&fs->conn, names);
    refresh(fs);
}

static CacheEntry *find_locked(FuseFs *fs, uint64_t parent, const char *name) {
    for (unsigned i = 0; i < CACHE_ENTRIES; ++i)
        if (fs->cache[i].parent == parent && !strcmp(fs->cache[i].name, name)) return &fs->cache[i];
    return NULL;
}

// Keeps what LOOKUP (or a reply with an entry) said, with the lookup it counted. Returns the
// number of entries to forget, which an entry replaced or evicted leaves in `forgets`.
static size_t remember_locked(FuseFs *fs, uint64_t parent, const char *name, const FuseEntryOut *entry,
                              FuseForgetOne *forgets) {
    size_t count = 0;
    CacheEntry *slot = find_locked(fs, parent, name);
    if (slot && slot->nodeid != entry->nodeid) {
        forgets[count++] = (FuseForgetOne){slot->nodeid, slot->nlookup};
        slot->nlookup = 0;
    }
    if (!slot) {
        for (unsigned i = 0; i < CACHE_ENTRIES && !slot; ++i)
            if (!fs->cache[i].parent) slot = &fs->cache[i];
        if (!slot) {
            slot = &fs->cache[0];
            for (unsigned i = 1; i < CACHE_ENTRIES; ++i)
                if (fs->cache[i].used < slot->used) slot = &fs->cache[i];
            forgets[count++] = (FuseForgetOne){slot->nodeid, slot->nlookup};
        }
        slot->nlookup = 0;
    }
    slot->parent = parent;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->nodeid = entry->nodeid;
    ++slot->nlookup;
    slot->used = ++fs->clock;
    slot->entry_deadline = deadline(entry->entry_valid, entry->entry_valid_nsec);
    slot->attr_deadline = deadline(entry->attr_valid, entry->attr_valid_nsec);
    slot->attr = entry->attr;
    return count;
}

static void remember(FuseFs *fs, uint64_t parent, const char *name, const FuseEntryOut *entry) {
    FuseForgetOne forgets[CACHE_ENTRIES + 2];
    int error;
    kernel_mutex_lock(&fs->lock);
    size_t count = refresh_locked(fs, forgets, &error);
    count += remember_locked(fs, parent, name, entry, forgets + count);
    kernel_mutex_unlock(&fs->lock);
    forget_all(fs, forgets, count);
}

// Takes the entry of `name` in `parent` out of the cache (unlink, rename, rmdir).
static void drop(FuseFs *fs, uint64_t parent, const char *name) {
    FuseForgetOne forgets[CACHE_ENTRIES + 1];
    int error;
    kernel_mutex_lock(&fs->lock);
    size_t count = refresh_locked(fs, forgets, &error);
    CacheEntry *entry = find_locked(fs, parent, name);
    if (entry) {
        forgets[count++] = (FuseForgetOne){entry->nodeid, entry->nlookup};
        entry->parent = 0;
    }
    kernel_mutex_unlock(&fs->lock);
    forget_all(fs, forgets, count);
}

static void store_attributes(FuseFs *fs, uint64_t nodeid, const FuseAttrOut *out) {
    int64_t until = deadline(out->attr_valid, out->attr_valid_nsec);
    kernel_mutex_lock(&fs->lock);
    for (unsigned i = 0; i < CACHE_ENTRIES; ++i)
        if (fs->cache[i].parent && fs->cache[i].nodeid == nodeid) {
            fs->cache[i].attr = out->attr;
            fs->cache[i].attr_deadline = until;
        }
    if (nodeid == ROOT_ID) {
        fs->root_attr = out->attr;
        fs->root_deadline = until;
    }
    kernel_mutex_unlock(&fs->lock);
}

// What a walk found: a node, its attributes (`fresh` when within their timeout), and how it was
// reached (the parent and name of its entry; parent 0 for the root or a directory node).
typedef struct {
    uint64_t nodeid;
    FuseAttr attr;
    int fresh;
    uint64_t parent;
    char name[KERNEL_NAME_MAX + 1];
} Found;

// LOOKUP of `name` in `parent`, from the cache while its entry is valid.
static int lookup(FuseFs *fs, uint64_t parent, const char *name, Found *out) {
    FuseForgetOne forgets[CACHE_ENTRIES];
    int error;
    kernel_mutex_lock(&fs->lock);
    size_t count = refresh_locked(fs, forgets, &error);
    CacheEntry *entry = error ? NULL : find_locked(fs, parent, name);
    int64_t now = now_ns();
    int hit = entry && now < entry->entry_deadline;
    if (hit) {
        entry->used = ++fs->clock;
        *out = (Found){.nodeid = entry->nodeid, .attr = entry->attr, .fresh = now < entry->attr_deadline,
                       .parent = parent};
        snprintf(out->name, sizeof(out->name), "%s", name);
    }
    kernel_mutex_unlock(&fs->lock);
    forget_all(fs, forgets, count);
    if (error || hit) return error;

    FuseEntryOut reply;
    int64_t result = request_named(fs, FUSE_LOOKUP, parent, NULL, 0, name, &reply, sizeof(reply));
    if (result < 0) return (int)result;
    if (!reply.nodeid) return -LINUX_ENOENT; // a negative entry
    remember(fs, parent, name, &reply);
    *out = (Found){.nodeid = reply.nodeid, .attr = reply.attr, .fresh = 1, .parent = parent};
    snprintf(out->name, sizeof(out->name), "%s", name);
    return 0;
}

static int getattr(FuseFs *fs, uint64_t nodeid, const uint64_t *fh, FuseAttr *out) {
    FuseGetattrIn body = {.getattr_flags = fh ? FUSE_GETATTR_FH : 0, .fh = fh ? *fh : 0};
    FuseAttrOut reply;
    KernelChannelPart part = {&body, sizeof(body)};
    int64_t result = request(fs, FUSE_GETATTR, nodeid, &part, 1, &reply, sizeof(reply));
    if (result < 0) return (int)result;
    store_attributes(fs, nodeid, &reply);
    *out = reply.attr;
    return 0;
}

// The attributes of what `found` names, asked again when they expired.
static int fresh_attributes(FuseFs *fs, Found *found) {
    if (found->fresh) return 0;
    int error = getattr(fs, found->nodeid, NULL, &found->attr);
    if (!error) found->fresh = 1;
    return error;
}

// Moves one of the cache's lookups of `found` to the caller (an open file, a directory node),
// which forgets it when it is done. Asks the daemon for one when the cache has none to give.
static int take_lookup(FuseFs *fs, const Found *found) {
    if (found->nodeid == ROOT_ID) return 0;
    if (found->parent) {
        int taken = 0;
        kernel_mutex_lock(&fs->lock);
        CacheEntry *entry = fs->owner == self_pid(fs) ? find_locked(fs, found->parent, found->name) : NULL;
        if (entry && entry->nodeid == found->nodeid) {
            taken = 1;
            if (--entry->nlookup == 0) entry->parent = 0;
        }
        kernel_mutex_unlock(&fs->lock);
        if (taken) return 0;
    }
    return -LINUX_ESTALE;
}

// ---- Walking paths ------------------------------------------------------------------------------

static const FuseNode *node_of(KernelFsNode node) { return (const FuseNode *)node.handle; }

static int walk(FuseFs *fs, KernelFsNode dir, const char *path, int follow_last, int parent_only, Found *out);

// The root, or what a directory node names.
static void start_of(KernelFsNode dir, Found *out) {
    const FuseNode *node = node_of(dir);
    *out = (Found){.nodeid = node ? node->nodeid : ROOT_ID};
}

// Walks `path` below `dir`. With `parent_only`, stops before the last component: `out` is its
// directory and out->name the component ("" when the path has none). A symbolic link is followed
// in the last component only with `follow_last`; an absolute target goes on from the mount's
// root (refactor/12-fuse.md, section 12).
static int walk(FuseFs *fs, KernelFsNode dir, const char *path, int follow_last, int parent_only, Found *out) {
    int error = allowed(fs);
    if (!error) error = refresh(fs); // ENOTCONN once aborted, whatever the cache holds
    if (error) return error;
    KernelWalk *state = malloc(sizeof(*state));
    uint64_t *stack = malloc(WALK_DEPTH * sizeof(*stack));
    if (!state || !stack) {
        free(state);
        free(stack);
        return -LINUX_ENOMEM;
    }
    error = kernel_walk_init(state, path);
    Found current;
    start_of(dir, &current);
    unsigned depth = 0;
    stack[0] = current.nodeid;
    int known_directory = 1; // the start is a directory
    while (!error) {
        int step = kernel_walk_next(state);
        if (step < 0) {
            error = step;
            break;
        }
        if (step == KERNEL_WALK_END) {
            if (state->trailing_slash && current.parent && (current.attr.mode & S_TYPE) != S_DIR) error = -LINUX_ENOTDIR;
            break;
        }
        if (!known_directory) {
            error = -LINUX_ENOTDIR;
            break;
        }
        if (step == KERNEL_WALK_DOT) continue;
        if (step == KERNEL_WALK_DOTDOT) {
            // Only a link's target has "..": back to the directory before, or the root.
            if (depth) --depth;
            current = (Found){.nodeid = stack[depth]};
            continue;
        }
        if (parent_only && state->last) {
            snprintf(current.name, sizeof(current.name), "%s", state->name);
            break;
        }
        Found next;
        error = lookup(fs, current.nodeid, state->name, &next);
        if (error) break;
        uint32_t type = next.attr.mode & S_TYPE;
        if (type == S_LNK && (!state->last || follow_last)) {
            char *target = malloc(KERNEL_PATH_MAX);
            if (!target) {
                error = -LINUX_ENOMEM;
                break;
            }
            int64_t length = request(fs, FUSE_READLINK, next.nodeid, NULL, 0, target, KERNEL_PATH_MAX - 1);
            int followed = length < 0 ? (int)length : kernel_walk_follow(state, target, (size_t)length);
            free(target);
            if (followed < 0) {
                error = followed;
                break;
            }
            if (followed == 1) {
                depth = 0;
                stack[0] = ROOT_ID;
                current = (Found){.nodeid = ROOT_ID};
            }
            known_directory = 1;
            continue;
        }
        if (depth + 1 < WALK_DEPTH) stack[++depth] = next.nodeid;
        else error = -LINUX_ENAMETOOLONG;
        current = next;
        known_directory = type == S_DIR;
    }
    free(state);
    free(stack);
    if (!error) *out = current;
    return error;
}

// A walk to the parent of a path that must name something to create or remove.
static int walk_parent(FuseFs *fs, KernelFsNode dir, const char *path, Found *out, int empty_error) {
    int error = walk(fs, dir, path, 1, 1, out);
    if (!error && !out->name[0]) error = empty_error;
    return error;
}

// The attributes of the file `path` names.
static int walk_attributes(FuseFs *fs, KernelFsNode dir, const char *path, int nofollow, Found *out) {
    int error = walk(fs, dir, path, !nofollow, 0, out);
    if (error) return error;
    if (out->nodeid == ROOT_ID && !out->parent) {
        kernel_mutex_lock(&fs->lock);
        int fresh = now_ns() < fs->root_deadline && fs->owner == self_pid(fs);
        if (fresh) out->attr = fs->root_attr;
        kernel_mutex_unlock(&fs->lock);
        out->fresh = fresh;
    }
    return fresh_attributes(fs, out);
}

// ---- Attributes ---------------------------------------------------------------------------------

static void stat_of(const FuseFs *fs, const FuseAttr *attr, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->dev_major = 0;
    out->dev_minor = fs->dev_minor;
    out->dev = fs->dev_minor;
    out->ino = attr->ino;
    out->nlink = attr->nlink;
    out->mode = attr->mode;
    out->uid = attr->uid;
    out->gid = attr->gid;
    // FUSE's rdev is Linux's 32-bit encoding of a device number.
    out->rdev_major = (attr->rdev >> 8) & 0xfff;
    out->rdev_minor = (attr->rdev & 0xff) | ((attr->rdev >> 12) & 0xfff00);
    out->rdev = attr->rdev;
    out->size = (int64_t)attr->size;
    out->blksize = attr->blksize ? attr->blksize : fs->options.blksize ? fs->options.blksize : 4096;
    out->blocks = (int64_t)attr->blocks;
    out->atime = (KernelTimespec){(int64_t)attr->atime, attr->atimensec};
    out->mtime = (KernelTimespec){(int64_t)attr->mtime, attr->mtimensec};
    out->ctime = (KernelTimespec){(int64_t)attr->ctime, attr->ctimensec};
}

static int setattr(FuseFs *fs, uint64_t nodeid, FuseSetattrIn *body) {
    FuseAttrOut reply;
    KernelChannelPart part = {body, sizeof(*body)};
    int64_t result = request(fs, FUSE_SETATTR, nodeid, &part, 1, &reply, sizeof(reply));
    if (result < 0) return (int)result;
    changed(fs, 0);
    store_attributes(fs, nodeid, &reply);
    return 0;
}

static void set_times(FuseSetattrIn *body, const KernelTimespec times[2]) {
    if (times[0].nsec != KERNEL_UTIME_OMIT) {
        body->valid |= FATTR_ATIME;
        body->atime = (uint64_t)times[0].sec;
        body->atimensec = (uint32_t)times[0].nsec;
    }
    if (times[1].nsec != KERNEL_UTIME_OMIT) {
        body->valid |= FATTR_MTIME;
        body->mtime = (uint64_t)times[1].sec;
        body->mtimensec = (uint32_t)times[1].nsec;
    }
}

static int statfs_of(FuseFs *fs, uint64_t nodeid, KernelStatfs *out) {
    FuseKstatfs reply;
    int64_t result = request(fs, FUSE_STATFS, nodeid, NULL, 0, &reply, sizeof(reply));
    if (result < 0) return (int)result;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_FUSE_SUPER_MAGIC;
    out->f_bsize = reply.bsize;
    out->f_frsize = reply.frsize ? reply.frsize : reply.bsize;
    out->f_blocks = reply.blocks;
    out->f_bfree = reply.bfree;
    out->f_bavail = reply.bavail;
    out->f_files = reply.files;
    out->f_ffree = reply.ffree;
    out->f_namelen = reply.namelen;
    return 0;
}

// ---- Open files ---------------------------------------------------------------------------------

typedef struct {
    FuseFs *fs;
    int record;       // the shared KernelFuseFile (an index + 1); 0 for O_PATH
    uint64_t nodeid;
    int directory;
    uint64_t kflags;  // KOPEN_*, as F_SETFL changes them
    // FOPEN_PASSTHROUGH: the daemon's backing file, imported into this process (open_backing),
    // which reads, writes and mappings use instead of the daemon; else no ops. Its own offset is
    // shared with the daemon's descriptor, so only pread and pwrite are used, at the open file's
    // offset (the record's).
    GuestFdResource backing;
    char path[];      // inside the file system, "/a/b"
} FuseFile;

static KernelFuseFile record_of(FuseFile *file) { return kernel_fuse_file_get(&file->fs->conn, file->record); }

static int file_after_fork(void *object, int in_child) {
    FuseFile *file = object;
    const KernelFileOps *backing = file->backing.ops;
    int error = backing && backing->after_fork ? backing->after_fork(file->backing.metadata, in_child) : 0;
    // The child holds the shared open file too: RELEASE waits for its close as well.
    if (!error && in_child && file->record) error = kernel_fuse_file_hold(&file->fs->conn, file->record);
    return error;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    if (file->directory) return -LINUX_EISDIR;
    if (file->backing.ops) return file->backing.ops->pread(file->backing.metadata, buffer, length, offset);
    KernelFuseConnRecord connection;
    int error = kernel_fuse_conn_record(&file->fs->conn, &connection);
    if (error) return error;
    KernelFuseFile shared = record_of(file);
    size_t chunk = connection.max_read ? connection.max_read : KERNEL_CHANNEL_DATA;
    size_t done = 0;
    while (done < length) {
        size_t size = length - done < chunk ? length - done : chunk;
        FuseReadIn body = {.fh = shared.fh, .offset = (uint64_t)offset + done, .size = (uint32_t)size,
                           .flags = linux_open_flags(file->fs, file->kflags)};
        KernelChannelPart part = {&body, sizeof(body)};
        int64_t result = kernel_fuse_request(&file->fs->conn, FUSE_READ, file->nodeid, &part, 1,
                                             (unsigned char *)buffer + done, size);
        if (result < 0) return done ? (int64_t)done : result;
        done += (size_t)result;
        if ((size_t)result < size) break;
    }
    return (int64_t)done;
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    if ((file->kflags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (file->backing.ops) {
        int64_t written = file->backing.ops->pwrite(file->backing.metadata, buffer, length, offset);
        if (written > 0) changed(file->fs, 0);
        return written;
    }
    KernelFuseConnRecord connection;
    int error = kernel_fuse_conn_record(&file->fs->conn, &connection);
    if (error) return error;
    KernelFuseFile shared = record_of(file);
    size_t chunk = connection.max_write;
    size_t done = 0;
    while (done < length) {
        size_t size = length - done < chunk ? length - done : chunk;
        FuseWriteIn body = {.fh = shared.fh, .offset = (uint64_t)offset + done, .size = (uint32_t)size,
                            .flags = linux_open_flags(file->fs, file->kflags)};
        KernelChannelPart parts[] = {{&body, sizeof(body)}, {(const unsigned char *)buffer + done, size}};
        FuseWriteOut reply = {0};
        int64_t result = kernel_fuse_request(&file->fs->conn, FUSE_WRITE, file->nodeid, parts, 2, &reply,
                                             sizeof(reply));
        if (result < 0) {
            if (done) break;
            return result;
        }
        if (reply.size > size) reply.size = (uint32_t)size;
        done += reply.size;
        if (reply.size < size) break;
    }
    if (done) changed(file->fs, 0);
    return (int64_t)done;
}

// The file's size: the backing file's for a passthrough open, whose writes the daemon never sees.
static int64_t file_size(FuseFile *file, int64_t *size) {
    if (file->backing.ops) {
        KernelStat status;
        int error = file->backing.ops->stat(file->backing.metadata, &status);
        if (!error) *size = status.size;
        return error;
    }
    KernelFuseFile shared = record_of(file);
    FuseAttr attr;
    int error = getattr(file->fs, file->nodeid, &shared.fh, &attr);
    if (!error) *size = (int64_t)attr.size;
    return error;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    if ((file->kflags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    KernelFuseFile shared = record_of(file);
    int64_t result = file_pread(object, buffer, length, shared.offset);
    if (result > 0) kernel_fuse_file_set_offset(&file->fs->conn, file->record, shared.offset + result);
    return result;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    int64_t offset = record_of(file).offset;
    if (file->kflags & KOPEN_APPEND) {
        int64_t error = file_size(file, &offset);
        if (error) return error;
    }
    int64_t result = file_pwrite(object, buffer, length, offset);
    if (result > 0) kernel_fuse_file_set_offset(&file->fs->conn, file->record, offset + result);
    return result;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    KernelFuseFile shared = record_of(file);
    if (shared.open_flags & FOPEN_NONSEEKABLE) return -LINUX_ESPIPE;
    int64_t position;
    if (file->directory) {
        // A directory's offset is the daemon's cookie: only a rewind or a cookie told before.
        if (whence != 0 || offset < 0) return -LINUX_EINVAL;
        position = offset;
    } else {
        int64_t size = 0;
        if (whence >= 2) {
            int64_t error = file_size(file, &size);
            if (error) return error;
        }
        switch (whence) {
        case 0: position = offset; break;
        case 1: position = shared.offset + offset; break;
        case 2: position = size + offset; break;
        default: // SEEK_DATA, SEEK_HOLE: FUSE's LSEEK is not asked; every byte is data
            position = kernel_seek_data_hole(size, offset, whence);
            if (position < 0) return position;
            break;
        }
        if (position < 0) return -LINUX_EINVAL;
    }
    kernel_fuse_file_set_offset(&file->fs->conn, file->record, position);
    return position;
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    FuseFile *file = object;
    if (!file->directory || !file->record) return -LINUX_ENOTDIR;
    KernelFuseFile shared = record_of(file);
    unsigned char *reply = malloc(capacity ? capacity : 1);
    if (!reply) return -LINUX_ENOMEM;
    FuseReadIn body = {.fh = shared.fh, .offset = (uint64_t)shared.offset, .size = (uint32_t)capacity};
    KernelChannelPart part = {&body, sizeof(body)};
    int64_t length = kernel_fuse_request(&file->fs->conn, FUSE_READDIR, file->nodeid, &part, 1, reply, capacity);
    assert(length <= (int64_t)capacity); // the reply is cut to what was asked (kernel_fuse_request)
    size_t used = 0;
    int64_t cookie = shared.offset;
    for (size_t at = 0; length > 0 && at + FUSE_NAME_OFFSET <= (size_t)length;) {
        FuseDirent dirent;
        memcpy(&dirent, reply + at, sizeof(dirent));
        size_t record = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + dirent.namelen);
        if (!dirent.namelen || dirent.namelen > KERNEL_NAME_MAX || at + FUSE_NAME_OFFSET + dirent.namelen > (size_t)length) {
            length = -LINUX_EIO;
            break;
        }
        char name[KERNEL_NAME_MAX + 1];
        memcpy(name, reply + at + FUSE_NAME_OFFSET, dirent.namelen);
        name[dirent.namelen] = 0;
        size_t written = kernel_dirent64((unsigned char *)buffer + used, capacity - used, dirent.ino,
                                         (int64_t)dirent.off, (uint8_t)dirent.type, name);
        if (!written) break;
        used += written;
        cookie = (int64_t)dirent.off;
        at += record;
    }
    free(reply);
    if (length < 0) return length;
    if (length > 0 && !used) return -LINUX_EINVAL; // the buffer holds no entry
    kernel_fuse_file_set_offset(&file->fs->conn, file->record, cookie);
    return (int64_t)used;
}

static int file_ftruncate(void *object, int64_t length) {
    FuseFile *file = object;
    if (!file->record || file->directory) return -LINUX_EINVAL;
    if ((file->kflags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    FuseSetattrIn body = {.valid = FATTR_SIZE | FATTR_FH, .size = (uint64_t)length, .fh = record_of(file).fh};
    return setattr(file->fs, file->nodeid, &body);
}

static uint32_t file_poll_mask(void *object) {
    (void)object;
    return GUEST_EVENT_DEFAULT_POLL;
}

static int file_get_flags(void *object) { return (int)((FuseFile *)object)->kflags; }

static int file_set_flags(void *object, unsigned flags) {
    FuseFile *file = object;
    const unsigned changeable = KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_DIRECT | KOPEN_NOATIME | KOPEN_FASYNC;
    file->kflags = (file->kflags & ~(uint64_t)changeable) | (flags & changeable);
    return 0;
}

static int file_stat(void *object, KernelStat *out) {
    FuseFile *file = object;
    FuseAttr attr;
    KernelFuseFile shared = file->record ? record_of(file) : (KernelFuseFile){0};
    int error = getattr(file->fs, file->nodeid, file->record && !file->directory ? &shared.fh : NULL, &attr);
    if (!error) stat_of(file->fs, &attr, out);
    KernelStat backing;
    if (!error && file->backing.ops && !file->backing.ops->stat(file->backing.metadata, &backing)) {
        out->size = backing.size; // as Linux's inode after a passthrough write
        out->blocks = backing.blocks;
    }
    return error;
}

static int file_statfs(void *object, KernelStatfs *out) {
    FuseFile *file = object;
    return statfs_of(file->fs, file->nodeid, out);
}

static int file_fsync(void *object, int data_only) {
    FuseFile *file = object;
    if (!file->record) return -LINUX_EBADF;
    FuseFsyncIn body = {.fh = record_of(file).fh, .fsync_flags = data_only ? 1 : 0};
    KernelChannelPart part = {&body, sizeof(body)};
    int64_t result = kernel_fuse_request(&file->fs->conn, file->directory ? FUSE_FSYNCDIR : FUSE_FSYNC, file->nodeid,
                                         &part, 1, NULL, 0);
    return result == -LINUX_ENOSYS ? 0 : result < 0 ? (int)result : 0; // as Linux: no fsync is success
}

static int file_chmod(void *object, uint32_t mode) {
    FuseFile *file = object;
    FuseSetattrIn body = {.valid = FATTR_MODE, .mode = mode & 07777};
    return setattr(file->fs, file->nodeid, &body);
}

static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    (void)mode;
    FuseFile *file = object;
    FuseSetattrIn body = {.valid = FATTR_UID | FATTR_GID, .uid = uid, .gid = gid};
    return setattr(file->fs, file->nodeid, &body);
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    FuseFile *file = object;
    FuseSetattrIn body = {0};
    set_times(&body, times);
    return body.valid ? setattr(file->fs, file->nodeid, &body) : 0;
}

// A mapping of a passthrough open maps the backing file.
static const GuestFdResource *file_host_file(void *object) {
    FuseFile *file = object;
    return file->backing.ops ? &file->backing : NULL;
}

static void file_close(void *object) {
    FuseFile *file = object;
    FuseFs *fs = file->fs;
    // This process's copy of the backing file; the daemon's stays until its BACKING_CLOSE.
    if (file->backing.ops) guest_resource_close(file->backing);
    if (file->record) {
        KernelFuseFile shared = record_of(file);
        // FLUSH with each close (refactor/12-fuse.md, section 6: once per open file in a process).
        if (!file->directory && !shared.no_release) {
            FuseFlushIn body = {.fh = shared.fh};
            KernelChannelPart part = {&body, sizeof(body)};
            kernel_fuse_request(&fs->conn, FUSE_FLUSH, file->nodeid, &part, 1, NULL, 0);
        }
        // The last hold sends RELEASE and forgets the open file's own lookup (take_lookup),
        // whichever process gives it back.
        kernel_fuse_file_release(&fs->conn, file->record);
    }
    free(file);
    fs_unref(fs);
}

static const KernelFileOps file_ops = {
    // The open file (fh, offset, holders) is the instance's (KernelFuseShared): fork adds the
    // child as a holder, so RELEASE goes once, after the last close in any process.
    .scope = KSCOPE_INSTANCE,
    .after_fork = file_after_fork,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .poll_mask = file_poll_mask,
    .get_flags = file_get_flags,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .statfs = file_statfs,
    .fsync = file_fsync,
    .chmod = file_chmod,
    .chown = file_chown,
    .utimens = file_utimens,
    .host_file = file_host_file,
    .close = file_close,
};

// FOPEN_PASSTHROUGH: backing file `id`, which the instance's broker holds since BACKING_OPEN
// (Instance.hold_handle), fetched into this process and made a host file (refactor/12-fuse.md,
// section 9). Each process fetches its own copy; the daemon may have closed its descriptor, or
// exited, since it registered the file.
static int open_backing(FuseFs *fs, int32_t id, uint64_t kflags, GuestFdResource *out) {
    Instance *instance = fs->conn.instance;
    KernelFuseBacking backing;
    // A daemon that names no registered backing file broke the protocol.
    if (!instance->fetch_handle || kernel_fuse_backing_get(&fs->conn, id, &backing)) return -LINUX_EIO;
    int64_t handle;
    int error = instance->fetch_handle(instance, backing.hold, 0, &handle);
    return error ? error : instance->open_handle(instance, handle, kflags, out);
}

static int make_file(FuseFs *fs, const Found *found, const char *path, uint64_t kflags, int directory,
                     const KernelFuseFile *shared, KernelOpened *out) {
    size_t length = strlen(path);
    FuseFile *file = calloc(1, sizeof(*file) + length + 2);
    if (!file) return -LINUX_ENOMEM;
    *file = (FuseFile){.fs = fs, .nodeid = found->nodeid, .directory = directory, .kflags = kflags};
    file->path[0] = '/';
    memcpy(file->path + 1, path, length + 1);
    int error = 0;
    if (shared && !directory && (shared->open_flags & FOPEN_PASSTHROUGH))
        error = open_backing(fs, shared->backing_id, kflags, &file->backing);
    int record = shared && !error ? kernel_fuse_file_new(&fs->conn, shared) : 0;
    if (error || record < 0) {
        if (file->backing.ops) guest_resource_close(file->backing);
        free(file);
        return error ? error : record;
    }
    file->record = record;
    fs_ref(fs);
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops}};
    return 0;
}

// The daemon's answer to RELEASE is not waited for by anyone; an open that fails after OPEN
// gives the file back the same way.
static void release_unused(FuseFs *fs, uint64_t nodeid, int directory, const FuseOpenOut *opened) {
    FuseReleaseIn body = {.fh = opened->fh};
    KernelChannelPart part = {&body, sizeof(body)};
    kernel_fuse_request(&fs->conn, directory ? FUSE_RELEASEDIR : FUSE_RELEASE, nodeid, &part, 1, NULL, 0);
}

// OPEN or OPENDIR of `found`, which holds one lookup for the open file.
static int open_found(FuseFs *fs, const Found *found, const char *path, uint64_t kflags, int directory,
                      KernelOpened *out) {
    KernelFuseConnRecord connection;
    int error = kernel_fuse_conn_record(&fs->conn, &connection);
    if (error) return error;
    uint64_t sent = kflags;
    if (!(connection.flags & FUSE_ATOMIC_O_TRUNC)) sent &= ~(uint64_t)KOPEN_TRUNC;
    FuseOpenIn body = {.flags = linux_open_flags(fs, sent)};
    FuseOpenOut opened = {0};
    KernelChannelPart part = {&body, sizeof(body)};
    int64_t result = request(fs, directory ? FUSE_OPENDIR : FUSE_OPEN, found->nodeid, &part, 1, &opened,
                             sizeof(opened));
    int no_open = result == -LINUX_ENOSYS && (connection.flags & (directory ? FUSE_NO_OPENDIR_SUPPORT
                                                                              : FUSE_NO_OPEN_SUPPORT));
    if (result < 0 && !no_open) return (int)result;
    // FOPEN_PASSTHROUGH (offered only with a broker, Instance.hold_handle): make_file fetches
    // the backing file, and the daemon answers no READ or WRITE of this open.
    KernelFuseFile shared = {.fh = opened.fh, .nodeid = found->nodeid, .open_flags = opened.open_flags,
                             .daemon_flags = linux_open_flags(fs, kflags), .backing_id = opened.backing_id,
                             .directory = (uint32_t)directory,
                             .no_release = (uint32_t)no_open};
    error = make_file(fs, found, path, kflags, directory, &shared, out);
    if (error) {
        if (!no_open) release_unused(fs, found->nodeid, directory, &opened);
        return error;
    }
    if ((kflags & KOPEN_TRUNC) && !directory && !(connection.flags & FUSE_ATOMIC_O_TRUNC)) {
        FuseSetattrIn truncate = {.valid = FATTR_SIZE | (no_open ? 0 : FATTR_FH), .fh = opened.fh};
        error = setattr(fs, found->nodeid, &truncate);
        if (error) {
            guest_resource_close(out->resource);
            *out = (KernelOpened){0};
            return error;
        }
    }
    if (kflags & KOPEN_TRUNC) changed(fs, 0);
    return 0;
}

// With default_permissions core/ checks every mode from the attributes (core/fd/sys_file.c,
// "Permissions"); without, the daemon decides, and core/ checks nothing (fuse_decides).
static int fuse_decides(void *instance) { return !((FuseFs *)instance)->options.default_permissions; }

// CREATE, or MKNOD and OPEN for a daemon without it.
static int create(FuseFs *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode, KernelOpened *out) {
    Found parent;
    int error = walk_parent(fs, dir, path, &parent, -LINUX_EISDIR);
    if (error) return error;
    struct {
        FuseEntryOut entry;
        FuseOpenOut open;
    } reply;
    FuseCreateIn body = {.flags = linux_open_flags(fs, kflags & ~(uint64_t)KOPEN_TRUNC), .mode = S_REG | (mode & 07777)};
    int64_t result = request_named(fs, FUSE_CREATE, parent.nodeid, &body, sizeof(body), parent.name, &reply,
                                   sizeof(reply));
    Found created = {.parent = 0};
    if (result >= 0) {
        if (!reply.entry.nodeid) return -LINUX_EIO;
        // The reply's lookup is the open file's.
        created = (Found){.nodeid = reply.entry.nodeid, .attr = reply.entry.attr, .fresh = 1};
        KernelFuseFile shared = {.fh = reply.open.fh, .nodeid = created.nodeid, .open_flags = reply.open.open_flags,
                                 .daemon_flags = linux_open_flags(fs, kflags), .backing_id = reply.open.backing_id};
        error = make_file(fs, &created, path, kflags, 0, &shared, out);
        if (error) {
            release_unused(fs, created.nodeid, 0, &reply.open);
            kernel_fuse_forget(&fs->conn, created.nodeid, 1);
        }
        return error;
    }
    if (result != -LINUX_ENOSYS) return (int)result;
    FuseMknodIn node = {.mode = S_REG | (mode & 07777)};
    FuseEntryOut entry;
    result = request_named(fs, FUSE_MKNOD, parent.nodeid, &node, sizeof(node), parent.name, &entry, sizeof(entry));
    if (result < 0) return (int)result;
    remember(fs, parent.nodeid, parent.name, &entry);
    created = (Found){.nodeid = entry.nodeid, .attr = entry.attr, .fresh = 1, .parent = parent.nodeid};
    snprintf(created.name, sizeof(created.name), "%s", parent.name);
    if (take_lookup(fs, &created)) return -LINUX_ESTALE;
    error = open_found(fs, &created, path, kflags & ~(uint64_t)KOPEN_TRUNC, 0, out);
    if (error) kernel_fuse_forget(&fs->conn, created.nodeid, 1);
    return error;
}

// ---- KernelFsOps --------------------------------------------------------------------------------

// The path of what (dir, path) names, inside the file system, without its leading slash.
static int full_path(KernelFsNode dir, const char *path, char *out, size_t cap) {
    const FuseNode *node = node_of(dir);
    const char *head = node ? node->path : "";
    int length = snprintf(out, cap, "%s%s%s", head, *head && *path ? "/" : "", path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int fuse_open(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                     const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // the daemon's: FUSE sends the caller's ids with the request
    FuseFs *fs = instance;
    char inside[KERNEL_PATH_MAX];
    int error = full_path(dir, path, inside, sizeof(inside));
    if (error) return error;
    Found found;
    error = walk(fs, dir, path, !(kflags & KOPEN_NOFOLLOW), 0, &found);
    if (error == -LINUX_ENOENT && (kflags & KOPEN_CREAT)) return create(fs, dir, path, kflags, mode, out);
    if (!error) error = fresh_attributes(fs, &found);
    if (error) return error;
    if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    uint32_t type = found.attr.mode & S_TYPE;
    if (kflags & KOPEN_PATH) {
        if ((kflags & KOPEN_DIRECTORY) && type != S_DIR) return -LINUX_ENOTDIR;
        if (take_lookup(fs, &found)) return -LINUX_ESTALE;
        error = make_file(fs, &found, inside, kflags, type == S_DIR, NULL, out);
        if (error && found.nodeid != ROOT_ID) kernel_fuse_forget(&fs->conn, found.nodeid, 1);
        return error;
    }
    if (type == S_LNK) return -LINUX_ELOOP; // O_NOFOLLOW
    if (type == S_DIR && (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY) return -LINUX_EISDIR;
    if (type != S_DIR && (kflags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
    if (take_lookup(fs, &found)) {
        // The cache let go of it meanwhile: look it up again for the open file.
        if (!found.parent) return -LINUX_ESTALE;
        drop(fs, found.parent, found.name);
        if ((error = lookup(fs, found.parent, found.name, &found)) || take_lookup(fs, &found))
            return error ? error : -LINUX_ESTALE;
    }
    error = open_found(fs, &found, inside, kflags, type == S_DIR, out);
    if (error && found.nodeid != ROOT_ID) kernel_fuse_forget(&fs->conn, found.nodeid, 1);
    return error;
}

static int fuse_stat(void *instance, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    FuseFs *fs = instance;
    Found found;
    int error = walk_attributes(fs, dir, path, nofollow, &found);
    if (!error) stat_of(fs, &found.attr, out);
    return error;
}

static int fuse_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, 1, 0, &found);
    return error ? error : statfs_of(fs, found.nodeid, out);
}

static int64_t fuse_readlink(void *instance, KernelFsNode dir, const char *path, char *out, size_t cap) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, 0, 0, &found);
    if (error) return error;
    if ((found.attr.mode & S_TYPE) != S_LNK) return -LINUX_EINVAL;
    char *target = malloc(KERNEL_PATH_MAX);
    if (!target) return -LINUX_ENOMEM;
    int64_t length = request(fs, FUSE_READLINK, found.nodeid, NULL, 0, target, KERNEL_PATH_MAX);
    if (length > 0) {
        if ((size_t)length > cap) length = (int64_t)cap;
        memcpy(out, target, (size_t)length);
    }
    free(target);
    return length;
}

// A reply with an entry: the new name is remembered with its lookup.
static int made(FuseFs *fs, const Found *parent, int64_t result, const FuseEntryOut *entry) {
    if (result < 0) return (int)result;
    if (!entry->nodeid) return -LINUX_EIO;
    changed(fs, 0); // the parent's times and link count
    remember(fs, parent->nodeid, parent->name, entry);
    return 0;
}

static int fuse_mkdir(void *instance, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    (void)owner; // the daemon's: FUSE sends the caller's ids with the request
    FuseFs *fs = instance;
    Found parent;
    int error = walk_parent(fs, dir, path, &parent, -LINUX_EEXIST);
    if (error) return error;
    FuseMkdirIn body = {.mode = mode & 07777};
    FuseEntryOut entry;
    int64_t result = request_named(fs, FUSE_MKDIR, parent.nodeid, &body, sizeof(body), parent.name, &entry, sizeof(entry));
    return made(fs, &parent, result, &entry);
}

static int fuse_mknod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner) {
    (void)owner; // the daemon's: FUSE sends the caller's ids with the request
    FuseFs *fs = instance;
    Found parent;
    int error = walk_parent(fs, dir, path, &parent, -LINUX_EEXIST);
    if (error) return error;
    FuseMknodIn body = {.mode = mode, .rdev = (uint32_t)device};
    FuseEntryOut entry;
    int64_t result = request_named(fs, FUSE_MKNOD, parent.nodeid, &body, sizeof(body), parent.name, &entry, sizeof(entry));
    return made(fs, &parent, result, &entry);
}

static int fuse_unlink(void *instance, KernelFsNode dir, const char *path, int remove_directory) {
    FuseFs *fs = instance;
    Found parent;
    int error = walk_parent(fs, dir, path, &parent, -LINUX_EBUSY);
    if (error) return error;
    int64_t result = request_named(fs, remove_directory ? FUSE_RMDIR : FUSE_UNLINK, parent.nodeid, NULL, 0,
                                   parent.name, NULL, 0);
    if (result < 0) return (int)result;
    changed(fs, 1);
    return 0;
}

static int fuse_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                       unsigned flags) {
    FuseFs *fs = instance;
    Found source, target;
    int error = walk_parent(fs, from, from_path, &source, -LINUX_EBUSY);
    if (!error) error = walk_parent(fs, to, to_path, &target, -LINUX_EBUSY);
    if (error) return error;
    size_t first = strlen(source.name) + 1, second = strlen(target.name) + 1;
    int64_t result;
    if (flags) {
        FuseRename2In body = {.newdir = target.nodeid, .flags = flags};
        KernelChannelPart parts[] = {{&body, sizeof(body)}, {source.name, first}, {target.name, second}};
        result = request(fs, FUSE_RENAME2, source.nodeid, parts, 3, NULL, 0);
        if (result == -LINUX_ENOSYS) result = -LINUX_EINVAL; // as Linux: no RENAME2, no flags
    } else {
        FuseRenameIn body = {.newdir = target.nodeid};
        KernelChannelPart parts[] = {{&body, sizeof(body)}, {source.name, first}, {target.name, second}};
        result = request(fs, FUSE_RENAME, source.nodeid, parts, 3, NULL, 0);
    }
    if (result < 0) return (int)result;
    changed(fs, 1);
    return 0;
}

static int fuse_link(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     int follow) {
    FuseFs *fs = instance;
    Found source, parent;
    int error = walk(fs, from, from_path, follow, 0, &source);
    if (!error && (source.attr.mode & S_TYPE) == S_DIR) error = -LINUX_EPERM;
    if (!error) error = walk_parent(fs, to, to_path, &parent, -LINUX_EEXIST);
    if (error) return error;
    FuseLinkIn body = {.oldnodeid = source.nodeid};
    FuseEntryOut entry;
    int64_t result = request_named(fs, FUSE_LINK, parent.nodeid, &body, sizeof(body), parent.name, &entry, sizeof(entry));
    return made(fs, &parent, result, &entry); // the source's link count changes with the parent's times
}

static int fuse_symlink(void *instance, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    (void)owner; // the daemon's: FUSE sends the caller's ids with the request
    FuseFs *fs = instance;
    Found parent;
    int error = walk_parent(fs, dir, path, &parent, -LINUX_EEXIST);
    if (error) return error;
    KernelChannelPart parts[] = {{parent.name, strlen(parent.name) + 1}, {target, strlen(target) + 1}};
    FuseEntryOut entry;
    int64_t result = request(fs, FUSE_SYMLINK, parent.nodeid, parts, 2, &entry, sizeof(entry));
    return made(fs, &parent, result, &entry);
}

static int fuse_chmod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    FuseSetattrIn body = {.valid = FATTR_MODE, .mode = mode & 07777};
    return setattr(fs, found.nodeid, &body);
}

static int fuse_chown(void *instance, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                      int nofollow) {
    (void)mode; // the daemon clears set-ID bits itself, as Linux leaves to it
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    FuseSetattrIn body = {.valid = FATTR_UID | FATTR_GID, .uid = uid, .gid = gid};
    return setattr(fs, found.nodeid, &body);
}

static int fuse_utimens(void *instance, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                        int nofollow) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    FuseSetattrIn body = {0};
    set_times(&body, times);
    return body.valid ? setattr(fs, found.nodeid, &body) : 0;
}

static int fuse_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    (void)instance;
    const FuseNode *fuse = node_of(node);
    int length = snprintf(out, cap, "/%s", fuse ? fuse->path : "");
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int fuse_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    FuseFs *fs = instance;
    if (resource->ops != &file_ops) return -LINUX_ENOTDIR;
    FuseFile *file = resource->metadata;
    if (file->fs != fs || !file->directory) return -LINUX_ENOTDIR;
    if (file->nodeid == ROOT_ID) {
        *out = (KernelFsNode){0};
        return 0;
    }
    // A node with a lookup of its own, by its path now.
    Found found;
    int error = walk(fs, (KernelFsNode){0}, file->path + 1, 1, 0, &found);
    if (!error && found.nodeid != file->nodeid) error = -LINUX_ESTALE;
    if (!error && take_lookup(fs, &found)) error = -LINUX_ESTALE;
    if (error) return error;
    size_t length = strlen(file->path + 1);
    FuseNode *node = malloc(sizeof(*node) + length + 1);
    if (!node) {
        kernel_fuse_forget(&fs->conn, found.nodeid, 1);
        return -LINUX_ENOMEM;
    }
    node->nodeid = found.nodeid;
    node->owner = self_pid(fs);
    memcpy(node->path, file->path + 1, length + 1);
    fs_ref(fs);
    *out = (KernelFsNode){.handle = (uintptr_t)node};
    return 0;
}

static void fuse_node_release(void *instance, KernelFsNode node) {
    FuseFs *fs = instance;
    FuseNode *fuse = (FuseNode *)node.handle;
    if (!fuse) return;
    // A fork child's copy holds no lookup: the parent's node does.
    if (fuse->owner == self_pid(fs)) kernel_fuse_forget(&fs->conn, fuse->nodeid, 1);
    free(fuse);
    fs_unref(fs);
}

static int fuse_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    if (resource->ops != &file_ops || ((FuseFile *)resource->metadata)->fs != instance) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "%s", ((FuseFile *)resource->metadata)->path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// The xattr requests; the daemon's ENOSYS is EOPNOTSUPP, as Linux answers then.
static int64_t xattr_result(int64_t result) { return result == -LINUX_ENOSYS ? -LINUX_EOPNOTSUPP : result; }

static int64_t xattr_query(FuseFs *fs, uint32_t opcode, uint64_t nodeid, const char *name, void *out, size_t cap) {
    FuseGetxattrIn body = {.size = (uint32_t)(cap > KERNEL_CHANNEL_DATA ? KERNEL_CHANNEL_DATA : cap)};
    KernelChannelPart parts[2] = {{&body, sizeof(body)}, {name, name ? strlen(name) + 1 : 0}};
    size_t count = name ? 2 : 1;
    if (!cap) {
        FuseGetxattrOut size;
        int64_t result = request(fs, opcode, nodeid, parts, count, &size, sizeof(size));
        return result < 0 ? xattr_result(result) : (int64_t)size.size;
    }
    int64_t result = kernel_fuse_request(&fs->conn, opcode, nodeid, parts, count, out, body.size);
    return xattr_result(result);
}

static int64_t fuse_getxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *name,
                             void *out, size_t cap) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    return error ? error : xattr_query(fs, FUSE_GETXATTR, found.nodeid, name, out, cap);
}

static int64_t fuse_listxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, char *out,
                              size_t cap) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    return error ? error : xattr_query(fs, FUSE_LISTXATTR, found.nodeid, NULL, out, cap);
}

static int fuse_setxattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *name,
                         const void *value, size_t size, int flags) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    KernelFuseConnRecord connection;
    if ((error = kernel_fuse_conn_record(&fs->conn, &connection))) return error;
    FuseSetxattrIn body = {.size = (uint32_t)size, .flags = (uint32_t)flags};
    // Without FUSE_SETXATTR_EXT the daemon reads the older, 8-byte header.
    size_t header = connection.flags & FUSE_SETXATTR_EXT ? sizeof(body) : FUSE_COMPAT_SETXATTR_IN_SIZE;
    KernelChannelPart parts[] = {{&body, header}, {name, strlen(name) + 1}, {value, size}};
    int64_t result = request(fs, FUSE_SETXATTR, found.nodeid, parts, 3, NULL, 0);
    if (result >= 0) changed(fs, 0);
    return (int)xattr_result(result < 0 ? result : 0);
}

static int fuse_removexattr(void *instance, KernelFsNode dir, const char *path, int nofollow, const char *name) {
    FuseFs *fs = instance;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    int64_t result = request_named(fs, FUSE_REMOVEXATTR, found.nodeid, NULL, 0, name, NULL, 0);
    return (int)xattr_result(result < 0 ? result : 0);
}

static int fuse_access(void *instance, KernelFsNode dir, const char *path, int nofollow, unsigned mode) {
    FuseFs *fs = instance;
    // With default_permissions the kernel decides from the mode, and never asks.
    if (fs->options.default_permissions) return KERNEL_FS_ACCESS_BY_MODE;
    Found found;
    int error = walk(fs, dir, path, !nofollow, 0, &found);
    if (error) return error;
    FuseAccessIn body = {.mask = mode};
    KernelChannelPart part = {&body, sizeof(body)};
    int64_t result = request(fs, FUSE_ACCESS, found.nodeid, &part, 1, NULL, 0);
    return result == -LINUX_ENOSYS ? 0 : result < 0 ? (int)result : 0; // as Linux: no ACCESS grants
}

// A FUSE file system's files are its daemon's, served over a connection that a snapshot does not
// record (core/snapshot/snapshot.c refuses while the instance has a runtime mount at all; this answers for
// one lazily unmounted that a working directory still holds).
static int fuse_snapshot(void *instance, KernelFsSnapshot *out) {
    (void)instance;
    strcpy(out->kind, "fuse");
    snprintf(out->identity, sizeof(out->identity), "a FUSE file system, whose files its daemon serves");
    return -LINUX_ENOTSUP;
}

// Not KernelFsOps.concurrent, though the connection queues each request with its own reply (the
// threads of a process could wait on several at once): the entry cache hands its lookups out in
// two steps under two takings of its lock (lookup, then take_lookup), and another thread's open or
// eviction between them takes the lookup away, which open, O_PATH and fchdir report as ESTALE. The
// calls that reach a FUSE mount therefore run holding the process's tables alone; the others do
// not wait for them.
static const KernelFsOps fuse_ops = {
    .open = fuse_open,
    .stat = fuse_stat,
    .statfs = fuse_statfs,
    .statfs_needs_server = 1,
    .readlink = fuse_readlink,
    .mkdir = fuse_mkdir,
    .mknod = fuse_mknod,
    .unlink = fuse_unlink,
    .rename = fuse_rename,
    .link = fuse_link,
    .symlink = fuse_symlink,
    .chmod = fuse_chmod,
    .chown = fuse_chown,
    .utimens = fuse_utimens,
    .describe = fuse_describe,
    .node_of = fuse_node_of,
    .node_release = fuse_node_release,
    .describe_file = fuse_describe_file,
    .getxattr = fuse_getxattr,
    .setxattr = fuse_setxattr,
    .listxattr = fuse_listxattr,
    .removexattr = fuse_removexattr,
    .access = fuse_access,
    .decides_permissions = fuse_decides,
    .snapshot = fuse_snapshot,
};

// ---- Mount options ------------------------------------------------------------------------------

static int number(const char *text, size_t length, int base, uint32_t *out) {
    if (!length || length > 11) return -LINUX_EINVAL;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        int digit = text[i] - '0';
        if (digit < 0 || digit >= base) return -LINUX_EINVAL;
        value = value * (uint64_t)base + (uint64_t)digit;
        if (value > UINT32_MAX) return -LINUX_EINVAL;
    }
    *out = (uint32_t)value;
    return 0;
}

int kernel_fuse_mount_options(const char *data, KernelFuseMountOptions *out, int *fd) {
    memset(out, 0, sizeof(*out));
    enum { HAVE_FD = 1, HAVE_ROOTMODE = 2, HAVE_USER = 4, HAVE_GROUP = 8 };
    unsigned have = 0;
    for (const char *at = data ? data : ""; *at;) {
        const char *end = strchr(at, ',');
        size_t length = end ? (size_t)(end - at) : strlen(at);
        const char *equals = memchr(at, '=', length);
        size_t key = equals ? (size_t)(equals - at) : length;
        const char *value = equals ? equals + 1 : NULL;
        size_t value_length = equals ? length - key - 1 : 0;
        uint32_t parsed = 0;
        int error = 0;
#define KEY(name) (key == sizeof(name) - 1 && !strncmp(at, name, key))
        if (!length) {
            // ",," is no option
        } else if (KEY("fd") && value) {
            error = number(value, value_length, 10, &parsed);
            *fd = (int)parsed;
            have |= HAVE_FD;
        } else if (KEY("rootmode") && value) {
            error = number(value, value_length, 8, &out->rootmode);
            have |= HAVE_ROOTMODE;
        } else if (KEY("user_id") && value) {
            error = number(value, value_length, 10, &out->user_id);
            have |= HAVE_USER;
        } else if (KEY("group_id") && value) {
            error = number(value, value_length, 10, &out->group_id);
            have |= HAVE_GROUP;
        } else if (KEY("max_read") && value) {
            error = number(value, value_length, 10, &out->max_read);
        } else if (KEY("blksize") && value) {
            error = number(value, value_length, 10, &out->blksize);
        } else if (KEY("default_permissions") && !value) {
            out->default_permissions = 1;
        } else if (KEY("allow_other") && !value) {
            out->allow_other = 1;
        } else {
            error = -LINUX_EINVAL;
        }
#undef KEY
        if (error) return error;
        at += length + (end ? 1 : 0);
    }
    if (have != (HAVE_FD | HAVE_ROOTMODE | HAVE_USER | HAVE_GROUP)) return -LINUX_EINVAL;
    if ((out->rootmode & S_TYPE) != S_DIR && (out->rootmode & S_TYPE) != S_REG) return -LINUX_EINVAL;
    return 0;
}

// ---- The type -----------------------------------------------------------------------------------

static int fuse_type_mount(struct Instance *instance, GuestFdTable *files, const char *source, const char *data,
                           KernelMountRecord *record) {
    (void)source;
    KernelFuseMountOptions options;
    int fd = -1;
    int error = kernel_fuse_mount_options(data, &options, &fd);
    if (error) return error;
    // fusermount3's rule, which the kernel applies itself (core/fs/sys_mount.h): a user mounts only
    // as itself.
    const KernelCredentials *cred = kernel_cred_current();
    if (!kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN) && options.user_id != cred->euid) return -LINUX_EPERM;
    const GuestFdResource *device = guest_fd_get(files, fd);
    if (!device) return -LINUX_EBADF;
    int64_t channel = kernel_fuse_device_connection(device, 1);
    if (channel < 0) return (int)channel;
    KernelFuseConn conn;
    if ((error = kernel_fuse_conn_view(instance, (uint32_t)channel, &conn))) return error;
    if ((error = kernel_fuse_conn_mount(&conn, options.max_read))) return error;
    record->key = (uint32_t)channel;
    memcpy(record->options, &options, sizeof(options));
    return 0;
}

static void fuse_type_unmount(struct Instance *instance, const KernelMountRecord *record, int force) {
    KernelFuseConn conn;
    if (kernel_fuse_conn_view(instance, record->key, &conn)) return;
    if (force) kernel_fuse_conn_abort(&conn); // umount -f: what waits on the daemon ends (ENOTCONN)
    kernel_fuse_conn_unmount(&conn);
}

static int fuse_type_attach(struct Instance *instance, const KernelMountRecord *record, void **out,
                            const KernelFsOps **ops, KernelFsNode *root, const struct KernelFiles *files) {
    FuseFs *fs = calloc(1, sizeof(*fs));
    if (!fs) return -LINUX_ENOMEM;
    int error = kernel_fuse_conn_view(instance, record->key, &fs->conn);
    if (error) {
        free(fs);
        return error;
    }
    memcpy(&fs->options, record->options, sizeof(fs->options));
    // The protocol's O_* flags are the machine's, not those of the calls a 32-bit program's become.
    fs->machine = kernel_current ? kernel_current->process->machine : files->machine;
    // Linux numbers the anonymous devices of such mounts from 0:x; one per record keeps st_dev
    // apart from the other mounts'.
    fs->dev_minor = fs->options.reserved ? fs->options.reserved : 64 + record->id;
    kernel_mutex_init(&fs->lock);
    fs->users = 1;
    fs->owner = self_pid(fs);
    kernel_fuse_conn_generation(&fs->conn, &fs->names, &fs->attributes);
    *out = fs;
    *ops = &fuse_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void fuse_type_detach(void *fs) { fs_unref(fs); }

const KernelFsType kernel_fuse_fs_type = {
    .name = "fuse",
    .user_mountable = 1,
    .nodev = 1,
    .mount = fuse_type_mount,
    .unmount = fuse_type_unmount,
    .attach = fuse_type_attach,
    .detach = fuse_type_detach,
};

int kernel_fuse_bind_record(const KernelMount *source, KernelMountRecord *record) {
    FuseFs *fs = source->fs;
    int error = kernel_fuse_conn_bind(&fs->conn);
    if (error) return error;
    KernelFuseMountOptions options = fs->options;
    options.reserved = fs->dev_minor; // a bind keeps the source filesystem's st_dev
    record->key = fs->conn.channel;
    memcpy(record->options, &options, sizeof(options));
    record->flags = source->flags;
    return 0;
}

const KernelFsType kernel_fuse_bind_type = {
    .name = "fuse",
    .unmount = fuse_type_unmount,
    .attach = fuse_type_attach,
    .detach = fuse_type_detach,
};
