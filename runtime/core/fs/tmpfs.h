#ifndef ELF_RUNTIME_CORE_FS_TMPFS_H
#define ELF_RUNTIME_CORE_FS_TMPFS_H

// tmpfs: files, directories, symbolic links, FIFOs and sockets in memory, as Linux's tmpfs keeps
// them (refactor/03-files.md, "tmpfs").
//
// Two halves. The records (KernelTmpStore) are what the files are: their nodes (inodes), the
// names in directories (entries), and the mounts' roots. They hold no pointers, so that they can
// live in memory every process of an instance maps (KernelInstanceShared.tmpfs): then one tree
// serves every process, the fork children and those that started on their own alike, as Linux's
// tmpfs is the same file system for every process that mounts it (KSCOPE_INSTANCE). A tmpfs that
// joins no instance's store (a test's) keeps a store of its own instead.
//
// The bytes of a regular file, and a symbolic link's target, are in a host memory object of the
// node's (core/host_memory.h), which a process maps to read and write and which a guest's
// MAP_SHARED mapping of the file maps too: every reader, writer and mapping of the file sees one
// copy of the bytes, in every process. In a store of an instance, the process that makes an object
// gives the instance's broker a copy to hold (Instance.hold_handle), so that it lasts while its
// node does, whichever processes come and go, and the node names it by the hold's id; each process
// fetches it (Instance.fetch_handle) and maps it once and keeps that (KernelTmpFs.cache) until the
// node lets it go (Instance.release_handle).
//
// One lock word guards every record of a store (kernel_ptable_lock_word, so that a process that
// died holding it does not wedge the instance); the store of a process of its own has a mutex.

#include "core/fd/files.h"
#include "../host_sync.h"
#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"
#include "../types.h"
#include "core/event/waiter.h"

#include <stdbool.h>
#include <stdint.h>

struct Instance;
struct KernelProcessTable;
struct SnapshotWriter;
struct SnapshotReader;
struct GuestMemory;

#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"

#ifndef HOST_TMPFS_MOUNTS
#define HOST_TMPFS_MOUNTS 32
#endif

#ifndef HOST_TMPFS_XATTRS
#define HOST_TMPFS_XATTRS 2048
#define HOST_TMPFS_XATTR_BYTES (512 * 1024)
#endif

#ifndef HOST_ASHMEM_RANGES
#define HOST_ASHMEM_RANGES 1024
#endif

#ifndef HOST_TMPFS_NODES
#define HOST_TMPFS_NODES 16384
#endif
#ifndef HOST_TMPFS_ENTRIES
#define HOST_TMPFS_ENTRIES 16384
#endif

enum {
    // Nodes and names of every tmpfs of one instance together: ENOSPC beyond, as Linux's
    // nr_inodes. The default /dev/shm, /tmp on Windows and the Windows rootfs overlay's upper layer
    // share them.
    KERNEL_TMPFS_NODES = HOST_TMPFS_NODES,
    KERNEL_TMPFS_ENTRIES = HOST_TMPFS_ENTRIES,
    KERNEL_TMPFS_HASH_BUCKETS = (KERNEL_TMPFS_ENTRIES >= 4096 ? 4096 : 64),
    // tmpfs mounts of one store, each by its name (kernel_tmpfs_attach).
    KERNEL_TMPFS_MOUNTS = HOST_TMPFS_MOUNTS,
    KERNEL_TMPFS_MOUNT_NAME = 32,
    KERNEL_TMPFS_MAGIC = 0x53504d54, // "TMPS"
    KERNEL_TMPFS_VERSION = 9,
    // Releases of bind mounts' roots that wait for the store's lock (kernel_tmpfs_release_bind).
    KERNEL_TMPFS_DEFERRED = 64,
    KERNEL_TMPFS_UNMOUNTS = 16,
    KERNEL_TMPFS_XATTRS = HOST_TMPFS_XATTRS,
    KERNEL_TMPFS_XATTR_BYTES = HOST_TMPFS_XATTR_BYTES,
    KERNEL_ASHMEM_RANGES = HOST_ASHMEM_RANGES,
};

