#ifndef ELF_RUNTIME_CORE_IMAGEFS_H
#define ELF_RUNTIME_CORE_IMAGEFS_H

// imagefs: a read-only root file system image ("ELFROOT" pack) as a KernelFsOps (core/fs/fs.h).
//
// imagefs reads the image through a data source (KernelImageSource) and does no I/O of its own. The
// first part of the image, its header, record table and string pool (everything before pool_end),
// is in memory for as long as the file system is: the source's own bytes where it holds the whole
// image in place (a host's mapping of the image file, a page's preloaded copy), else a copy imagefs
// reads once as it starts. The rest, the files' contents and the link targets, is read through the
// source as it is needed. The bytes must stay unchanged while the file system is mounted or any file
// of it is open. The file system is an index of the image (core/fs/indexfs.h, kernel_indexfs_ops):
// its names, stats and link targets are kept in memory once a directory is looked into, and a
// regular file opened is read from the image. Everything imagefs keeps about an open file is that
// file's position, so any number of threads may use the file system and its open files at once.
//
// The sources today hold the whole image in memory (kernel_imagefs_init: the native hosts map the
// image file, the wasm host is handed it preloaded). The interface is the one a source that fetches
// the image a block at a time (HTTP Range requests in a browser, refactor/34-wasm.md section 8.2)
// takes; what such a source will need beyond it, a read that waits for a block that is not there
// yet, is said at KernelImageSource.read.
//
// ---- Image format -----------------------------------------------------------------------------
//
// All integers are little-endian. An image is a header, a record table, a string pool and data:
//
//   offset 0   char     magic[8]   "ELFROOT3" ("ELFROOT2", "ELFROOT1": see below)
//          8   uint64   count      number of records
//         16   uint64   pool_end   end of the string pool, where data may start
//         24   record   records[count]
//
//   record (ELFROOT3, 40 bytes):        record (ELFROOT1, 24 bytes):
//          0   uint64   path                  0   uint64   path
//          8   uint64   offset                8   uint64   offset
//         16   uint64   length               16   uint64   length
//         24   uint32   mode
//         28   uint32   mtime      (ELFROOT3: Unix seconds, 0 if unset; ELFROOT2: reserved, 0)
//         32   uint32   uid
//         36   uint32   gid
//
// An ELFROOT2 record is the first 32 bytes of an ELFROOT3 one: its files are root's (uid and gid
// 0). The packers take the owners from a tar archive's headers (refactor/15-credentials.md).
//
// `path` is the image offset of a NUL-terminated absolute path in the string pool, which runs from
// the end of the record table to pool_end. Paths are normalized ("/a/b": no empty, "." or ".."
// component, no trailing slash, never "/" itself), shorter than KERNEL_PATH_MAX, and the records
// are sorted by path in strictly increasing byte order (strcmp), so each path appears once.
//
// `mode` is the Linux st_mode, type included: a regular file (S_IFREG), whose contents are the
// `length` bytes at `offset`; a symbolic link (S_IFLNK), whose target is those bytes (1 to
// KERNEL_PATH_MAX - 1 of them, no NUL); or a directory (S_IFDIR, length 0). Only the type and the
// permission bits (07777) may be set. Data lies between pool_end and the end of the image; records
// may share it.
//
// A directory need not have a record: every proper prefix of a path that ends before a "/" is a
// directory, with mode 0755 and owned by root unless a record says otherwise. The root is such a directory. A record
// that is not a directory has nothing below it.
//
// ELFROOT1 images have no mode: each record is a regular file with mode 0755, so that the guest
// can run programs from it.
//
// ---- Behavior ---------------------------------------------------------------------------------
//
// core/ follows the symbolic links of the paths it resolves, across mounts (core/fd/files.h). A link
// imagefs follows itself (a path given straight to it) stays inside the image: a relative target
// from the directory holding the link, an absolute one from the image's root, and ".." in a target
// climbs the directories the walk went through, stopping at the root. More than 40 links in one
// lookup is ELOOP.
//
// Opening for writing, truncating and creating fail with EROFS. Files are owned as their records
// say, have no times (0), and inode numbers that stay the same for the life of the image.

#include "indexfs.h"

#include <stddef.h>

// Where an image's bytes come from. Used from any thread at once (the file system is concurrent).
typedef struct KernelImageSource {
    // Copies `length` bytes at image offset `offset` (in bounds: imagefs checked the image) to
    // `out`. 0, or a negative Linux errno, which the read that needed them returns.
    //
    // A source that fetches the image as it is read will answer -LINUX_EAGAIN for bytes it does not
    // have yet, and give a queue (core/event/waiter.h) it notifies when they come: the read then
    // parks on it (core/event/park.h) and runs again. Not yet: no source answers so today, and the
    // file reads that would park (read, the program loader's) are not opened to parking.
    int (*read)(void *context, uint64_t offset, void *out, size_t length);
    void *context;
    // The whole image in place, `size` bytes, or NULL where the source holds it elsewhere. With it
    // imagefs reads its first part in place, and a loader may take a file's contents without a
    // copy (kernel_imagefs_contents).
    const unsigned char *bytes;
    uint64_t size; // the image's
} KernelImageSource;

