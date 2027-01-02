// overlayfs (overlayfs.h): layers of file systems stacked into one.
//
// Nodes: a directory node of the overlay is an OverlayNode, as Linux's ovl_entry: the directory's
// node in each layer it merges (the upper one, when it has one, then the lower ones), which layers
// those are, its bottom layer's inode number (the overlay's for it), and its path in the overlay.
// The root is handle 0, whose node the overlay keeps (KernelOverlayFs.root_node); any other node
// is counted, held by the directory entry cache, a walk, a working directory or an open directory.
// Every call starts from a node and asks each layer by its own node: looking a name up costs one
// lookup per layer it merges, and a whiteout or opaque check where a lower layer could show
// through (step).
//
// A node goes stale in one way only: a directory that only lower layers had gets an upper one when
// something below it is copied up (copy_up_directory), and an upper directory moves when it is
// renamed (only upper directories can be). Both are reported (kernel_files_node_changed), which drops
// the cached entries of the directory in every process of the instance and moves the cache's
// generation (kernel_dcache_generation); a node that is used after the generation moved checks
// itself first (refresh): one without an upper layer looks for it, one with asks the upper layer
// where it is now. A copy-up in this process gives the node at hand its upper layer at once.
//
// An open directory is an OverlayDir that holds its node and lists the merged names. Other files
// open as their layer's own open files. Its position and status flags are its process's until a
// second process holds the description (SCM_RIGHTS, an exec's handoff); then they move into a
// generated text of the instance (core/fs/kernfs.h, kernel_text_share_directory) that also says
// which directory it is, by its path in the overlay and its bottom layer's identity, and every
// process that holds the description opens the directory again from it (overlay_adopt_description).

#include "overlayfs.h"
#include "core/util/spare_pool.h"
#include "kernfs.h"
#include "listing.h"
#include "../abi_wire.h"
#include "core/fs/dcache.h"
#include "core/fs/dir_lock.h"
#include "core/fd/shared_status.h"
#include "core/task/cred.h"
#include "../linux_errno.h"

#include <assert.h>
#include <stdatomic.h>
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
    // In OverlayNode.merge, beside the layers: a layer below its top one has its name too.
    MERGE_BELOW = 1u << 31,
};

// What a step of a call returns when the name it was about became something else before the call had
// its lock: nothing is changed, and the call starts over. No caller of the overlay sees it.
enum { CHANGED = 1 };

static const char WHITEOUT_PREFIX[] = ".wh.";
static const char OPAQUE_NAME[] = ".wh..wh..opq";
static const char COPY_PREFIX[] = ".wh..wh..copy."; // a copy in progress
static uint32_t next_device = 0x80; // st_dev minors of overlays, after tmpfs's

static int is_type(const KernelStat *status, uint32_t type) { return (status->mode & MODE_TYPE) == type; }
static int is_directory(const KernelStat *status) { return is_type(status, MODE_DIRECTORY); }
static unsigned bit(unsigned layer) { return 1u << layer; }
static unsigned top_of(unsigned merge) { return (unsigned)__builtin_ctz(merge); }

static int reserved(const char *name) { return !strncmp(name, WHITEOUT_PREFIX, sizeof(WHITEOUT_PREFIX) - 1); }

// Linux overlayfs's own whiteout: a character device 0:0.
static int whiteout_device(const KernelStat *status) {
    return is_type(status, MODE_CHARACTER) && !status->rdev_major && !status->rdev_minor;
}

// `base`, "/" unless it is "", and `name`, into `out` of KERNEL_PATH_MAX bytes.
static int join(char *out, const char *base, const char *name) {
    int length = snprintf(out, KERNEL_PATH_MAX, "%s%s%s", base, *base ? "/" : "", name);
    return length < 0 || length >= KERNEL_PATH_MAX ? -LINUX_ENAMETOOLONG : 0;
}

// ---- Asking the layers ----------------------------------------------------------------------------

static const KernelFsLayer *layer_of(const KernelOverlayFs *fs, unsigned layer) { return &fs->layers[layer]; }
static const KernelFsLayer *upper(const KernelOverlayFs *fs) { return &fs->layers[0]; }

static void layer_release(const KernelOverlayFs *fs, unsigned layer, KernelFsNode node) {
    const KernelFsLayer *at = layer_of(fs, layer);
    if (at->ops->node_release) at->ops->node_release(at->fs, node);
}

// Entry `name` of directory `dir` of `layer` (KernelFsOps.lookup).
static int ask(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *name, KernelStat *out,
               KernelFsNode *child) {
    const KernelFsLayer *at = layer_of(fs, layer);
    return at->ops->lookup(at->fs, dir, name, out, child);
}

static int stat_in(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *path, KernelStat *out) {
    const KernelFsLayer *at = layer_of(fs, layer);
    return at->ops->stat(at->fs, dir, path, 1, out);
}

static int open_in(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *path, uint64_t kflags,
                   uint32_t mode, const KernelNewOwner *owner, KernelOpened *out) {
    const KernelFsLayer *at = layer_of(fs, layer);
    *out = (KernelOpened){0};
    int error = at->ops->open(at->fs, dir, path, kflags, mode, owner, out);
    if (!error && layer) out->resource.read_only = 1;
    return error;
}

// The owner of a copy of a file with `status`: the file's own (KernelNewOwner).
static KernelNewOwner owner_of(const KernelStat *status) {
    return (KernelNewOwner){.uid = status->uid, .gid = status->gid};
}

// 1 or 0, or a negative errno when the layer could not say: that is no "no", or an I/O error would
// show a removed name again.
static int marker_answer(int error) {
    if (!error) return 1;
    return error == -LINUX_ENOENT || error == -LINUX_ENOTDIR || error == -LINUX_ENAMETOOLONG ||
                   error == -LINUX_EACCES || error == -LINUX_EPERM ? 0 : error;
}

// Whether `layer` has a file named `name` (a reserved name) in its directory `dir`.
static int has_marker(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *name) {
    KernelStat status;
    return marker_answer(ask(fs, layer, dir, name, &status, NULL));
}

static int has_whiteout(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *name) {
    char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
    snprintf(marker, sizeof(marker), "%s%s", WHITEOUT_PREFIX, name);
    return has_marker(fs, layer, dir, marker);
}

// Whether directory `name` of `dir` in `layer` is opaque; `child` is its node there, or NULL.
static int is_opaque(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, const char *name,
                     const KernelFsNode *child) {
    if (child) return has_marker(fs, layer, *child, OPAQUE_NAME);
    char path[KERNEL_NAME_MAX + sizeof(OPAQUE_NAME) + 1];
    KernelStat status;
    snprintf(path, sizeof(path), "%s/%s", name, OPAQUE_NAME);
    return marker_answer(stat_in(fs, layer, dir, path, &status));
}

static int unlink_upper(const KernelOverlayFs *fs, KernelFsNode dir, const char *path, int directory) {
    const KernelFsLayer *at = upper(fs);
    return at->ops->unlink ? at->ops->unlink(at->fs, dir, path, directory) : -LINUX_EPERM;
}

static int rename_upper(const KernelOverlayFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, unsigned flags) {
    const KernelFsLayer *at = upper(fs);
    return at->ops->rename ? at->ops->rename(at->fs, from, from_path, to, to_path, flags) : -LINUX_EPERM;
}

// Makes an empty file `name` in directory `dir` of the upper layer; one that exists already will
// do: 1 when it was made, 0 when it was there, or a negative errno. `name` may be a path below `dir`.
static int put_marker(const KernelOverlayFs *fs, KernelFsNode dir, const char *name) {
    KernelOpened opened;
    int error = open_in(fs, 0, dir, name, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644, NULL, &opened);
    if (error) return error == -LINUX_EEXIST ? 0 : error;
    kernel_opened_release(&opened);
    return 1;
}

// The same where it does not matter which: 0 or a negative errno.
static int make_marker(const KernelOverlayFs *fs, KernelFsNode dir, const char *name) {
    int made = put_marker(fs, dir, name);
    return made < 0 ? made : 0;
}

static void whiteout_name(char out[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)], const char *name) {
    snprintf(out, KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX), "%s%s", WHITEOUT_PREFIX, name);
}

static int make_whiteout(const KernelOverlayFs *fs, KernelFsNode dir, const char *name) {
    char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
    whiteout_name(marker, name);
    return make_marker(fs, dir, marker);
}

// Makes directory `name` of upper directory `dir` opaque.
static int make_opaque(const KernelOverlayFs *fs, KernelFsNode dir, const char *name) {
    char path[KERNEL_NAME_MAX + sizeof(OPAQUE_NAME) + 1];
    snprintf(path, sizeof(path), "%s/%s", name, OPAQUE_NAME);
    return make_marker(fs, dir, path);
}

// ---- Nodes --------------------------------------------------------------------------------------

typedef struct OverlayPath {
    struct OverlayPath *older; // the paths the node had before: a reader may still hold one
    char text[];
} OverlayPath;

#define GONE (UINT64_C(1) << 63) // in OverlayNode.placed: above any count

struct OverlayNode {
    _Atomic uint32_t refs;
    // The layers it was made with (bit 0 is the upper layer) and MERGE_BELOW; the root's are found
    // at its first use.
    _Atomic uint32_t merge;
    // The upper directory it got since, when it was made without one (install_upper): NULL, or
    // whole and there for good. One pointer, so that no thread, and no child forked meanwhile, sees
    // a part of it.
    _Atomic(KernelFsNode *) attached;
    uint32_t owned;             // layer nodes it releases (not the layers' roots)
    _Atomic unsigned bottom;    // its bottom layer (the root's is found at its first use)
    _Atomic uint64_t bottom_dev, bottom_ino;
    _Atomic uint64_t generation; // kernel_dcache_generation when it was last checked (refresh)
    // Of a directory that has layers below, which cannot move: whose losses tell of its removal
    // (kernel_dir_losses: its parent's, or its own when that is not known), and that count as of when it was
    // last looked for in its place (in_place), with GONE when it was not there. No call of the instance brings a
    // removed one back; the failed rmdir of another instance may.
    KernelNodeId keeper;
    _Atomic uint64_t placed;
    _Atomic(OverlayPath *) path; // its path in the overlay: "" for the root, else "a/b"
    KernelFsNode layers[KERNEL_OVERLAY_LAYERS_MAX];
};

static OverlayPath *path_new(const char *text, OverlayPath *older) {
    size_t length = strlen(text);
    OverlayPath *path = malloc(sizeof(*path) + length + 1);
    if (!path) return NULL;
    path->older = older;
    memcpy(path->text, text, length + 1);
    return path;
}

static OverlayNode *node_hold(KernelOverlayFs *fs, OverlayNode *node) {
    if (node != fs->root_node) atomic_fetch_add_explicit(&node->refs, 1, memory_order_relaxed);
    return node;
}

// Frees `node`, which nothing holds any more: the layer nodes it owns and every path it had.
static void node_free(KernelOverlayFs *fs, OverlayNode *node) {
    for (unsigned layer = 0; layer < fs->count; ++layer)
        if (node->owned & bit(layer)) layer_release(fs, layer, node->layers[layer]);
    KernelFsNode *attached = atomic_load(&node->attached);
    if (attached) layer_release(fs, 0, *attached);
    free(attached);
    for (OverlayPath *path = atomic_load(&node->path), *older; path; path = older) {
        older = path->older;
        free(path);
    }
    free(node);
}

static void node_put(KernelOverlayFs *fs, OverlayNode *node) {
    if (!node || node == fs->root_node) return;
    if (atomic_fetch_sub_explicit(&node->refs, 1, memory_order_acq_rel) != 1) return;
    node_free(fs, node);
}

static OverlayNode *node_at(KernelOverlayFs *fs, KernelFsNode handle) {
    return handle.handle ? (OverlayNode *)handle.handle : fs->root_node;
}

static KernelFsNode handle_of(const KernelOverlayFs *fs, OverlayNode *node) {
    return node == fs->root_node ? (KernelFsNode){0} : (KernelFsNode){.handle = (uintptr_t)node};
}

static void set_path(OverlayNode *node, const char *text) {
    OverlayPath *old = atomic_load_explicit(&node->path, memory_order_acquire);
    if (!strcmp(old->text, text)) return;
    OverlayPath *path = path_new(text, old);
    if (!path) return;
    while (!atomic_compare_exchange_weak_explicit(&node->path, &old, path, memory_order_acq_rel,
                                                  memory_order_acquire))
        path->older = old;
}

// The directory of `node` in the upper layer, or NULL while it has none.
static const KernelFsNode *upper_of(OverlayNode *node) {
    if (atomic_load_explicit(&node->merge, memory_order_acquire) & bit(0)) return &node->layers[0];
    return atomic_load_explicit(&node->attached, memory_order_acquire);
}

// Whether `node` was not in its place when it was last looked for.
static int is_gone(OverlayNode *node) { return (atomic_load_explicit(&node->placed, memory_order_acquire) & GONE) != 0; }

static uint64_t merged_ino(unsigned layer, uint64_t ino) {
    return (uint64_t)layer << 56 | (ino & ((UINT64_C(1) << 56) - 1));
}

// Who the directory is whose bottom layer is `layer`, where it is `ino` on `dev`: what
// kernel_node_id makes of its stat (fill_stat).
static KernelNodeId merged_id(const KernelOverlayFs *fs, unsigned layer, uint64_t dev, uint64_t ino) {
    return kernel_node_id_on(fs->device, merged_ino(layer, ino), dev, ino);
}

// The locks of its directories: the instance's.
static KernelDirLocks *locks_of(const KernelOverlayFs *fs) { return fs->locks ? fs->locks : kernel_dir_locks_current(); }

// Gives `node`, made without one, the upper directory `found` (which it takes), unless another
// thread was first. It has one after, or this is -ENOMEM.
static int install_upper(KernelOverlayFs *fs, OverlayNode *node, KernelFsNode found) {
    KernelFsNode *mine = malloc(sizeof(*mine)), *none = NULL;
    if (mine) *mine = found;
    if (mine && atomic_compare_exchange_strong(&node->attached, &none, mine)) return 0;
    free(mine);
    layer_release(fs, 0, found);
    return upper_of(node) ? 0 : -LINUX_ENOMEM;
}

// The upper directory at overlay path `path` (not "" : the root has one), with an owned node of it,
// as long as it and every directory above it merge the layers below: one that is opaque or has a
// whiteout beside it is another directory than the lower one of its path (ENOENT, and *covered; so is
// a file there, with ENOTDIR, and a whiteout where nothing is).
static int walk_merged(const KernelOverlayFs *fs, const char *path, KernelFsNode *out, int *covered) {
    KernelStat status;
    *covered = 0;
    KernelFsNode at = upper(fs)->root;
    int owned = 0, error = *path ? 0 : -LINUX_EINVAL;
    char name[KERNEL_NAME_MAX + 1];
    while (!error && *path) {
        size_t length = strcspn(path, "/");
        if (length > KERNEL_NAME_MAX) {
            error = -LINUX_ENAMETOOLONG;
            break;
        }
        memcpy(name, path, length);
        name[length] = 0;
        path += length + (path[length] == '/');
        KernelFsNode next = {0};
        error = ask(fs, 0, at, name, &status, &next);
        if (!error && !is_directory(&status)) {
            error = -LINUX_ENOTDIR;
            *covered = 1; // by another file
        } else if (error == -LINUX_ENOENT) {
            int hidden = has_whiteout(fs, 0, at, name);
            if (hidden < 0) error = hidden;
            *covered = hidden > 0;
        }
        if (error) break;
        int other = has_whiteout(fs, 0, at, name);
        if (!other) other = has_marker(fs, 0, next, OPAQUE_NAME);
        if (other) error = other < 0 ? other : -LINUX_ENOENT;
        if (other > 0) *covered = 1;
        if (owned) layer_release(fs, 0, at);
        at = next;
        owned = 1;
    }
    if (error && owned) layer_release(fs, 0, at);
    if (!error) *out = at;
    return error;
}

// Whether `node`, which has layers below, is the directory at its path still: 1; 0 when it was
// removed; or a negative errno, also when the path cannot be searched (EACCES). *found is its upper directory with an owned node when it is, and
// *there whether it has one.
static int look_for(const KernelOverlayFs *fs, OverlayNode *node, KernelFsNode *found, int *there) {
    int covered, error = walk_merged(fs, atomic_load_explicit(&node->path, memory_order_acquire)->text, found, &covered);
    const KernelFsNode *own = upper_of(node);
    *there = !error;
    if (covered) return 0;
    if (error == -LINUX_ENOENT) return !own; // one that had an upper directory has lost it
    if (error) return error;
    if (!own) return 1;
    KernelStat now, was;
    error = stat_in(fs, 0, *found, "", &now);
    if (!error) error = stat_in(fs, 0, *own, "", &was);
    if (!error && now.dev == was.dev && now.ino == was.ino) return 1;
    layer_release(fs, 0, *found);
    *there = 0;
    return error == -LINUX_ENOENT ? 0 : error;
}