// A node. Free when `mount` is 0. Indices of other records are index + 1, 0 for none.
typedef struct {
    uint32_t mode;           // type and permissions, as st_mode
    uint32_t uid, gid;
    uint32_t refcount;       // its entries, the entries in it, the open files, its mount's root
    uint32_t links;          // entries that name it
    uint32_t mount;          // its mount (index + 1)
    uint32_t generation;     // moves when the record is freed: a directory handle of the old node is stale
    uint32_t first, last;    // a directory's entries, in the order of their cookies
    uint32_t entry_count;    // number of linked entries in this directory
    uint32_t dir_version;    // bumped on entry_append/entry_remove to validate getdents64 cursors
    uint32_t entry;          // a directory's entry, or a memfd's detached label
    uint32_t subdirectories;
    uint32_t next_free;      // free list, or the list of memfds held only by a mapping
    uint32_t seals;
    uint32_t xattrs;         // number of extended attributes this inode owns
    uint32_t rdev_major, rdev_minor; // a character or block device node's device (init_special_inode)
    uint8_t memfd;
    uint8_t linkable;        // open(O_TMPFILE) without O_EXCL made it, and no link yet (I_LINKABLE)
    uint8_t ashmem;          // ashmem protection mask, plus bit 3 when this node is ashmem
    uint8_t shm_allocated;   // a shared memory object (KERNEL_TMPFS_SHM_OBJECTS) has been sized, even if its size is zero
    uint8_t sysv;            // a System V shared memory segment's (a memfd too; its label "SYSV%08x")
    uint8_t mapped;          // it has been mapped: its object holds what it grows by (tmpfs.c, resize)
    uint8_t holes;           // its object may not hold some page below its size: ask the host (tmpfs.c, run_at)
    KernelObjectId mapping;  // a memfd's shared memory object
    uint64_t ino;            // unique in the store, never reused
    int64_t next_cookie;     // a directory's next getdents position
    KernelTimespec atime, mtime, ctime;
    uint64_t size;           // a regular file's length, a symbolic link's target's
    uint64_t object;         // the key of its memory object, 0 while it has none
    uint64_t capacity;       // what the object can hold (host_memory_capacity)
    // What its object holds is a set of pages the host keeps (host_memory_extent), not a number
    // here: these two only bound it and count it.
    uint64_t reach;          // what tmpfs grew the object over: it holds nothing past its last page
    uint64_t charged;        // the bytes its mount counts for it (statfs, size=): the pages tmpfs held
} KernelTmpNodeRecord;

// A name in a directory (Linux's dentry). Free when `dir` is 0.
typedef struct {
    uint32_t node;     // what it names while linked; 0 after
    uint32_t dir;      // the directory it is in, or was last in, which it holds
    uint32_t next;     // the next entry of the directory
    uint32_t prev;     // the previous entry of the directory (O(1) entry_remove)
    uint32_t hash_next; // next entry in store->entry_hash bucket
    uint32_t name_hash; // cached FNV-1a hash of (dir, name)
    uint32_t refcount; // held while linked, by open files, by the directory it names
    uint32_t linked;
    uint32_t next_free;
    // A directory's getdents positions: 0 is ".", 1 is "..", and an entry is at its cookie, which
    // stays while the entry is in the directory, so that positions do not move under a reader.
    int64_t cookie;
    char name[KERNEL_NAME_MAX + 1];
} KernelTmpEntryRecord;

