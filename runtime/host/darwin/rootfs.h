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
#include "core/task/program.h"
#include "../posix/dir_fs.h"

#include <sys/stat.h>

#define ROOTFS_PATH_MAX KERNEL_PATH_MAX

// What a request asks. The file system queries are KernelFsOps calls (core/fs/fs.h) and the calls on
// an open file that the sandbox keeps from the worker; the socket queries serve the guest's Unix
// socket names (local_namespace.h).
enum RootfsQuery {
    ROOTFS_MOUNTS,   // which mounts exist, which of them are writable, which immutable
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
    ROOTFS_SOCKET_BIND,    // node, path, the socket
    ROOTFS_SOCKET_CONNECT, // node, path, the socket
    ROOTFS_SOCKET_UNLINK,  // node, path
    ROOTFS_SOCKET_NAME,    // path: the host path a guest socket is bound to
    ROOTFS_SOCKET_BIND_INODE,    // guest sockaddr, inode key, socket
    ROOTFS_SOCKET_CONNECT_INODE, // guest sockaddr, inode key, socket
    ROOTFS_LOOKUP,   // one component and, if requested, an owned directory node
    ROOTFS_ROOT_DEVICE_STATUS, // read-only boot volume query on the configured lower root
    ROOTFS_CHOWN,    // node, path, guest owner, mode, flags (nonzero: do not follow)
    ROOTFS_SET_DIR_ATTRIBUTE, // open upper directory node, attribute kind and value
    ROOTFS_CHOWN_FD, // open file node, guest owner and mode
    ROOTFS_TIMES_FD, // open file node and times
    ROOTFS_GETXATTR_FD, // open file node, attribute name and capacity
    ROOTFS_MEASURE_PLATFORM_CODE, // Apple-signed executable from the lower root
    ROOTFS_VERIFY_PLATFORM_TEXT, // lower-root library descriptor, flags = file offset, mode = length
    ROOTFS_QUERY_COUNT,
};

enum { ROOT_MOUNT, HOME_MOUNT, TMP_MOUNT, ROOT_UPPER_MOUNT, ROOTFS_MOUNT_COUNT };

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
    int socket; // ROOTFS_SOCKET_BIND and ROOTFS_SOCKET_CONNECT; -1 otherwise
} RootfsRequest;

typedef struct {
    // A Linux errno for the file system queries, a host errno for the socket queries (socket.c
    // translates those itself), as a positive number; 0 on success.
    int error;
    union {
        KernelStat stat;
        KernelStatfs statfs;
        uint64_t root_device_status;
        uint64_t xattr_size;
        uint8_t code_digest[SHA256_DIGEST_BYTES];
        char path[ROOTFS_PATH_MAX]; // READLINK, DESCRIBE and SOCKET_NAME, NUL-terminated
        struct {
            unsigned present, writable, immutable; // one bit per mount
            DarwinBootCode boot_code;
        } mounts;
    };
} RootfsReply;

// The host errno of a negative Linux errno from a path lookup, for the socket queries and the other
// callers that speak the host's errnos. Linux and Darwin share the numbers up to ERANGE.
int rootfs_host_error(int error);

// ---- The worker's side --------------------------------------------------------------------------

// Sends `request` on `channel` and waits for the reply; a descriptor the reply carries is put in
// *file, -1 when there is none. Returns reply->error, or the error of the channel itself in the
// query's convention. A channel of -1 answers ENOENT: a worker without a root file system.
int rootfs_call(int channel, const RootfsRequest *request, RootfsReply *reply, int *file);

// ---- The launcher's side ------------------------------------------------------------------------

typedef struct LocalNamespace LocalNamespace;
typedef struct InstanceJobs InstanceJobs;

typedef struct {
    const char *prefix; // where the guest sees it
    DirFs dir;
    int present, writable;
    int immutable; // nothing changes it while the guest runs: the worker indexes it (core/fs/indexfs.h)
} RootfsMount;

typedef struct {
    RootfsMount mounts[ROOTFS_MOUNT_COUNT];
    DarwinBootCode boot_code;
    char scratch[64]; // broker-owned mounts, removed at teardown
} Rootfs;

// Mount the guest root, optional /root, and in an instance, /tmp. ELFRUN_ROOT_UPPER names a
// writable directory over the read-only root. A supplied scratch directory
// belongs to the launcher. Otherwise the broker creates and removes its own scratch directory.
// The root is writable only with ELFRUN_WRITABLE_ROOT=1; with
// ELFRUN_ROOT_CACHE=immutable instead, nothing changes it while the guest runs. Returns 0, or
// -1 with errno set.
int rootfs_init(Rootfs *fs, const char *root, const char *home, int instance, const char *scratch_directory);
int rootfs_boot_darwin(Rootfs *fs, const char *root);
unsigned rootfs_darwin_sandbox_schema(const Rootfs *fs);
void rootfs_destroy(Rootfs *fs);

// Answers the file system queries; `nodes` are checked already. Returns 0 or a negative Linux errno.
int rootfs_answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file);
// Whether directory `node` is one of mount node.mount, as rootfs_answer needs of the nodes it is
// given. Returns 0 or a negative Linux errno.
int rootfs_check_node(const Rootfs *fs, RootfsNode node);
// The guest path a socket at `path` below `node` is known by: its parent directory as the mount
// resolves it, and its name. Returns 0 or a host errno.
int rootfs_socket_key(const Rootfs *fs, RootfsNode node, const char *path, char key[ROOTFS_PATH_MAX]);
// Whether something is at `path` below `node`, not following a final symbolic link. Returns 0 or
// a host errno.
int rootfs_exists(const Rootfs *fs, RootfsNode node, const char *path);

// Answers one request waiting on `channel`: a file system or socket query, or a job call
// (instance_jobs.h).
void rootfs_serve(const Rootfs *fs, int channel, LocalNamespace *local, InstanceJobs *jobs);

#endif