// look_for, and what it says is noted in the node. A name that is covered may be so for a moment
// (remove_empty) and the directory stay after all: that is asked again when the call that has its lock
// is through. When the path cannot be searched, the upper directory itself may know that it was removed;
// otherwise it is what it was, and is asked again the next time.
static int look_again(const KernelOverlayFs *fs, OverlayNode *node, KernelFsNode *found, int *there) {
    KernelDirLocks *locks = locks_of(fs);
    int waits = !kernel_dir_locks_held(locks);
    uint64_t losses = kernel_dir_losses(locks, node->keeper);
    int answer = look_for(fs, node, found, there);
    if (!answer && waits) {
        KernelDirHold hold;
        kernel_dir_lock(locks, &node->keeper, 1, &hold);
        losses = kernel_dir_losses(locks, node->keeper);
        answer = look_for(fs, node, found, there);
        kernel_dir_unlock(&hold);
        if (!answer) atomic_store_explicit(&node->placed, losses | GONE, memory_order_release);
    }
    if (answer > 0) atomic_store_explicit(&node->placed, losses, memory_order_release);
    if (answer < 0 && !marker_answer(answer)) {
        const KernelFsNode *own = upper_of(node);
        KernelStat status;
        return own && !stat_in(fs, 0, *own, "", &status) && !status.nlink ? 0 : !is_gone(node);
    }
    return answer;
}

// Whether the directory `node` is where it was, for an answer that a layer below gave about it: an
// rmdir takes the whiteouts out of a directory's upper layer before the directory, and what they hid is
// no name of a removed one. 1, 0 when it was removed, or a negative errno. Costs nothing while the
// directory it is in loses none.
static int in_place(const KernelOverlayFs *fs, OverlayNode *node) {
    if (node == fs->root_node) return 1;
    uint64_t placed = atomic_load_explicit(&node->placed, memory_order_acquire);
    if (kernel_dir_lost_none(locks_of(fs), node->keeper, placed & ~GONE)) return !(placed & GONE);
    KernelFsNode found;
    int there, answer = look_again(fs, node, &found, &there);
    if (there) layer_release(fs, 0, found);
    return answer;
}

// Looks for the upper directory a node without one may have got since (a copy-up of another
// process). A new directory where this one was is not it: this one was removed.
static int find_upper(KernelOverlayFs *fs, OverlayNode *node) {
    KernelFsNode found;
    int there, answer = look_again(fs, node, &found, &there);
    if (there) return install_upper(fs, node, found);
    return answer < 0 ? answer : 0; // a layer that could not say is asked again next time
}

// Checks a node again once a directory changed what it is (see above). While another thread, of any
// process, copies a directory up or moves one and has not reported it, a node is checked whatever the
// generation says: a third thread may have seen the change and gone by it already.
static int refresh(KernelOverlayFs *fs, OverlayNode *node) {
    const KernelFsNode *above = upper_of(node);
    uint64_t now;
    int unsettled = kernel_dcache_unsettled(&now);
    if (!unsettled && atomic_load_explicit(&node->generation, memory_order_acquire) == now) {
        // One of the layers below alone may have been removed, which nobody reports: its parent's
        // losses tell.
        if (above || node == fs->root_node) return 0;
        uint64_t placed = atomic_load_explicit(&node->placed, memory_order_acquire) & ~GONE;
        if (kernel_dir_lost_none(locks_of(fs), node->keeper, placed)) return 0;
    }
    if (above) {
        // One without layers below may have moved: the upper layer knows where it is.
        int fixed = (atomic_load_explicit(&node->merge, memory_order_acquire) & ~(MERGE_BELOW | bit(0))) != 0;
        char where[KERNEL_PATH_MAX];
        const KernelFsLayer *at = upper(fs);
        if (!fixed && at->ops->describe && !at->ops->describe(at->fs, *above, where, sizeof(where)))
            set_path(node, where[0] == '/' ? where + 1 : where);
        if (is_gone(node)) {
            KernelFsNode found;
            int there, answer = look_again(fs, node, &found, &there);
            if (there) layer_release(fs, 0, found);
            if (answer < 0) return answer;
        }
    } else {
        int error = find_upper(fs, node);
        if (error) return error;
    }
    atomic_store_explicit(&node->generation, now, memory_order_release);
    return 0;
}

// The root merges every layer's, down to the first opaque one: found out once.
static int root_ready(KernelOverlayFs *fs) {
    OverlayNode *root = fs->root_node;
    if (atomic_load_explicit(&root->merge, memory_order_acquire)) return 0;
    unsigned merge = 0, bottom = 0;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        merge |= bit(layer);
        bottom = layer;
        if (layer + 1 < fs->count && has_marker(fs, layer, root->layers[layer], OPAQUE_NAME) > 0) break;
    }
    KernelStat status;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        int error = stat_in(fs, layer, root->layers[layer], "", &status);
        if (error) return error;
        if (layer == bottom) break;
    }
    // Threads that find it at once find the same, and each publishes it whole: merge last.
    atomic_store_explicit(&root->bottom, bottom, memory_order_relaxed);
    atomic_store(&root->bottom_dev, status.dev);
    atomic_store(&root->bottom_ino, status.ino);
    atomic_store_explicit(&root->merge, merge | (merge != 1 ? MERGE_BELOW : 0), memory_order_release);
    return 0;
}

// What a directory node is now, copied out of it.
typedef struct {
    OverlayNode *node;
    unsigned merge;
    int below;
    unsigned bottom;
    uint64_t bottom_dev, bottom_ino;
    KernelFsNode layers[KERNEL_OVERLAY_LAYERS_MAX];
    const char *path; // valid while the node is held
    int removed;      // it is known to be gone: it has no names
} View;

static int view_load(KernelOverlayFs *fs, OverlayNode *node, View *out) {
    assert(node); // a held one, or the root's, which is there from init to destroy
    int error = node == fs->root_node ? root_ready(fs) : refresh(fs, node);
    if (error) return error;
    uint32_t merge = atomic_load_explicit(&node->merge, memory_order_acquire);
    const KernelFsNode *above = upper_of(node);
    if (above) merge |= merge & bit(0) ? 0 : bit(0) | MERGE_BELOW;
    out->node = node;
    out->merge = merge & ~(uint32_t)MERGE_BELOW;
    out->below = (merge & MERGE_BELOW) != 0;
    out->bottom = atomic_load_explicit(&node->bottom, memory_order_relaxed);
    out->bottom_dev = atomic_load(&node->bottom_dev);
    out->bottom_ino = atomic_load(&node->bottom_ino);
    for (unsigned layer = 0; layer < KERNEL_OVERLAY_LAYERS_MAX; ++layer)
        out->layers[layer] = out->merge & bit(layer) ? node->layers[layer] : (KernelFsNode){0};
    if (above) out->layers[0] = *above;
    out->path = atomic_load_explicit(&node->path, memory_order_acquire)->text;
    out->removed = is_gone(node);
    return 0;
}

// Who a directory is, as the directory entry cache knows it.
static KernelNodeId view_id(const KernelOverlayFs *fs, const View *view) {
    return merged_id(fs, view->bottom, view->bottom_dev, view->bottom_ino);
}

// Whether two views are of one directory. A layer may lie on several devices, whose roots share one number.
static int same_directory(const View *left, const View *right) {
    return left->bottom == right->bottom && left->bottom_dev == right->bottom_dev &&
           left->bottom_ino == right->bottom_ino;
}

// ---- Lookup -------------------------------------------------------------------------------------

// What a name is. A directory merges the layers in `merge`, whose bottom one is `bottom` with
// inode number `bottom_ino`.
typedef struct {
    int layer;         // the topmost layer that has it; -1 when it is missing
    KernelStat status; // its status there
    unsigned merge;
    unsigned bottom;
    uint64_t bottom_dev, bottom_ino;
    int below;         // a layer under `layer` would show the name without it: removing it needs a whiteout
    int covered;       // a whiteout beside the upper layer's own entry hides those layers already
    // A directory's node in each layer of `merge`, when they were asked for (`nodes`); the
    // ones in `owned` are released with it.
    unsigned nodes, owned;
    KernelFsNode child[KERNEL_OVERLAY_LAYERS_MAX];
    OverlayNode *self; // the name is the directory that the call started from (held)
    KernelNodeId in;   // the directory it was asked for in
    uint64_t version;  // that one's version then (kernel_dir_version)
    uint64_t losses;   // and its losses (kernel_dir_losses)
    int over;          // whether that one had an upper layer, as far as was known
} Found;

static void found_release(KernelOverlayFs *fs, Found *found) {
    for (unsigned layer = 0; layer < fs->count; ++layer)
        if (found->owned & bit(layer)) layer_release(fs, layer, found->child[layer]);
    found->owned = found->nodes = 0;
    node_put(fs, found->self);
    found->self = NULL;
}

// A stat of what `found` names, as the overlay shows it.
static void fill_stat(const KernelOverlayFs *fs, const Found *found, KernelStat *out) {
    *out = found->status;
    if (!is_directory(out)) return;
    out->dev = out->dev_minor = fs->device;
    out->dev_major = 0;
    out->ino = merged_ino(found->bottom, found->bottom_ino);
    out->file_flags |= KERNEL_FILE_BACKING_ID;
    out->backing_dev = found->bottom_dev;
    out->backing_ino = found->bottom_ino;
}

static KernelNodeId found_id(const KernelOverlayFs *fs, const Found *found) {
    KernelStat status;
    fill_stat(fs, found, &status);
    return kernel_node_id(&status);
}

// The layers below `layer` that `merge` holds.
static int lower_in(unsigned merge, unsigned layer) { return (merge >> (layer + 1)) != 0; }

enum {
    WANT_NODES = 1, // a directory's nodes in its layers (Found.child)
    WANT_BELOW = 2, // Found.below, for a call that removes the name
    IDENTITY = 8,   // revalidation compares identity, type and change time only
    LEAF = 16,      // no child needed on the bottom layer of a metadata walk
    FAST_DIR = 32,  // intermediate dir in probe_tree: only directory vs non-dir/link/whiteout needed
    ENTRY = 4,      // resolve: the call works on the name in its directory, even for ""
};

// Looks `name` up in directory `dir`: each layer it merges is asked by its node, top down, until
// one has a file that is not a directory, a whiteout, or an opaque directory. A layer's whiteout
// hides the name in the layers below, whether or not the layer has the name itself; it is asked
// for one only once a layer below turns out to have the name. The questions are not one moment: a
// layer that lacked the name and then has a whiteout may have got the name and the whiteout in
// between, so the name is only missing when that layer, asked again, still lacks it.
static int ask_layers(KernelOverlayFs *fs, const View *dir, const char *name, unsigned flags, Found *out) {
again:
    *out = (Found){.layer = -1};
    if (reserved(name)) return 0;
    unsigned unasked = 0; // layers above this one that were not asked for a whiteout yet
    int merging = 0;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        if (!(dir->merge & bit(layer))) continue;
        int more = lower_in(dir->merge, layer);
        KernelStat status;
        KernelFsNode child = {0};
        const KernelFsLayer *at = layer_of(fs, layer);
        int need_node = (flags & WANT_NODES) && (!(flags & LEAF) || (more && !at->ops->stat));
        int error = (flags & IDENTITY) && at->ops->lookup_identity
                        ? at->ops->lookup_identity(at->fs, dir->layers[layer], name, &status, NULL)
                        : ((flags & FAST_DIR) && need_node && at->ops->lookup_dir
                               ? at->ops->lookup_dir(at->fs, dir->layers[layer], name, &status, &child)
                               : ask(fs, layer, dir->layers[layer], name, &status, need_node ? &child : NULL));
        if (error) {
            if (layer > 0 && need_node && (error == -LINUX_EPERM || error == -LINUX_EACCES) &&
                out->layer == 0 && merging)
                continue;
            if (error != -LINUX_ENOENT && error != -LINUX_ENOTDIR) {
                found_release(fs, out);
                return error;
            }
            if (more) unasked |= bit(layer);
            continue;
        }
        int has_child = need_node && is_directory(&status);
        // The device form of a whiteout has the name's place: it hides the name in its layer too.
        int hidden = whiteout_device(&status);
        for (unsigned above = 0; !hidden && above < layer; ++above) {
            if (!(unasked & bit(above))) continue;
            hidden = has_whiteout(fs, above, dir->layers[above], name);
            if (!hidden) continue;
            if (hidden < 0) {
                if (has_child) layer_release(fs, layer, child);
                found_release(fs, out);
                return hidden;
            }
            KernelStat now;
            if (out->layer < 0 && !ask(fs, above, dir->layers[above], name, &now, NULL)) {
                if (has_child) layer_release(fs, layer, child);
                goto again; // nothing was found yet: there is nothing to release
            }
        }
        unasked = more ? bit(layer) : 0;
        if (hidden) {
            out->covered = !out->layer;
            if (has_child) layer_release(fs, layer, child);
            break;
        }
        if (out->layer < 0) {
            out->layer = (int)layer;
            out->status = status;
            merging = is_directory(&status);
        } else {
            out->below = 1;
            if (!merging || !is_directory(&status)) {
                if (has_child) layer_release(fs, layer, child);
                break;
            }
        }
        if (merging) {
            out->merge |= bit(layer);
            out->bottom = layer;
            out->bottom_dev = status.dev;
            out->bottom_ino = status.ino;
            if (has_child) {
                out->child[layer] = child;
                out->nodes |= bit(layer);
                out->owned |= bit(layer);
            }
            int opaque = more ? is_opaque(fs, layer, dir->layers[layer], name, has_child ? &child : NULL) : 0;
            if (opaque < 0) {
                found_release(fs, out);
                return opaque;
            }
            if (opaque) merging = 0;
        } else if (has_child) {
            layer_release(fs, layer, child);
        }
        // Whether a layer below has the name matters only to a call that removes it.
        if (!merging && (out->below || !(flags & WANT_BELOW))) break;
    }
    return 0;
}

// Once the upper has dropped out, a lower layer may reach the parent
// directly. Keep the leaf for step(), including whiteouts and file type.
// Whether an answer about directory `dir` that a layer below gave stands (in_place). Of a directory
// known without an upper layer it does: that is what it was when the view was made.
static int stands(const KernelOverlayFs *fs, const View *dir) {
    return (dir->merge & bit(0)) && (dir->merge & ~bit(0)) ? in_place(fs, dir->node) : 1;
}

// Looks `name` up in directory `dir`, as it was at one moment: an answer that took several questions
// is asked for again, under the directory's lock, when a call was changing the directory meanwhile. A
// removed directory has no names.
static int step(KernelOverlayFs *fs, const View *dir, const char *name, unsigned flags, Found *out) {
    KernelDirLocks *locks = locks_of(fs);
    KernelNodeId id = view_id(fs, dir);
    uint64_t version = kernel_dir_version(locks, id), losses = kernel_dir_losses(locks, id);
    *out = (Found){.layer = -1};
    int error = dir->removed ? 0 : ask_layers(fs, dir, name, flags, out);
    // The upper layer alone says what a file of its own is, and what a directory without layers below has.
    int one = dir->merge == bit(0) || !(dir->merge & bit(0)) || (!error && !out->layer && !is_directory(&out->status));
    if (!one && !kernel_dir_unchanged(locks, id, version) && !kernel_dir_locks_held(locks)) {
        if (!error) found_release(fs, out);
        KernelDirHold hold;
        kernel_dir_lock(locks, &id, 1, &hold);
        version = kernel_dir_version(locks, id);
        losses = kernel_dir_losses(locks, id);
        error = ask_layers(fs, dir, name, flags, out);
        kernel_dir_unlock(&hold);
    }
    if (!error && (out->layer > 0 || (out->merge & ~bit(0)))) {
        int answer = stands(fs, dir);
        if (answer <= 0) {
            found_release(fs, out);
            *out = (Found){.layer = -1};
            error = answer;
        }
    }
    out->in = id;
    out->version = version;
    out->losses = losses;
    out->over = dir->merge & bit(0);
    return error;
}

// Asks again what `name` of `dir`, whose lock the caller holds, is, unless it cannot have changed since
// `found`: a directory that got its upper layer only since may have changed before the version was
// read. CHANGED, with `found` the new answer, when it is not the same file any more; ENOENT when the
// directory was removed.
static int recheck(KernelOverlayFs *fs, const View *dir, const char *name, unsigned flags, Found *found) {
    int answer = stands(fs, dir);
    if (answer <= 0) return answer ? answer : -LINUX_ENOENT;
    if (found->over == (int)(dir->merge & bit(0)) && kernel_dir_unchanged(locks_of(fs), view_id(fs, dir), found->version))
        return 0;
    Found before = *found;
    found_release(fs, found);
    int error = step(fs, dir, name, flags, found);
    if (error) return error;
    if (found->layer != before.layer) return CHANGED;
    if (found->layer < 0) return 0;
    int same = found->status.dev == before.status.dev && found->status.ino == before.status.ino &&
               found->merge == before.merge && !((found->status.mode ^ before.status.mode) & MODE_TYPE);
    return same ? 0 : CHANGED;
}

static const char *descend_lower(KernelFsLayer lower, KernelFsNode *node, const char *path) {
    const char *last = strrchr(path, '/');
    if (!last || !last[1] || last - path >= KERNEL_PATH_MAX) return path;
    for (const char *part = path; part <= last;) {
        size_t len = strcspn(part, "/");
        if (!len || len > KERNEL_NAME_MAX || reserved(part) || (len == 1 && part[0] == '.') ||
            (len == 2 && part[0] == '.' && part[1] == '.')) return path;
        part += len + 1;
    }
    char parent[KERNEL_PATH_MAX];
    memcpy(parent, path, (size_t)(last - path));
    parent[last - path] = 0;
    KernelFsNode child;
    if (lower.ops->descend(lower.fs, *node, parent, &child)) return path;
    lower.ops->node_release(lower.fs, *node);
    *node = child;
    return last + 1;
}

