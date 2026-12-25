#ifndef ELF_RUNTIME_ROOTFS_H
#define ELF_RUNTIME_ROOTFS_H

// The guest's host directories, which the sandboxed worker reaches through its launcher.
//
// The worker cannot open files below a host directory itself, so the launcher holds each directory
// the guest sees as a DirFs (host/posix/dir_fs.h) and answers the worker's file system operations
// over the broker channel (process.h, WORKER_BROKER_FD). The worker mounts one proxy file system
// per launcher mount in its mount table (proxy_fs.h): core/ resolves every guest path, chooses the
// mount and hands the launcher a directory of that mount and a path below it, which the DirFs walks
// without leaving the mount. The launcher trusts nothing in a request: it checks that a directory
// the worker sends is inside the mount it names, and refuses to change a read-only mount.

#include "../../core/types.h"
#include "core/instance/run_spec.h"
#include "core/task/program.h"
#include "../../core/fd/owner.h"
#include "core/fd/files.h"
#include "../posix/dir_fs.h"
#include "personality/darwin/program.h"

#include <sys/stat.h>

#define ROOTFS_PATH_MAX KERNEL_PATH_MAX

// What a request asks. The file system queries are KernelFsOps calls (core/fs/fs.h) and the calls on
// an open file that the sandbox keeps from the worker.
enum RootfsQuery {
    ROOTFS_MOUNTS,   // flags: a mount's index; the reply says how many there are, and that one's prefix and flags
    ROOTFS_OPEN,     // node, path, flags (KOPEN_*), mode: the open file in the reply's descriptor
    ROOTFS_STAT,     // node, path, flags (nonzero: do not follow)
    ROOTFS_STATFS,   // node, path
    ROOTFS_READLINK, // node, path
    ROOTFS_MKDIR,    // node, path, mode
    ROOTFS_MKNOD,    // node, path, mode
    ROOTFS_UNLINK,   // node, path, flags (nonzero: a directory)
    ROOTFS_RENAME,   // node, path, second node, second path, flags (KERNEL_RENAME_*)
    ROOTFS_LINK,     // node, path, second node, second path, flags (nonzero: follow)
    ROOTFS_SYMLINK,  // node, path, second path (the target)
    ROOTFS_CHMOD,    // node, path, mode, flags (nonzero: do not follow)
    ROOTFS_TIMES,    // node, path, times, flags (nonzero: do not follow)
    ROOTFS_DESCRIBE, // node: its path inside the mount
    ROOTFS_LIST,     // node: a snapshot of its entries, as getdents64 records
    ROOTFS_CHMOD_FD, // node, which may be any open file of the mount, mode
    // KernelFsOps.open_whole and stat_whole (core/fd/files.c, "Whole paths"): as OPEN and STAT, a path
    // of several components walked in one call that follows no link; the reply's `outcome` says
    // when it is not the answer (KERNEL_FS_WALK) or names a link to follow (KERNEL_FS_LINK, its
    // target in the reply's path).
    ROOTFS_OPEN_WHOLE,
    ROOTFS_STAT_WHOLE,
    // KernelFsOps.lookup: node, path (one name), flags (nonzero: a directory comes back as the
    // reply's descriptor).
    ROOTFS_LOOKUP,
    // The metadata block of a file (core/fs/hostfs.h): RECORD_READ of node, path; RECORD_FD of node,
    // which may be any open file of the mount (a marker file the worker opened); RECORD_WRITE of
    // node, path, the request's owner (flags nonzero: remove it). CHOWN: node, path, the owner's uid
    // and gid, mode, flags (nonzero: do not follow).
    ROOTFS_RECORD_READ,
    ROOTFS_RECORD_FD,
    ROOTFS_RECORD_WRITE,
    ROOTFS_CHOWN,
    // KernelHostfsLower.create: node, path, mode (type and permissions), flags (KOPEN_*), the
    // request's owner (the record), stage. A regular file comes back as the reply's descriptor; the
    // reply's outcome is KERNEL_HOSTFS_STAGES when the launcher must stage and was not let.
    ROOTFS_CREATE,
    ROOTFS_ROOT_DEVICE_STATUS, // read-only boot volume query on the configured lower root
    ROOTFS_SET_DIR_ATTRIBUTE, // open upper directory node, attribute kind and value
    ROOTFS_CHOWN_FD, // open file node, guest owner and mode
    ROOTFS_TIMES_FD, // open file node and times
    ROOTFS_XATTR,    // node, paths[0]=path, paths[1]=name, mode=KernelXattrOperation, uid=nofollow, flags=cap/xflags
    ROOTFS_XATTR_FD, // open file node, paths[0]=name, mode=KernelXattrOperation, flags=cap/xflags
    ROOTFS_GETXATTR_FD, // open file node, attribute name and capacity
    ROOTFS_GETXATTR,    // dir node, path[0], attr path[1], capacity in flags, nofollow in mode
    ROOTFS_LISTXATTR,   // dir node, path[0], capacity in flags, nofollow in mode
    ROOTFS_SETXATTR,    // dir node, path[0], attr path[1], payload pipe in nodes[1], size in flags, nofollow|(xflags<<1) in mode
    ROOTFS_REMOVEXATTR, // dir node, path[0], attr path[1], nofollow in mode
    ROOTFS_MEASURE_PLATFORM_CODE, // Apple-signed executable from the lower root
    ROOTFS_VERIFY_PLATFORM_TEXT, // lower-root library descriptor, flags = file offset, mode = length
    ROOTFS_OVERLAY_STAT, // relative to the merged root, flags = overlay device, mode = KERNEL_TREE_* plus ROOTFS_TREE_REDIRECT
    ROOTFS_LIST_SMALL, // flags: capacity. Complete records inline or in a pipe, byte count in outcome
    ROOTFS_OVERLAY_OPEN_DIR, // lower-only directory, returns a node as LOOKUP does
    ROOTFS_OVERLAY_OPEN_READ, // lower directory or lower parent of a regular file
    ROOTFS_QUERY_COUNT,
};