typedef struct {
    char name[KERNEL_TMPFS_MOUNT_NAME]; // who mounts it ("/dev/shm"); "" for a free record
    uint32_t root;                      // its root node
    uint32_t device;                    // st_dev (an anonymous device: major 0, this minor)
    uint64_t inodes;                    // nodes that exist, for statfs
    uint64_t bytes;                     // what the objects of its files hold, for statfs
    uint64_t max_bytes, max_inodes;      // optional superblock limits (0: no per-mount limit)
    uint32_t flags;                      // KERNEL_MOUNT_*, for operations on open files
    int runtime;                        // mounted with mount(2)
    int retired;                        // removed from the namespace, possibly still open
    int supplied;                       // the runtime's files, not the guest's (kernel_tmpfs_supply)
} KernelTmpMount;

typedef struct {
    int64_t offset;
    int64_t dir_cursor_offset; // offset when dir_cursor was saved
    uint32_t dir_cursor;       // cached entry index for getdents64 (UINT32_MAX = EOF, 0 = none)
    uint32_t dir_version;      // node->dir_version when dir_cursor was saved
    unsigned flags;
} KernelTmpFileState;

// An instance open description. The description owns one reference to the inode and
// its original name. A named FIFO keeps its I/O state in the shared pipe table.
typedef struct {
    KernelObjectId id;
    uint32_t node, entry;
    KernelTmpFileState state;
} KernelTmpDescription;

typedef struct {
    uint64_t start, end;
    uint32_t node;
    uint32_t purged;
} KernelAshmemRange;

typedef struct {
    uint32_t node;            // zero when the entry is free
    uint32_t offset, size;    // value in the packed byte area
    char name[KXATTR_NAME_MAX + 1];
} KernelTmpXattr;

typedef struct KernelTmpStore {
    uint32_t magic, version, size, reserved;
    _Atomic uint32_t lock;
    // Moves when an object is dropped: each process lets go of the views it has of dropped ones.
    _Atomic uint32_t dropped;
    uint32_t free_nodes, free_entries; // the free lists
    uint32_t used_nodes, used_entries; // records above these were never used
    uint32_t mapped_only;    // memfd nodes retained after the last FD reference
    // Some slot of `deferred` holds a node whose bind mount let go of it while another process
    // held the lock: the next to take the lock unrefs it (tmpfs.c, drain_deferred).
    _Atomic uint32_t deferred_pending;
    _Atomic uint32_t deferred[KERNEL_TMPFS_DEFERRED];
    // The same for a mount whose record left its last mount namespace while another process held
    // the lock (tmpfs.c, tmp_type_unmount): the next to take the lock retires it, if it is still
    // the mount of that name. state: 0 free, 1 being written, 2 to do.
    struct {
        _Atomic uint32_t state;
        uint32_t key;
        char name[KERNEL_TMPFS_MOUNT_NAME];
    } unmounts[KERNEL_TMPFS_UNMOUNTS];
    uint64_t next_ino, next_object, next_mount;
    KernelTmpMount mounts[KERNEL_TMPFS_MOUNTS];
    KernelTmpNodeRecord nodes[KERNEL_TMPFS_NODES];
    KernelTmpEntryRecord entries[KERNEL_TMPFS_ENTRIES];
    uint32_t entry_hash[KERNEL_TMPFS_HASH_BUCKETS];
    KERNEL_SLOT_POOL_STORAGE(description_pool, KERNEL_TMPFS_DESCRIPTIONS);
    KernelTmpDescription descriptions[KERNEL_TMPFS_DESCRIPTIONS];
    KernelAshmemRange ashmem_ranges[KERNEL_ASHMEM_RANGES];
    uint32_t xattr_bytes;
    KernelTmpXattr xattrs[KERNEL_TMPFS_XATTRS];
    unsigned char xattr_values[KERNEL_TMPFS_XATTR_BYTES];
} KernelTmpStore;

// Formats zeroed memory as an empty store: it touches only the header, so that the records cost
// nothing until they are used.
void kernel_tmpfs_store_format(KernelTmpStore *store);
// 0 when `store` is one kernel_tmpfs_store_format made (another process's), else -LINUX_EINVAL.
int kernel_tmpfs_store_check(const KernelTmpStore *store);