// Return a guest path, never follow a link on the host. Even a relative
// target has to restart at the guest root to see mounts and other layers.
static int tree_link(KernelFsLayer layer, KernelFsNode node, const char *name, const char *start,
                     const char *component, const char *rest, char *out, int raw) {
    if (!layer.ops->readlink) return KERNEL_FS_WALK;
    int64_t len = layer.ops->readlink(layer.fs, node, name, out, KERNEL_PATH_MAX);
    if (len <= 0 || len >= KERNEL_PATH_MAX) return KERNEL_FS_WALK;
    if (raw) {
        out[len] = 0;
        return KERNEL_FS_RAW_LINK;
    }
    size_t prefix = out[0] == '/' ? 0 : 1 + (size_t)(component - start);
    size_t suffix = strlen(rest);
    if (prefix + (size_t)len + suffix >= KERNEL_PATH_MAX) return KERNEL_FS_WALK;
    if (prefix) {
        // Only leading "../" can cancel a component already checked by
        // step(). The prefix contains no links or mount crossings. Keep
        // every component after the first new name for the guest walk.
        size_t skip = 0;
        while (prefix > 1 && (size_t)len - skip >= 3 && !memcmp(out + skip, "../", 3)) {
            --prefix;
            while (prefix > 1 && start[prefix - 2] != '/') --prefix;
            skip += 3;
        }
        len -= (int64_t)skip;
        memmove(out + prefix, out + skip, (size_t)len);
        out[0] = '/';
        memcpy(out + 1, start, prefix - 1);
    }
    memcpy(out + prefix + len, rest, suffix + 1);
    return KERNEL_FS_LINK;
}

// Keep only the current directory's layer handles. step() applies the
// same whiteout, opacity and bottom-inode rules as the regular walker.
// Validate every component here as well: this path can come over IPC.
static int probe_tree(KernelFsLayer above, KernelFsLayer below, uint32_t device,
                      const char *path, unsigned flags, KernelStat *out, KernelFsNode *open_dir,
                      unsigned *out_layer, char *redirect, size_t *volume) {
    // The layers are assigned, not initialized: the analyzer reads a structure argument copied into
    // an initializer as zero (a null ops).
    KernelOverlayFs fs = {.count = 2, .device = device};
    fs.layers[0] = above;
    fs.layers[1] = below;
    View parent = {.merge = bit(0) | bit(1), .layers = {above.root, below.root}};
    if (has_marker(&fs, 0, above.root, OPAQUE_NAME) > 0) parent.merge = bit(0);
    Found held = {0};
    const char *start = path;
    int search_all = (flags & KERNEL_TREE_SEARCH_ALL) != 0;
    // A single-layer shortcut would skip the device of an intermediate directory.
    int can_descend_lower = !volume && search_all && below.ops->descend && below.ops->node_release;
    int can_descend_upper = !volume && search_all && above.ops->descend && above.ops->node_release;
    uint64_t previous = 0;
    int result = KERNEL_FS_WALK;
    while (*path) {
        size_t len = strcspn(path, "/");
        if (!len || len > KERNEL_NAME_MAX || (len == 1 && path[0] == '.') ||
            (len == 2 && path[0] == '.' && path[1] == '.')) break;
        char name[KERNEL_NAME_MAX + 1];
        memcpy(name, path, len);
        name[len] = 0;
        Found next;
        unsigned leaf_flag = (!path[len] && (!open_dir || (flags & KERNEL_TREE_OPEN_FILE))) ? LEAF : 0;
        unsigned dir_flag = (path[len] && search_all && !volume) ? FAST_DIR : 0;
        if (ask_layers(&fs, &parent, name, WANT_NODES | leaf_flag | dir_flag, &next)) break;
        if (next.layer >= 0 && is_type(&next.status, MODE_LINK)) {
            if (!path[len] && (flags & KERNEL_TREE_NOFOLLOW)) {
                if (!open_dir) {
                    fill_stat(&fs, &next, out);
                    result = 0;
                }
            } else if (redirect) {
                int raw = !path[len] && !open_dir && (flags & KERNEL_TREE_READLINK);
                result = tree_link(fs.layers[next.layer], parent.layers[next.layer], name, start, path,
                                   path + len, redirect, raw);
            }
            found_release(&fs, &next);
            break;
        }
        if (open_dir && !path[len] && is_type(&next.status, MODE_REGULAR) &&
            (next.layer == 1 || (out_layer && next.layer == 0)) &&
            (held.owned & bit((unsigned)next.layer))) {
            // step checked the upper entry, whiteouts and opacity. Hand off
            // the parent before dropping the rest of this level's handles.
            unsigned layer = (unsigned)next.layer;
            *open_dir = held.child[layer];
            held.owned &= ~bit(layer);
            if (out_layer) *out_layer = layer;
            *out = next.status;
            found_release(&fs, &next);
            result = 0;
            break;
        }
        found_release(&fs, &held);
        held = next;
        if (held.layer < 0) {
            // All visible layers answered, including any whiteout. Only
            // report this lookup's result, never cache a negative entry.
            result = -LINUX_ENOENT;
            break;
        }
        if (volume) {
            if (!is_directory(&held.status) || !held.bottom_dev) break;
            if (held.bottom_dev != previous) *volume = (size_t)(path - start) + len;
            previous = held.bottom_dev;
        }
        if (!path[len]) {
            if (open_dir) {
                unsigned layer = held.merge == bit(1) ? 1u : (out_layer && held.merge == bit(0) ? 0u : 2u);
                if (layer > 1u || !(held.owned & bit(layer))) break;
                *open_dir = held.child[layer];
                held.owned &= ~bit(layer);
                if (out_layer) *out_layer = layer;
                *out = held.status;
                result = 0;
            } else if (is_directory(&held.status) || is_type(&held.status, MODE_REGULAR)) {
                fill_stat(&fs, &held, out);
                result = 0;
            }
            break;
        }
        // Otherwise the worker needs to check search permission per directory.
        if (!is_directory(&held.status) || (!search_all && (held.status.mode & 0111) != 0111)) break;
        path += len + 1;
        if (can_descend_lower && held.merge == bit(1) && (held.owned & bit(1))) {
            can_descend_lower = 0;
            path = descend_lower(below, &held.child[1], path);
        } else if (can_descend_upper && held.merge == bit(0) && (held.owned & bit(0))) {
            can_descend_upper = 0;
            path = descend_lower(above, &held.child[0], path);
        }
        parent.merge = held.merge;
        memcpy(parent.layers, held.child, sizeof(parent.layers));
    }
    found_release(&fs, &held);
    return result;
}

int kernel_overlayfs_stat_tree(KernelFsLayer above, KernelFsLayer below, uint32_t device,
                               const char *path, unsigned flags, KernelStat *out, KernelFsNode *lower_dir,
                               char *redirect) {
    return probe_tree(above, below, device, path, flags, out, lower_dir, NULL, redirect, NULL);
}

int kernel_overlayfs_open_tree_probe(KernelFsLayer above, KernelFsLayer below, uint32_t device,
                                     const char *path, unsigned flags, KernelStat *out,
                                     KernelFsNode *open_dir, unsigned *out_layer, char *redirect) {
    return probe_tree(above, below, device, path, flags, out, open_dir, out_layer, redirect, NULL);
}

int kernel_overlayfs_volume_tree(KernelFsLayer above, KernelFsLayer below, const char *path,
                                 unsigned flags, uint64_t *device, size_t *prefix) {
    KernelStat st;
    size_t length = 0;
    int result = probe_tree(above, below, 0, path, flags & KERNEL_TREE_SEARCH_ALL, &st, NULL, NULL, NULL, &length);
    if (!result) {
        *device = st.backing_dev;
        *prefix = length;
    }
    return result;
}

// The directory `dir` itself, as a Found (its nodes borrowed from the view).
static int found_self(KernelOverlayFs *fs, const View *dir, Found *out) {
    *out = (Found){.layer = (int)top_of(dir->merge), .merge = dir->merge, .bottom = dir->bottom,
                   .bottom_dev = dir->bottom_dev, .bottom_ino = dir->bottom_ino,
                   .below = dir->below, .nodes = dir->merge};
    memcpy(out->child, dir->layers, sizeof(out->child));
    int error = stat_in(fs, (unsigned)out->layer, dir->layers[out->layer], "", &out->status);
    // An upper layer that keeps nothing of a removed directory: what the layer below has of it says
    // what it was.
    int gone = dir->removed || (error == -LINUX_ENOENT && !out->layer && lower_in(dir->merge, 0));
    if (gone && error) error = stat_in(fs, dir->bottom, dir->layers[dir->bottom], "", &out->status);
    if (error) return error;
    if (gone) out->status.nlink = 0;
    out->self = node_hold(fs, dir->node);
    return 0;
}

// A node of the directory `found` names (with its nodes: WANT_NODES), at overlay path `path`.
static OverlayNode *node_from_found(KernelOverlayFs *fs, Found *found, const char *path, uint64_t generation) {
    if (found->self) return node_hold(fs, found->self);
    OverlayNode *node = calloc(1, sizeof(*node));
    if (!node || !(node->path = path_new(path, NULL))) {
        free(node);
        return NULL;
    }
    atomic_init(&node->refs, 1);
    atomic_init(&node->merge, found->merge | (found->below ? MERGE_BELOW : 0));
    atomic_init(&node->bottom_dev, found->bottom_dev);
    atomic_init(&node->bottom_ino, found->bottom_ino);
    atomic_init(&node->generation, generation);
    atomic_init(&node->bottom, found->bottom);
    node->keeper = found->in.dev ? found->in
                                 : merged_id(fs, found->bottom, found->bottom_dev, found->bottom_ino);
    atomic_init(&node->placed, found->in.dev ? found->losses : 0);
    node->owned = found->owned & found->merge;
    memcpy(node->layers, found->child, sizeof(node->layers));
    found->owned &= ~node->owned;
    return node;
}

// Where a call's name is: its directory, and the name in it ("" for the directory itself).
typedef struct {
    View dir;          // holds a reference to dir.node
    const char *name;
    uint64_t generation; // the cache's, before the layers were asked
    char name_buffer[KERNEL_NAME_MAX + 1];
    char full[KERNEL_PATH_MAX]; // the name's path in the overlay
} Where;

static void where_release(KernelOverlayFs *fs, Where *at) {
    node_put(fs, at->dir.node);
    at->dir.node = NULL;
}

// Where `path` below directory `handle` is, and what it names. Every component before the last
// must be a directory; the last may be missing (found->layer -1). Reserved names are missing. On an
// error neither needs releasing.
static int resolve(KernelOverlayFs *fs, KernelFsNode handle, const char *path, unsigned flags, Where *at,
                   Found *found) {
    *found = (Found){.layer = -1};
    at->generation = kernel_dcache_generation();
    at->dir.node = NULL;
    OverlayNode *dir = node_hold(fs, node_at(fs, handle));
    int error = view_load(fs, dir, &at->dir);
    if (error) {
        node_put(fs, dir);
        return error;
    }
    if (!*path && (!(flags & ENTRY) || dir == fs->root_node)) {
        at->name = "";
        strcpy(at->full, at->dir.path);
        error = found_self(fs, &at->dir, found);
        if (error) where_release(fs, at);
        return error;
    }
    if (!*path) {
        // The directory as a name in its parent: from the root, by its path.
        strcpy(at->full, at->dir.path);
        path = at->full;
        where_release(fs, at);
        if ((error = view_load(fs, fs->root_node, &at->dir))) return error;
    }
    for (;;) {
        size_t length = strcspn(path, "/");
        if (length > KERNEL_NAME_MAX) error = -LINUX_ENAMETOOLONG;
        if (error) break;
        memcpy(at->name_buffer, path, length);
        at->name_buffer[length] = 0;
        if (!path[length]) break;
        path += length + 1;
        Found between;
        char sub[KERNEL_PATH_MAX];
        error = step(fs, &at->dir, at->name_buffer, WANT_NODES, &between);
        if (!error && between.layer < 0) error = -LINUX_ENOENT;
        else if (!error && !is_directory(&between.status)) error = -LINUX_ENOTDIR;
        if (!error) error = join(sub, at->dir.path, at->name_buffer);
        OverlayNode *next = error ? NULL : node_from_found(fs, &between, sub, at->generation);
        if (!error && !next) error = -LINUX_ENOMEM;
        found_release(fs, &between);
        if (error) break;
        where_release(fs, at);
        if ((error = view_load(fs, next, &at->dir))) {
            node_put(fs, next); // the view holds nothing
            break;
        }
    }
    at->name = at->name_buffer;
    assert(at->dir.path != at->full); // a view's path is its node's (view_load)
    if (!error) error = join(at->full, at->dir.path, at->name);
    if (!error) error = step(fs, &at->dir, at->name, flags & (WANT_NODES | WANT_BELOW | IDENTITY), found);
    if (error) where_release(fs, at);
    return error;
}

// Like resolve, for a path that must name something.
static int resolve_existing(KernelOverlayFs *fs, KernelFsNode handle, const char *path, unsigned flags, Where *at,
                            Found *found) {
    int error = resolve(fs, handle, path, flags, at, found);
    if (!error && found->layer < 0) {
        where_release(fs, at);
        error = -LINUX_ENOENT;
    }
    return error;
}

static void done(KernelOverlayFs *fs, Where *at, Found *found) {
    found_release(fs, found);
    where_release(fs, at);
}

// ---- Listing directories ------------------------------------------------------------------------

typedef struct {
    char *name;
    int64_t cookie; // an open directory's listing: its position (name_cookie)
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
    listing->entries[listing->count++] = (Entry){copy, 0, ino, type, (uint8_t)layer, (uint8_t)whiteout};
    return 0;
}

typedef struct {
    Listing *listing;
    unsigned layer;
} LayerListing;

static int add_layer_name(void *context, const char *name, uint64_t ino, uint8_t type) {
    LayerListing *at = context;
    return listing_add(at->listing, name, ino, type, at->layer, 0);
}

// Every name in directory `dir` of `layer`, raw: reserved names too, and no "." or "..".
static int read_layer(const KernelOverlayFs *fs, unsigned layer, KernelFsNode dir, Listing *out) {
    const KernelFsLayer *at = layer_of(fs, layer);
    LayerListing context = {out, layer};
    return kernel_fs_list(at->ops, at->fs, dir, add_layer_name, &context);
}

static int by_name_then_layer(const void *left, const void *right) {
    const Entry *a = left, *b = right;
    int order = strcmp(a->name, b->name);
    if (!order) order = (int)a->layer - (int)b->layer;
    return order ? order : (int)a->whiteout - (int)b->whiteout;
}

// The merged names of a directory whose layers are `merge`, with its node in each (`layers`): each
// name once, the topmost layer's, without the names whiteouts hide and without reserved names.
static int list_merged(const KernelOverlayFs *fs, const KernelFsNode *layers, unsigned merge, Listing *out) {
    *out = (Listing){0};
    int error = 0;
    for (unsigned layer = 0; !error && layer < fs->count; ++layer) {
        if (!(merge & bit(layer))) continue;
        size_t first = out->count;
        error = read_layer(fs, layer, layers[layer], out);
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
                KernelStat status;
                entry->whiteout = !stat_in(fs, layer, layers[layer], entry->name, &status) && whiteout_device(&status);
            }
        }
    }
    if (error) {
        listing_free(out);
        return error;
    }
    if (out->count) qsort(out->entries, out->count, sizeof(*out->entries), by_name_then_layer); // NULL when empty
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
            top.layer = below->layer;
        }
        for (size_t other = index + 1; other < next; ++other) free(out->entries[other].name);
        if (top.whiteout || !top.name[0]) free(top.name);
        else out->entries[kept++] = top;
        index = next;
    }
    out->count = kept;
    return 0;
}

// list_merged of `dir` as it was at one moment (step). ENOENT when it was removed.
static int list_directory(const KernelOverlayFs *fs, const View *dir, Listing *out) {
    *out = (Listing){0};
    if (dir->removed) return -LINUX_ENOENT;
    KernelDirLocks *locks = locks_of(fs);
    KernelNodeId id = view_id(fs, dir);
    uint64_t version = kernel_dir_version(locks, id);
    int error = list_merged(fs, dir->layers, dir->merge, out);
    if (dir->merge == bit(0) || !(dir->merge & bit(0))) return error;
    if (!kernel_dir_unchanged(locks, id, version) && !kernel_dir_locks_held(locks)) {
        if (!error) listing_free(out);
        KernelDirHold hold;
        kernel_dir_lock(locks, &id, 1, &hold);
        error = list_merged(fs, dir->layers, dir->merge, out);
        kernel_dir_unlock(&hold);
    }
    int answer = error ? 1 : stands(fs, dir);
    if (answer > 0) return error;
    listing_free(out);
    return answer ? answer : -LINUX_ENOENT;
}

// ---- Removing names -----------------------------------------------------------------------------
//
// Every change of a name has one step in the upper layer that decides what the name is, and what
// comes before it changes nothing anyone sees: a name is covered (its whiteout made) while it is
// still there, and a whiteout stays where it is when the name is made again. So a process that ends
// between two steps leaves the old state or the new one, never a removed file back.

// Covers `name` of upper directory `dir`: what the layers below have under it is hidden from now
// on, with or without the name in `dir`. 1 when it was not yet, 0 when it was, or a negative errno.
static int cover(const KernelOverlayFs *fs, KernelFsNode dir, const char *name) {
    char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
    whiteout_name(marker, name);
    return put_marker(fs, dir, marker);
}