// The launcher's mounts, in the order rootfs_config_from_spec makes them: the root, its upper layer
// (--upper) when there is one, /tmp, then each -v. The worker mounts each at its prefix, but an
// upper layer: it goes over the mount before it, which has the same prefix, as an overlay
// (core/fs/overlayfs.h).
enum { ROOT_MOUNT = 0, ROOTFS_MOUNT_MAX = 16 };
// The longest guest path a mount of the launcher's is at (ProxyFs.prefix, with its NUL): a mount
// table's (KernelMount.prefix).
enum { ROOTFS_PREFIX_MAX = KERNEL_MOUNT_PREFIX };
// What a mount is (RootfsMount.flags, and the ROOTFS_MOUNTS reply).
enum {
    ROOTFS_WRITABLE = 1u << 0,
    ROOTFS_IMMUTABLE = 1u << 1, // nothing changes it while the guest runs: the worker indexes it (core/fs/indexfs.h)
    ROOTFS_UPPER = 1u << 2,     // the writable layer over the mount before it
    ROOTFS_SCRATCH = 1u << 3,   // the launcher's own directory: a restore takes another (KernelFsSnapshot.rebind)
    ROOTFS_PACK = 1u << 4,      // a read-only ELFROOT3 rootfs pack (core/fs/imagefs.h), fd passed to worker
    ROOTFS_PACK_URL = 1u << 5,  // remote http(s):// ELFROOT3 rootfs pack URL (opened by worker via HTTP Range)
    ROOTFS_PINNED = 1u << 7,    // private local pack inherited from the launcher
    ROOTFS_EMPTY = 1u << 6,     // an empty in-memory tmpfs root (--root scratch / unnamed)
    ROOTFS_CACHE_TRUST = 1u << 8, // caller requested cache=trust
    ROOTFS_CACHE_NONE = 1u << 9,  // caller requested cache=none
};

// A directory of one launcher mount: a host descriptor of it, or -1 for the mount's root. The
// descriptor is borrowed for the request.
typedef struct {
    int fd;
    int mount;
} RootfsNode;

typedef struct {
    enum RootfsQuery query;
    RootfsNode nodes[2];
    const char *paths[2];
    uint64_t flags;
    uint32_t mode, uid, gid;
    KernelTimespec times[2];
    KernelOwner owner; // ROOTFS_RECORD_WRITE, ROOTFS_CHOWN (uid and gid), ROOTFS_CREATE
    int stage;         // ROOTFS_CREATE (KERNEL_HOSTFS_STAGE_*)
    const void *xattr_value; // ROOTFS_XATTR / ROOTFS_XATTR_FD (KXATTR_SET)
    size_t xattr_size;
} RootfsRequest;

enum { ROOTFS_TREE_REDIRECT = 8, ROOTFS_TREE_VOLUME = 16, ROOTFS_TREE_PARENT = 32, ROOTFS_TREE_OPEN_DIRECT = 64 };
enum { ROOTFS_LAYER_OPENED = 1u << 16, ROOTFS_LAYER_FLAGS_EXACT = 1u << 17 };