// Starts with its index: a pointer to a KernelImageFs is the file system that kernel_indexfs_ops
// mounts (KernelIndexFs).
typedef struct KernelImageFs {
    KernelIndexFs index;
    struct Instance *instance;
    KernelImageSource source;
    // The image's first part in memory, its header to pool_end: the source's bytes, or `copy`.
    const unsigned char *bytes;
    unsigned char *copy;
    size_t size;        // the image's
    size_t count;       // records
    size_t record_size; // 24 (ELFROOT1), 32 (ELFROOT2) or 40 (ELFROOT3)
    // The host's handle of the image file (MmSource.host_file: what a private mapping of it maps),
    // -1 for none (kernel_imagefs_init): with one, a regular file's bytes are that file's from their
    // offset (KernelFileOps.backing), which the loader maps instead of copying where they lie as its
    // host maps (core/task/image.h). The host sets it after kernel_imagefs_init, and keeps it open while
    // the file system is mounted.
    int64_t host_file;
    // Optional host acceleration for a resident pack. Return 1 with its SHA-256, 0 to use core.
    int (*hash_pack)(const unsigned char *bytes, size_t size, unsigned char digest[32]);
    int pinned; // host holds an immutable local version throughout this instance
    size_t *page_offsets; // immutable once page_slots publishes the completed index
    _Atomic size_t page_slots;
    int has_snapshot_identity;
    char snapshot_identity[65];
    // Where this image can be fetched again (RunSpec.root_url, or the URL --root named), or NULL:
    // recorded in a snapshot with the image's digest (KernelFsSnapshot.source). Set by the host
    // after kernel_imagefs_init; the string outlives the file system.
    const char *source_url;
} KernelImageFs;

// One builder per image. With the identity already pinned, lookups may run
// concurrently and return a miss until the entire index is available.
// Match only whole file pages of an immutable root. Offset zero is never a file page.
void kernel_imagefs_index_pages(KernelImageFs *fs);
size_t kernel_imagefs_match_page(const KernelImageFs *fs, const void *data, size_t size);

KernelImageFs *kernel_imagefs_of(const KernelFsOps *ops, void *fs);
int kernel_imagefs_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);
// A pinned regular file is saved by its pack record, even after a copy-up hides the path.
int kernel_imagefs_description(const GuestFdResource *file, uint64_t *record, uint64_t *key);
int kernel_imagefs_restore(struct Instance *instance, uint64_t record, const char *path, unsigned flags,
                           uint64_t offset, GuestFdResource *out);

// Checks the whole image (the format above, every offset and length in bounds) and makes `fs` the
// file system it holds, read through `source`, which the caller keeps (and keeps working) while the
// file system is there. Returns 0, -LINUX_ENOEXEC when the source holds no image, -LINUX_EINVAL
// when it holds a malformed one, or the source's error.
int kernel_imagefs_open(KernelImageFs *fs, const KernelImageSource *source);
// kernel_imagefs_open of a source that is `size` bytes in memory at `bytes` (a host's mapping of
// the image file, or a copy it was handed).
int kernel_imagefs_init(KernelImageFs *fs, const void *bytes, size_t size);
// Lets go of what the index holds, and of imagefs's copy of the first part; the source stays the
// host's.
void kernel_imagefs_destroy(KernelImageFs *fs);

// The root directory, for kernel_files_mount with kernel_indexfs_ops.
KernelFsNode kernel_imagefs_root(const KernelImageFs *fs);

// The contents of `file` when it is an open regular file of an imagefs whose source holds the image
// in place: a range of the image, so that a host can map or load it without copying. Returns 0, or
// -LINUX_EINVAL for any other file (the caller reads it instead).
int kernel_imagefs_contents(const GuestFdResource *file, const void **bytes, size_t *size);
// Borrow an exact regular file from a resident image without opening it or following links.
const unsigned char *kernel_imagefs_resident_file(const KernelImageFs *fs, const char *path, size_t *size);
// Returns 1 if `file` is an open regular file of a KernelImageFs (either in-memory or block-cached).
int kernel_imagefs_is_file(const GuestFdResource *file);
// Reads `[offset, offset + length)` from an imagefs file into a freshly allocated buffer `*out_buf`
// (caller frees). Used when mapping a block-cached (e.g. HTTP/COS) pack file without a contiguous
// in-memory pointer. Returns 0 or a negative Linux errno.
int kernel_imagefs_read_slice(const GuestFdResource *file, uint64_t offset, size_t length,
                              unsigned char **out_buf, size_t *out_len);

// Pluggable 64 KiB block-cached KernelImageSource adapter (43-lazy-snapshot-cos.md): wraps any
// random-access backend (COS HTTP 206 Range, JS Fetch Worker, local file) so imagefs fetches only
// the ELFROOT3 index + touched 64 KiB file blocks on demand.
enum { KERNEL_IMAGE_CACHE_DEFAULT_MAX_BYTES = 64u * 1024u * 1024u }; // 64 MiB LRU cap

typedef struct KernelImageBlockEntry {
    uint64_t block_index;
    unsigned char *data;
    size_t valid_bytes;
    uint64_t stamp;
} KernelImageBlockEntry;

typedef struct KernelImageBlockCache {
    int (*read_range)(void *context, uint64_t offset, size_t length, void *out);
    void *context;
    uint64_t size;
    size_t block_size;   // default 65536 (1 MiB recommended for COS)
    size_t max_bytes;    // LRU eviction cap (0 = unlimited; default 64 MiB)
    size_t cached_bytes;
    uint64_t clock;
    uint64_t evictions;
    KernelImageBlockEntry *entries;
    size_t count, capacity;
    KernelMutex lock;
} KernelImageBlockCache;

// Initializes a block-cached KernelImageSource. `block_size == 0` uses 65536 (64 KiB).
void kernel_image_block_cache_init(KernelImageBlockCache *cache, uint64_t total_size, size_t block_size,
                                   int (*read_range)(void *context, uint64_t offset, size_t length, void *out),
                                   void *context, KernelImageSource *out_source);
void kernel_image_block_cache_set_limit(KernelImageBlockCache *cache, size_t max_bytes);
void kernel_image_block_cache_destroy(KernelImageBlockCache *cache);

#endif