// Locks the entry's directory, and with it the directory `also` when there is one, for a call that
// changes the name.
static void lock_entry(const KernelOverlayFs *fs, const View *dir, const KernelNodeId *also, KernelDirHold *hold) {
    KernelNodeId dirs[] = {view_id(fs, dir), also ? *also : (KernelNodeId){0, 0}};
    kernel_dir_lock(locks_of(fs), dirs, also ? 2 : 1, hold);
}

// Whether the name of the entry needs a whiteout once it leaves the upper layer, or already has one:
// another call that failed to remove the entry may take that one away again (put_back).
static int lies_over(const Found *found) { return found->layer > 0 || found->below || found->covered; }

// An upper directory on its way out: whether its name was covered for that, whether it must stay so
// (it is not what it was, or not there), which directory it is in the upper layer, and what
// make_empty took from it.
typedef struct {
    int covered, stays;
    KernelStat was;
    Listing cleared;
} Emptied;

// While its name is covered, a directory that is still there is one of the upper layer's alone, by
// another identity: what is made in it by its path then is reported under that one, and nodes from
// before know it by the merged one. Announced under both, from before it is covered until
// put_back's report or the end of the directory. `at` is its status in the upper layer.
typedef struct {
    KernelChange merged, alone;
} Emptying;

static KernelNodeId alone_id(const KernelOverlayFs *fs, const KernelStat *at) {
    return merged_id(fs, 0, at->dev, at->ino);
}

static void emptying_end(Emptying *emptying) {
    kernel_change_end(&emptying->merged);
    kernel_change_end(&emptying->alone);
}

// Puts back what make_empty took from upper directory `child`, the entry `found` of `at`, which
// stays after all. The name is uncovered last, when the whiteouts inside hide again what the layers
// below have, and only while it is still this directory's: one that another call removed or moved
// away meanwhile needs the whiteout. (Between the look and the unlink it may still go: what a
// change announced to the whole instance is for, refactor/63-overlay-objects.md, section 5.)
static void put_back(const KernelOverlayFs *fs, const Where *at, const Found *found, KernelFsNode child,
                     Emptied *taken) {
    KernelFsNode dir = at->dir.layers[0];
    int error = 0;
    for (size_t index = 0; index < taken->cleared.count; ++index) {
        const Entry *entry = &taken->cleared.entries[index];
        int failed = entry->whiteout ? make_whiteout(fs, child, entry->name) : make_marker(fs, child, entry->name);
        if (failed) error = failed;
    }
    KernelStat now;
    if (!error && taken->covered && !taken->stays && !ask(fs, 0, dir, at->name, &now, NULL) && now.dev == taken->was.dev &&
        now.ino == taken->was.ino) {
        char marker[KERNEL_NAME_MAX + sizeof(WHITEOUT_PREFIX)];
        whiteout_name(marker, at->name);
        (void)unlink_upper(fs, dir, marker, 0);
    }
    listing_free(&taken->cleared);
    if (!taken->covered) return;
    // While its name was covered the directory was one of the upper layer's alone, with another
    // identity. What was learned of either is asked again.
    kernel_files_entry_changed(view_id(fs, &at->dir), at->name);
    kernel_files_node_changed(found_id(fs, found));
    kernel_files_node_changed(alone_id(fs, &taken->was));
}

// Makes upper directory `child`, the entry `found` of `at`, which the overlay shows empty, empty in
// the upper layer too, so that it can be removed or replaced. Its name is covered before
// (`covered`: by this call), so that nothing the whiteouts in it hid shows meanwhile. The upper
// layer decides at the removal whether it is still empty; put_back follows when it was not.
static int make_empty(const KernelOverlayFs *fs, const Where *at, const Found *found, KernelFsNode child, int covered,
                      Emptied *out) {
    *out = (Emptied){.covered = covered};
    Listing raw = {0};
    int error = ask(fs, 0, at->dir.layers[0], at->name, &out->was, NULL);
    if (error == -LINUX_ENOENT) { // another call took it: the name is free, and stays covered
        out->stays = 1;
        return 0;
    }
    if (!error) error = read_layer(fs, 0, child, &raw);
    // The opaque marker last: it hides what is below where the name could not be covered, and for a
    // version of vmia that does not know a whiteout beside a directory.
    for (int last = 0; !error && last < 2; ++last) {
        for (size_t index = 0; !error && index < raw.count; ++index) {
            Entry *entry = &raw.entries[index];
            KernelStat status;
            int device = !reserved(entry->name) && entry->type == KERNEL_DT_CHR &&
                         !stat_in(fs, 0, child, entry->name, &status) && whiteout_device(&status);
            if ((!device && !reserved(entry->name)) || last != !strcmp(entry->name, OPAQUE_NAME)) continue;
            error = unlink_upper(fs, child, entry->name, 0);
            if (error == -LINUX_ENOENT) error = 0;
            // A copy in progress is not put back: its maker finds it gone.
            if (error || !strncmp(entry->name, COPY_PREFIX, sizeof(COPY_PREFIX) - 1)) continue;
            error = listing_add(&out->cleared, entry->name, 0, entry->type, 0, device);
            if (error) out->stays = 1; // it cannot be put back
        }
    }
    listing_free(&raw);
    if (error) put_back(fs, at, found, child, out);
    return error;
}

// Whether the overlay shows directory `found` (with its nodes) empty: ENOTEMPTY when it is not. An
// answer from before the caller locked the directory (*version) stands when nothing changed in it.
static int check_empty(const KernelOverlayFs *fs, const Found *found, uint64_t *version) {
    KernelDirLocks *locks = locks_of(fs);
    KernelNodeId id = found_id(fs, found);
    if (*version && kernel_dir_unchanged(locks, id, *version)) return 0;
    *version = kernel_dir_version(locks, id);
    Listing listing;
    int error = list_merged(fs, found->child, found->merge, &listing);
    if (error) return error;
    if (listing.count) error = -LINUX_ENOTEMPTY;
    listing_free(&listing);
    return error;
}

// ---- Copy-up ------------------------------------------------------------------------------------

// Copies regular file `name` of directory `from` of `layer` to `to` in upper directory `dir`, the
// first `size` bytes of it.
static int copy_data(const KernelOverlayFs *fs, unsigned layer, KernelFsNode from, const char *name, KernelFsNode dir,
                     const char *to, int64_t size, const KernelNewOwner *owner) {
    KernelOpened source, target;
    int error = open_in(fs, 0, dir, to, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0600, owner, &target);
    if (error) return error;
    if (!size) {
        kernel_opened_release(&target);
        return 0;
    }
    if ((error = open_in(fs, layer, from, name, KOPEN_RDONLY, 0, NULL, &source))) {
        kernel_opened_release(&target);
        return error;
    }
    const GuestFdResource *in = kernel_opened_resource(&source), *out = kernel_opened_resource(&target);
    unsigned char *buffer = malloc(COPY_CHUNK);
    if (!buffer) error = -LINUX_ENOMEM;
    else if (!in->ops || !in->ops->pread || !out->ops || !out->ops->pwrite) error = -LINUX_EIO;
    for (int64_t copied = 0; !error && copied < size;) {
        size_t chunk = size - copied < COPY_CHUNK ? (size_t)(size - copied) : COPY_CHUNK;
        int64_t count = in->ops->pread(in->metadata, buffer, chunk, copied);
        if (count <= 0) {
            error = (int)count; // a file shorter than it was: what it has is copied
            break;
        }
        for (int64_t written = 0; !error && written < count;) {
            int64_t result =
                out->ops->pwrite(out->metadata, buffer + written, (size_t)(count - written), copied + written);
            if (result <= 0) error = result ? (int)result : -LINUX_EIO;
            else written += result;
        }
        copied += count;
    }
    free(buffer);
    kernel_opened_release(&source);
    kernel_opened_release(&target);
    return error;
}

// Gives `name` of upper directory `dir` the owner, mode and times of `status`. An upper layer that
// cannot record an owner leaves the copy the standard user's (refactor/15-credentials.md), and one
// that cannot keep the set-id and sticky bits (a Windows directory without extended attributes,
// as under wine: EPERM) the copy's permission bits without them: /var/tmp's 01777 must not make
// the first file made in it fail.
static int copy_attributes(const KernelOverlayFs *fs, KernelFsNode dir, const char *name, const KernelStat *status) {
    const KernelFsLayer *at = upper(fs);
    int error = 0;
    if (!is_type(status, MODE_LINK) && at->ops->chmod) {
        error = at->ops->chmod(at->fs, dir, name, status->mode & 07777, 1);
        if (error == -LINUX_EPERM && (status->mode & 07000))
            error = at->ops->chmod(at->fs, dir, name, status->mode & 0777, 1);
    }
    KernelStat copy;
    if (!error && at->ops->chown && !at->ops->stat(at->fs, dir, name, 1, &copy) &&
        (copy.uid != status->uid || copy.gid != status->gid || (copy.mode & 07777) != (status->mode & 07777)))
        (void)at->ops->chown(at->fs, dir, name, status->uid, status->gid, status->mode & 07777, 1);
    KernelTimespec times[2] = {status->atime, status->mtime};
    if (!error && at->ops->utimens) error = at->ops->utimens(at->fs, dir, name, times, 1);
    return error == -LINUX_EOPNOTSUPP ? 0 : error;
}

// The capabilities (security.capability) of lower file `name` in `from`, layer `layer`, onto its copy
// `copy` in upper directory `dir`, as Linux's copy-up copies a file's attributes: a program keeps
// them through a chmod or a chown of a later layer's. Other attributes are not copied yet
// (refactor/90-known-defects.md). An upper layer that keeps no attributes takes the copy without them.
static int copy_file_caps(const KernelOverlayFs *fs, unsigned layer, KernelFsNode from, const char *name,
                          KernelFsNode dir, const char *copy) {
    const KernelFsLayer *source = layer_of(fs, layer), *at = upper(fs);
    unsigned char value[64];
    int64_t got = source->ops->getxattr
                      ? source->ops->getxattr(source->fs, from, name, 1, KERNEL_FCAPS_XATTR, value, sizeof(value))
                      : -LINUX_EOPNOTSUPP;
    if (got < 0) return got == -LINUX_ENODATA || got == -LINUX_EOPNOTSUPP ? 0 : (int)got;
    int error = at->ops->setxattr ? at->ops->setxattr(at->fs, dir, copy, 1, KERNEL_FCAPS_XATTR, value, (size_t)got, 0)
                                  : -LINUX_EOPNOTSUPP;
    return error == -LINUX_EOPNOTSUPP ? 0 : error;
}

// Makes directory `name` of upper directory `dir` as the copy of lower directory `id`, with
// `status`. Other nodes, here and in other processes, may stand for that one: they learn of its upper
// layer by the report (refresh), which is due once it is there, its attributes copied or not.
static int copy_directory(const KernelOverlayFs *fs, KernelFsNode dir, const char *name, const KernelStat *status,
                          KernelNodeId id) {
    const KernelFsLayer *at = upper(fs);
    KernelNewOwner owner = owner_of(status);
    KernelChange change;
    kernel_files_node_changing(id, &change);
    int error = at->ops->mkdir ? at->ops->mkdir(at->fs, dir, name, status->mode & 07777, &owner) : -LINUX_EPERM;
    int there = !error || error == -LINUX_EEXIST; // another process sharing the upper layer was first
    if (!error) error = copy_attributes(fs, dir, name, status);
    else if (there) error = 0;
    if (there) kernel_files_node_changed(id);
    kernel_change_end(&change);
    return error;
}

// Makes the copy of `name` of directory `from` of layer `found->layer` as `to` in upper directory
// `dir`: EEXIST, with nothing made, when `to` is taken. A regular file keeps its data unless
// `truncate`; a link has `target`.
static int make_copy(const KernelOverlayFs *fs, KernelFsNode from, const char *name, const Found *found,
                     const char *target, int truncate, KernelFsNode dir, const char *to) {
    const KernelFsLayer *at = upper(fs);
    const KernelStat *status = &found->status;
    KernelNewOwner owner = owner_of(status);
    switch (status->mode & MODE_TYPE) {
    case MODE_REGULAR:
        return copy_data(fs, (unsigned)found->layer, from, name, dir, to, truncate ? 0 : status->size, &owner);
    case MODE_LINK:
        return at->ops->symlink ? at->ops->symlink(at->fs, target, dir, to, &owner) : -LINUX_EPERM;
    default:
        // FIFOs and sockets; devices cannot be made (mknod is EPERM for them).
        return at->ops->mknod ? at->ops->mknod(at->fs, dir, to, status->mode, 0, &owner) : -LINUX_EPERM;
    }
}

// Gives the finished copy `temporary` of upper directory `dir` its name, which must be free: EEXIST,
// and the copy stays where it is, when it is taken. A file system that cannot rename without
// replacing gives it the name as a link; one that has no links either is asked for the name first.
static int place_copy(const KernelOverlayFs *fs, KernelFsNode dir, const char *temporary, const char *name) {
    const KernelFsLayer *at = upper(fs);
    int error = rename_upper(fs, dir, temporary, dir, name, KERNEL_RENAME_NOREPLACE);
    if (error != -LINUX_EINVAL && error != -LINUX_EOPNOTSUPP && error != -LINUX_ENOSYS) return error;
    error = at->ops->link ? at->ops->link(at->fs, dir, temporary, dir, name, 0) : -LINUX_EPERM;
    if (!error) {
        (void)unlink_upper(fs, dir, temporary, 0);
        return 0;
    }
    if (error == -LINUX_EEXIST) return error;
    KernelStat status;
    if (!ask(fs, 0, dir, name, &status, NULL)) return -LINUX_EEXIST;
    return rename_upper(fs, dir, temporary, dir, name, 0);
}

// `found`, an entry of `dir`, has just been copied up under the directory's lock: the copy is the name's
// now, over the lower layer's.
static void copied(const KernelOverlayFs *fs, const View *dir, Found *found) {
    found->layer = 0;
    found->below = 1;
    found->over = 1;
    found->version = kernel_dir_version(locks_of(fs), view_id(fs, dir));
}

// Copies file `name` of overlay directory `at`, which has an upper layer, into that: what `found` says
// it is, in a lower layer. A regular file keeps its data unless `truncate`. `found` is the copy after;
// CHANGED when the name is something else by the time the copy is made.
static int copy_object(KernelOverlayFs *fs, const View *at, const char *name, Found *found, unsigned flags, int truncate) {
    KernelFsNode dir = at->layers[0], from = at->layers[found->layer];
    char target[KERNEL_PATH_MAX] = "";
    if (is_type(&found->status, MODE_LINK)) {
        const KernelFsLayer *source = layer_of(fs, (unsigned)found->layer);
        int64_t length = source->ops->readlink ? source->ops->readlink(source->fs, from, name, target, sizeof(target) - 1)
                                               : -LINUX_EINVAL;
        if (length < 0) return (int)length;
        target[length] = 0;
    }
    // The copy is made under a hidden name in the same directory, then renamed into place. The
    // name whites out only a reserved name; a process sharing the upper layer may hold one.
    char temporary[64];
    int error;
    for (unsigned tries = 0;; ++tries) {
        snprintf(temporary, sizeof(temporary), "%s%llu", COPY_PREFIX,
                 (unsigned long long)atomic_fetch_add_explicit(&fs->copies, 1, memory_order_relaxed) + 1);
        error = make_copy(fs, from, name, found, target, truncate, dir, temporary);
        if (error != -LINUX_EEXIST) break;
        if (tries == 64) return -LINUX_EEXIST;
    }
    if (!error) error = copy_attributes(fs, dir, temporary, &found->status);
    if (!error && is_type(&found->status, MODE_REGULAR) && !truncate)
        error = copy_file_caps(fs, (unsigned)found->layer, from, name, dir, temporary);
    if (!error) {
        KernelNodeId id = view_id(fs, at);
        KernelChange change;
        KernelDirHold hold;
        lock_entry(fs, at, NULL, &hold);
        error = recheck(fs, at, name, flags, found);
        if (!error) {
            kernel_dir_changing(&hold);
            kernel_files_entry_changing(id, name, &change);
            error = place_copy(fs, dir, temporary, name);
            if (!error) kernel_files_entry_changed(id, name);
            kernel_change_end(&change);
            if (!error) copied(fs, at, found);
            // One of another instance was first (nobody's of this one can be): its copy stands.
            if (error == -LINUX_EEXIST) error = CHANGED;
        }
        kernel_dir_unlock(&hold);
    }
    if (error) unlink_upper(fs, dir, temporary, 0);
    return error;
}

