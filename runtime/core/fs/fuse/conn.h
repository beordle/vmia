#ifndef ELF_RUNTIME_CORE_FS_FUSE_CONN_H
#define ELF_RUNTIME_CORE_FS_FUSE_CONN_H

// A FUSE connection (refactor/12-fuse.md, section 6): the protocol between the kernel and a
// daemon, on top of one instance channel (core/instance/channel.h). It knows nothing of paths, file
// systems, devfs or descriptors.
//
// The connection's state is the channel's user record, in the instance's shared memory: INIT's
// outcome, the next unique id, the opcodes the daemon answered ENOSYS, a generation that the
// daemon's invalidations move, and the passthrough backing files. The open files of every FUSE
// mount (fh, offset, who holds them) are records of KernelFuseShared beside it, so that fork
// shares them as Linux shares an open file description, and RELEASE goes out once.
//
// Clients (core/fs/fuse/fusefs.c) make requests; the daemon side (core/fs/fuse/dev.c, /dev/fuse)
// reads them and writes replies. Every operation returns a value, or a negative Linux errno.

#include "core/host_sync.h"
#include "core/instance/channel.h"
#include "wire.h"

#include <stddef.h>
#include <stdint.h>

struct Instance;
struct KernelTask;

enum {
    KERNEL_FUSE_CONN_NEW = 0, // INIT not answered yet
    KERNEL_FUSE_CONN_READY,
    KERNEL_FUSE_CONN_FAILED,  // INIT answered with an error or a protocol we do not speak
};

typedef struct {
    int32_t id;    // 0: free
    int32_t owner; // the daemon process that registered it
    int64_t hold;  // the broker's hold of the backing file (Instance.hold_handle)
} KernelFuseBacking;

// The connection's record (KernelChannel.user).
typedef struct {
    uint32_t state;
    uint32_t minor;          // the daemon's protocol minor
    uint64_t flags;          // negotiated INIT flags (flags | flags2 << 32)
    uint32_t max_write, max_read, max_readahead, time_gran;
    uint32_t max_stack_depth;
    uint32_t mounts;         // mounts made with it
    uint64_t next_unique;
    uint64_t init_unique;
    uint64_t enosys;         // bit n: opcode n was answered ENOSYS (opcodes below 64)
    // The caches of every process check these (kernel_fuse_conn_generation): `names` moves when a
    // name goes or changes what it names (UNLINK, RMDIR, RENAME, and the daemon's invalidations),
    // `attributes` when a file's attributes change (WRITE, SETATTR, ...). Linux has one cache, so
    // what one process changes another sees at once; the processes here have one each, kept
    // coherent through these.
    uint32_t names;
    uint32_t attributes;
    uint32_t no_interrupt;   // INTERRUPT was answered ENOSYS
    uint32_t passthrough;    // INIT agreed on FUSE_PASSTHROUGH
    int32_t last_backing;
    uint32_t reserved;
    KernelFuseBacking backing[KERNEL_FUSE_BACKING];
} KernelFuseConnRecord;

_Static_assert(sizeof(KernelFuseConnRecord) <= KERNEL_CHANNEL_USER, "the record fits the channel's user area");

// An open file of a FUSE mount, shared by the processes that hold it: one hold per open file
// description in a process (fork adds the child's), given back by close, or for a process that
// ended without closing, by kernel_fuse_process_gone. The last one sends RELEASE.
typedef struct {
    uint32_t channel; // 0: free
    uint32_t directory;
    struct {
        int32_t pid;
        uint32_t count;
    } holders[KERNEL_FUSE_FILE_HOLDERS];
    uint64_t fh;
    uint64_t nodeid;
    int64_t offset;
    uint32_t open_flags;    // FOPEN_*
    uint32_t daemon_flags;  // the open flags as the daemon reads them (its architecture's O_*)
    int32_t backing_id;     // FOPEN_PASSTHROUGH: the backing file, else 0
    uint32_t no_release;    // opened without OPEN/OPENDIR (ENOSYS): no RELEASE either
} KernelFuseFile;

typedef struct KernelFuseShared {
    KernelFuseFile files[KERNEL_FUSE_FILES];
} KernelFuseShared;

// The opens of the device in a process (Instance.fuse_devices; core/fs/fuse/dev.h), which the listener of its view of
// the instance's channels looks through (kernel_channel_listen): the processes that view serves
// share them, as they share the listener.
typedef struct KernelFuseDevices {
    KernelMutex lock;
    struct FuseDevice *first;
} KernelFuseDevices;

// A process's handle on one connection.
typedef struct {
    struct Instance *instance;
    KernelChannels *channels;
    KernelFuseShared *shared;
    uint32_t channel;
} KernelFuseConn;

// The instance's FUSE state (-ENODEV for no instance).
int kernel_fuse_conn_view(struct Instance *instance, uint32_t channel, KernelFuseConn *out);

// ---- The daemon side ----------------------------------------------------------------------------

