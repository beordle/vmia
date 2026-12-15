// The rootfs pack reader (core/fs/imagefs.c, the ELFROOT1/2/3 image format of core/fs/imagefs.h):
// `--root FILE.pack`, `vmia run IMAGE`, the browser page's rootfs.pack and a pack a snapshot's
// SNAPSHOT_ROOT_SOURCE names (fetched from a URL by `vmia restore`) are read by it.
//
// The input is the image. It is opened twice: as the native hosts and the page hold it, whole in
// memory (kernel_imagefs_init), and through a source that copies what it is asked for
// (kernel_imagefs_open, as the block cache of a pack read by ranges does). Each image the reader
// accepts is then used as a guest would: the tree walked by getdents from the root, every entry
// stat'ed, every link read and followed, every regular file read whole and at offsets, and a few
// paths looked up through links; and its pages indexed for snapshots (kernel_imagefs_index_pages).

#include "fuzz.h"
#include "core/fd/files.h"
#include "core/fs/imagefs.h"
#include "core/fs/kernfs.h"
#include "core/linux_errno.h"

#include <string.h>

enum { VISIT_MAX = 512, DEPTH_MAX = 12, PATH_BYTES = 4096 };

typedef struct {
    KernelImageFs *fs;
    const KernelFsOps *ops;
    unsigned visited;
} Walk;

static const KernelFsNode root = {0};

static void read_file(Walk *walk, const char *path, const KernelStat *status) {
    KernelOpened opened = {0};
    if (walk->ops->open(walk->fs, root, path, KOPEN_RDONLY, 0, NULL, &opened)) return;
    const KernelFileOps *ops = opened.resource.ops;
    void *file = opened.resource.metadata;
    unsigned char buffer[4096];
    uint64_t total = 0;
    int64_t got;
    while (ops->read && (got = ops->read(file, buffer, sizeof(buffer), 0)) > 0) {
        FUZZ_ASSERT((size_t)got <= sizeof(buffer));
        total += (uint64_t)got;
        if (total > (64u << 20)) break;
    }
    if (ops->read && total <= (64u << 20)) FUZZ_ASSERT(total == (uint64_t)status->size);
    if (ops->pread) {
        (void)ops->pread(file, buffer, 7, (int64_t)status->size - 3);
        (void)ops->pread(file, buffer, sizeof(buffer), INT64_MAX - 1);
    }
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(&opened.resource, &bytes, &size)) {
        FUZZ_ASSERT(size == (size_t)status->size);
        volatile unsigned char sum = 0;
        for (size_t i = 0; i < size; i += 509) sum ^= ((const unsigned char *)bytes)[i];
        if (size) sum ^= ((const unsigned char *)bytes)[size - 1];
    }
    unsigned char *slice = NULL;
    size_t sliced = 0;
    if (!kernel_imagefs_read_slice(&opened.resource, 1, 4096, &slice, &sliced)) free(slice);
    kernel_opened_release(&opened);
}

static void walk_dir(Walk *walk, char *path, size_t length, int depth) {
    if (depth > DEPTH_MAX) return;
    KernelOpened opened = {0};
    if (walk->ops->open(walk->fs, root, length ? path : ".", KOPEN_DIRECTORY, 0, NULL, &opened)) return;
    const KernelFileOps *ops = opened.resource.ops;
    void *dir = opened.resource.metadata;
    unsigned char buffer[2048];
    int64_t count;
    while (walk->visited < VISIT_MAX && ops->getdents && (count = ops->getdents(dir, buffer, sizeof(buffer))) > 0) {
        FUZZ_ASSERT((size_t)count <= sizeof(buffer));
        for (int64_t at = 0; at < count && walk->visited < VISIT_MAX;) {
            // struct linux_dirent64: ino, off, reclen, type, name.
            FUZZ_ASSERT(count - at >= 19);
            uint16_t reclen = (uint16_t)(buffer[at + 16] | buffer[at + 17] << 8);
            FUZZ_ASSERT(reclen >= 20 && reclen <= count - at);
            const char *name = (const char *)buffer + at + 19;
            size_t name_length = strnlen(name, reclen - 19);
            FUZZ_ASSERT(name_length < (size_t)(reclen - 19));
            at += reclen;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            FUZZ_ASSERT(name_length > 0 && !memchr(name, '/', name_length));
            if (length + 1 + name_length >= PATH_BYTES) continue;
            size_t child = length;
            if (length) path[child++] = '/';
            memcpy(path + child, name, name_length + 1);
            child += name_length;
            ++walk->visited;
            KernelStat status;
            if (!walk->ops->stat(walk->fs, root, path, 1, &status)) {
                uint32_t type = status.mode & 0170000;
                if (type == 0120000) {
                    char target[KERNEL_PATH_MAX];
                    int64_t got = walk->ops->readlink(walk->fs, root, path, target, sizeof(target));
                    if (got >= 0) FUZZ_ASSERT((size_t)got <= sizeof(target));
                    KernelStat followed;
                    (void)walk->ops->stat(walk->fs, root, path, 0, &followed);
                } else if (type == 0100000) {
                    read_file(walk, path, &status);
                } else if (type == 0040000) {
                    walk_dir(walk, path, child, depth + 1);
                }
            }
            path[length] = 0;
        }
    }
    kernel_opened_release(&opened);
}

static void use(KernelImageFs *fs) {
    Walk walk = {fs, kernel_indexfs_ops_of(&fs->index), 0};
    char path[PATH_BYTES] = "";
    walk_dir(&walk, path, 0, 0);
    static const char *const paths[] = {"bin/sh", "etc/passwd", "a/../b", "lib/ld-musl-x86_64.so.1", "x/y/z/"};
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        KernelStat status;
        if (!walk.ops->stat(fs, root, paths[i], 0, &status) && (status.mode & 0170000) == 0100000)
            read_file(&walk, paths[i], &status);
    }
    KernelStatfs info;
    (void)walk.ops->statfs(fs, root, "", &info);
    // The pages of an immutable root, as a snapshot of a pinned root matches them.
    if (fs->source.bytes) {
        fs->pinned = 1;
        kernel_imagefs_index_pages(fs);
        static const unsigned char zero[4096];
        (void)kernel_imagefs_match_page(fs, zero, sizeof(zero));
    }
}

typedef struct {
    const uint8_t *data;
    size_t size;
} Copying;

static int copying_read(void *context, uint64_t offset, void *out, size_t length) {
    const Copying *copying = context;
    FUZZ_ASSERT(offset <= copying->size && length <= copying->size - offset);
    memcpy(out, copying->data + offset, length);
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // A copy of exactly the input's size, so that a read past it is the sanitizer's to see.
    uint8_t *image = malloc(size ? size : 1);
    if (!image) return 0;
    memcpy(image, data, size);
    KernelImageFs fs;
    memset(&fs, 0, sizeof(fs));
    if (!kernel_imagefs_init(&fs, image, size)) {
        use(&fs);
        kernel_imagefs_destroy(&fs);
    }
    Copying copying = {image, size};
    KernelImageSource source = {.read = copying_read, .context = &copying, .bytes = NULL, .size = size};
    memset(&fs, 0, sizeof(fs));
    if (!kernel_imagefs_open(&fs, &source)) {
        use(&fs);
        kernel_imagefs_destroy(&fs);
    }
    free(image);
    return 0;
}