// Makes sure directory `node` has an upper layer: every directory above it, from the root, and
// it are copied up where they are not, and `node` gets its upper directory at once. Every other
// process (and every other node of it here) learns of it through the cache (refresh). A directory
// without an upper layer cannot have moved: its path is still where it is.
static int copy_up_directory_once(KernelOverlayFs *fs, OverlayNode *node) {
    View view;
    int error = view_load(fs, node, &view);
    if (error || (view.merge & bit(0))) return error;
    char path[KERNEL_PATH_MAX], sub[KERNEL_PATH_MAX];
    strcpy(path, view.path);
    uint64_t generation = kernel_dcache_generation();
    OverlayNode *dir = fs->root_node;
    for (const char *cursor = path; !error && *cursor;) {
        size_t length = strcspn(cursor, "/");
        char name[KERNEL_NAME_MAX + 1];
        if (length > KERNEL_NAME_MAX) {
            error = -LINUX_ENAMETOOLONG;
            break;
        }
        memcpy(name, cursor, length);
        name[length] = 0;
        memcpy(sub, path, (size_t)(cursor - path) + length); // the path up to and with `name`
        sub[(cursor - path) + length] = 0;
        cursor += length + (cursor[length] == '/');
        int last = !*cursor;
        View at;
        Found found;
        if ((error = view_load(fs, dir, &at)) || (error = step(fs, &at, name, WANT_NODES, &found))) break;
        if (found.layer < 0) error = -LINUX_ENOENT;
        else if (!is_directory(&found.status)) error = -LINUX_ENOTDIR;
        else if (last && (found.merge & ~bit(0)) != view.merge) error = -LINUX_ENOENT; // not this one any more
        if (!error && !(found.merge & bit(0))) {
            KernelStat status;
            KernelFsNode made;
            KernelDirHold hold;
            lock_entry(fs, &at, NULL, &hold);
            if ((error = recheck(fs, &at, name, WANT_NODES, &found)) == CHANGED) {
                // Another call copied it up, or took it away.
                kernel_dir_unlock(&hold);
                found_release(fs, &found);
                break;
            }
            if (!error) kernel_dir_changing(&hold);
            if (!error) error = copy_directory(fs, at.layers[0], name, &found.status, found_id(fs, &found));
            if (!error) error = ask(fs, 0, at.layers[0], name, &status, &made);
            if (!error && !is_directory(&status)) {
                layer_release(fs, 0, made);
                error = -LINUX_ENOTDIR;
            }
            if (!error) {
                found.child[0] = made;
                found.nodes |= bit(0);
                found.owned |= bit(0);
                found.merge |= bit(0);
                copied(fs, &at, &found);
            }
            kernel_dir_unlock(&hold);
        }
        OverlayNode *next = NULL;
        if (!error && last) {
            error = install_upper(fs, node, found.child[0]);
            found.owned &= ~bit(0);
            if (node->keeper.dev == found.in.dev && node->keeper.ino == found.in.ino) // it was there just now
                atomic_store_explicit(&node->placed, found.losses, memory_order_release);
        } else if (!error && !(next = node_from_found(fs, &found, sub, generation))) {
            error = -LINUX_ENOMEM;
        }
        found_release(fs, &found);
        node_put(fs, dir);
        dir = next ? next : fs->root_node;
    }
    node_put(fs, dir);
    return error;
}

static int copy_up_directory(KernelOverlayFs *fs, OverlayNode *node) {
    int error;
    do error = copy_up_directory_once(fs, node);
    while (error == CHANGED);
    return error;
}

// The entry's directory, which `at` holds, is in the upper layer after, and `at` says so.
static int ready_directory(KernelOverlayFs *fs, Where *at) {
    assert(at->dir.node); // resolve holds the entry's directory
    int error = copy_up_directory(fs, at->dir.node);
    return error ? error : view_load(fs, at->dir.node, &at->dir);
}

// Copies what `found` names, entry `at->name` of `at->dir` asked for with `flags`, up, with every
// directory above it. A regular file keeps its data unless `truncate`. The entry's directory is in
// the upper layer after (at->dir.layers[0]), and so is the entry (found->layer 0), but on CHANGED.
static int copy_up(KernelOverlayFs *fs, Where *at, Found *found, unsigned flags, int truncate) {
    if (!found->layer) return 0;
    if (found->self) {
        int error = copy_up_directory(fs, found->self);
        if (!error) found->layer = 0, found->below = 1;
        return error;
    }
    int error = ready_directory(fs, at);
    if (error) return error;
    if (!is_directory(&found->status)) return copy_object(fs, &at->dir, at->name, found, flags, truncate);
    KernelDirHold hold;
    lock_entry(fs, &at->dir, NULL, &hold);
    error = recheck(fs, &at->dir, at->name, flags, found);
    if (!error) {
        kernel_dir_changing(&hold);
        error = copy_directory(fs, at->dir.layers[0], at->name, &found->status, found_id(fs, found));
    }
    if (!error) copied(fs, &at->dir, found);
    kernel_dir_unlock(&hold);
    return error;
}

// Where in the upper layer a call on the copied-up entry goes: its directory and name there.
static int upper_entry(KernelOverlayFs *fs, Where *at, const Found *found, KernelFsNode *dir, const char **name) {
    if (!found->self) {
        *dir = at->dir.layers[0];
        *name = at->name;
        return 0;
    }
    View self;
    int error = view_load(fs, found->self, &self);
    if (error) return error;
    *dir = self.layers[0];
    *name = "";
    return 0;
}

// Readies the upper layer for a new name in the locked directory of `at`, which the overlay does not
// show. *covered: a whiteout there hides the name, which a lower layer may have. It stays: the new
// file is over it, and it goes on hiding what is below. The device form of one has the name's place
// and makes way, once the name is covered by the other form.
static int clear_place(const KernelOverlayFs *fs, const Where *at, int *covered) {
    *covered = 0;
    KernelFsNode dir = at->dir.layers[0];
    KernelStat status;
    if (!ask(fs, 0, dir, at->name, &status, NULL) && whiteout_device(&status)) {
        // A name too long for the other form has only this one: until the call makes the name, it
        // shows what the layers below have.
        int error, bare = (error = make_whiteout(fs, dir, at->name)) == -LINUX_ENAMETOOLONG;
        if (error && !bare) return error;
        // One another call took away meanwhile (ENOENT) is gone as this one wants it.
        if ((error = unlink_upper(fs, dir, at->name, 0)) && error != -LINUX_ENOENT) return error;
        if (bare) kernel_files_entry_changed(view_id(fs, &at->dir), at->name);
        *covered = 1;
        return 0;
    }
    int there = has_whiteout(fs, 0, dir, at->name);
    *covered = there > 0;
    return there < 0 ? there : 0;
}

// Before a call makes the name of `at`, which `found` says is missing: copies its directory up, locks
// it, and readies the upper layer. The call makes the name and unlocks `hold`. EEXIST when another call
// made the name first. Holds nothing on an error.
static int begin_new(KernelOverlayFs *fs, Where *at, Found *found, KernelDirHold *hold, int *covered) {
    *covered = 0;
    hold->table = NULL;
    if (reserved(at->name)) return -LINUX_EINVAL;
    int error = ready_directory(fs, at);
    if (error) return error;
    lock_entry(fs, &at->dir, NULL, hold);
    error = recheck(fs, &at->dir, at->name, 0, found);
    if (error == CHANGED) error = -LINUX_EEXIST;
    if (!error) {
        kernel_dir_changing(hold);
        error = clear_place(fs, at, covered);
    }
    if (error) kernel_dir_unlock(hold);
    return error;
}

// Before the entry leaves the upper layer: covers it, when a lower layer would show the name then.
static int hide_below(const KernelOverlayFs *fs, const Where *at, const Found *found) {
    if (!lies_over(found)) return 0;
    int covered = cover(fs, at->dir.layers[0], at->name);
    // The entry of a lower layer had no whiteout when it was found: another call removed it first.
    if (!covered && found->layer > 0) return -LINUX_ENOENT;
    return covered < 0 ? covered : 0;
}

// Removes the directory `found`, which the overlay shows empty. Covering the name is all it takes
// for a directory of a lower layer; the upper layer's rmdir decides about one it has, also one that
// another call copied up meanwhile to make something in it. `emptying` announces it (remove_empty).
static int remove_covered(const KernelOverlayFs *fs, const Where *at, const Found *found, Emptying *emptying) {
    KernelFsNode dir = at->dir.layers[0], child;
    KernelStat status;
    int covered = lies_over(found) ? cover(fs, dir, at->name) : 0;
    if (covered < 0) return covered;
    if (!covered && found->layer > 0) return -LINUX_ENOENT; // another call removed it first
    int error = ask(fs, 0, dir, at->name, &status, &child);
    if (error) return error == -LINUX_ENOENT && found->layer > 0 ? 0 : error;
    if (!is_directory(&status)) return found->layer > 0 ? 0 : -LINUX_ENOTDIR; // `child` is nothing to release
    // An opaque one was made after this call took the name away.
    if (found->layer > 0 && has_marker(fs, 0, child, OPAQUE_NAME) > 0) {
        layer_release(fs, 0, child);
        return 0;
    }
    if (!emptying->alone.table) kernel_files_node_changing(alone_id(fs, &status), &emptying->alone);
    Emptied taken;
    error = make_empty(fs, at, found, child, covered, &taken);
    if (!error) {
        error = unlink_upper(fs, dir, at->name, 1);
        if (error == -LINUX_ENOENT) taken.stays = 1; // another call removed it
        if (error) put_back(fs, at, found, child, &taken);
        else listing_free(&taken.cleared);
    }
    layer_release(fs, 0, child);
    return error;
}

static int remove_empty(const KernelOverlayFs *fs, const Where *at, const Found *found) {
    Emptying emptying = {0};
    kernel_files_node_changing(found_id(fs, found), &emptying.merged);
    if (!found->layer) kernel_files_node_changing(alone_id(fs, &found->status), &emptying.alone);
    int error = remove_covered(fs, at, found, &emptying);
    emptying_end(&emptying);
    return error;
}

// ---- Open directories ---------------------------------------------------------------------------

typedef struct {
    KernelOverlayFs *fs;
    // Held; NULL in a directory another process sent that this one could not find again where it
    // was (removed, or moved meanwhile: overlay_adopt_description), which lists and names nothing.
    OverlayNode *node;
    KernelStat status; // as it was opened, for once it is removed
    char *gone;        // the path such a directory was sent by, while node is NULL
    KernelMutex lock;
    Listing listing;   // taken at the first getdents, and again after a rewind; by cookie
    int listed;
    uint64_t rewinds;  // the description's count of reads from position 0 when it was taken
    // Its position (the text's offset: 0 is ".", 1 is "..", else the cookie of the next entry,
    // name_cookie) and status flags but O_PATH; once shared, the instance's, with what the
    // directory is. Under `lock`, which also orders a share against every other reader of `text`.
    KernelGeneratedText text;
    unsigned path_only; // KOPEN_PATH or 0: no call reads its text then, which it cannot change
} OverlayDir;

static unsigned directory_flags_locked(OverlayDir *dir) { return kernel_text_flags(&dir->text) | dir->path_only; }

static unsigned directory_flags(OverlayDir *dir) {
    kernel_mutex_lock(&dir->lock);
    unsigned flags = directory_flags_locked(dir);
    kernel_mutex_unlock(&dir->lock);
    return flags;
}

static const KernelFileOps directory_ops;

int kernel_overlayfs_directory_backing(const GuestFdResource *file, uint64_t *dev, uint64_t *ino) {
    if (!file || file->ops != &directory_ops) return 0;
    const OverlayDir *dir = file->metadata;
    *dev = dir->status.backing_dev;
    *ino = dir->status.backing_ino;
    return 1;
}

static int directory_stat(void *object, KernelStat *out) {
    OverlayDir *dir = object;
    View view;
    Found found = {.layer = -1};
    if (!dir->node || view_load(dir->fs, dir->node, &view) || found_self(dir->fs, &view, &found)) {
        *out = dir->status;
        out->nlink = 0;
        return 0;
    }
    fill_stat(dir->fs, &found, out);
    found_release(dir->fs, &found);
    return 0;
}

// ---- Positions ----------------------------------------------------------------------------------
//
// Past "." (0) and ".." (1), a merged directory's position is a cookie of the name read next:
// the listing is in the order of its names' cookies, a position is where the first name whose
// cookie is not below it is, and an entry's d_off is its cookie + 1. Each process that holds the
// description lists the directory for itself (its nodes are its own), and a position means the
// same in every listing, whatever names were made or removed between them: a name that stays is
// read once, as on Linux, whichever holder reads on. (Linux's overlayfs keeps one merged listing
// on the struct file and counts in it; the processes here have no memory in common for one.)
// Linux lists again at position 0 (ovl_iterate), so a holder at position 0 lists afresh, and its
// move from 0 counts one more rewind in the description's shared text, in the same step under the
// instance tmpfs's lock (kernel_text_move); a process whose listing was taken at an older count
// lists again before it reads on: no holder reads on from a listing older than the last rewind, so
// a name removed before it is never read. Holders that read from 0 at once do not undo each other:
// one moves, and the others, whose moves fail, read on after it, as under f_pos_lock. A holder
// that only reads on where another left the position does not list again (the names that stay are
// where they were, by cookie); names made since that holder's listing may then be missed, which
// POSIX leaves open (readdir). The cookie is a hash of the name, as ext4's d_off is: two names of one cookie are never parted by
// the end of a getdents but the first's (refactor/14-unix-sockets.md, section 6).

static int64_t name_cookie(const char *name) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (const unsigned char *at = (const unsigned char *)name; *at; ++at) hash = (hash ^ *at) * UINT64_C(0x100000001b3);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xc4ceb9fe1a85ec53);
    hash ^= hash >> 33;
    return 2 + (int64_t)(hash >> 2); // 2 to 2^62 + 1: an entry's d_off, one more, stays positive
}

static int by_cookie(const void *left, const void *right) {
    const Entry *a = left, *b = right;
    if (a->cookie != b->cookie) return a->cookie < b->cookie ? -1 : 1;
    return strcmp(a->name, b->name);
}

static void order_by_cookie(Listing *listing) {
    for (size_t index = 0; index < listing->count; ++index)
        listing->entries[index].cookie = name_cookie(listing->entries[index].name);
    if (listing->count) qsort(listing->entries, listing->count, sizeof(*listing->entries), by_cookie);
}

int64_t kernel_overlayfs_position_of_entry(const GuestFdResource *file, int64_t entry) {
    if (!file || file->ops != &directory_ops) return -LINUX_ENOTDIR;
    if (entry <= 2) return entry; // ".", "..", the first name: the same in both forms
    OverlayDir *dir = file->metadata;
    if (!dir->node) return -LINUX_ENOENT;
    View view;
    Listing listing;
    int error = view_load(dir->fs, dir->node, &view);
    // In the order of the names, as the entries were counted.
    if (!error) error = list_directory(dir->fs, &view, &listing);
    if (error) return error;
    size_t passed = (uint64_t)(entry - 2) < listing.count ? (size_t)(entry - 2) : listing.count;
    int64_t last = 1, first = INT64_MAX; // the highest cookie passed over, the lowest still to come
    for (size_t index = 0; index < listing.count; ++index) {
        int64_t cookie = name_cookie(listing.entries[index].name);
        if (index < passed && cookie > last) last = cookie;
        if (index >= passed && cookie < first) first = cookie;
    }
    int end = passed == listing.count;
    listing_free(&listing);
    if (end) return last + 1;
    return last < first ? first : -LINUX_ERANGE;
}

// The first entry at `position` (2 or more) or after it.
static size_t entry_at(const Listing *listing, int64_t position) {
    size_t low = 0, high = listing->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (listing->entries[middle].cookie < position) low = middle + 1;
        else high = middle;
    }
    return low;
}

// The records from `position` on that fit in `capacity` (*next: the position after them): their
// length, or -EINVAL when not even the first fits.
static int64_t fill_records(OverlayDir *dir, int64_t position, void *buffer, size_t capacity, int backing,
                            int64_t *next) {
    size_t written = 0, record = 1, run = 0;
    while (record && position < 2) {
        // Copy-up and rename preserve the open directory's bottom inode.
        // Neither synthetic entry needs a fresh stat of the upper layer.
        uint64_t ino = backing ? dir->status.backing_ino : dir->status.ino;
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, ino, position + 1, KERNEL_DT_DIR,
                                 position ? ".." : ".");
        if (record) ++position;
        written += record;
    }
    for (size_t index = record ? entry_at(&dir->listing, position) : dir->listing.count;
         index < dir->listing.count; ++index) {
        const Entry *entry = &dir->listing.entries[index];
        int same = index && entry->cookie == entry[-1].cookie && written;
        if (!same) run = written; // where the records of this cookie start
        uint64_t ino = entry->ino;
        if (!backing && (entry->type == KERNEL_DT_DIR || entry->type == KERNEL_DT_CHR))
            ino = merged_ino(entry->layer, ino);
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, ino, entry->cookie + 1,
                                 entry->type, entry->name);
        if (!record) {
            // The next call starts at this cookie again, with every name of it.
            if (same && run) written = run, position = entry->cookie;
            break;
        }
        position = entry->cookie + 1;
        written += record;
    }
    *next = position;
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

// Whether an open directory was removed since it was listed: ENOENT then.
static int still_there(const KernelOverlayFs *fs, OverlayNode *node) {
    if (node == fs->root_node) return 0;
    if (atomic_load_explicit(&node->merge, memory_order_acquire) & ~(MERGE_BELOW | bit(0))) {
        int answer = in_place(fs, node);
        return answer < 0 ? answer : answer ? 0 : -LINUX_ENOENT;
    }
    KernelStat status;
    int error = stat_in(fs, 0, *upper_of(node), "", &status);
    return error ? error : status.nlink ? 0 : -LINUX_ENOENT;
}