typedef struct KernelTmpCache KernelTmpCache;
typedef struct TmpFile TmpFile;

// One process's tmpfs mount: a mount of the store's, with this process's handles and views of the
// memory objects of its files.
typedef struct KernelTmpFs {
    KernelTmpStore *store;
    struct KernelProcessTable *table; // whose pids the lock word holds; NULL for a store of its own
    struct Instance *instance;        // where the objects come from; NULL: this process makes them
    KernelMutex lock;                 // a store of its own
    uint32_t mount;                   // its index in store->mounts
    int owns_store;
    int track_regular_opens; // give regular files a process-owned instance description on open
    // How a blocking open of a FIFO drops and retakes the process's locks; optional.
    const KernelBlockHooks *block;
    KernelTmpCache *cache;   // by node index; made on first use
    uint32_t dropped_seen;   // store->dropped when the cache last let go of dropped objects
    int32_t holder;          // the process whose references the open files hold (a fork child takes them)
    TmpFile *files;          // this process's open files of it
    uint32_t *restored;      // nodes a restore holds until kernel_tmpfs_snapshot_finish
    uint32_t restored_count;
} KernelTmpFs;

// core/ follows the symbolic links of paths it resolves (core/fd/files.h). A link tmpfs follows itself
// (the last component of a path given straight to it) stays inside it: an absolute target starts
// from its root, and ".." stops there.
extern const KernelFsOps kernel_tmpfs_ops;
extern const struct KernelFsType kernel_tmpfs_type;
int kernel_tmpfs_bind(KernelTmpFs *fs, KernelFsNode start, const char *path, uint32_t *slot, uint64_t *handle);
int kernel_tmpfs_attach_bind(struct Instance *instance, uint32_t slot, uint64_t handle, void **out, KernelFsNode *root);
void kernel_tmpfs_bind_reference(void *fs, KernelFsNode root, int retain);
void kernel_tmpfs_release_bind(struct Instance *instance, uint32_t slot, uint64_t handle);
struct KernelDirEntry;
int kernel_tmpfs_list_root(KernelTmpFs *fs, struct KernelDirEntry **entries, size_t *count);
extern const struct KernelFifoInodeOps kernel_tmpfs_fifo_inodes;

// A tmpfs of this process's own, in a store of its own. 0 or a negative Linux errno.
int kernel_tmpfs_init(KernelTmpFs *fs);
// The tmpfs named `name` of `instance`'s store (Instance.tmpfs), made empty when it has none of
// that name yet: every process that attaches a name sees the same files. Without a store (an
// instance whose processes share no memory, or none) it is kernel_tmpfs_init. 0 or a negative
// Linux errno.
int kernel_tmpfs_attach(KernelTmpFs *fs, struct Instance *instance, const char *name);
// As kernel_tmpfs_attach, but a tmpfs made now has the owner, permissions and times of `root` for its
// root directory, as an overlay's upper layer made for a lower one shows the lower's root
// (core/fs/mount_plan.h). One that exists keeps its own.
int kernel_tmpfs_attach_as(KernelTmpFs *fs, struct Instance *instance, const char *name, const KernelStat *root);
// Lets go of `fs` (kernel_tmpfs_init's or kernel_tmpfs_attach's): what this process holds of it,
// and its store when the store is the process's own; an instance's store keeps its files for the
// other processes. The directory entry cache forgets its names. 0, or -LINUX_EBUSY while a file of
// it is open in this process, which leaves it as it was. A tmpfs that has none is nothing to do.
int kernel_tmpfs_destroy(KernelTmpFs *fs);