typedef struct {
    // A Linux errno, as a positive number; 0 on success.
    int error;
    // ROOTFS_OPEN_WHOLE and ROOTFS_STAT_WHOLE without an error: 0 for the answer, else
    // KERNEL_FS_WALK or KERNEL_FS_LINK (the link's target in `path`). ROOTFS_CREATE: 0, or
    // KERNEL_HOSTFS_STAGES.
    int outcome;
    // ROOTFS_OVERLAY_OPEN_*: 0 for upper layer, 1 for lower layer.
    uint32_t layer;
    union {
        KernelStat stat;
        struct { uint64_t device; size_t prefix; } volume;
        KernelStatfs statfs;
        uint64_t root_device_status;
        uint64_t xattr_size;
        struct {
            uint64_t size;
            unsigned char data[ROOTFS_PATH_MAX];
        } xattr;
        uint8_t code_digest[SHA256_DIGEST_BYTES];
        unsigned char records[ROOTFS_PATH_MAX];
        char path[ROOTFS_PATH_MAX]; // READLINK and DESCRIBE, NUL-terminated
        struct {
            int has; // 1 with `owner`, 0 when the file has none
            KernelOwner owner;
        } record; // RECORD_READ, RECORD_FD
        struct {
            unsigned count; // how many mounts there are
            unsigned flags; // the asked one's (ROOTFS_WRITABLE ...), when it is one
            char prefix[ROOTFS_PREFIX_MAX];
            char host_path[ROOTFS_PATH_MAX]; // backing host directory for unsandboxed direct DirFs
            DarwinBootCode boot_code;
        } mounts;
    };
} RootfsReply;

// The host errno of a negative Linux errno from a path lookup, for the callers that speak the
// host's errnos. Linux and Darwin share the numbers up to ERANGE.
int rootfs_host_error(int error);

// One nonblocking transfer, with only the read end passed to the peer.
int rootfs_payload_pipe(const void *first, size_t length, const void *second, size_t extra);
int rootfs_read_payload(int fd, void *buffer, size_t size);
// Temporary seekable file holding `size` bytes of `buffer`, returning its fd or -1.
int rootfs_payload_file(const void *buffer, size_t size);

// ---- The worker's side --------------------------------------------------------------------------

// Sends `request` on `channel` and waits for the reply; a descriptor the reply carries is put in
// *file, -1 when there is none. Returns reply->error, or the error of the channel itself in the
// query's convention. A channel of -1 answers ENOENT: a worker without a root file system.
int rootfs_call(int channel, const RootfsRequest *request, RootfsReply *reply, int *file);

// ---- The launcher's side ------------------------------------------------------------------------

typedef struct InstanceJobs InstanceJobs;

typedef struct {
    char prefix[ROOTFS_PREFIX_MAX]; // where the guest sees it
    unsigned flags;                 // ROOTFS_WRITABLE ...
    DirFs dir;
    int pack_fd;                    // open pack file descriptor when ROOTFS_PACK is set, else -1
} RootfsMount;

typedef struct {
    RootfsMount mounts[ROOTFS_MOUNT_MAX];
    unsigned count;
    DarwinBootCode boot_code;
    char scratch[64]; // broker-owned mounts, removed at teardown
} Rootfs;

// What an instance's guest sees of the host's directories: each host directory, where, and how.
// /tmp is not one of them: rootfs_init adds it.
typedef struct {
    struct {
        const char *host, *guest;
        unsigned flags; // ROOTFS_WRITABLE, ROOTFS_IMMUTABLE, ROOTFS_UPPER
    } mounts[ROOTFS_MOUNT_MAX - 1];
    unsigned count;
    int boot_darwin;
    int external_darwin_root;
    int pinned_pack;
} RootfsConfig;
// The host directories of `spec` (--root, --upper, -v) as a Darwin instance holds them. 0, or
// EINVAL with why in `message`.
int rootfs_config_from_spec(const RunSpec *spec, RootfsConfig *config, char *message, size_t capacity);

// Opens the directories of `config`, and /tmp after the root and its upper layer. A supplied
// scratch directory belongs to the launcher. Otherwise the broker creates and removes its own
// scratch directory. Returns 0, or -1 with errno set.
int rootfs_init(Rootfs *fs, const RootfsConfig *config, const char *scratch_directory);
int rootfs_boot_darwin(Rootfs *fs, const char *root);
unsigned rootfs_darwin_sandbox_schema(const Rootfs *fs);
void rootfs_destroy(Rootfs *fs);

// Answers the file system queries; `nodes` are checked already. Returns 0 or a negative Linux errno.
int rootfs_answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file);
// Whether directory `node` is one of mount node.mount, as rootfs_answer needs of the nodes it is
// given. Returns 0 or a negative Linux errno.
int rootfs_check_node(const Rootfs *fs, RootfsNode node);
// Answers one request waiting on `channel`: a file system query, or a job call (instance_jobs.h).
// If `attached` is non-NULL and the worker sent a persistent direct-channel attach request, sets
// `*attached` to the accepted socket fd (caller owns it and serves it via rootfs_serve_direct).
int rootfs_serve_one(const Rootfs *fs, int channel, InstanceJobs *jobs, int *attached);
void rootfs_serve(const Rootfs *fs, int channel, InstanceJobs *jobs);
// Answers one request on a persistent direct worker channel (no per-call reply socketpair).
// Returns 1 if a request was served, 0 if none is waiting (EAGAIN), or -1 on EOF/error.
int rootfs_serve_direct(const Rootfs *fs, int channel);

#endif