static int64_t read_directory_locked(OverlayDir *dir, void *buffer, size_t capacity, int backing) {
    if (directory_flags_locked(dir) & KOPEN_PATH) return -LINUX_EBADF;
    if (!dir->node) return -LINUX_ENOENT; // removed, as Linux's IS_DEADDIR
    KernelDirectoryMark mark;
    int error = kernel_text_directory_mark(&dir->text, &mark);
    for (;;) {
        if (error) return error;
        if (!mark.position || (dir->listed && mark.rewinds != dir->rewinds)) {
            // A read from the start, by whichever holder of the description: the directory as it
            // is now (Linux's overlayfs lists it again at position 0, ovl_iterate), which the move
            // from 0 counts for every holder. Or another holder read on from the start since this
            // one listed it.
            listing_free(&dir->listing);
            dir->listed = 0;
        }
        if (!dir->listed) {
            View view;
            error = view_load(dir->fs, dir->node, &view);
            if (!error) error = list_directory(dir->fs, &view, &dir->listing);
            if (error) return error;
            order_by_cookie(&dir->listing);
            dir->listed = 1;
            dir->rewinds = mark.rewinds;
        } else if ((error = still_there(dir->fs, dir->node))) {
            return error;
        }
        int64_t next, written = fill_records(dir, mark.position, buffer, capacity, backing, &next);
        if (written <= 0 || next == mark.position) return written;
        // As under Linux's f_pos_lock, whichever holder of the description reads: from where it
        // is, which another process may have moved (or read from the start) since it was read.
        int moved = kernel_text_move(&dir->text, &mark, next);
        if (moved > 0) dir->rewinds = mark.rewinds; // counted one more if it read on from 0
        if (moved) return moved < 0 ? moved : written;
    }
}

static int64_t read_directory(void *object, void *buffer, size_t capacity, int backing) {
    OverlayDir *dir = object;
    kernel_mutex_lock(&dir->lock);
    int64_t result = read_directory_locked(dir, buffer, capacity, backing);
    kernel_mutex_unlock(&dir->lock);
    return result;
}

static int64_t directory_getdents(void *object, void *buffer, size_t capacity) {
    return read_directory(object, buffer, capacity, 0);
}

int64_t kernel_overlayfs_volume_dirents(const GuestFdResource *file, void *buffer, size_t capacity) {
    if (file->ops == &directory_ops) return read_directory(file->metadata, buffer, capacity, 1);
    return file->ops->getdents(file->metadata, buffer, capacity);
}

static int64_t directory_lseek(void *object, int64_t offset, int whence) {
    OverlayDir *dir = object;
    if (whence != 0 && whence != 1) return -LINUX_EINVAL;
    kernel_mutex_lock(&dir->lock);
    // One step of the description's (an offset past the end, or not positive, is EINVAL).
    int64_t next = directory_flags_locked(dir) & KOPEN_PATH ? -LINUX_EBADF
                                                             : kernel_text_lseek(&dir->text, offset, whence);
    if (!next && dir->listed) {
        // rewinddir: the next getdents lists the directory as it is then.
        listing_free(&dir->listing);
        dir->listed = 0;
    }
    kernel_mutex_unlock(&dir->lock);
    return next;
}

static int64_t directory_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)object, (void)buffer, (void)length, (void)open_flags;
    return -LINUX_EISDIR;
}

static int directory_statfs(void *object, KernelStatfs *out);
static int directory_chmod(void *object, uint32_t mode);
static int directory_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode);
static int directory_utimens(void *object, const KernelTimespec times[2]);

static int directory_fsync(void *object, int data_only) {
    (void)object, (void)data_only;
    return 0;
}

static int directory_get_flags(void *object) { return (int)directory_flags(object); }

static int directory_set_flags(void *object, unsigned flags) {
    OverlayDir *dir = object;
    kernel_mutex_lock(&dir->lock);
    int error = kernel_text_directory_set_flags(&dir->text, flags);
    kernel_mutex_unlock(&dir->lock);
    return error;
}

// Where directory `node` is now, "" for the root; -ENOENT once it has no name (removed), with its
// last path. A directory that can have moved has an upper layer (only upper directories are
// renamed, and what is below one is upper too), which knows where it is (KernelFsOps.describe),
// whether or not this process has heard of the move yet (refresh waits for the cache's
// generation), and, by its status (no link left), whether its name was removed. Removal is the
// layer's status, never guessed from the path: a host directory removed is described by its last
// name and the host's " (deleted)", which is no part of a path, but a live directory may have a
// name that ends so.
static int path_now(KernelOverlayFs *fs, OverlayNode *node, char out[KERNEL_PATH_MAX]) {
    View view;
    int error = view_load(fs, node, &view);
    if (error) return error;
    const KernelFsLayer *at = upper(fs);
    error = (view.merge & bit(0)) && at->ops->describe ? at->ops->describe(at->fs, view.layers[0], out, KERNEL_PATH_MAX)
                                                        : -LINUX_ENOTSUP;
    if (!error) {
        if (out[0] == '/') memmove(out, out + 1, strlen(out));
        KernelStat status;
        if (!at->ops->stat || at->ops->stat(at->fs, view.layers[0], "", 1, &status) || status.nlink) return 0;
        static const char deleted[] = " (deleted)";
        size_t length = strlen(out);
        if (length >= sizeof(deleted) - 1 && !strcmp(out + length - (sizeof(deleted) - 1), deleted))
            out[length - (sizeof(deleted) - 1)] = 0;
        return -LINUX_ENOENT;
    }
    int length = snprintf(out, KERNEL_PATH_MAX, "%s", view.path);
    if (length < 0 || length >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    return error == -LINUX_ENOENT ? error : 0;
}

// KernelFileOps.share: the text says which directory the description is, so that another
// process's overlay opens it again: at each send, its path now and its status (nlink 0 once
// removed), and its bottom layer's identity.
static int directory_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    OverlayDir *dir = object;
    *identity = KERNEL_SHARED_DIRECTORY;
    KernelDirectoryName name = {.dev = dir->status.backing_dev, .ino = dir->status.backing_ino,
                                .path_only = dir->path_only};
    char *path = create && dir->node ? malloc(KERNEL_PATH_MAX) : NULL;
    int shared = create && dir->node && !path ? -LINUX_ENOMEM : 0;
    if (path) {
        directory_stat(dir, &name.status);
        shared = path_now(dir->fs, dir->node, path);
        if (shared == -LINUX_ENOENT) {
            // It has no name: it arrives removed, by the last one this process knew.
            name.status.nlink = 0;
            shared = 0;
        }
    }
    if (!shared) {
        kernel_mutex_lock(&dir->lock);
        shared = kernel_text_share_directory(&dir->text, path, &name, create, id);
        kernel_mutex_unlock(&dir->lock);
    }
    free(path);
    return shared;
}

static void directory_description_created(void *object, GuestFileDescription *wrapper) {
    OverlayDir *dir = object;
    kernel_mutex_lock(&dir->lock);
    kernel_text_created(&dir->text, wrapper);
    kernel_mutex_unlock(&dir->lock);
}

// fork copies a directory of its process's own (as before it is shared); one whose description is
// the instance's already, the child holds too.
static int directory_fork_prepare(void *object, int32_t child, int undo) {
    OverlayDir *dir = object;
    kernel_mutex_lock(&dir->lock);
    int shared = kernel_text_shared(&dir->text) ? kernel_text_fork_prepare(&dir->text, child, undo) : 0;
    kernel_mutex_unlock(&dir->lock);
    return shared;
}

// The child's copy of the lock is as the host's fork found it: another thread's at that moment.
static int directory_after_fork(void *object, int in_child) {
    OverlayDir *dir = object;
    if (in_child) kernel_mutex_init(&dir->lock);
    return kernel_text_after_fork(&dir->text, in_child);
}

static void directory_close(void *object) {
    OverlayDir *dir = object;
    listing_free(&dir->listing);
    kernel_text_close(&dir->text);
    kernel_mutex_destroy(&dir->lock);
    node_put(dir->fs, dir->node);
    free(dir->gone);
    free(dir);
}

static const KernelFileOps directory_ops = {
    .no_fasync = 1,
    .scope = KSCOPE_PROCESS,
    .read = directory_read,
    .lseek = directory_lseek,
    .getdents = directory_getdents,
    .get_flags = directory_get_flags,
    .set_flags = directory_set_flags,
    .stat = directory_stat,
    .statfs = directory_statfs,
    .fsync = directory_fsync,
    .chmod = directory_chmod,
    .chown = directory_chown,
    .utimens = directory_utimens,
    .description_created = directory_description_created,
    .fork_prepare = directory_fork_prepare,
    .after_fork = directory_after_fork,
    .share = directory_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = directory_close,
    // Its listing and position are under its lock, its node is shared by atomic steps, and its
    // flags change only under the tables alone (F_SETFL).
    .concurrent = 1,
};

static OverlayDir *own_directory(const KernelOverlayFs *fs, const GuestFdResource *resource) {
    if (resource->ops != &directory_ops) return NULL;
    OverlayDir *dir = resource->metadata;
    return dir->fs == fs ? dir : NULL;
}

// Opens directory `found` with its held nodes and original overlay path.
static int open_directory(KernelOverlayFs *fs, const char *path, uint64_t generation, Found *found,
                          uint64_t kflags, KernelOpened *out) {
    OverlayDir *dir = calloc(1, sizeof(*dir));
    if (!dir || !(dir->node = node_from_found(fs, found, path, generation))) {
        free(dir);
        return -LINUX_ENOMEM;
    }
    dir->fs = fs;
    fill_stat(fs, found, &dir->status);
    dir->text.flags = kernel_directory_status_flags(kflags) & ~(unsigned)KOPEN_PATH;
    dir->path_only = (unsigned)(kflags & KOPEN_PATH);
    kernel_mutex_init(&dir->lock);
    *out = (KernelOpened){.resource = {.metadata = dir, .kind = GUEST_FILE_KERNEL, .ops = &directory_ops}};
    return 0;
}

// ---- KernelFsOps --------------------------------------------------------------------------------

int kernel_overlayfs_open_layer(KernelOverlayFs *fs, unsigned layer, const char *path, uint64_t generation,
                                KernelFsNode node, const KernelStat *status, uint64_t kflags, KernelOpened *out) {
    if (layer >= fs->count) return KERNEL_FS_WALK;
    if (is_type(status, MODE_REGULAR)) {
        const char *slash = strrchr(path, '/');
        int error = KERNEL_FS_WALK;
        int writing = (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY;
        if (kflags & KOPEN_DIRECTORY) error = -LINUX_ENOTDIR;
        else if (slash && !(kflags & (KOPEN_CREAT | KOPEN_TRUNC | KOPEN_PATH)) && (!writing || layer == 0)) {
            // Keep hostfs marker handling and never follow a replacement link.
            error = open_in(fs, layer, node, slash + 1, (kflags & ~(uint64_t)KOPEN_EXCL) | KOPEN_NOFOLLOW,
                            0, NULL, out);
            if (error == -LINUX_ELOOP) error = KERNEL_FS_WALK;
            if (!error && kernel_opened_resource(out)->kind == GUEST_FILE_DIRECTORY) {
                kernel_opened_release(out);
                error = KERNEL_FS_WALK;
            }
        }
        layer_release(fs, layer, node);
        return error;
    }
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY) {
        layer_release(fs, layer, node);
        return -LINUX_EISDIR;
    }
    Found found = {.layer = (int)layer, .status = *status, .merge = bit(layer), .bottom = (int)layer,
                   .bottom_dev = status->dev, .bottom_ino = status->ino,
                   .nodes = bit(layer), .owned = bit(layer)};
    found.child[layer] = node;
    int error = open_directory(fs, path, generation, &found, kflags, out);
    found_release(fs, &found);
    return error;
}

int kernel_overlayfs_open_lower(KernelOverlayFs *fs, const char *path, uint64_t generation, KernelFsNode node,
                                const KernelStat *status, uint64_t kflags, KernelOpened *out) {
    return kernel_overlayfs_open_layer(fs, 1, path, generation, node, status, kflags, out);
}

// When a read-only lower directory (e.g. root-owned 0700 or macOS SIP-protected) can stat
// cleanly while denying host open(), materialize an opaque directory in the writable upper layer
// preserving guest ownership while ensuring host-side accessibility.
static int materialize_locked_dir(KernelOverlayFs *fs, KernelFsNode dir, const char *path) {
    if (fs->count <= 1 || !upper(fs)->ops->mkdir) return 0;
    Where at;
    Found found;
    if (resolve(fs, dir, path, 0, &at, &found)) return 0;
    int materialized = 0;
    if (found.layer > 0 && is_directory(&found.status) && at.name[0]) {
        const KernelFsLayer *top = upper(fs);
        const KernelNewOwner dir_owner = owner_of(&found.status);
        KernelDirHold hold = {0};
        int error = ready_directory(fs, &at);
        if (!error) {
            lock_entry(fs, &at.dir, NULL, &hold);
            error = recheck(fs, &at.dir, at.name, 0, &found);
        }
        if (!error) {
            kernel_dir_changing(&hold);
            kernel_dir_losing(&hold);
            error = top->ops->mkdir(top->fs, at.dir.layers[0], at.name, (found.status.mode & 07777u) | 0700u, &dir_owner);
            if (!error || error == -LINUX_EEXIST) {
                (void)make_opaque(fs, at.dir.layers[0], at.name);
                materialized = 1;
            }
        } else if (error == CHANGED) {
            materialized = 1; // whoever changed it: the caller looks again
        }
        kernel_dir_unlock(&hold);
    }
    done(fs, &at, &found);
    return materialized;
}

static int open_once(KernelOverlayFs *fs, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                     const KernelNewOwner *owner, KernelOpened *out, int exclusive_create) {
    Where at;
    Found found;
    *out = (KernelOpened){0};
    int error = resolve(fs, node, path, WANT_NODES, &at, &found);
    if ((error == -LINUX_EPERM || error == -LINUX_EACCES) && materialize_locked_dir(fs, node, path))
        error = resolve(fs, node, path, WANT_NODES, &at, &found);
    if (error) return error;
    int create = (kflags & KOPEN_CREAT) != 0;
    const KernelStat *status = &found.status;
    int path_only = (kflags & KOPEN_PATH) != 0;
    unsigned access = kflags & KOPEN_ACCMODE;
    if (found.layer < 0) {
        int covered;
        KernelDirHold hold;
        if (!create) error = -LINUX_ENOENT;
        else if (kflags & KOPEN_DIRECTORY) error = -LINUX_EINVAL;
        else if (exclusive_create && !upper(fs)->ops->open_exclusive) error = -LINUX_EPERM;
        else if (!(error = begin_new(fs, &at, &found, &hold, &covered))) {
            // Exclusive, whatever the caller asked: an open that finds a FIFO there would sleep.
            const KernelFsLayer *layer = upper(fs);
            error = exclusive_create
                ? layer->ops->open_exclusive(layer->fs, at.dir.layers[0], at.name, kflags, mode, owner, out)
                : open_in(fs, 0, at.dir.layers[0], at.name, kflags | KOPEN_EXCL, mode, owner, out);
            kernel_dir_unlock(&hold);
        }
        if (create && error == -LINUX_EEXIST && !(kflags & KOPEN_EXCL)) error = CHANGED; // made meanwhile
    } else if (create && (kflags & KOPEN_EXCL)) {
        error = -LINUX_EEXIST;
    } else if (is_directory(status)) {
        // core/ checked that the caller may (core/fd/sys_file.c, "Permissions").
        if (!(error = kernel_directory_open_error(kflags)))
            error = open_directory(fs, at.full, at.generation, &found, kflags, out);
    } else if (kflags & KOPEN_DIRECTORY) {
        error = -LINUX_ENOTDIR;
    } else {
        int truncates = (kflags & KOPEN_TRUNC) && is_type(status, MODE_REGULAR);
        // A change: the file is copied up. Devices and FIFOs open where they are, as on Linux.
        if (found.layer && !path_only && (access != KOPEN_RDONLY || truncates) && is_type(status, MODE_REGULAR))
            error = copy_up(fs, &at, &found, WANT_NODES, truncates);
        if (!error)
            error = open_in(fs, (unsigned)found.layer, at.dir.layers[found.layer], at.name,
                            kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), mode, NULL, out);
        if (create && error == -LINUX_ENOENT && !found.layer && !is_type(status, MODE_LINK))
            error = CHANGED; // removed meanwhile: made anew. A link, new since core/ resolved it, has no such file
    }
    done(fs, &at, &found);
    return error;
}

static int open_entry(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                      const KernelNewOwner *owner, KernelOpened *out, int exclusive_create) {
    int error;
    do error = open_once(instance, node, path, kflags, mode, owner, out, exclusive_create);
    while (error == CHANGED);
    return error;
}

static int overlay_open(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                        const KernelNewOwner *owner, KernelOpened *out) {
    return open_entry(instance, node, path, kflags, mode, owner, out, 0);
}

static int overlay_open_exclusive(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                                  const KernelNewOwner *owner, KernelOpened *out) {
    return open_entry(instance, node, path, kflags | KOPEN_CREAT | KOPEN_EXCL, mode, owner, out, 1);
}

static int overlay_tmpfile(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                           KernelOpened *out) {
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, WANT_NODES, &at, &found);
    if (error) return error;
    const KernelFsLayer *layer = upper(fs);
    OverlayNode *dir = NULL;
    View view;
    if (!is_directory(&found.status)) error = -LINUX_ENOTDIR;
    else if (!layer->ops->tmpfile) error = -LINUX_EOPNOTSUPP;
    else if (!(dir = node_from_found(fs, &found, at.full, at.generation))) error = -LINUX_ENOMEM;
    if (!error) error = copy_up_directory(fs, dir);
    if (!error) error = view_load(fs, dir, &view);
    if (!error) error = layer->ops->tmpfile(layer->fs, view.layers[0], "", kflags, mode, out);
    node_put(fs, dir);
    done(fs, &at, &found);
    return error;
}

static int overlay_stat(void *instance, KernelFsNode node, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow; // core/ follows links (core/fd/files.h); the overlay has no magic ones
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    fill_stat(fs, &found, out);
    done(fs, &at, &found);
    return 0;
}