// The process ends: its open files of `fs` let go of the store's records now, as Linux closes a
// process's files before its parent can reap it. Its views and handles go with the process.
void kernel_tmpfs_process_exit(KernelTmpFs *fs);
void kernel_tmpfs_rights_exit(struct Instance *instance);
void kernel_tmpfs_rights_destroy(struct Instance *instance);

int kernel_tmpfs_memfd_create(struct Instance *instance, GuestFdTable *files, const struct GuestMemory *memory,
                              uint64_t name, uint32_t flags);
enum { KERNEL_ASHMEM_INO = 120, KERNEL_ASHMEM_MINOR = 60 };
void kernel_ashmem_stat(KernelStat *out);
bool kernel_ashmem_file(const GuestFdResource *resource);
int64_t kernel_ashmem_ioctl(const GuestFdResource *resource, const struct GuestMemory *memory,
                            uint32_t request, uint64_t argument);
int kernel_ashmem_open(struct Instance *instance, unsigned flags, KernelOpened *out);
int kernel_tmpfs_is_memfd(const GuestFdResource *resource);
#define KERNEL_TMPFS_SHM_OBJECTS "POSIX shm objects"
int kernel_tmpfs_shm_open(KernelTmpFs *fs, GuestFdTable *files, const char *name, uint64_t flags, uint32_t mode);
int kernel_tmpfs_shm_unlink(KernelTmpFs *fs, const char *name);
int kernel_tmpfs_is_shm_object(const GuestFdResource *resource);
// An unnamed, sealed regular file of the instance's tmpfs that holds `size` bytes of `text`, open
// with status flags `flags` (read-only, say: the bytes are in it already) at `offset`, whose open
// description is the instance's at once (*id): the text of a generated file another process reads
// too (core/fs/kernfs.c). 1 with *out, 0 when the instance has no tmpfs to keep it, or a negative
// errno.
int kernel_tmpfs_text_create(struct Instance *instance, const void *text, size_t size, unsigned flags,
                             int64_t offset, GuestFdResource *out, KernelObjectId *id);
// Such a text, `resource`, written again from byte `at` with `size` bytes of `text` (no further than
// it reaches: its size stays), at once for every reader (a read of it whole sees the old bytes or
// the new). 0 or a negative errno.
int kernel_tmpfs_text_write(const GuestFdResource *resource, size_t at, const void *text, size_t size);
// Its description's offset and the count the text holds at byte `at` (a uint64_t of the host's), read
// together, at once for every process that holds the description. 0 or a negative errno.
int kernel_tmpfs_text_mark(const GuestFdResource *resource, size_t at, int64_t *offset, uint64_t *count);
// Its description's offset becomes `next` if it is still *offset and the count at `at` still *count,
// and a move from offset 0 raises the count by one in the same step (*count: the new count): 1; 0
// with both as they are now; or a negative errno.
int kernel_tmpfs_text_move(const GuestFdResource *resource, size_t at, int64_t *offset, uint64_t *count, int64_t next);
// ---- System V shared memory (core/ipc/sysvipc.h) ------------------------------------------------
//
// A segment's bytes are an unnamed regular file of the instance's "/dev/shm" store (Linux's shm is
// shmem too), found by no name, which the segment's record holds by its inode number until
// IPC_RMID; its attaches map it as a memfd is mapped, and the mappings hold it after.

// A new segment's node of `size` bytes, held by the caller: its mount (index in the store), inode
// number and mapping identity. 0 or a negative errno.
int kernel_tmpfs_segment_create(struct Instance *instance, uint64_t size, int32_t key, uint32_t *mount, uint64_t *ino,
                                uint64_t *identity);
// The caller's hold of the node goes (IPC_RMID).
void kernel_tmpfs_segment_release(struct Instance *instance, uint32_t mount, uint64_t ino);
// The node open for shmat to map (read and write, or read only), whoever holds it: -ENOENT once
// nothing does. The caller closes it (guest_resource_close).
int kernel_tmpfs_segment_open(struct Instance *instance, uint32_t mount, uint64_t ino, int writable,
                              GuestFdResource *out);
