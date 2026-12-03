#ifndef ELF_RUNTIME_CORE_FS_FUSE_CONN_H
#define ELF_RUNTIME_CORE_FS_FUSE_CONN_H

// A FUSE connection (refactor/12-fuse.md, section 6): the protocol between the kernel and a
// daemon, on top of one instance channel (core/channel.h). It knows nothing of paths, file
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

#include "../../channel.h"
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
    int32_t id;     // 0: free
    int32_t owner;  // the daemon process that registered it
    int64_t handle; // the backing file's host handle in the owner's process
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
    uint32_t invalidation;   // moves with each invalidation the daemon sends
    uint32_t no_interrupt;   // INTERRUPT was answered ENOSYS
    uint32_t passthrough;    // INIT agreed on FUSE_PASSTHROUGH
    int32_t last_backing;
    KernelFuseBacking backing[KERNEL_FUSE_BACKING];
} KernelFuseConnRecord;

_Static_assert(sizeof(KernelFuseConnRecord) <= KERNEL_CHANNEL_USER, "the record fits the channel's user area");

// An open file of a FUSE mount, shared by the processes that hold it.
typedef struct {
    uint32_t channel; // 0: free
    uint32_t holds;   // descriptions in processes: one per process that has it open
    uint64_t fh;
    uint64_t nodeid;
    int64_t offset;
    uint32_t open_flags; // FOPEN_*
    uint32_t kflags;     // KOPEN_*, as opened
    int32_t backing_id;  // FOPEN_PASSTHROUGH: the backing file, else 0
    uint32_t directory;
    uint32_t no_release; // opened without OPEN/OPENDIR (ENOSYS): no RELEASE either
    uint32_t reserved;
} KernelFuseFile;

typedef struct KernelFuseShared {
    KernelFuseFile files[KERNEL_FUSE_FILES];
} KernelFuseShared;

// A process's handle on one connection.
typedef struct {
    struct Instance *instance;
    KernelChannels *channels;
    KernelFuseShared *shared;
    uint32_t channel;
} KernelFuseConn;

// The instance's FUSE state, or -ENODEV when the instance has none (no shared memory).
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
// FUSE_DEV_IOC_BACKING_OPEN of a host file whose handle in the calling process is `handle`: the
// backing id, or -EOPNOTSUPP when passthrough was not agreed (it is offered only when the
// instance can import handles, Instance.import_handle), -ENOMEM when the table is full.
int kernel_fuse_backing_open(KernelFuseConn *conn, int64_t handle);
int kernel_fuse_backing_close(KernelFuseConn *conn, int32_t id);

// ---- The mount ----------------------------------------------------------------------------------

// The mount takes the connection: -EINVAL when it is mounted already or aborted. Queues INIT,
// whose reply the daemon's write delivers (mount does not wait: the daemon reads INIT after
// mount returns).
int kernel_fuse_conn_mount(KernelFuseConn *conn, uint32_t max_read);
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
// The invalidation generation (caches made under an older one are stale).
uint32_t kernel_fuse_conn_generation(KernelFuseConn *conn);
// The backing file `id` registered: its owner and handle. 0 or -ENOENT.
int kernel_fuse_backing_get(KernelFuseConn *conn, int32_t id, KernelFuseBacking *out);

// Open file records. `file` names a record (an index + 1). New: holds 1.
int kernel_fuse_file_new(KernelFuseConn *conn, const KernelFuseFile *file);
void kernel_fuse_file_hold(KernelFuseConn *conn, int file);
// Gives back a hold: returns 1 when it was the last (the caller sends RELEASE), copying the record.
int kernel_fuse_file_release(KernelFuseConn *conn, int file, KernelFuseFile *out);
KernelFuseFile kernel_fuse_file_get(KernelFuseConn *conn, int file);
void kernel_fuse_file_set_offset(KernelFuseConn *conn, int file, int64_t offset);

#endif