// One step of a walk (KernelFsOps.lookup): `name` in each layer the directory merges, by its node
// there; a directory's node holds each layer's node of it.
static int overlay_lookup(void *instance, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, dir, name, child ? WANT_NODES : 0, &at, &found);
    if (child && (error == -LINUX_EPERM || error == -LINUX_EACCES) &&
        materialize_locked_dir(fs, dir, name))
        error = resolve_existing(fs, dir, name, WANT_NODES, &at, &found);
    if (error) return error;
    fill_stat(fs, &found, out);
    if (child && is_directory(out)) {
        OverlayNode *node = node_from_found(fs, &found, at.full, at.generation);
        if (node) *child = handle_of(fs, node);
        else error = -LINUX_ENOMEM;
    }
    done(fs, &at, &found);
    return error;
}

// What the directory entry cache may keep (core/fs/dcache.h): what every layer allows. The lower
// layers are never changed through the overlay; every change to the upper one is made by a call
// that core/ reports, or by a copy-up that the overlay reports (kernel_files_node_changed).
static int overlay_cache_policy(void *instance) {
    const KernelOverlayFs *fs = instance;
    int policy = KERNEL_FS_CACHE_IMMUTABLE;
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        const KernelFsLayer *at = layer_of(fs, layer);
        int own = at->ops->cache_policy ? at->ops->cache_policy(at->fs) : KERNEL_FS_CACHE_NONE;
        if (own < policy) policy = own;
    }
    return policy;
}

// For KERNEL_FS_CACHE_REVALIDATE: the name is looked up again (without opening a directory's
// nodes) and must be the same file, unchanged. A directory that a copy-up gave an upper layer has
// that layer's change time: it is not the same.
static int overlay_revalidate(void *instance, KernelFsNode dir, const char *name, const KernelStat *cached) {
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    if (resolve_existing(fs, dir, name, IDENTITY, &at, &found)) return 0;
    KernelStat now;
    fill_stat(fs, &found, &now);
    done(fs, &at, &found);
    return now.dev == cached->dev && now.ino == cached->ino && now.ctime.sec == cached->ctime.sec &&
           now.ctime.nsec == cached->ctime.nsec && (now.mode & MODE_TYPE) == (cached->mode & MODE_TYPE);
}

static int statfs_upper(const KernelOverlayFs *fs, KernelStatfs *out) {
    const KernelFsLayer *at = upper(fs);
    int error = at->ops->statfs ? at->ops->statfs(at->fs, at->root, "", out) : 0;
    if (!error) out->f_type = OVERLAY_MAGIC;
    return error;
}

int kernel_overlayfs_statfs_known(const KernelOverlayFs *fs, KernelStatfs *out) {
    int error = statfs_upper(fs, out);
    if (!error) out->f_fsid[0] = (int32_t)fs->device;
    return error;
}

static int overlay_statfs(void *instance, KernelFsNode node, const char *path, KernelStatfs *out) {
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    done(fs, &at, &found);
    return kernel_overlayfs_statfs_known(fs, out);
}

static int64_t overlay_readlink(void *instance, KernelFsNode node, const char *path, char *out, size_t cap) {
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    const KernelFsLayer *layer = layer_of(fs, (unsigned)found.layer);
    int64_t result = !is_type(&found.status, MODE_LINK) || !layer->ops->readlink
                         ? -LINUX_EINVAL
                         : layer->ops->readlink(layer->fs, at.dir.layers[found.layer], at.name, out, cap);
    done(fs, &at, &found);
    return result;
}

// What mkdir, mknod and symlink share: the name must be new, and its place ready in the upper
// layer (begin_new). Returns 0 with `hold` to unlock and `at` and `found` to release (made).
static int prepare_make(KernelOverlayFs *fs, KernelFsNode node, const char *path, int supported, Where *at,
                        Found *found, KernelDirHold *hold, int *covered) {
    int error = resolve(fs, node, path, ENTRY, at, found);
    if (error) return error;
    if (found->layer >= 0) error = -LINUX_EEXIST;
    else if (!supported) error = -LINUX_EPERM;
    else error = begin_new(fs, at, found, hold, covered);
    if (error) done(fs, at, found);
    return error;
}

static void made(KernelOverlayFs *fs, Where *at, Found *found, KernelDirHold *hold) {
    kernel_dir_unlock(hold);
    done(fs, at, found);
}

static int overlay_mkdir(void *instance, KernelFsNode node, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    KernelOverlayFs *fs = instance;
    const KernelFsLayer *layer = upper(fs);
    Where at;
    Found found;
    KernelDirHold hold;
    int covered;
    int error = prepare_make(fs, node, path, layer->ops->mkdir != NULL, &at, &found, &hold, &covered);
    if (error) return error;
    error = layer->ops->mkdir(layer->fs, at.dir.layers[0], at.name, mode, owner);
    // A whiteout beside it hides what a lower layer has there. The marker says so again to a version
    // of vmia that does not know one beside a directory: without it the directory is made all the same.
    if (!error && covered) {
        int marked = make_opaque(fs, at.dir.layers[0], at.name);
        if (marked && has_whiteout(fs, 0, at.dir.layers[0], at.name) <= 0) { // the name is too long for one
            (void)unlink_upper(fs, at.dir.layers[0], at.name, 1);
            kernel_files_entry_changed(view_id(fs, &at.dir), at.name); // it may have been seen
            error = marked;
        }
    }
    made(fs, &at, &found, &hold);
    return error;
}

static int overlay_mknod(void *instance, KernelFsNode node, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner) {
    KernelOverlayFs *fs = instance;
    const KernelFsLayer *layer = upper(fs);
    Where at;
    Found found;
    KernelDirHold hold;
    int covered;
    int error = prepare_make(fs, node, path, layer->ops->mknod != NULL, &at, &found, &hold, &covered);
    if (error) return error;
    error = layer->ops->mknod(layer->fs, at.dir.layers[0], at.name, mode, device, owner);
    made(fs, &at, &found, &hold);
    return error;
}

static int overlay_symlink(void *instance, const char *target, KernelFsNode node, const char *path, const KernelNewOwner *owner) {
    KernelOverlayFs *fs = instance;
    const KernelFsLayer *layer = upper(fs);
    Where at;
    Found found;
    KernelDirHold hold;
    int covered;
    int error = prepare_make(fs, node, path, layer->ops->symlink != NULL, &at, &found, &hold, &covered);
    if (error) return error;
    error = layer->ops->symlink(layer->fs, target, at.dir.layers[0], at.name, owner);
    made(fs, &at, &found, &hold);
    return error;
}

static int unlink_once(KernelOverlayFs *fs, KernelFsNode node, const char *path, int remove_directory) {
    const unsigned how = WANT_NODES | WANT_BELOW;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, ENTRY | how, &at, &found);
    if (error) return error;
    int directory = is_directory(&found.status);
    uint64_t emptied = 0;
    if (!*at.name) error = remove_directory ? -LINUX_EBUSY : -LINUX_EISDIR;
    else if (remove_directory && !directory) error = -LINUX_ENOTDIR;
    else if (!remove_directory && directory) error = -LINUX_EISDIR;
    else if (found.status.file_flags & KERNEL_FILE_NOUNLINK) error = -LINUX_EPERM;
    else if (directory) error = check_empty(fs, &found, &emptied);
    if (!error) error = ready_directory(fs, &at);
    if (!error) {
        // A directory is locked with its name: nothing is made in it meanwhile.
        KernelNodeId id = found_id(fs, &found);
        KernelDirHold hold;
        lock_entry(fs, &at.dir, directory ? &id : NULL, &hold);
        error = recheck(fs, &at.dir, at.name, how, &found);
        if (!error && directory) error = check_empty(fs, &found, &emptied);
        if (!error) {
            kernel_dir_changing(&hold);
            if (directory) kernel_dir_losing(&hold);
            if (directory) error = remove_empty(fs, &at, &found);
            else if (!(error = hide_below(fs, &at, &found)) && !found.layer)
                error = unlink_upper(fs, at.dir.layers[0], at.name, 0);
        }
        kernel_dir_unlock(&hold);
    }
    done(fs, &at, &found);
    return error;
}

static int overlay_unlink(void *instance, KernelFsNode node, const char *path, int remove_directory) {
    int error;
    do error = unlink_once(instance, node, path, remove_directory);
    while (error == CHANGED);
    return error;
}

// A directory that only the upper layer has: one rename can move.
static int upper_only(const Found *found) { return !found->layer && found->merge == bit(0); }

enum { RENAME_FLAGS = WANT_NODES | WANT_BELOW }; // how rename asks for its names

// Both names are asked again under the lock of their directories.
static int recheck_both(KernelOverlayFs *fs, const Where *source, Found *moved, const Where *target, Found *replaced) {
    int error = recheck(fs, &source->dir, source->name, RENAME_FLAGS, moved);
    return error ? error : recheck(fs, &target->dir, target->name, RENAME_FLAGS, replaced);
}

// Exchanges two entries of the upper layer, whose directories are locked.
static int exchange(const KernelOverlayFs *fs, const Where *source, const Found *moved, const Where *target,
                    const Found *replaced) {
    int moves_directory = is_directory(&moved->status), replaces_directory = is_directory(&replaced->status), error;
    // Neither directory may merge what a lower layer has under the name it gets. Both names stay in
    // the upper layer: they need no whiteout.
    if ((moves_directory && lies_over(replaced) && (error = make_marker(fs, moved->child[0], OPAQUE_NAME))) ||
        (replaces_directory && lies_over(moved) && (error = make_marker(fs, replaced->child[0], OPAQUE_NAME))))
        return error;
    KernelChange moving = {0}, replacing = {0};
    if (moves_directory) kernel_files_node_changing(found_id(fs, moved), &moving);
    if (replaces_directory) kernel_files_node_changing(found_id(fs, replaced), &replacing);
    error = rename_upper(fs, source->dir.layers[0], source->name, target->dir.layers[0], target->name,
                         KERNEL_RENAME_EXCHANGE);
    if (!error && moves_directory) kernel_files_node_changed(found_id(fs, moved));
    if (!error && replaces_directory) kernel_files_node_changed(found_id(fs, replaced));
    kernel_change_end(&moving);
    kernel_change_end(&replacing);
    return error;
}

// Moves an entry of the upper layer to a name that is free or replaced. The directories are locked,
// and a directory that is replaced, which the overlay shows empty, is too.
static int move_entry(const KernelOverlayFs *fs, const Where *source, const Found *moved, const Where *target,
                      const Found *replaced, unsigned flags) {
    int exists = replaced->layer >= 0, moves_directory = is_directory(&moved->status);
    // The source is covered before the target is touched: its name may be too long for that.
    int error = hide_below(fs, source, moved), covered = 0;
    if (!error && !exists) error = clear_place(fs, target, &covered);
    // A directory taking a name a lower layer shows must hide what that layer has under it.
    if (!error && moves_directory && (covered || (exists && lies_over(replaced))))
        error = make_marker(fs, moved->child[0], OPAQUE_NAME);
    if (error) return error;
    Emptied taken = {0};
    Emptying emptying = {0};
    int empties = exists && is_directory(&replaced->status) && !replaced->layer;
    if (empties) {
        kernel_files_node_changing(found_id(fs, replaced), &emptying.merged);
        kernel_files_node_changing(alone_id(fs, &replaced->status), &emptying.alone);
        KernelFsNode dir = target->dir.layers[0];
        int hides = lies_over(replaced) ? cover(fs, dir, target->name) : 0;
        // The new directory takes the name, so one too long for a whiteout can do without: the old one
        // is opaque until the last of its markers goes.
        if (hides == -LINUX_ENAMETOOLONG) hides = make_marker(fs, replaced->child[0], OPAQUE_NAME);
        error = hides < 0 ? hides : make_empty(fs, target, replaced, replaced->child[0], hides, &taken);
        if (error) {
            emptying_end(&emptying);
            return error;
        }
    }
    KernelChange moving = {0};
    if (moves_directory) kernel_files_node_changing(found_id(fs, moved), &moving);
    error = rename_upper(fs, source->dir.layers[0], source->name, target->dir.layers[0], target->name,
                         flags & KERNEL_RENAME_NOREPLACE);
    // Its nodes now have another path (refresh).
    if (!error && moves_directory) kernel_files_node_changed(found_id(fs, moved));
    kernel_change_end(&moving);
    if (error && empties) put_back(fs, target, replaced, replaced->child[0], &taken);
    else listing_free(&taken.cleared);
    emptying_end(&emptying);
    return error;
}

static int rename_entries(KernelOverlayFs *fs, Where *source, Found *moved, Where *target, Found *replaced,
                          unsigned flags) {
    if (!*source->name || !*target->name) return -LINUX_EBUSY;
    if (reserved(target->name)) return -LINUX_EINVAL;
    int exists = replaced->layer >= 0, exchanges = (flags & KERNEL_RENAME_EXCHANGE) != 0;
    if (exchanges && !exists) return -LINUX_ENOENT;
    if ((flags & KERNEL_RENAME_NOREPLACE) && exists) return -LINUX_EEXIST;
    // By what the directories are: their paths may be a moment old.
    if (same_directory(&source->dir, &target->dir) && !strcmp(source->name, target->name)) return 0;
    if ((moved->status.file_flags | (exists ? replaced->status.file_flags : 0)) & KERNEL_FILE_NOUNLINK)
        return -LINUX_EPERM;
    size_t length = strlen(source->full);
    if (!strncmp(target->full, source->full, length) && target->full[length] == '/') return -LINUX_EINVAL; // below itself
    int moves_directory = is_directory(&moved->status), replaces_directory = exists && is_directory(&replaced->status);
    // Without redirects, a directory of a lower layer cannot move: EXDEV, and the caller copies.
    if (moves_directory && !upper_only(moved)) return -LINUX_EXDEV;
    if (exchanges && replaces_directory && !upper_only(replaced)) return -LINUX_EXDEV;
    uint64_t emptied = 0;
    int error = 0;
    if (exists && !exchanges) {
        if (moves_directory && !replaces_directory) return -LINUX_ENOTDIR;
        if (!moves_directory && replaces_directory) return -LINUX_EISDIR;
        if (replaces_directory && (error = check_empty(fs, replaced, &emptied))) return error;
    }
    if ((error = copy_up(fs, source, moved, RENAME_FLAGS, 0))) return error;
    if ((error = exchanges ? copy_up(fs, target, replaced, RENAME_FLAGS, 0) : ready_directory(fs, target))) return error;
    // Either directory may be the other, or above it, and have an upper layer only since.
    if ((error = view_load(fs, source->dir.node, &source->dir)) || (error = view_load(fs, target->dir.node, &target->dir)))
        return error;
    KernelNodeId dirs[] = {view_id(fs, &source->dir), view_id(fs, &target->dir), {0, 0}};
    int empties = replaces_directory && !exchanges;
    if (empties) dirs[2] = found_id(fs, replaced);
    KernelDirHold hold;
    kernel_dir_lock(locks_of(fs), dirs, empties ? 3 : 2, &hold);
    error = recheck_both(fs, source, moved, target, replaced);
    if (!error && empties) error = check_empty(fs, replaced, &emptied);
    if (!error) {
        kernel_dir_changing(&hold);
        if (replaces_directory) kernel_dir_losing(&hold);
        error = exchanges ? exchange(fs, source, moved, target, replaced)
                          : move_entry(fs, source, moved, target, replaced, flags);
    }
    kernel_dir_unlock(&hold);
    return error;
}

KERNEL_SPARE_POOL(where_pair, Where, 4, 2 * sizeof(Where))

static int rename_once(KernelOverlayFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                       const char *to_path, unsigned flags) {
    Where *at = where_pair_take();
    if (!at) return -LINUX_ENOMEM;
    Found moved, replaced = {.layer = -1};
    unsigned how = ENTRY | RENAME_FLAGS;
    int error = resolve_existing(fs, from, from_path, how, &at[0], &moved);
    if (!error) {
        error = resolve(fs, to, to_path, how, &at[1], &replaced);
        if (!error) {
            error = rename_entries(fs, &at[0], &moved, &at[1], &replaced, flags);
            done(fs, &at[1], &replaced);
        }
        done(fs, &at[0], &moved);
    }
    where_pair_give(at);
    return error;
}

static int overlay_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                          const char *to_path, unsigned flags) {
    int error;
    do error = rename_once(instance, from, from_path, to, to_path, flags);
    while (error == CHANGED);
    return error;
}

static int link_once(KernelOverlayFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                     const char *to_path) {
    const KernelFsLayer *layer = upper(fs);
    Where *at = where_pair_take();
    if (!at) return -LINUX_ENOMEM;
    Found linked, existing;
    KernelDirHold hold;
    int covered;
    int error = resolve_existing(fs, from, from_path, 0, &at[0], &linked);
    if (!error) {
        error = resolve(fs, to, to_path, ENTRY, &at[1], &existing);
        if (!error) {
            if (is_directory(&linked.status)) error = -LINUX_EPERM;
            else if (existing.layer >= 0) error = -LINUX_EEXIST;
            else if (!layer->ops->link) error = -LINUX_EPERM;
            else if (!(error = copy_up(fs, &at[0], &linked, 0, 0)) &&
                     !(error = begin_new(fs, &at[1], &existing, &hold, &covered))) {
                if (!(error = view_load(fs, at[0].dir.node, &at[0].dir)))
                    error = layer->ops->link(layer->fs, at[0].dir.layers[0], at[0].name, at[1].dir.layers[0], at[1].name, 0);
                kernel_dir_unlock(&hold);
            }
            done(fs, &at[1], &existing);
        }
        done(fs, &at[0], &linked);
    }
    where_pair_give(at);
    return error;
}