// The name of store mount `mount` ("/dev/shm"), or NULL.
const char *kernel_tmpfs_segment_mount(struct Instance *instance, uint32_t mount);
// A restore: the node `ino` of the mount named `name`, which the tmpfs's restore brought back, is a
// segment's again, held by the caller when `hold`; its mount index and identity. 0 or a negative errno.
int kernel_tmpfs_segment_adopt(struct Instance *instance, const char *name, uint64_t ino, int32_t key, int hold,
                               uint32_t *mount, uint64_t *identity);
// The host memory object of a segment's node, holding at least `end` bytes, and the identity its
// mappings name: what a restore maps an attach of an older snapshot with.
int kernel_tmpfs_segment_object(struct Instance *instance, uint32_t mount, uint64_t ino, uint64_t end,
                                int64_t *handle, uint64_t *capacity, uint64_t *identity);
// Writes `size` bytes at `offset` of a segment's node: an older snapshot's bytes.
int kernel_tmpfs_segment_write(struct Instance *instance, uint32_t mount, uint64_t ino, const void *bytes,
                               uint64_t size, uint64_t offset);

struct MmSource;
typedef int64_t (*KernelTmpfsMap)(void *context, const uint64_t args[6], const struct MmSource *source);
int64_t kernel_tmpfs_object_map(const GuestFdResource *resource, const uint64_t args[6],
                               KernelTmpfsMap map, void *context);
void kernel_tmpfs_note_mapping(KernelTmpFs *fs, uint64_t ino, KernelObjectId mapping);
// A guest's access `access` (GUEST_READ, GUEST_WRITE or GUEST_EXEC) at `address` of `memory`
// faulted on a page that the host only reserves, where the host holds a page of a tmpfs file's
// object once a shared mapping of it is touched (Windows; core/host_memory.h, host_memory_capacity_committed):
// the page is held from now on, the mount charged for it, as Linux's shmem_fault allocates it. 1
// when it is held and the host gives the guest's page the region's access; 0 when `address` is in no
// mapping of a tmpfs file that allows `access` (the fault is the guest's own: SIGSEGV); a negative
// Linux errno when the access is SIGBUS: at or past the end of the file rounded up to a page
// (-LINUX_EFAULT), the mount full (-LINUX_ENOSPC), the host out of memory. The caller holds the
// address space (its read side), and no tmpfs lock: tmpfs touches no guest memory under it.
int kernel_tmpfs_touch(struct Instance *instance, const struct GuestMemory *memory, uint64_t address,
                       unsigned access);

// ---- Snapshots ------------------------------------------------------------------------------------
//
// A tmpfs is saved whole: its tree (names, types, modes, owners, times, link targets) and its files'
// bytes, in one SNAPSHOT_TMPFS section per mount (core/snapshot/snapshot.c), and restored into the restoring
// instance's tmpfs of the same name, which must be empty, with the same inode numbers, so that open
// files and shared mappings of its files find them again (kernel_tmpfs_snapshot_node).

// Writes the payload of `fs`'s section: every node of the mount, the regular files no name leads
// to that a process still holds open among them. 0 or a negative Linux errno.
int kernel_tmpfs_snapshot_save(KernelTmpFs *fs, struct SnapshotWriter *out);
// Reads one section's mount name (for the caller to find the tmpfs to restore into); then
// kernel_tmpfs_snapshot_restore reads the rest into `fs`.
void kernel_tmpfs_snapshot_name(struct SnapshotReader *in, char *name, size_t capacity);
int kernel_tmpfs_snapshot_restore(KernelTmpFs *fs, struct SnapshotReader *in);
// The restore is over (its files are open again): the restored nodes no name leads to and no
// file holds go.
void kernel_tmpfs_snapshot_finish(KernelTmpFs *fs);
// An unlinked, writable anonymous regular file in tmpfs (used to restore unlinked open host files
// from a snapshot). Returns 0 on success or a negative Linux errno.
int kernel_tmpfs_unlinked_create(struct Instance *instance, const void *bytes, size_t size, uint32_t mode,
                                 unsigned flags, int64_t offset, GuestFdResource *out);