// A new connection, held by the calling process (open of /dev/fuse): its channel, or -ENFILE.
int64_t kernel_fuse_conn_open(struct Instance *instance);
// What fork, dup and FUSE_DEV_IOC_CLONE do to the holds of the calling process.
int kernel_fuse_conn_hold(KernelFuseConn *conn);
void kernel_fuse_conn_release(KernelFuseConn *conn);
// read(2) of /dev/fuse: the next request. `capacity` must hold the largest request (-EINVAL).
int64_t kernel_fuse_conn_read(KernelFuseConn *conn, void *buffer, size_t capacity, int nonblock,
                              struct KernelTask *task);
// write(2) of /dev/fuse: a reply or a notification. Returns `length`, -EINVAL for a malformed
// message, -ENOENT for a reply to no request.
int64_t kernel_fuse_conn_write(KernelFuseConn *conn, const void *buffer, size_t length);
int kernel_fuse_conn_ready(KernelFuseConn *conn);
// FUSE_DEV_IOC_BACKING_OPEN of a host file whose handle in the calling process is `handle`, which
// the instance's broker holds from then on (Instance.hold_handle, the same hold a host file in
// flight in an AF_UNIX socket is): the backing id, or -EOPNOTSUPP when the instance cannot hold
// handles (passthrough is not offered at all), -EPERM when the daemon did not agree to it,
// -ENOMEM when the table is full, or the hold's error. BACKING_CLOSE releases the hold: 0, -EPERM
// likewise, -ENOENT for an id not registered. Clients fetch a backing file with
// Instance.fetch_handle. A connection's end (its last /dev/fuse holder closed or gone) releases
// the holds it still has.
int kernel_fuse_backing_open(KernelFuseConn *conn, int64_t handle);
int kernel_fuse_backing_close(KernelFuseConn *conn, int32_t id);

// ---- The mount ----------------------------------------------------------------------------------

// The mount takes the connection: -EINVAL when it is mounted already or aborted. Queues INIT,
// whose reply the daemon's write delivers (mount does not wait: the daemon reads INIT after
// mount returns).
int kernel_fuse_conn_mount(KernelFuseConn *conn, uint32_t max_read);
// A bind mount shares the initialized connection and keeps it mounted until its last bind goes.
int kernel_fuse_conn_bind(KernelFuseConn *conn);
// umount: sends DESTROY (when INIT succeeded) and waits for its reply, shuts the daemon's
// side (its reads answer ENODEV) and gives the mount's reference back.
void kernel_fuse_conn_unmount(KernelFuseConn *conn);
void kernel_fuse_conn_abort(KernelFuseConn *conn);

// ---- Clients ------------------------------------------------------------------------------------

// A request and its reply: `parts` after the header, and the reply's body (after the out
// header) copied to `out`, at most `capacity` bytes. Waits for INIT first. Returns the body's
// length, or the daemon's error, -ENOTCONN once the connection is aborted, -ENOSYS for an opcode
// the daemon answered ENOSYS before (without asking again), -EINTR for a signal before the
// daemon read it.
int64_t kernel_fuse_request(KernelFuseConn *conn, uint32_t opcode, uint64_t nodeid, const KernelChannelPart *parts,
                            size_t count, void *out, size_t capacity);
// FORGET: no reply.
void kernel_fuse_forget(KernelFuseConn *conn, uint64_t nodeid, uint64_t nlookup);
// What INIT agreed: copies the record. 0, or -ENOTCONN.
int kernel_fuse_conn_record(KernelFuseConn *conn, KernelFuseConnRecord *out);
// The generations caches are made under (KernelFuseConnRecord.names and .attributes); a cache
// made under older ones is stale. 0, or -ENOTCONN once the connection is aborted.
int kernel_fuse_conn_generation(KernelFuseConn *conn, uint32_t *names, uint32_t *attributes);
// What a request that succeeded changed, for every process's caches: names (1) or only
// attributes (0).
void kernel_fuse_conn_changed(KernelFuseConn *conn, int names);
// The backing file `id` registered: its owner and handle. 0 or -ENOENT.
int kernel_fuse_backing_get(KernelFuseConn *conn, int32_t id, KernelFuseBacking *out);

// Open file records. `file` names a record (an index + 1). New: held once by the calling process;
// -ENFILE when every record is in use.
int kernel_fuse_file_new(KernelFuseConn *conn, const KernelFuseFile *file);
// One more hold by the calling process (a fork child's): 0, or -ENFILE past
// KERNEL_FUSE_FILE_HOLDERS processes.
int kernel_fuse_file_hold(KernelFuseConn *conn, int file);
// Gives back a hold of the calling process. The last one sends RELEASE (or RELEASEDIR), without
// waiting for its reply, and FORGETs the open file's lookup of its node.
void kernel_fuse_file_release(KernelFuseConn *conn, int file);
KernelFuseFile kernel_fuse_file_get(KernelFuseConn *conn, int file);
void kernel_fuse_file_set_offset(KernelFuseConn *conn, int file, int64_t offset);

// Process `pid` ended (kernel_instance_process_gone): its holds of FUSE open files go, as its
// close would have given them back.
void kernel_fuse_process_gone(struct Instance *instance, int32_t pid);

#endif