static int overlay_link(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, int follow) {
    (void)follow; // core/ followed a link it was to follow
    int error;
    do error = link_once(instance, from, from_path, to, to_path);
    while (error == CHANGED);
    return error;
}

// An open file gets a name: only a file of the upper layer can (one O_TMPFILE made there, or one
// opened after its copy-up), and the upper layer decides (KernelFsOps.link_file).
static int overlay_link_file(void *instance, const GuestFdResource *file, KernelFsNode to, const char *to_path) {
    KernelOverlayFs *fs = instance;
    const KernelFsLayer *layer = upper(fs);
    if (!layer->ops->link_file) return -LINUX_EXDEV;
    Where at;
    Found existing;
    KernelDirHold hold;
    int covered;
    int error = resolve(fs, to, to_path, ENTRY, &at, &existing);
    if (error) return error;
    if (existing.layer >= 0) error = -LINUX_EEXIST;
    else if (!(error = begin_new(fs, &at, &existing, &hold, &covered))) {
        error = layer->ops->link_file(layer->fs, file, at.dir.layers[0], at.name);
        kernel_dir_unlock(&hold);
    }
    done(fs, &at, &existing);
    return error;
}

// What chmod, chown, utimens, file_flags and xattrs share: the file is copied up, and the call made on the copy.
typedef struct {
    int kind; // 0 chmod, 1 chown, 2 utimens, 3 file_flags, 4 setxattr, 5 removexattr
    uint32_t mode, uid, gid;
    const KernelTimespec *times;
    const char *xattr_name;
    const void *xattr_value;
    size_t xattr_size;
} Change;

static int change(KernelOverlayFs *fs, Where *at, Found *found, const Change *what) {
    const KernelFsLayer *layer = upper(fs);
    if (what->kind == 0 && !layer->ops->chmod) return -LINUX_EPERM;
    if (what->kind == 1 && !layer->ops->chown) return -LINUX_EPERM;
    if (what->kind == 2 && !layer->ops->utimens) return -LINUX_EPERM;
    if (what->kind == 3 && !layer->ops->set_file_flags) return -LINUX_EOPNOTSUPP;
    if (what->kind == 4 && !layer->ops->setxattr) return -LINUX_EOPNOTSUPP;
    if (what->kind == 5 && !layer->ops->removexattr) return -LINUX_EOPNOTSUPP;
    KernelFsNode dir;
    const char *name;
    int error = copy_up(fs, at, found, 0, 0);
    if (!error) error = upper_entry(fs, at, found, &dir, &name);
    if (error) return error;
    switch (what->kind) {
    case 0:
        return layer->ops->chmod(layer->fs, dir, name, what->mode, 1);
    case 1:
        return layer->ops->chown(layer->fs, dir, name, what->uid, what->gid, what->mode, 1);
    case 3:
        return layer->ops->set_file_flags(layer->fs, dir, name, what->mode, 1);
    case 4:
        return layer->ops->setxattr(layer->fs, dir, name, 1, what->xattr_name, what->xattr_value, what->xattr_size,
                                    (int)what->mode);
    case 5:
        return layer->ops->removexattr(layer->fs, dir, name, 1, what->xattr_name);
    default:
        return layer->ops->utimens(layer->fs, dir, name, what->times, 1);
    }
}

static int change_once(KernelOverlayFs *fs, KernelFsNode node, const char *path, const Change *what) {
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    if (what->kind == 0 && is_type(&found.status, MODE_LINK)) error = -LINUX_EOPNOTSUPP; // Linux has no mode for a link
    else error = change(fs, &at, &found, what);
    done(fs, &at, &found);
    return error;
}

static int change_path(KernelOverlayFs *fs, KernelFsNode node, const char *path, const Change *what) {
    int error;
    do error = change_once(fs, node, path, what);
    while (error == CHANGED);
    return error;
}

// The same for an open directory: its node is the call's.
static int change_directory(OverlayDir *dir, const Change *what) {
    if (!dir->node) return -LINUX_ENOENT;
    KernelFsNode handle = handle_of(dir->fs, dir->node);
    return change_path(dir->fs, handle, "", what);
}

static int overlay_chmod(void *instance, KernelFsNode node, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    return change_path(instance, node, path, &(Change){.kind = 0, .mode = mode});
}

static int overlay_chown(void *instance, KernelFsNode node, const char *path, uint32_t uid, uint32_t gid,
                         uint32_t mode, int nofollow) {
    (void)nofollow;
    return change_path(instance, node, path, &(Change){.kind = 1, .mode = mode, .uid = uid, .gid = gid});
}

static int overlay_utimens(void *instance, KernelFsNode node, const char *path, const KernelTimespec times[2],
                           int nofollow) {
    (void)nofollow;
    return change_path(instance, node, path, &(Change){.kind = 2, .times = times});
}

static int overlay_set_file_flags(void *instance, KernelFsNode node, const char *path, uint32_t value, int nofollow) {
    (void)nofollow;
    return change_path(instance, node, path, &(Change){.kind = 3, .mode = value});
}

static int layer_entry(KernelOverlayFs *fs, Where *at, const Found *found, KernelFsNode *dir, const char **name) {
    if (!found->self) {
        *dir = at->dir.layers[found->layer];
        *name = at->name;
        return 0;
    }
    View self;
    int error = view_load(fs, found->self, &self);
    if (error) return error;
    *dir = self.layers[found->layer];
    *name = "";
    return 0;
}

static int64_t overlay_getxattr(void *instance, KernelFsNode node, const char *path, int nofollow,
                                const char *attr, void *out, size_t cap) {
    (void)nofollow;
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    const KernelFsLayer *layer = layer_of(fs, (unsigned)found.layer);
    KernelFsNode dir;
    const char *name;
    int64_t result = !layer->ops->getxattr ? -LINUX_EOPNOTSUPP
                     : (error = layer_entry(fs, &at, &found, &dir, &name)) ? error
                     : layer->ops->getxattr(layer->fs, dir, name, 1, attr, out, cap);
    done(fs, &at, &found);
    return result;
}

static int64_t overlay_listxattr(void *instance, KernelFsNode node, const char *path, int nofollow,
                                 char *out, size_t cap) {
    (void)nofollow;
    KernelOverlayFs *fs = instance;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    const KernelFsLayer *layer = layer_of(fs, (unsigned)found.layer);
    KernelFsNode dir;
    const char *name;
    int64_t result = !layer->ops->listxattr ? -LINUX_EOPNOTSUPP
                     : (error = layer_entry(fs, &at, &found, &dir, &name)) ? error
                     : layer->ops->listxattr(layer->fs, dir, name, 1, out, cap);
    done(fs, &at, &found);
    return result;
}

static int setxattr_once(KernelOverlayFs *fs, KernelFsNode node, const char *path, const char *attr,
                         const void *value, size_t size, int flags) {
    const KernelFsLayer *layer = upper(fs);
    if (!layer->ops->setxattr) return -LINUX_EOPNOTSUPP;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    KernelFsNode dir;
    const char *name;
    error = copy_up(fs, &at, &found, 0, 0);
    if (!error) error = upper_entry(fs, &at, &found, &dir, &name);
    if (!error) error = layer->ops->setxattr(layer->fs, dir, name, 1, attr, value, size, flags);
    done(fs, &at, &found);
    return error;
}

static int overlay_setxattr(void *instance, KernelFsNode node, const char *path, int nofollow,
                            const char *attr, const void *value, size_t size, int flags) {
    (void)nofollow;
    int error;
    do error = setxattr_once(instance, node, path, attr, value, size, flags);
    while (error == CHANGED);
    return error;
}

static int removexattr_once(KernelOverlayFs *fs, KernelFsNode node, const char *path, const char *attr) {
    const KernelFsLayer *layer = upper(fs);
    if (!layer->ops->removexattr) return -LINUX_EOPNOTSUPP;
    Where at;
    Found found;
    int error = resolve_existing(fs, node, path, 0, &at, &found);
    if (error) return error;
    KernelFsNode dir;
    const char *name;
    error = copy_up(fs, &at, &found, 0, 0);
    if (!error) error = upper_entry(fs, &at, &found, &dir, &name);
    if (!error) error = layer->ops->removexattr(layer->fs, dir, name, 1, attr);
    done(fs, &at, &found);
    return error;
}

static int overlay_removexattr(void *instance, KernelFsNode node, const char *path, int nofollow,
                               const char *attr) {
    (void)nofollow;
    int error;
    do error = removexattr_once(instance, node, path, attr);
    while (error == CHANGED);
    return error;
}

static int overlay_set_dir_attribute(void *instance, KernelFsNode node, unsigned attribute, uint32_t value,
                                     const char *label) {
    KernelOverlayFs *fs = instance;
    const KernelFsLayer *layer = upper(fs);
    if (!layer->ops->set_dir_attribute) return -LINUX_EOPNOTSUPP;
    View view;
    int error = view_load(fs, node_at(fs, node), &view);
    if (error) return error;
    if (!(view.merge & bit(0))) return -LINUX_EROFS;
    return layer->ops->set_dir_attribute(layer->fs, view.layers[0], attribute, value, label);
}

static int directory_statfs(void *object, KernelStatfs *out) { return statfs_upper(((OverlayDir *)object)->fs, out); }

// fchmod's EBADF for an O_PATH descriptor is the system call's (core/fd/sys_file.c); a chmod through
// /proc/self/fd/N reaches the directory through just such a descriptor.
static int directory_chmod(void *object, uint32_t mode) {
    return change_directory(object, &(Change){.kind = 0, .mode = mode});
}

static int directory_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    return change_directory(object, &(Change){.kind = 1, .mode = mode, .uid = uid, .gid = gid});
}

static int directory_utimens(void *object, const KernelTimespec times[2]) {
    return change_directory(object, &(Change){.kind = 2, .times = times});
}

static int describe_node(KernelOverlayFs *fs, OverlayNode *node, char *out, size_t cap) {
    View view;
    int error = view_load(fs, node, &view);
    if (error) return error;
    int length = snprintf(out, cap, "/%s", view.path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int overlay_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    KernelOverlayFs *fs = instance;
    return describe_node(fs, node_at(fs, node), out, cap);
}

static int overlay_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    KernelOverlayFs *fs = instance;
    OverlayDir *dir = own_directory(fs, resource);
    if (dir && !dir->node) {
        int length = snprintf(out, cap, "/%s (deleted)", dir->gone);
        return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
    }
    if (dir) return describe_node(fs, dir->node, out, cap);
    // A file is its layer's, at the same path.
    for (unsigned layer = 0; layer < fs->count; ++layer) {
        const KernelFsLayer *at = layer_of(fs, layer);
        if (at->ops->describe_file && !at->ops->describe_file(at->fs, resource, out, cap)) return 0;
    }
    return -LINUX_ENOENT;
}

static int overlay_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    KernelOverlayFs *fs = instance;
    OverlayDir *dir = own_directory(fs, resource);
    if (!dir) return -LINUX_ENOTDIR;
    if (!dir->node) return -LINUX_ENOENT;
    *out = handle_of(fs, node_hold(fs, dir->node));
    return 0;
}

static int overlay_owns(void *instance, const GuestFdResource *file) {
    return own_directory(instance, file) != NULL;
}

// The open directory of shared description `id` (directory_share), which this process holds: the
// directory at its path, as long as it is the same directory (its bottom layer's identity). One
// that is not there any more (removed, or moved since it was sent) still arrives, as Linux
// delivers it: its status as it was sent, its position and flags, and nothing to list or look up
// in (-ENOENT), as a removed directory has; so an exec's handoff, which cannot fail by then, never
// fails for it.
static int overlay_adopt_description(void *instance, struct Instance *owner, KernelObjectId id, uint64_t identity,
                                     GuestFdResource *out) {
    KernelOverlayFs *fs = instance;
    if (identity != KERNEL_SHARED_DIRECTORY) return -LINUX_ESTALE;
    KernelGeneratedText text;
    KernelDirectoryName name;
    char path[KERNEL_PATH_MAX];
    int error = kernel_text_adopt_directory(&text, owner, id, path, sizeof(path), &name);
    if (error) return error;
    KernelOpened opened = {0};
    uint64_t kflags = KOPEN_RDONLY | KOPEN_DIRECTORY | (name.path_only ? KOPEN_PATH : 0);
    error = name.status.nlink ? open_entry(fs, (KernelFsNode){0}, path, kflags, 0, NULL, &opened, 0) : -LINUX_ENOENT;
    OverlayDir *dir = error ? NULL : own_directory(fs, kernel_opened_resource(&opened));
    if (!error && (!dir || dir->status.backing_dev != name.dev || dir->status.backing_ino != name.ino)) {
        kernel_opened_release(&opened); // another directory has its name now
        dir = NULL;
    }
    if (!dir && error != -LINUX_ENOMEM) {
        dir = calloc(1, sizeof(*dir));
        if (dir && !(dir->gone = strdup(path))) {
            free(dir);
            dir = NULL;
        }
        if (dir) {
            dir->fs = fs;
            dir->status = name.status;
            dir->status.nlink = 0;
            dir->path_only = name.path_only;
            kernel_mutex_init(&dir->lock);
            opened = (KernelOpened){.resource = {.metadata = dir, .kind = GUEST_FILE_KERNEL, .ops = &directory_ops}};
        }
    }
    if (!dir) {
        kernel_text_close(&text);
        return -LINUX_ENOMEM;
    }
    kernel_text_close(&dir->text);
    dir->text = text;
    *out = *kernel_opened_resource(&opened);
    return 0;
}

int kernel_overlayfs_directory_fixed(void *instance, KernelFsNode node) {
    KernelOverlayFs *fs = instance;
    View view;
    return !view_load(fs, node_at(fs, node), &view) && (view.merge & ~bit(0)) != 0;
}

static void overlay_node_release(void *instance, KernelFsNode node) {
    KernelOverlayFs *fs = instance;
    node_put(fs, node_at(fs, node));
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
        if (layer == 1 && fs->count == 2 && !strcmp(out->identity, "tmpfs:/") && !strcmp(what.kind, "imagefs")) {
            out->pack = what.pack;
            memcpy(out->source, what.source, sizeof(out->source));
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
    .open_exclusive = overlay_open_exclusive,
    .stat = overlay_stat,
    .lookup = overlay_lookup,
    .cache_policy = overlay_cache_policy,
    .revalidate = overlay_revalidate,
    .statfs = overlay_statfs,
    .readlink = overlay_readlink,
    .mkdir = overlay_mkdir,
    .mknod = overlay_mknod,
    .unlink = overlay_unlink,
    .rename = overlay_rename,
    .link = overlay_link,
    .link_file = overlay_link_file,
    .symlink = overlay_symlink,
    .chmod = overlay_chmod,
    .chown = overlay_chown,
    .utimens = overlay_utimens,
    .getxattr = overlay_getxattr,
    .setxattr = overlay_setxattr,
    .listxattr = overlay_listxattr,
    .removexattr = overlay_removexattr,
    .set_dir_attribute = overlay_set_dir_attribute,
    .set_file_flags = overlay_set_file_flags,
    .describe = overlay_describe,
    .node_of = overlay_node_of,
    .node_release = overlay_node_release,
    .owns = overlay_owns,
    .adopt_description = overlay_adopt_description,
    .describe_file = overlay_describe_file,
    .tmpfile = overlay_tmpfile,
    .snapshot = overlay_snapshot,
    .concurrent = 1, // see overlayfs.h, "Threads"
};

int kernel_overlayfs_init(KernelOverlayFs *fs, KernelFsLayer upper_layer, const KernelFsLayer *lowers,
                          unsigned lower_count) {
    if (!lower_count || lower_count >= KERNEL_OVERLAY_LAYERS_MAX) return -LINUX_EINVAL;
    // Every layer is walked by node, by threads at once.
    for (unsigned layer = 0; layer <= lower_count; ++layer) {
        const KernelFsOps *ops = layer ? lowers[layer - 1].ops : upper_layer.ops;
        if (!ops->lookup || !ops->stat || !ops->open || !ops->concurrent) return -LINUX_EINVAL;
    }
    OverlayNode *root = calloc(1, sizeof(*root));
    if (!root || !(root->path = path_new("", NULL))) {
        free(root);
        return -LINUX_ENOMEM;
    }
    *fs = (KernelOverlayFs){.count = lower_count + 1, .device = next_device++, .root_node = root};
    fs->layers[0] = upper_layer;
    memcpy(&fs->layers[1], lowers, lower_count * sizeof(*lowers));
    atomic_init(&root->refs, 1);
    for (unsigned layer = 0; layer < fs->count; ++layer) root->layers[layer] = fs->layers[layer].root;
    return 0;
}

void kernel_overlayfs_destroy(KernelOverlayFs *fs) {
    if (!fs->root_node) return;
    kernel_dcache_forget_fs(fs); // the cache's entries hold nodes of it
    node_free(fs, fs->root_node);
    fs->root_node = NULL;
}

uint64_t kernel_overlayfs_root_device(const KernelOverlayFs *fs) {
    const OverlayNode *root = fs->root_node;
    return atomic_load_explicit(&root->merge, memory_order_acquire) ? atomic_load(&root->bottom_dev) : 0;
}

KernelFsNode kernel_overlayfs_root(const KernelOverlayFs *fs) {
    (void)fs;
    return (KernelFsNode){0};
}