// Whether `resource` is an open file of a tmpfs: its mount's name, its inode, its offset and its
// open flags. 0, or -LINUX_ENOENT.
int kernel_tmpfs_file_identity(const GuestFdResource *resource, char *mount, size_t capacity, uint64_t *ino,
                               int64_t *offset, unsigned *open_flags);
// Opens node `ino` of `fs`, linked or not, as an open file with `open_flags` at `offset`: what a
// restore makes of a file kernel_tmpfs_file_identity described. 0 or a negative Linux errno.
int kernel_tmpfs_open_node(KernelTmpFs *fs, uint64_t ino, unsigned open_flags, int64_t offset, GuestFdResource *out);
// For a descriptor crossing to a new worker: promote a regular file or directory of the instance's tmpfs,
// and return 1 with its ID and optionally its mount name. 0 for another resource, or a negative errno.
int kernel_tmpfs_share_file(const GuestFdResource *resource, char *mount, size_t capacity, KernelObjectId *id);
// Builds the worker's wrapper for a description whose hold was reserved by fork_prepare.
int kernel_tmpfs_adopt_file(KernelTmpFs *fs, KernelObjectId id, GuestFdResource *out);
// Adopt directly from the instance store when the process has no view of the original mount.
int kernel_tmpfs_adopt_description(struct Instance *instance, KernelObjectId id, const char *mount, GuestFdResource *out);
// Install under the receiving process's FD lock and an outstanding SCM_RIGHTS receipt.
int kernel_tmpfs_install_right(struct Instance *instance, GuestFdTable *files, KernelObjectId id, unsigned fd_flags);
// The name `fs` was attached by ("/dev/shm"), which a snapshot records it by.
const char *kernel_tmpfs_name(const KernelTmpFs *fs);
// Marks `fs` as holding what the runtime supplies with a device (the GPU's drivers,
// core/fs/gpu_driver.h), which a snapshot does not save: its mount is recorded as supplied
// (KernelFsSnapshot.supplied), its files are not, and a process that holds one of them open or
// mapped is not saved. kernel_tmpfs_supplied says whether it is.
void kernel_tmpfs_supply(KernelTmpFs *fs);
int kernel_tmpfs_supplied(const KernelTmpFs *fs);
// Whether a mapping's identity (GuestRegion.object, KernelFileOps.memory_object) names a file of
// `fs`: 0 with its inode number, or -LINUX_ENOENT. What a snapshot records of a shared mapping.
int kernel_tmpfs_identity_ino(const KernelTmpFs *fs, uint64_t identity, uint64_t *ino);
// A host handle of node `ino`'s memory object in this process, holding at least `end` bytes, its
// size, and the identity a mapping of it has, for a restore to map: as KernelFileOps.memory_object
// does for an open file.
int kernel_tmpfs_node_object(KernelTmpFs *fs, uint64_t ino, uint64_t end, int64_t *handle, uint64_t *capacity,
                             uint64_t *identity);
int kernel_tmpfs_node_read(KernelTmpFs *fs, uint64_t ino, uint64_t offset, void *dst, size_t size);
// A read-only file `name` of the root directory that holds a 32-bit counter in the guest's byte order
// (little-endian): kernel_tmpfs_counter_add makes it with 0 unless the name is there already, and
// kernel_tmpfs_counter_advance adds 1 to it, seen at once by who has it open or mapped, when it is.
int kernel_tmpfs_counter_add(KernelTmpFs *fs, const char *name);
int kernel_tmpfs_counter_advance(KernelTmpFs *fs, const char *name);

#endif
