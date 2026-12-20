// AF_UNIX sockets as the guest sees them (unix_socket.h; refactor/14-unix-sockets.md).
//
// An open file is a UnixFile: the endpoint's reference and the description's status flags. The
// process keeps one KernelUnixLocal per endpoint it has open files of, with the wake watch its
// waiters sleep on (core/event/wake.h). Every call that may wait tries, and on -EAGAIN subscribes, arms
// and tries again before it sleeps with the process's locks released; guest memory is checked
// again on every try, since another thread may have unmapped it meanwhile.

#include "unix_socket.h"
#include "../linux_errno.h"
#include "core/fd/fasync.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "core/task/shared_file.h"
#include "core/fd/sys_file.h"
#include "core/fs/tmpfs.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/event/epoll.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/event/shared_pipe.h"
#include "core/net/socket.h"
#include "core/net/transport_wait.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/task/call_memory.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/types.h"

#include <stdlib.h>
#include <string.h>

enum {
    LINUX_AF_UNIX = 1,
    LINUX_SOL_SOCKET = 1,
    LINUX_SCM_RIGHTS = 1,
    LINUX_SCM_CREDENTIALS = 2,
    LINUX_SOCK_RAW = 3,
    LINUX_SOCK_TYPE_FLAGS = GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC,
    LINUX_MSG_OOB = 0x1, LINUX_MSG_PEEK = 0x2, LINUX_MSG_CTRUNC = 0x8, LINUX_MSG_TRUNC = 0x20, LINUX_MSG_DONTWAIT = 0x40, LINUX_MSG_WAITALL = 0x100,
    LINUX_MSG_ERRQUEUE = 0x2000, LINUX_MSG_NOSIGNAL = 0x4000, LINUX_MSG_CMSG_CLOEXEC = 0x40000000,
    // Socket options of SOL_SOCKET (asm-generic, which x86-64 and AArch64 share).
    LINUX_SO_DEBUG = 1, LINUX_SO_REUSEADDR = 2, LINUX_SO_TYPE = 3, LINUX_SO_ERROR = 4, LINUX_SO_DONTROUTE = 5, LINUX_SO_BROADCAST = 6, LINUX_SO_SNDBUF = 7, LINUX_SO_RCVBUF = 8,
    LINUX_SO_KEEPALIVE = 9, LINUX_SO_OOBINLINE = 10, LINUX_SO_NO_CHECK = 11, LINUX_SO_PRIORITY = 12, LINUX_SO_REUSEPORT = 15, LINUX_SO_PASSCRED = 16,
    LINUX_SO_PEERCRED = 17,
    LINUX_SO_ACCEPTCONN = 30, LINUX_SO_SNDBUFFORCE = 32, LINUX_SO_RCVBUFFORCE = 33,
    CAP_NET_ADMIN = 12,
    CMSG_HEADER = 16, // struct cmsghdr on a 64-bit guest
    CMSG_CREDENTIALS_LENGTH = CMSG_HEADER + sizeof(KernelUnixCredentials),
    SOCKADDR_UN = 2 + KERNEL_UNIX_PATH,
    MODE_TYPE = 0170000,
    MODE_SOCKET = 0140000,
};

struct KernelUnixLocal {
    struct KernelUnixLocal *next;
    uint32_t ref;
    unsigned count; // open files of it in this process
    KernelWakeWatch watch;
};
typedef struct KernelUnixLocal UnixLocal;

typedef struct {
    KernelUnix *view;
    UnixLocal *local;
    uint32_t ref;
    unsigned type;
    _Atomic unsigned flags; // KOPEN_ status flags: KOPEN_RDWR, KOPEN_NONBLOCK
} UnixFile;

static const KernelFileOps unix_file_ops;

static size_t cmsg_align(size_t length) { return (length + 7) & ~(size_t)7; }

static size_t cmsg_space_used(size_t length, uint64_t available) {
    size_t aligned = cmsg_align(length);
    return aligned < available ? aligned : (size_t)available;
}

// ---- The process's entries ----------------------------------------------------------------------

static UnixLocal *local_get(KernelUnix *view, uint32_t ref) {
    kernel_mutex_lock(&view->locals_lock);
    UnixLocal *local = view->locals;
    while (local && local->ref != ref) local = local->next;
    if (local) {
        ++local->count;
    } else if ((local = calloc(1, sizeof(*local)))) {
        local->ref = ref;
        local->count = 1;
        kernel_wake_watch(view->wake, &local->watch, kernel_unix_point(view, ref));
        local->next = view->locals;
        view->locals = local;
    }
    kernel_mutex_unlock(&view->locals_lock);
    return local;
}

static void local_put(KernelUnix *view, UnixLocal *local) {
    kernel_mutex_lock(&view->locals_lock);
    int last = !--local->count;
    if (last) {
        UnixLocal **link = &view->locals;
        while (*link != local) link = &(*link)->next;
        *link = local->next;
    }
    kernel_mutex_unlock(&view->locals_lock);
    if (!last) return;
    kernel_wake_unwatch(view->wake, &local->watch);
    free(local);
}

void kernel_unix_forked(KernelUnix *view) { kernel_mutex_init(&view->locals_lock); }

// An open file of `ref`, which this process holds once more for it.
static int make_file(KernelUnix *view, uint32_t ref, unsigned open_flags, GuestFdResource *out) {
    UnixFile *file = calloc(1, sizeof(*file));
    UnixLocal *local = file ? local_get(view, ref) : NULL;
    if (!local) {
        free(file);
        return -LINUX_ENOMEM;
    }
    *file = (UnixFile){.view = view, .local = local, .ref = ref, .type = kernel_unix_type(view, ref)};
    atomic_store(&file->flags, KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK));
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &unix_file_ops};
    return 0;
}

// make_file and a descriptor; the hold goes again on failure.
static int install(KernelUnix *view, GuestFdTable *files, uint32_t ref, unsigned open_flags, int cloexec) {
    GuestFdResource resource;
    int error = make_file(view, ref, open_flags, &resource);
    if (error) {
        kernel_unix_drop(view, ref, view->table->self);
        return error;
    }
    return guest_fd_add(files, resource, cloexec ? GUEST_FD_CLOEXEC : 0);
}

int kernel_unix_install_right(KernelUnix *view, GuestFdTable *files, uint32_t ref, unsigned open_flags,
                              int cloexec) {
    int error = kernel_unix_hold(view, ref, view->table->self);
    return error ? error : install(view, files, ref, open_flags, cloexec);
}

int kernel_unix_file(const GuestFdResource *resource, uint32_t *ref, unsigned *open_flags) {
    if (!resource || resource->ops != &unix_file_ops) return 0;
    UnixFile *file = resource->metadata;
    if (ref) *ref = file->ref;
    if (open_flags) *open_flags = atomic_load(&file->flags);
    return 1;
}

int kernel_unix_is_dgram(const GuestFdResource *resource) {
    if (!resource || resource->ops != &unix_file_ops) return 0;
    const UnixFile *file = resource->metadata;
    return file->type == KERNEL_UNIX_DGRAM;
}

int kernel_unix_file_adopt(KernelUnix *view, uint32_t ref, unsigned open_flags, GuestFdResource *out) {
    return make_file(view, ref, open_flags, out);
}

// ---- Waiting ------------------------------------------------------------------------------------

// One try of an operation: its result, or -EAGAIN with *wait the endpoint whose wake point tells
// when to try again (core/net/transport_wait.h).
typedef int64_t (*Attempt)(UnixFile *file, void *context, uint32_t *wait);
typedef KernelTransportParkable Parkable;

typedef struct {
    UnixFile *file;
    Attempt attempt;
    void *context;
    Parkable parkable;
} Waiting;

static int64_t attempt_of(void *context, uint32_t *wait) {
    Waiting *waiting = context;
    return waiting->attempt(waiting->file, waiting->context, wait);
}

static int parkable_of(void *context) {
    Waiting *waiting = context;
    return waiting->parkable(waiting->context);
}

// Tries until completion, an error, a signal, or the socket's deadline. The caller decides
// whether any transferred bytes take precedence over a wait error. Where the call may park, it
// parks rather than sleeps (`parkable` says whether it can now), and runs again from the start,
// its deadline the one it began with.
static int64_t wait_for(UnixFile *file, int nonblock, KernelTimeval timeout, uint32_t interest, Attempt attempt,
                        void *context, Parkable parkable) {
    Waiting waiting = {file, attempt, context, parkable};
    KernelTransportWaiter waiter = {file->view, file->ref, &file->local->watch};
    return kernel_transport_wait(&waiter, nonblock, timeout, interest, attempt_of, &waiting,
                                 parkable ? parkable_of : NULL);
}

static KernelTimeval timeout_of(UnixFile *file, int writing) {
    KernelTimeval value = {0};
    kernel_unix_timeout(file->view, file->ref, writing, NULL, &value);
    return value;
}

// ---- Moving bytes -------------------------------------------------------------------------------

// What a send or receive works on: guest vectors (checked on each try) or one host buffer.
typedef struct {
    const GuestMemory *memory; // NULL: `buffer`
    const GuestIOVec *vectors;
    size_t count;
    void *buffer;
    size_t total;
    size_t done;      // what earlier tries moved
    size_t receive_target;
    unsigned flags;   // MSG_*
    const KernelUnixName *to;
    const KernelUnixRight *rights;
    unsigned right_count;
    int rights_sent;   // they went with the first bytes, in this run or one before it parked
    int rights_handed; // this run's references of them went with the message
    const KernelUnixCredentials *given; // a send's own SCM_CREDENTIALS, else NULL
    KernelUnixRight *received; // a receive's files
    unsigned capacity;
    KernelUnixReceived info;
    KernelUnixIovec host[64];
    unsigned nofile; // a send's RLIMIT_NOFILE, which its user's files in flight may not exceed
} Transfer;

// The host memory of what is left of the transfer, `done` bytes in, as at most 64 pieces.
static int host_vectors(Transfer *transfer, int writing, size_t *count, size_t *total) {
    size_t skip = transfer->done, pieces = 0, bytes = 0;
    size_t remaining = transfer->total - transfer->done;
    if (!transfer->memory) {
        transfer->host[0] = (KernelUnixIovec){(char *)transfer->buffer + transfer->done, remaining};
        *count = 1;
        *total = remaining;
        return 0;
    }
    unsigned access = writing ? GUEST_READ : GUEST_WRITE;
    for (size_t index = 0; index < transfer->count && pieces < 64; ++index) {
        uint64_t length = transfer->vectors[index].length;
        if (skip >= length) {
            skip -= (size_t)length;
            continue;
        }
        uint64_t base = transfer->vectors[index].base.value + skip;
        length -= skip;
        skip = 0;
        if (length > remaining - bytes) length = remaining - bytes;
        if (!length) continue;
        if (guest_memory_prefix(transfer->memory, (GuestAddress){base}, (size_t)length, access) != length)
            return -LINUX_EFAULT;
        // One host vector a piece of it that lies on the host in one piece.
        for (uint64_t at = 0; at < length && pieces < 64;) {
            size_t piece = guest_memory_piece(transfer->memory, base + at, (size_t)(length - at));
            transfer->host[pieces++] = (KernelUnixIovec){guest_memory_data(transfer->memory, base + at), piece};
            bytes += piece;
            at += piece;
        }
    }
    *count = pieces;
    *total = bytes;
    return 0;
}

static int64_t try_send(UnixFile *file, void *context, uint32_t *wait) {
    Transfer *transfer = context;
    size_t count, total;
    int error = host_vectors(transfer, 1, &count, &total);
    if (error) return error;
    KernelUnixSendIdentity identity = {.claimed = transfer->given};
    kernel_unix_credentials(&identity.sender, 1);
    int with_rights = !transfer->rights_sent && transfer->right_count;
    int64_t result = kernel_unix_send(file->view, file->ref, transfer->to, transfer->host, count, total,
                                      with_rights ? transfer->rights : NULL, with_rights ? transfer->right_count : 0,
                                      &identity, transfer->nofile, wait);
    if (result >= 0 && with_rights && (result > 0 || file->type != KERNEL_UNIX_STREAM))
        transfer->rights_sent = transfer->rights_handed = 1;
    if (result > 0 && file->type == KERNEL_UNIX_STREAM) {
        transfer->done += (size_t)result;
        // A blocking stream send sends it all: the rest waits for room.
        if (transfer->done < transfer->total && !(transfer->flags & LINUX_MSG_DONTWAIT)) return -LINUX_EAGAIN;
        return (int64_t)transfer->done;
    }
    if (result == -LINUX_EAGAIN && transfer->done) return -LINUX_EAGAIN;
    return result;
}

// A send that waits for room parks with what it sent, and goes on from there when it runs again
// (send_resumed).
static int send_parkable(void *context) {
    const Transfer *transfer = context;
    kernel_park_progress(kernel_current, (int64_t)transfer->done);
    return 1;
}

// What a send that parked had sent: its rights went with its first bytes.
static size_t send_resumed(void) {
    int64_t done = kernel_park_redo(kernel_current);
    return done > 0 ? (size_t)done : 0;
}

// A send of `transfer`: what it returns, with SIGPIPE for EPIPE unless MSG_NOSIGNAL.
static int64_t send_transfer(UnixFile *file, Transfer *transfer, int nonblock) {
    if ((transfer->done = send_resumed())) transfer->rights_sent = 1;
    int64_t result = wait_for(file, nonblock, timeout_of(file, 1), GUEST_EVENT_OUT, try_send, transfer, send_parkable);
    // What went before the error; a parked one carries it to its run again.
    if (result < 0 && result != KERNEL_PARK && transfer->done) result = (int64_t)transfer->done;
    if (result == -LINUX_EPIPE && !(transfer->flags & LINUX_MSG_NOSIGNAL))
        kernel_signal_broken_pipe(kernel_current);
    return result;
}

static int64_t try_receive(UnixFile *file, void *context, uint32_t *wait) {
    Transfer *transfer = context;
    (void)wait;
    int peek = (transfer->flags & LINUX_MSG_PEEK) != 0;
    for (;;) {
        size_t count, total;
        int error = host_vectors(transfer, 0, &count, &total);
        if (error) return error;
        KernelUnixReceived info;
        const KernelUnixReceived *previous = transfer->done ? &transfer->info : NULL;
        int64_t result = kernel_unix_receive(file->view, file->ref, transfer->host, count, total,
                                             peek ? KERNEL_UNIX_MSG_PEEK : 0,
                                             transfer->received, transfer->capacity, previous, &info);
        if (result < 0) return result;
        if (!previous) transfer->info = info;
        else {
            transfer->info.flags |= info.flags & KERNEL_UNIX_MSG_CTRUNC;
            transfer->info.right_count = info.right_count;
        }
        transfer->done += (size_t)result;
        // Linux returns a Unix stream peek when it reaches the currently queued tail.
        if (file->type != KERNEL_UNIX_STREAM || peek || !result || info.stream_boundary ||
            transfer->done >= transfer->receive_target)
            return (int64_t)transfer->done;
        if ((size_t)result < total) return -LINUX_EAGAIN;
        // All vectors in this window were filled. Try the next window before sleeping.
    }
}

// A receive parks before it has taken anything, or, once it has, where it writes straight into
// guest memory (recvmsg, recvfrom, and read and readv: unix_read_guest): it keeps what the first
// part said (the message's credentials, sender) and goes on from there. A read into a buffer of
// the kernel's that took some sleeps instead: what the buffer holds would be lost. One that took
// rights does not wait (they end a stream read).
static const char receive_tag = 0;

static int receive_parkable(void *context) {
    const Transfer *transfer = context;
    if (!transfer->done) return 1;
    if (!transfer->memory || transfer->info.right_count) return 0;
    KernelUnixReceived *kept = malloc(sizeof(*kept));
    if (!kept) return 0;
    *kept = transfer->info;
    if (kernel_park_keep(kernel_current, kept, free, &receive_tag)) return 0; // the keep freed it
    kernel_park_progress(kernel_current, (int64_t)transfer->done);
    return 1;
}

static int64_t receive_transfer(UnixFile *file, Transfer *transfer, int nonblock, int socket_call) {
    (void)socket_call;
    if (transfer->flags & LINUX_MSG_ERRQUEUE) return -LINUX_EAGAIN; // AF_UNIX has no error queue
    if (file->type == KERNEL_UNIX_STREAM) {
        int64_t target = 1;
        if (!nonblock) {
            if (transfer->flags & LINUX_MSG_WAITALL) target = (int64_t)transfer->total;
            else kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_RCVLOWAT, &target);
        }
        transfer->receive_target = (size_t)target < transfer->total ? (size_t)target : transfer->total;
    }
    KernelUnixReceived *kept = kernel_park_may(kernel_current) ? kernel_park_reclaim(kernel_current, &receive_tag) : NULL;
    if (kept) {
        transfer->info = *kept;
        transfer->done = (size_t)kernel_park_redo(kernel_current);
        free(kept);
    }
    int64_t result = wait_for(file, nonblock, timeout_of(file, 0), GUEST_EVENT_IN, try_receive, transfer,
                              receive_parkable);
    if (result < 0 && result != KERNEL_PARK && transfer->done) result = (int64_t)transfer->done;
    return result;
}

// ---- The open file (KernelFileOps) --------------------------------------------------------------

static int nonblocking(const UnixFile *file, unsigned flags) {
    return ((atomic_load(&((UnixFile *)file)->flags) | flags) & KOPEN_NONBLOCK) != 0;
}

static int64_t unix_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    UnixFile *file = obj;
    Transfer transfer = {.buffer = buf, .total = len};
    return receive_transfer(file, &transfer, nonblocking(file, open_flags), 0);
}

// read and readv write straight into guest memory, as recvmsg does, so that one that took some
// and waits for more (SO_RCVLOWAT) parks with it rather than sleeps. Where the host may not store
// into guest memory as it is (guest_memory_plain_stores), the staged read; and for more vectors
// than one try takes (Transfer.host), which would cut a datagram short.
static int unix_read_guest(void *obj, const GuestMemory *memory, const GuestIOVec *vectors, size_t count,
                           int64_t *result) {
    if (!guest_memory_plain_stores(memory) || count > sizeof(((Transfer *)0)->host) / sizeof(KernelUnixIovec))
        return 0;
    size_t total = 0;
    for (size_t index = 0; index < count; ++index) total += (size_t)vectors[index].length;
    UnixFile *file = obj;
    Transfer transfer = {.memory = memory, .vectors = vectors, .count = count, .total = total};
    *result = receive_transfer(file, &transfer, nonblocking(file, 0), 0);
    return 1;
}

static int64_t unix_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    UnixFile *file = obj;
    Transfer transfer = {.buffer = (void *)buf, .total = len};
    return send_transfer(file, &transfer, nonblocking(file, open_flags));
}

static uint32_t unix_poll_mask(void *obj) {
    UnixFile *file = obj;
    // A poll or epoll that sleeps next has subscribed to the watch's queue already.
    kernel_wake_arm(file->view->wake, file->local->watch.point);
    return guest_poll_with_normal(kernel_unix_poll(file->view, file->ref));
}

static KernelWaiterQueue *unix_wait_queue(void *obj, int for_write) {
    (void)for_write;
    return &((UnixFile *)obj)->local->watch.queue;
}

static int unix_get_flags(void *obj) { return (int)atomic_load(&((UnixFile *)obj)->flags); }

static int unix_set_flags(void *obj, unsigned open_flags) {
    UnixFile *file = obj;
    atomic_store(&file->flags, KOPEN_RDWR | (open_flags & KOPEN_NONBLOCK));
    return 0;
}

static int unix_stat(void *obj, KernelStat *out) {
    UnixFile *file = obj;
    memset(out, 0, sizeof(*out));
    out->mode = 0140777;
    out->ino = file->ref;
    out->nlink = 1;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->blksize = 4096;
    return 0;
}

static int unix_describe(void *obj, char *out, size_t cap) { return kernel_file_inode_name(unix_stat, obj, out, cap); }

static int64_t unix_ioctl(void *obj, uint32_t request, void *arg) {
    UnixFile *file = obj;
    unsigned option;
    switch (request) {
    case KERNEL_FIONREAD: option = KERNEL_UNIX_OPTION_INQ; break;
    case KERNEL_TIOCOUTQ: option = KERNEL_UNIX_OPTION_OUTQ; break;
    default: return -LINUX_ENOTTY;
    }
    int64_t value = 0;
    int error = kernel_unix_get_option(file->view, file->ref, option, &value);
    if (error) return error;
    int32_t bytes = (int32_t)value;
    memcpy(arg, &bytes, sizeof(bytes));
    return 0;
}

static int unix_fork_prepare(void *obj, int32_t child, int undo) {
    UnixFile *file = obj;
    if (undo) {
        kernel_unix_drop(file->view, file->ref, child);
        return 0;
    }
    return kernel_unix_hold(file->view, file->ref, child);
}

// In the child: the hold its parent took for it must be there (a full table refused it: ENFILE
// closes the child's descriptors).
static int unix_after_fork(void *obj, int in_child) {
    UnixFile *file = obj;
    if (!in_child) return 0;
    return kernel_unix_held(file->view, file->ref, file->view->table->self) ? 0 : -LINUX_ENFILE;
}

static int unix_lock_description(void *obj, KernelObjectId *id) {
    const UnixFile *file = obj;
    if (id) *id = kernel_unix_description_id(file->ref);
    return 1;
}

static uint64_t unix_snapshot_key(uint32_t old_ref) {
    return (UINT64_C(0x554e4958) << 32) | old_ref;
}

typedef struct {
    uint32_t new_ref;
    uint32_t old_peer;
    uint8_t state;
    uint8_t shutdown;
} RestoredUnix;

static void put_unix_creds(SnapshotWriter *out, const KernelUnixCredentials *c) {
    snapshot_put_u32(out, (uint32_t)c->pid);
    snapshot_put_u32(out, c->uid);
    snapshot_put_u32(out, c->gid);
}

static void get_unix_creds(SnapshotReader *in, KernelUnixCredentials *c) {
    c->pid = (int32_t)snapshot_get_u32(in);
    c->uid = snapshot_get_u32(in);
    c->gid = snapshot_get_u32(in);
}

// The record of an AF_UNIX socket in a snapshot: version 1 added its SOL_SOCKET flags, version 2
// its open file's signal-driven I/O (fcntl F_SETOWN, O_ASYNC: a u8 whether set, then the record).
enum { UNIX_SNAPSHOT_VERSION = 2 };

static int unix_snapshot(void *obj, struct SnapshotWriter *out) {
    UnixFile *file = obj;
    KernelUnix *view = file->view;
    if (!view || !view->area || !view->data) return -LINUX_ENOTSUP;
    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *ep = kernel_transport_open(&op, file->ref);
    if (!ep) {
        kernel_transport_end(&op);
        return -LINUX_EBADF;
    }
    if (ep->state != KERNEL_TRANSPORT_UNCONNECTED && ep->state != KERNEL_TRANSPORT_LISTENING &&
        ep->state != KERNEL_TRANSPORT_CONNECTED) {
        kernel_transport_end(&op);
        return -LINUX_ENOTSUP;
    }
    if (ep->accept_count > 0) {
        kernel_transport_end(&op);
        return -LINUX_ENOTSUP;
    }
    for (uint32_t idx = ep->head; idx; idx = op.area->messages[idx - 1].next) {
        if (op.area->messages[idx - 1].right_count > 0) {
            kernel_transport_end(&op);
            return -LINUX_ENOTSUP;
        }
    }

    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_UNIX, UNIX_SNAPSHOT_VERSION));
    snapshot_put_u32(out, file->ref);
    snapshot_put_u32(out, atomic_load(&file->flags));
    snapshot_put_u8(out, ep->type);
    snapshot_put_u8(out, ep->state);
    snapshot_put_u8(out, ep->shutdown);
    snapshot_put_u8(out, ep->passcred);
    snapshot_put_u32(out, (uint32_t)ep->error);
    snapshot_put_u32(out, ep->peer);
    snapshot_put_u32(out, ep->backlog);
    snapshot_put_u32(out, ep->peercred);
    put_unix_creds(out, &ep->peer_credentials);
    put_unix_creds(out, &ep->credentials);
    snapshot_put_u32(out, ep->sndbuf);
    snapshot_put_u32(out, ep->rcvbuf);
    snapshot_put_u32(out, (uint32_t)ep->receive_low_water);
    snapshot_put_u32(out, (uint32_t)ep->linger.enabled);
    snapshot_put_u32(out, (uint32_t)ep->linger.seconds);
    snapshot_put_u64(out, (uint64_t)ep->receive_timeout.sec);
    snapshot_put_u64(out, (uint64_t)ep->receive_timeout.usec);
    snapshot_put_u64(out, (uint64_t)ep->send_timeout.sec);
    snapshot_put_u64(out, (uint64_t)ep->send_timeout.usec);

    snapshot_put_u8(out, ep->name.kind);
    snapshot_put_u8(out, ep->name.length);
    snapshot_put_u64(out, ep->name.device);
    snapshot_put_u64(out, ep->name.inode);
    if (ep->name.length) snapshot_put_bytes(out, ep->name.bytes, ep->name.length);
    snapshot_put_u16(out, ep->sock_flags); // version 1
    int has_async = kernel_fasync_set_up(&ep->async); // version 2
    snapshot_put_u8(out, (uint8_t)has_async);
    if (has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        kernel_fasync_encode(&ep->async, record);
        snapshot_put_bytes(out, record, sizeof(record));
    }

    snapshot_put_u32(out, ep->queue_count);
    for (uint32_t idx = ep->head; idx && !out->error; idx = op.area->messages[idx - 1].next) {
        KernelTransportMessage *msg = &op.area->messages[idx - 1];
        uint32_t rem = msg->length > msg->offset ? msg->length - msg->offset : 0;
        snapshot_put_u32(out, rem);
        snapshot_put_u32(out, msg->has_credentials);
        put_unix_creds(out, &msg->credentials);
        if (rem) {
            unsigned char *buf = malloc(rem);
            if (!buf) {
                out->error = -LINUX_ENOMEM;
                break;
            }
            KernelTransportIovec iov = {.base = buf, .length = rem};
            KernelTransportCursor cursor = {0, 0};
            kernel_transport_copy_out(&op, msg, 0, &iov, 1, &cursor, rem, 0);
            snapshot_put_bytes(out, buf, rem);
            free(buf);
        }
    }

    kernel_transport_end(&op);
    return out->error;
}

typedef struct {
    uint32_t old_ref, open_flags;
    uint8_t type, state, shutdown, passcred;
    int32_t error;
    uint32_t old_peer, backlog, peercred;
    KernelUnixCredentials peer_credentials, credentials;
    uint32_t sndbuf, rcvbuf;
    int32_t receive_low_water;
    KernelSocketLinger linger;
    KernelTimeval receive_timeout, send_timeout;
    KernelUnixName name;
    uint16_t sock_flags;
    int has_async;
    GuestFileAsync async;
} UnixSnapshotHeader;

static int read_unix_header(SnapshotReader *in, uint32_t version, UnixSnapshotHeader *h) {
    *h = (UnixSnapshotHeader){0};
    h->old_ref = snapshot_get_u32(in);
    h->open_flags = snapshot_get_u32(in);
    h->type = snapshot_get_u8(in);
    h->state = snapshot_get_u8(in);
    h->shutdown = snapshot_get_u8(in);
    h->passcred = snapshot_get_u8(in);
    h->error = (int32_t)snapshot_get_u32(in);
    h->old_peer = snapshot_get_u32(in);
    h->backlog = snapshot_get_u32(in);
    h->peercred = snapshot_get_u32(in);
    get_unix_creds(in, &h->peer_credentials);
    get_unix_creds(in, &h->credentials);
    h->sndbuf = snapshot_get_u32(in);
    h->rcvbuf = snapshot_get_u32(in);
    h->receive_low_water = (int32_t)snapshot_get_u32(in);
    h->linger.enabled = (int32_t)snapshot_get_u32(in);
    h->linger.seconds = (int32_t)snapshot_get_u32(in);
    h->receive_timeout.sec = (int64_t)snapshot_get_u64(in);
    h->receive_timeout.usec = (int64_t)snapshot_get_u64(in);
    h->send_timeout.sec = (int64_t)snapshot_get_u64(in);
    h->send_timeout.usec = (int64_t)snapshot_get_u64(in);
    h->name.kind = snapshot_get_u8(in);
    h->name.length = snapshot_get_u8(in);
    h->name.device = snapshot_get_u64(in);
    h->name.inode = snapshot_get_u64(in);
    if (h->name.length > KERNEL_UNIX_PATH) return -LINUX_EINVAL;
    if (h->name.length) {
        snapshot_get_bytes(in, h->name.bytes, h->name.length);
        h->name.bytes[h->name.length] = 0;
    }
    if (version >= 1) h->sock_flags = snapshot_get_u16(in) & KERNEL_UNIX_SOCK_FLAGS;
    if (version >= 2) h->has_async = snapshot_get_u8(in) != 0;
    if (h->has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        snapshot_get_bytes(in, record, sizeof(record));
        int error = in->error ? in->error : kernel_fasync_decode(record, 1, &h->async);
        if (error) return error;
    }
    return in->error;
}

static int unix_snapshot_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                 GuestFdResource *out) {
    if (version > UNIX_SNAPSHOT_VERSION) return -LINUX_EINVAL;
    UnixSnapshotHeader h;
    int error = read_unix_header(in, version, &h);
    if (error) return error;
    if (h.type != KERNEL_UNIX_STREAM && h.type != KERNEL_UNIX_DGRAM && h.type != KERNEL_UNIX_SEQPACKET)
        return -LINUX_EINVAL;
    Instance *instance = restore->process->instance;
    if (!instance || !instance->unix_sockets) return -LINUX_ENODEV;
    KernelUnix *view = instance->unix_sockets;

    uint32_t new_ref = 0;
    error = kernel_unix_open(view, h.type, &new_ref);
    if (error) return error;

    if (h.name.kind == KERNEL_UNIX_NAME_PATH && h.name.length > 0 && restore->files) {
        // Re-stat the pathname socket on the restored filesystem so connect() finds its current (dev, ino).
        KernelPath resolved;
        if (!kernel_path_resolve(restore->files, KERNEL_AT_FDCWD, h.name.bytes, 0, &resolved)) {
            KernelStat st;
            if (resolved.mount->ops->stat &&
                !resolved.mount->ops->stat(resolved.mount->fs, resolved.node, resolved.rest, 0, &st)) {
                h.name.device = st.dev;
                h.name.inode = st.ino;
            }
            kernel_path_release(&resolved);
        }
    }
    if ((h.state != KERNEL_TRANSPORT_CONNECTED || h.type == KERNEL_UNIX_DGRAM) &&
        (h.name.kind == KERNEL_UNIX_NAME_ABSTRACT || h.name.kind == KERNEL_UNIX_NAME_PATH)) {
        error = kernel_unix_bind(view, new_ref, &h.name);
        if (error && error != -LINUX_EADDRINUSE) {
            kernel_unix_drop(view, new_ref, view->table->self);
            return error;
        }
    }
    if (h.state == KERNEL_TRANSPORT_LISTENING) {
        error = kernel_unix_listen(view, new_ref, (int)h.backlog, &h.credentials);
        if (error && error != -LINUX_EINVAL) {
            kernel_unix_drop(view, new_ref, view->table->self);
            return error;
        }
    }

    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *ep = kernel_transport_open(&op, new_ref);
    if (ep) {
        if (h.state == KERNEL_TRANSPORT_CONNECTED && h.type != KERNEL_UNIX_DGRAM) ep->name = h.name;
        ep->shutdown = h.shutdown;
        ep->passcred = h.passcred;
        ep->sock_flags = h.sock_flags;
        ep->error = h.error;
        ep->peercred = h.peercred;
        ep->peer_credentials = h.peer_credentials;
        ep->credentials = h.credentials;
        ep->sndbuf = h.sndbuf;
        ep->rcvbuf = h.rcvbuf;
        ep->receive_low_water = h.receive_low_water;
        ep->linger = h.linger;
        ep->receive_timeout = h.receive_timeout;
        ep->send_timeout = h.send_timeout;
    }
    kernel_transport_end(&op);

    RestoredUnix *kept = calloc(1, sizeof(*kept));
    if (!kept) {
        kernel_unix_drop(view, new_ref, view->table->self);
        return -LINUX_ENOMEM;
    }
    *kept = (RestoredUnix){.new_ref = new_ref, .old_peer = h.old_peer, .state = h.state, .shutdown = h.shutdown};
    error = kernel_snapshot_keep(restore, unix_snapshot_key(h.old_ref), kept, free);
    if (error) {
        free(kept);
        kernel_unix_drop(view, new_ref, view->table->self);
        return error;
    }

    error = make_file(view, new_ref, h.open_flags, out);
    if (error) {
        kernel_unix_drop(view, new_ref, view->table->self);
        return error;
    }
    return 0;
}

static int unix_snapshot_link(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int fd) {
    (void)fd;
    UnixSnapshotHeader h;
    int error = read_unix_header(in, version, &h);
    if (error) return error;
    Instance *instance = restore->process->instance;
    if (!instance || !instance->unix_sockets) return -LINUX_ENODEV;
    KernelUnix *view = instance->unix_sockets;

    RestoredUnix *self_kept = kernel_snapshot_object(restore, unix_snapshot_key(h.old_ref));
    if (!self_kept) return -LINUX_EINVAL;
    RestoredUnix *peer_kept = h.old_peer ? kernel_snapshot_object(restore, unix_snapshot_key(h.old_peer)) : NULL;

    uint32_t queue_count = snapshot_get_u32(in);
    if (in->error) return in->error;

    KernelTransportOp op;
    kernel_transport_begin(&op, view);
    KernelTransportEndpoint *ep = kernel_transport_open(&op, self_kept->new_ref);
    KernelTransportEndpoint *peer_ep = peer_kept ? kernel_transport_open(&op, peer_kept->new_ref) : NULL;
    if (!ep) {
        kernel_transport_end(&op);
        return -LINUX_EBADF;
    }
    if (h.state == KERNEL_TRANSPORT_CONNECTED) {
        ep->state = KERNEL_TRANSPORT_CONNECTED;
        if (peer_ep) {
            ep->peer = peer_kept->new_ref;
        } else {
            ep->peer = 0;
            ep->shutdown |= KERNEL_UNIX_SHUT_WR;
        }
    }
    for (uint32_t i = 0; i < queue_count; ++i) {
        uint32_t rem = snapshot_get_u32(in);
        uint32_t has_creds = snapshot_get_u32(in);
        KernelUnixCredentials creds;
        get_unix_creds(in, &creds);
        const void *bytes = rem ? snapshot_get_view(in, rem) : NULL;
        if (in->error) {
            error = in->error;
            break;
        }
        KernelTransportEndpoint *charger = peer_ep ? peer_ep : ep;
        uint32_t msg_index = 0;
        KernelTransportMessage *msg = kernel_transport_new_message(&op, charger, &msg_index);
        if (!msg) {
            error = -LINUX_ENOMEM;
            break;
        }
        msg->has_credentials = has_creds;
        msg->credentials = creds;
        if (rem) {
            KernelTransportIovec iov = {.base = (void *)bytes, .length = rem};
            KernelTransportCursor cursor = {0, 0};
            size_t wrote = kernel_transport_append(&op, charger, msg, &iov, 1, &cursor, rem);
            if (wrote != rem) {
                kernel_transport_free_message(&op, msg_index);
                error = -LINUX_ENOMEM;
                break;
            }
        }
        kernel_transport_enqueue(&op, ep, msg_index);
    }
    // After the queue: the messages it restored are no news to the owner, as no SIGIO said so.
    if (!error && h.has_async) {
        kernel_fasync_restore_owner(restore->process->instance->processes, &h.async, 0);
        ep->async = h.async;
    }
    kernel_transport_end(&op);
    return error;
}

const KernelSnapshotFileKind kernel_unix_snapshot_kind = {
    KERNEL_SNAPSHOT_FILE_UNIX, UNIX_SNAPSHOT_VERSION, unix_snapshot_restore, unix_snapshot_link,
};

static void unix_close(void *obj) {
    UnixFile *file = obj;
    kernel_unix_drop(file->view, file->ref, file->view->table->self);
    local_put(file->view, file->local);
    free(file);
}

static int64_t unix_socket_call(void *obj, const struct GuestSockets *sockets, unsigned operation,
                                const uint64_t args[6]);
static int64_t unix_sendmsg(void *obj, const GuestSockets *sockets, uint64_t address, uint32_t flags, int *short_send);

static int unix_socket_error(void *obj, int error) {
    UnixFile *file = obj;
    if (error) return kernel_unix_set_option(file->view, file->ref, KERNEL_UNIX_OPTION_ERROR, error);
    int64_t pending;
    int result = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_ERROR, &pending);
    return result ? result : (int)pending;
}

// The endpoint's state is the instance's, under its area's lock (core/net/unix.c), and the
// process's own under locals_lock or atomic: threads of a process use one socket at once.
// An AF_UNIX socket sends its own signal-driven I/O (core/net/transport.c, kernel_transport_signal):
// its endpoint, in the instance's memory as its open file description is, keeps the description's
// owner, signal and O_ASYNC for every process that holds it.
static void unix_async_state(void *obj, GuestFileAsync *state, unsigned fields) {
    UnixFile *file = obj;
    kernel_transport_async_state(file->view, file->ref, state, fields);
}

static const KernelFileOps unix_file_ops = {
    .scope = KSCOPE_INSTANCE,
    .async_state = unix_async_state,
    .concurrent = 1,
    .after_fork = unix_after_fork,
    .fork_prepare = unix_fork_prepare,
    .transfer_limit = 512 * 1024, // a datagram written whole: larger than any SO_SNDBUF allows
    .waits = 1,
    .snapshot = unix_snapshot,
    .read = unix_read,
    .read_guest = unix_read_guest,
    .write = unix_write,
    .ioctl = unix_ioctl,
    .poll_mask = unix_poll_mask,
    .wait_queue = unix_wait_queue,
    .get_flags = unix_get_flags,
    .set_flags = unix_set_flags,
    .stat = unix_stat,
    .lock_description = unix_lock_description,
    .lock_namespace = KERNEL_LOCK_NAMESPACE_UNIX,
    .socket_call = unix_socket_call,
    .socket_sendmsg = unix_sendmsg,
    .socket_error = unix_socket_error,
    .describe = unix_describe,
    .close = unix_close,
};

// ---- Names --------------------------------------------------------------------------------------

typedef struct {
    int unspecified; // AF_UNSPEC (a datagram socket's disconnect)
    int autobind;    // only the family
    int abstract;
    char path[KERNEL_UNIX_PATH + 1];
    KernelUnixName name; // the abstract name, or the bytes of a path (its node not yet found)
} Address;

static int read_address(const GuestSockets *sockets, uint64_t address, uint64_t length, Address *out) {
    memset(out, 0, sizeof(*out));
    if (length < 2 || length > SOCKADDR_UN) return -LINUX_EINVAL;
    unsigned char bytes[SOCKADDR_UN + 1] = {0};
    if (guest_copy_in(sockets->memory, address, bytes, (size_t)length)) return -LINUX_EFAULT;
    uint16_t family;
    memcpy(&family, bytes, 2);
    if (family == 0) {
        out->unspecified = 1;
        return 0;
    }
    if (family != LINUX_AF_UNIX) return -LINUX_EINVAL;
    if (length == 2) {
        out->autobind = 1;
        return 0;
    }
    size_t size = (size_t)length - 2;
    if (!bytes[2]) {
        out->abstract = 1;
        out->name.kind = KERNEL_UNIX_NAME_ABSTRACT;
        out->name.length = (uint8_t)size;
        memcpy(out->name.bytes, bytes + 2, size);
        return 0;
    }
    memcpy(out->path, bytes + 2, size); // ends at its first NUL, or at the length (bytes is zeroed)
    out->name.kind = KERNEL_UNIX_NAME_PATH;
    out->name.length = (uint8_t)(strlen(out->path) + 1);
    memcpy(out->name.bytes, out->path, out->name.length);
    return 0;
}

int kernel_unix_path_node(const KernelPath *path, uint32_t umask, int bind, KernelStat *status) {
    const KernelMount *mount = path->mount;
    if (bind) {
        int error = kernel_files_mknod(path, MODE_SOCKET | 0777, 0, umask);
        if (error) return error == -LINUX_EEXIST ? -LINUX_EADDRINUSE : error;
    }
    if (!mount->ops->stat) return -LINUX_ENOENT;
    int error = mount->ops->stat(mount->fs, path->node, path->rest, bind, status);
    if (error) return error;
    if ((status->mode & MODE_TYPE) != MODE_SOCKET) return -LINUX_ECONNREFUSED;
    // A socket on a read-only mount is still reached: only its mode counts.
    return bind ? 0 : kernel_fs_permitted(status->mode, status->uid, status->gid, KERNEL_ACCESS_WRITE);
}

void kernel_unix_path_rollback(const KernelPath *path, const KernelStat *created) {
    const KernelMount *mount = path->mount;
    KernelStat current;
    if (mount->ops->unlink && mount->ops->stat &&
        !mount->ops->stat(mount->fs, path->node, path->rest, 1, &current) &&
        current.dev == created->dev && current.ino == created->ino &&
        !mount->ops->unlink(mount->fs, path->node, path->rest, 0)) {
        kernel_path_changed(path);
    }
}

static int path_node(const GuestSockets *sockets, Address *address, int make) {
    KernelFiles *files = sockets->kernel_files;
    if (!files) return make ? -LINUX_EOPNOTSUPP : -LINUX_ENOENT;
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, address->path, make ? KERNEL_PATH_ENTRY : KERNEL_PATH_FOLLOW,
                                    &path);
    if (error) return error;
    KernelStat status;
    error = guest_socket_sandbox_address(make, &path);
    if (!error) error = kernel_unix_path_node(&path, kernel_files_umask(files), make, &status);
    if (!error) {
        address->name.device = status.dev;
        address->name.inode = status.ino;
    }
    kernel_path_release(&path);
    return error;
}

// A made node goes again when the bind fails after it.
static void path_unmake(const GuestSockets *sockets, const Address *address) {
    KernelPath path;
    if (!sockets->kernel_files ||
        kernel_path_resolve(sockets->kernel_files, KERNEL_AT_FDCWD, address->path, KERNEL_PATH_ENTRY, &path))
        return;
    KernelStat created = {.dev = address->name.device, .ino = address->name.inode};
    kernel_unix_path_rollback(&path, &created);
    kernel_path_release(&path);
}

// The destination of connect or sendto, found.
static int target_name(const GuestSockets *sockets, Address *address) {
    if (address->autobind) return -LINUX_EINVAL;
    return address->abstract ? guest_socket_sandbox_address(0, NULL) : path_node(sockets, address, 0);
}

// Writes `name` as a sockaddr_un to (buffer, *length), as accept, getsockname and recvfrom do:
// the length it has, and as much of it as fits.
static int write_name(const GuestSockets *sockets, uint64_t buffer, uint64_t length_address, const KernelUnixName *name,
                      int none) {
    uint32_t capacity;
    if (guest_copy_in(sockets->memory, length_address, &capacity, sizeof(capacity))) return -LINUX_EFAULT;
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    unsigned char bytes[SOCKADDR_UN + 1] = {LINUX_AF_UNIX, 0};
    uint32_t size = none ? 0 : 2;
    if (!none && name && name->kind != KERNEL_UNIX_NAME_NONE) {
        memcpy(bytes + 2, name->bytes, name->length);
        size += name->length;
    }
    uint32_t count = capacity < size ? capacity : size;
    if (count && guest_copy_out(sockets->memory, buffer, bytes, count)) return -LINUX_EFAULT;
    return guest_copy_out(sockets->memory, length_address, &size, sizeof(size)) ? -LINUX_EFAULT : 0;
}

// ---- Files in flight ----------------------------------------------------------------------------

static Instance *instance_of(void) {
    KernelTask *task = kernel_current;
    return task && task->process ? task->process->instance : NULL;
}

static int collect_description(const GuestSockets *sockets, const GuestFdResource *resource,
                               KernelUnixRight *right) {
    KernelObjectId id;
    unsigned kind;
    KernelSharedFile shared;
    int status = sockets->kernel_files ? kernel_shared_file_of(sockets->kernel_files, resource, 1, &shared) : 0;
    if (status < 0) return status;
    if (status) {
        *right = (KernelUnixRight){.kind = KERNEL_UNIX_RIGHT_STATUS, .maker = (uint8_t)shared.maker,
                                   .mount = shared.mount, .description = shared.id, .identity = shared.identity};
        return 0;
    }
    if (kernel_event_file_id(resource, &id)) kind = KERNEL_UNIX_RIGHT_EVENT;
    else if (kernel_shared_fifo_file_id(resource, &id)) kind = KERNEL_UNIX_RIGHT_FIFO;
    else {
        int shared = kernel_tmpfs_share_file(resource, NULL, 0, &id);
        if (shared <= 0) return shared ? shared : -LINUX_EOPNOTSUPP;
        kind = KERNEL_UNIX_RIGHT_TMPFS;
    }
    *right = (KernelUnixRight){.kind = (uint8_t)kind, .description = id};
    return 0;
}

// Instance descriptions travel by ID, UNIX endpoints by reference and host files by broker hold.
// On failure nothing is left held.
static int collect_rights(UnixFile *self, const GuestSockets *sockets, Instance *instance, const int32_t *fds,
                          unsigned count, KernelUnixRight *rights, GuestFileDescription **source_files) {
    int error = 0;
    unsigned index = 0;
    for (; index < count && !error; ++index) {
        GuestFileDescription *description = guest_fd_acquire(sockets->files, fds[index]);
        if (!description) {
            error = -LINUX_EBADF;
            break;
        }
        if (guest_file_guard_flags(description) & GUEST_FD_GUARD_SOCKET) {
            guest_file_release(description);
            error = -LINUX_EPERM;
            break;
        }
        const GuestFdResource *resource = guest_file_resource(description);
        int64_t native = instance && instance->unix_host_handle ? instance->unix_host_handle(resource)
                       : resource->kind == GUEST_FILE_NATIVE ? (int64_t)resource->handle : -1;
        uint32_t ref;
        unsigned flags;
        if (kernel_unix_file(resource, &ref, &flags)) {
            UnixFile *other = resource->metadata;
            if (other->view != self->view) error = -LINUX_EOPNOTSUPP;
            else rights[index] = (KernelUnixRight){.kind = KERNEL_UNIX_RIGHT_ENDPOINT, .open_flags = flags, .endpoint = ref};
        } else if (native >= 0 && instance && instance->hold_handle && instance->open_handle) {
            int64_t hold;
            int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata)
                                                                       : KOPEN_RDWR;
            // Its description, where the instance keeps it (KernelFileOps.description).
            KernelObjectId shared = {0};
            int inet = guest_socket_resource(*resource);
            if (inet) {
                // The native handle by itself lacks the guest's mark, tags and bound names.
                int described = resource->ops && resource->ops->poll_description && instance->description_files
                                    ? resource->ops->poll_description(resource->metadata, 1, &shared) : 0;
                if (described <= 0) error = described ? described : -LINUX_EOPNOTSUPP;
            } else if (resource->ops && resource->ops->description && instance->description_files) {
                int described = resource->ops->description(resource->metadata, 1, &shared);
                if (described < 0) error = described;
                else if (!described) shared = (KernelObjectId){0};
            }
            if (!error) error = instance->hold_handle(instance, native, &hold);
            if (!error)
                rights[index] = (KernelUnixRight){
                    .kind = KERNEL_UNIX_RIGHT_HANDLE, .inet = inet,
                    .open_flags = open_flags < 0 ? KOPEN_RDWR : (unsigned)open_flags,
                    .mount = sockets->kernel_files ? kernel_files_mount_key(sockets->kernel_files, resource) : 0,
                    .hold = hold,
                    .description = shared};
        } else if (resource->kind == GUEST_FILE_SOCKET) {
            KernelObjectId id;
            error = guest_socket_right_export(resource, &id);
            if (!error) {
                rights[index] = (KernelUnixRight){.kind = KERNEL_UNIX_RIGHT_SOCKET, .description = id};
                source_files[index] = description;
            } else if (error == -LINUX_EOPNOTSUPP && instance && !instance->open_handle) {
                error = 0;
                guest_file_retain(description);
                rights[index] = (KernelUnixRight){
                    .kind = KERNEL_UNIX_RIGHT_LOCAL_DESC,
                    .hold = (int64_t)(uintptr_t)description,
                };
                source_files[index] = description;
            }
        } else if (kernel_gpu_dmabuf_resource(resource)) {
            rights[index] = (KernelUnixRight){.kind = KERNEL_UNIX_RIGHT_DMABUF,
                                              .endpoint = kernel_gpu_dmabuf_resource(resource)};
        } else if (instance && instance->description_files && self->view == instance->unix_sockets) {
            error = collect_description(sockets, resource, &rights[index]);
            if (error == -LINUX_EOPNOTSUPP && !instance->open_handle) {
                error = 0;
                guest_file_retain(description);
                rights[index] = (KernelUnixRight){
                    .kind = KERNEL_UNIX_RIGHT_LOCAL_DESC,
                    .hold = (int64_t)(uintptr_t)description,
                };
            }
            if (!error) source_files[index] = description;
        } else {
            error = -LINUX_EOPNOTSUPP;
        }
        if (!source_files[index]) guest_file_release(description);
        if (error) break;
    }
    if (error) {
        for (unsigned taken = 0; taken < index; ++taken) {
            if (source_files[taken]) guest_file_release(source_files[taken]);
            if (rights[taken].kind == KERNEL_UNIX_RIGHT_HANDLE && instance && instance->release_handle)
                instance->release_handle(instance, rights[taken].hold);
            else if (rights[taken].kind == KERNEL_UNIX_RIGHT_LOCAL_DESC)
                guest_file_release((GuestFileDescription *)(uintptr_t)rights[taken].hold);
        }
    }
    return error;
}

static void release_rights(Instance *instance, const KernelUnixRight *rights, unsigned count) {
    for (unsigned index = 0; index < count; ++index) {
        if (rights[index].kind == KERNEL_UNIX_RIGHT_HANDLE && instance && instance->release_handle)
            instance->release_handle(instance, rights[index].hold);
        else if (rights[index].kind == KERNEL_UNIX_RIGHT_LOCAL_DESC)
            guest_file_release((GuestFileDescription *)(uintptr_t)rights[index].hold);
    }
}

// This process's file of a received description, from its kind of right; the process holds the
// description.
static int adopt_description(const GuestSockets *sockets, Instance *instance, const KernelUnixRight *right,
                             GuestFdResource *out) {
    KernelObjectId id = right->description;
    switch (right->kind) {
    case KERNEL_UNIX_RIGHT_EVENT: return kernel_event_file_adopt(instance, sockets->files->epolls, id, out);
    case KERNEL_UNIX_RIGHT_FIFO: return kernel_shared_fifo_adopt(instance, id, out);
    case KERNEL_UNIX_RIGHT_STATUS: {
        KernelSharedFile file = {.maker = right->maker, .mount = right->mount, .id = id, .identity = right->identity};
        KernelTask *task = kernel_current;
        return sockets->kernel_files ? kernel_shared_file_adopt(sockets->kernel_files, task ? task->process : NULL,
                                                                &file, out)
                                     : -LINUX_EOPNOTSUPP;
    }
    default: return -LINUX_EOPNOTSUPP;
    }
}

// The receipt keeps the record live while a fresh process hold is installed. A local
// alias shares the existing wrapper, which already owns the process's single hold.
// Under the process's adopt lock (core/fd/fd_table.h).
static int install_description_adopting(const GuestSockets *sockets, Instance *instance,
                                        const KernelUnixRight *right, unsigned flags) {
    KernelObjectId id = right->description;
    GuestFileDescription *wrapper = guest_description_find(instance->description_files, id.index);
    if (wrapper) {
        int fd = guest_fd_add_file(sockets->files, wrapper, flags);
        if (fd >= 0) kernel_object_right_installed(instance->objects, id);
        return fd;
    }
    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, id, objects->processes->self, 0);
    if (error) return error;
    GuestFdResource resource;
    error = adopt_description(sockets, instance, right, &resource);
    if (error) {
        kernel_object_put(objects, id);
        return error;
    }
    int fd = guest_fd_add(sockets->files, resource, flags);
    if (fd >= 0) kernel_object_right_installed(objects, id);
    return fd;
}

static int install_description(const GuestSockets *sockets, Instance *instance, const KernelUnixRight *right,
                               unsigned flags) {
    guest_description_adopt_lock(instance->description_files);
    int fd = install_description_adopting(sockets, instance, right, flags);
    guest_description_adopt_unlock(instance->description_files);
    return fd;
}

// A host file in flight (KERNEL_UNIX_RIGHT_HANDLE): the broker's copy of its handle, this process's
// file of the mount that opened it in the sender again, and, with `wrappers`, of the description it
// was there (KernelFileOps.join_description): this process's file of that description when it has
// one already, whose handle the broker's copy is not needed for.
static int install_host_file(KernelUnix *view, const GuestSockets *sockets, Instance *instance,
                             const KernelUnixRight *right, int peek, unsigned flags, GuestDescriptionFiles *wrappers) {
    KernelObjectId id = right->description;
    KernelObjects *objects = instance->objects;
    GuestFileDescription *wrapper = wrappers ? guest_description_find(wrappers, id.index) : NULL;
    if (wrapper) {
        int fd = guest_fd_add_file(sockets->files, wrapper, flags);
        if (fd >= 0) kernel_object_right_installed(objects, id);
        kernel_unix_right_drop(view, right, peek);
        return fd;
    }
    int64_t handle;
    int error = instance->fetch_handle(instance, right->hold, !peek, &handle);
    if (error) {
        kernel_unix_right_drop(view, right, peek); // the broker's copy goes too, if it is still there
        return error;
    }
    GuestFdResource resource;
    if (right->inet) {
        error = guest_socket_right_adopt(sockets, instance, id, (uintptr_t)handle, &resource);
        int fd = error ? error : guest_fd_add(sockets->files, resource, flags);
        if (fd >= 0) kernel_object_right_installed(objects, id);
        kernel_unix_right_drop(view, right, 1);
        return fd;
    }
    // A file of a mount: that mount's file again, as it was in the sender.
    error = right->mount && sockets->kernel_files
                ? kernel_files_adopt(sockets->kernel_files, right->mount, handle, right->open_flags, &resource)
                : -LINUX_ENOENT;
    if (error == -LINUX_ENOENT) error = instance->open_handle(instance, handle, right->open_flags, &resource);
    int joined = 0;
    if (!error && wrappers && resource.ops && resource.ops->join_description &&
        !kernel_object_hold(objects, id, objects->processes->self, 0)) {
        joined = !resource.ops->join_description(resource.metadata, instance, id);
        if (!joined) kernel_object_put(objects, id);
    }
    int fd = error ? error : guest_fd_add(sockets->files, resource, flags);
    if (fd >= 0 && joined) kernel_object_right_installed(objects, id);
    kernel_unix_right_drop(view, right, 1); // the fetch took the broker's copy
    return fd;
}

// A received file as a descriptor of this process: 0 or the descriptor, or an error with the
// right let go of.
static int install_right(UnixFile *self, const GuestSockets *sockets, Instance *instance,
                         const KernelUnixRight *right, int peek, int cloexec) {
    KernelUnix *view = self->view;
    if (right->kind == KERNEL_UNIX_RIGHT_ENDPOINT)
        return install(view, sockets->files, right->endpoint, right->open_flags, cloexec);
    if (right->kind != KERNEL_UNIX_RIGHT_HANDLE) {
        unsigned flags = cloexec ? GUEST_FD_CLOEXEC : 0;
        int fd;
        switch (right->kind) {
        case KERNEL_UNIX_RIGHT_SOCKET:
            fd = guest_socket_right_install(sockets, instance, right->description, flags);
            break;
        case KERNEL_UNIX_RIGHT_TMPFS:
            fd = kernel_tmpfs_install_right(instance, sockets->files, right->description, flags);
            break;
        case KERNEL_UNIX_RIGHT_DMABUF:
            fd = kernel_gpu_dmabuf_install_right(instance, sockets->files, right->endpoint, flags);
            break;
        case KERNEL_UNIX_RIGHT_LOCAL_DESC: {
            GuestFileDescription *desc = (GuestFileDescription *)(uintptr_t)right->hold;
            fd = desc ? guest_fd_add_file(sockets->files, guest_file_retain(desc), flags) : -LINUX_EBADF;
            break;
        }
        default:
            fd = instance && instance->description_files
                     ? install_description(sockets, instance, right, flags) : -LINUX_EOPNOTSUPP;
            break;
        }
        kernel_unix_right_drop(view, right, peek);
        return fd;
    }
    if (!instance || !instance->fetch_handle || !instance->open_handle) {
        kernel_unix_right_drop(view, right, peek);
        return -LINUX_EOPNOTSUPP;
    }
    unsigned flags = cloexec ? GUEST_FD_CLOEXEC : 0;
    // A host file whose description is the instance's: finding this process's file of it, or else
    // making one, is one step (core/fd/fd_table.h, guest_description_adopt_lock).
    GuestDescriptionFiles *wrappers = kernel_object_valid(right->description) ? instance->description_files : NULL;
    if (wrappers) guest_description_adopt_lock(wrappers);
    int fd = install_host_file(view, sockets, instance, right, peek, flags, wrappers);
    if (wrappers) guest_description_adopt_unlock(wrappers);
    return fd;
}

// ---- Messages -----------------------------------------------------------------------------------

static int read_vectors(const GuestSockets *sockets, uint64_t address, uint64_t count, GuestIOVec **out,
                        size_t *total) {
    *out = NULL;
    *total = 0;
    if (count > GUEST_SOCKET_IOV_MAX) return -LINUX_EMSGSIZE;
    if (!count) return 0;
    GuestIOVec *vectors = kernel_call_alloc((size_t)count * sizeof(*vectors));
    if (!vectors) return -LINUX_ENOMEM;
    if (guest_copy_in(sockets->memory, address, vectors, (size_t)count * sizeof(*vectors))) {
        kernel_call_free(vectors);
        return -LINUX_EFAULT;
    }
    uint64_t sum = 0;
    for (uint64_t index = 0; index < count; ++index) {
        if ((int64_t)vectors[index].length < 0) {
            kernel_call_free(vectors);
            return -LINUX_EINVAL;
        }
        sum += vectors[index].length;
        if (sum > INT32_MAX) sum = INT32_MAX; // as Linux, a transfer moves at most MAX_RW_COUNT
    }
    *out = vectors;
    *total = (size_t)sum;
    return 0;
}

// The control messages of a send: the files of SCM_RIGHTS (at most 253), and SCM_CREDENTIALS
// (*given_set), which name the sender's own ids unless it has the capabilities to claim others.
static int read_control(const GuestSockets *sockets, uint64_t control, uint64_t length, int32_t *fds, unsigned *count,
                        KernelUnixCredentials *given, int *given_set) {
    *count = 0;
    *given_set = 0;
    if (!length) return 0;
    if (length > 64 * 1024) return -LINUX_ENOBUFS;
    unsigned char *bytes = malloc((size_t)length);
    if (!bytes) return -LINUX_ENOMEM;
    int error = guest_copy_in(sockets->memory, control, bytes, (size_t)length) ? -LINUX_EFAULT : 0;
    for (size_t offset = 0; !error && offset + CMSG_HEADER <= length;) {
        uint64_t size;
        int32_t level, type;
        memcpy(&size, bytes + offset, 8);
        memcpy(&level, bytes + offset + 8, 4);
        memcpy(&type, bytes + offset + 12, 4);
        if (size < CMSG_HEADER || size > length - offset) {
            error = -LINUX_EINVAL;
            break;
        }
        const unsigned char *data = bytes + offset + CMSG_HEADER;
        size_t data_size = (size_t)size - CMSG_HEADER;
        if (level == LINUX_SOL_SOCKET && type == LINUX_SCM_RIGHTS) {
            // Linux counts complete descriptors. An empty list carries no rights.
            size_t more = data_size / sizeof(*fds);
            if (more > KERNEL_UNIX_SCM_MAX - *count) error = -LINUX_EINVAL;
            else if (more) {
                memcpy(fds + *count, data, more * sizeof(*fds));
                *count += (unsigned)more;
            }
        } else if (level == LINUX_SOL_SOCKET && type == LINUX_SCM_CREDENTIALS) {
            if (data_size != sizeof(*given)) error = -LINUX_EINVAL;
            else {
                memcpy(given, data, sizeof(*given));
                error = kernel_unix_credentials_allowed(given);
                *given_set = !error;
            }
        } else if (level == LINUX_SOL_SOCKET) {
            error = -LINUX_EINVAL;
        }
        offset += cmsg_align((size_t)size);
    }
    free(bytes);
    return error;
}

static int64_t send_message(UnixFile *file, const GuestSockets *sockets, const GuestIOVec *vectors, size_t count,
                            size_t total, uint64_t name, uint32_t name_length, uint64_t control,
                            uint64_t control_length, unsigned flags) {
    if (flags & LINUX_MSG_OOB) return -LINUX_EOPNOTSUPP;
    Address address;
    int error = 0;
    int has_name = name && name_length && file->type != KERNEL_UNIX_SEQPACKET;
    if (has_name && (error = read_address(sockets, name, name_length, &address))) return error;
    if (has_name && file->type == KERNEL_UNIX_DGRAM && (error = target_name(sockets, &address))) return error;
    int32_t fds[KERNEL_UNIX_SCM_MAX];
    unsigned right_count = 0;
    KernelUnixCredentials given;
    int given_set;
    if ((error = read_control(sockets, control, control_length, fds, &right_count, &given, &given_set))) return error;
    KernelUnixRight rights[KERNEL_UNIX_SCM_MAX];
    // Keep local source descriptions live while a blocking send releases the FD lock.
    GuestFileDescription *source_files[KERNEL_UNIX_SCM_MAX] = {0};
    // A send that parked sent its rights with its first bytes: they are not taken again.
    if (kernel_park_redo(kernel_current) > 0) right_count = 0;
    if (right_count && (error = collect_rights(file, sockets, instance_of(), fds, right_count, rights, source_files))) return error;
    Transfer transfer = {.memory = sockets->memory, .vectors = vectors, .count = count, .total = total,
                         .flags = flags, .to = has_name ? &address.name : NULL, .rights = rights,
                         .right_count = right_count, .given = given_set ? &given : NULL,
                         .nofile = sockets->files ? (unsigned)guest_fd_soft_limit(sockets->files) : GUEST_FD_LIMIT};
    int64_t result = send_transfer(file, &transfer, nonblocking(file, flags & LINUX_MSG_DONTWAIT ? KOPEN_NONBLOCK : 0));
    if (!transfer.rights_handed) release_rights(instance_of(), rights, right_count);
    for (unsigned index = 0; index < right_count; ++index)
        if (source_files[index]) guest_file_release(source_files[index]);
    return result;
}

static int64_t unix_sendmsg(void *obj, const GuestSockets *sockets, uint64_t address, uint32_t flags, int *short_send) {
    GuestSocketMessage message;
    if (guest_copy_in(sockets->memory, address, &message, sizeof(message))) return -LINUX_EFAULT;
    GuestIOVec *vectors;
    size_t total;
    int error = read_vectors(sockets, message.vectors, message.vector_count, &vectors, &total);
    if (error) return error;
    int64_t result = send_message(obj, sockets, vectors, (size_t)message.vector_count, total, message.name,
                                  message.name_length, message.control, message.control_length, flags);
    kernel_call_free(vectors);
    if (short_send && result >= 0) *short_send = (size_t)result < total;
    return result;
}

// The control messages of a receive: SCM_CREDENTIALS for SO_PASSCRED, then SCM_RIGHTS with the
// files that fit. Returns the bytes written and sets MSG_CTRUNC as Linux's put_cmsg and
// scm_detach_fds do.
static int64_t write_control(UnixFile *file, const GuestSockets *sockets, uint64_t control, uint64_t length,
                             Transfer *transfer, int passcred, unsigned *flags) {
    size_t used = 0;
    int error = 0;
    unsigned char buffer[CMSG_HEADER + 4 * KERNEL_UNIX_SCM_MAX + 8];
    if (passcred) {
        if (length < CMSG_HEADER) *flags |= LINUX_MSG_CTRUNC;
        else {
            uint64_t size = CMSG_CREDENTIALS_LENGTH;
            if (size > length) {
                *flags |= LINUX_MSG_CTRUNC;
                size = length;
            }
            int32_t level = LINUX_SOL_SOCKET, type = LINUX_SCM_CREDENTIALS;
            memcpy(buffer, &size, 8);
            memcpy(buffer + 8, &level, 4);
            memcpy(buffer + 12, &type, 4);
            memcpy(buffer + CMSG_HEADER, &transfer->info.credentials, (size_t)size - CMSG_HEADER);
            if (guest_copy_out(sockets->memory, control, buffer, (size_t)size)) error = -LINUX_EFAULT;
            used = cmsg_space_used(CMSG_CREDENTIALS_LENGTH, length);
        }
    }
    unsigned given = transfer->info.right_count, installed = 0;
    int peek = (transfer->flags & LINUX_MSG_PEEK) != 0, cloexec = (transfer->flags & LINUX_MSG_CMSG_CLOEXEC) != 0;
    int32_t fds[KERNEL_UNIX_SCM_MAX];
    // Where the descriptors' numbers go is checked before any is installed, as Linux's
    // scm_detach_fds writes each number before it installs the file: a descriptor installed and
    // then closed again would be one another thread of the process may already use (a receive
    // runs beside the process's other descriptor calls, KSYS_LOCK_FILE).
    uint64_t rights_size = CMSG_HEADER + 4 * (uint64_t)given;
    if (!error && given && (length < used + rights_size ||
                            guest_memory_prefix(sockets->memory, (GuestAddress){control + used}, (size_t)rights_size,
                                                GUEST_WRITE) != rights_size))
        error = -LINUX_EFAULT;
    for (unsigned index = 0; index < given; ++index) {
        if (error) kernel_unix_right_drop(file->view, &transfer->received[index], peek);
        int fd = error ? error : install_right(file, sockets, instance_of(), &transfer->received[index], peek, cloexec);
        if (fd < 0) {
            if (!error) error = fd;
            *flags |= LINUX_MSG_CTRUNC;
            // The rest go (install_right let go of the one that failed).
            for (unsigned rest = index + 1; rest < given; ++rest)
                kernel_unix_right_drop(file->view, &transfer->received[rest], peek);
            break;
        }
        fds[installed++] = fd;
    }
    if (installed) {
        uint64_t size = CMSG_HEADER + 4 * (uint64_t)installed;
        int32_t level = LINUX_SOL_SOCKET, type = LINUX_SCM_RIGHTS;
        memcpy(buffer, &size, 8);
        memcpy(buffer + 8, &level, 4);
        memcpy(buffer + 12, &type, 4);
        memcpy(buffer + CMSG_HEADER, fds, 4 * (size_t)installed);
        if (guest_copy_out(sockets->memory, control + used, buffer, (size_t)size)) {
            // Another thread unmapped the buffer while an install slept: the descriptors go again,
            // but under the read side only those of KernelFileOps.concurrent files may (core/fd/
            // fd_table.h, "Locking"); any other stays installed.
            for (unsigned index = 0; index < installed; ++index)
                if (kernel_lock_files_shared(kernel_current)) guest_fd_close_concurrent(sockets->files, fds[index]);
                else guest_fd_close(sockets->files, fds[index]);
            *flags |= LINUX_MSG_CTRUNC;
        } else {
            used += cmsg_space_used((size_t)size, length - used);
        }
    }
    if (transfer->info.flags & KERNEL_UNIX_MSG_CTRUNC) *flags |= LINUX_MSG_CTRUNC;
    (void)error; // the bytes were received: as Linux, a failed install shows only as MSG_CTRUNC
    return (int64_t)used;
}

// How many descriptors fit in a control buffer of `length` bytes after SCM_CREDENTIALS.
static unsigned rights_capacity(uint64_t length, int passcred) {
    if (passcred) length -= cmsg_space_used(CMSG_CREDENTIALS_LENGTH, length);
    if (length < CMSG_HEADER + 4) return 0;
    uint64_t count = (length - CMSG_HEADER) / 4;
    return count > KERNEL_UNIX_SCM_MAX ? KERNEL_UNIX_SCM_MAX : (unsigned)count;
}

static int64_t receive_message(UnixFile *file, const GuestSockets *sockets, uint64_t message_address,
                               unsigned flags) {
    GuestSocketMessage message;
    if (guest_copy_in(sockets->memory, message_address, &message, sizeof(message))) return -LINUX_EFAULT;
    if (flags & LINUX_MSG_OOB) return -LINUX_EINVAL;
    GuestIOVec *vectors;
    size_t total;
    int error = read_vectors(sockets, message.vectors, message.vector_count, &vectors, &total);
    if (error) return error;
    int64_t passcred = 0;
    kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_PASSCRED, &passcred);
    unsigned capacity = message.control ? rights_capacity(message.control_length, passcred != 0) : 0;
    KernelUnixRight *rights = capacity ? kernel_call_alloc(capacity * sizeof(*rights)) : NULL;
    if (capacity && !rights) {
        kernel_call_free(vectors);
        return -LINUX_ENOMEM;
    }
    Transfer transfer = {.memory = sockets->memory, .vectors = vectors, .count = (size_t)message.vector_count,
                         .total = total, .flags = flags, .received = rights, .capacity = capacity};
    int64_t result = receive_transfer(file, &transfer,
                                      nonblocking(file, flags & LINUX_MSG_DONTWAIT ? KOPEN_NONBLOCK : 0), 1);
    kernel_call_free(vectors);
    if (result < 0) {
        kernel_call_free(rights);
        return result;
    }
    unsigned out_flags = 0;
    if (transfer.info.flags & KERNEL_UNIX_MSG_TRUNC) out_flags |= LINUX_MSG_TRUNC;
    int64_t control_used = 0;
    if (message.control && message.control_length)
        control_used = write_control(file, sockets, message.control, message.control_length, &transfer, passcred != 0,
                                     &out_flags);
    else if (transfer.info.right_count || (transfer.info.flags & KERNEL_UNIX_MSG_CTRUNC) || passcred) {
        for (unsigned index = 0; index < transfer.info.right_count; ++index)
            kernel_unix_right_drop(file->view, &transfer.received[index], (flags & LINUX_MSG_PEEK) != 0);
        out_flags |= LINUX_MSG_CTRUNC;
    }
    kernel_call_free(rights);
    uint64_t base = message_address;
    if (message.name) {
        int none = transfer.info.from.kind == KERNEL_UNIX_NAME_NONE;
        uint32_t capacity_name = message.name_length;
        unsigned char bytes[SOCKADDR_UN + 1] = {LINUX_AF_UNIX, 0};
        uint32_t size = 0;
        if (!none) {
            memcpy(bytes + 2, transfer.info.from.bytes, transfer.info.from.length);
            size = 2 + transfer.info.from.length;
        }
        uint32_t count = capacity_name < size ? capacity_name : size;
        if (count && guest_copy_out(sockets->memory, message.name, bytes, count)) return -LINUX_EFAULT;
        if (guest_copy_out(sockets->memory, base + offsetof(GuestSocketMessage, name_length), &size, sizeof(size)))
            return -LINUX_EFAULT;
    }
    uint64_t control_length = (uint64_t)control_used;
    if (guest_copy_out(sockets->memory, base + offsetof(GuestSocketMessage, control_length), &control_length, 8) ||
        guest_copy_out(sockets->memory, base + offsetof(GuestSocketMessage, flags), &out_flags, 4))
        return -LINUX_EFAULT;
    if ((flags & LINUX_MSG_TRUNC) && file->type != KERNEL_UNIX_STREAM) return transfer.info.length;
    return result;
}

// ---- Options ------------------------------------------------------------------------------------

static int get_int_output(const GuestSockets *sockets, uint64_t value, uint64_t length_address, const void *data,
                          uint32_t size) {
    uint32_t capacity;
    if (guest_copy_in(sockets->memory, length_address, &capacity, sizeof(capacity))) return -LINUX_EFAULT;
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    uint32_t count = capacity < size ? capacity : size;
    if (count && guest_copy_out(sockets->memory, value, data, count)) return -LINUX_EFAULT;
    return guest_copy_out(sockets->memory, length_address, &count, sizeof(count)) ? -LINUX_EFAULT : 0;
}

static int unix_timeout_option(UnixFile *file, const GuestSockets *sockets, const uint64_t args[6], int reading) {
    int writing = (int)args[2] == LINUX_SO_SNDTIMEO_OLD || (int)args[2] == LINUX_SO_SNDTIMEO_NEW;
    KernelTimeval timeout;
    if (reading) {
        int error = kernel_unix_timeout(file->view, file->ref, writing, NULL, &timeout);
        return error ? error : guest_socket_timeout_write(sockets, args, timeout);
    }
    int error = guest_socket_timeout_read(sockets, args, &timeout);
    return error ? error : kernel_unix_timeout(file->view, file->ref, writing, &timeout, NULL);
}

static int64_t get_option(UnixFile *file, const GuestSockets *sockets, const uint64_t args[6]) {
    if (args[1] != LINUX_SOL_SOCKET) return -LINUX_EOPNOTSUPP;
    int option = (int)args[2];
    int32_t value = 0;
    int64_t stored = 0;
    int error = 0;
    switch (option) {
    case LINUX_SO_TYPE: value = (int32_t)file->type; break;
    case LINUX_SO_DOMAIN: case LINUX_SO_PROTOCOL:
        return guest_socket_identity_option(sockets, args, 1, LINUX_AF_UNIX, 0);
    case LINUX_SO_ERROR: error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_ERROR, &stored); break;
    case LINUX_SO_SNDBUF: error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_SNDBUF, &stored); break;
    case LINUX_SO_RCVBUF: error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_RCVBUF, &stored); break;
    case LINUX_SO_PASSCRED: error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_PASSCRED, &stored); break;
    case LINUX_SO_ACCEPTCONN:
        error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_ACCEPTCONN, &stored);
        break;
    case LINUX_SO_SNDLOWAT: value = 1; break;
    case LINUX_SO_RCVLOWAT:
        error = kernel_unix_get_option(file->view, file->ref, KERNEL_UNIX_OPTION_RCVLOWAT, &stored);
        break;
    case LINUX_SO_DEBUG: case LINUX_SO_REUSEADDR: case LINUX_SO_KEEPALIVE: case LINUX_SO_BROADCAST:
    case LINUX_SO_DONTROUTE: case LINUX_SO_OOBINLINE: case LINUX_SO_NO_CHECK: {
        int flag = kernel_unix_sock_flag(file->view, file->ref, (unsigned)option, -1);
        if (flag < 0) return flag;
        value = flag;
        break;
    }
    case LINUX_SO_REUSEPORT: case LINUX_SO_PRIORITY:
        value = 0;
        break;
    case LINUX_SO_PEERCRED: {
        KernelUnixCredentials credentials;
        if ((error = kernel_unix_peer_credentials(file->view, file->ref, &credentials))) return error;
        return get_int_output(sockets, args[3], args[4], &credentials, sizeof(credentials));
    }
    case LINUX_SO_LINGER: {
        KernelSocketLinger linger;
        int error = kernel_unix_linger(file->view, file->ref, NULL, &linger);
        return error ? error : guest_socket_linger_write(sockets, args, linger);
    }
    case LINUX_SO_RCVTIMEO_OLD: case LINUX_SO_SNDTIMEO_OLD: case LINUX_SO_RCVTIMEO_NEW: case LINUX_SO_SNDTIMEO_NEW:
        return unix_timeout_option(file, sockets, args, 1);
    default: return -LINUX_ENOPROTOOPT;
    }
    if (error) return error;
    if (option == LINUX_SO_ERROR || option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF || option == LINUX_SO_PASSCRED ||
        option == LINUX_SO_ACCEPTCONN || option == LINUX_SO_RCVLOWAT)
        value = (int32_t)stored;
    return get_int_output(sockets, args[3], args[4], &value, sizeof(value));
}

static int64_t set_option(UnixFile *file, const GuestSockets *sockets, const uint64_t args[6]) {
    if (args[1] != LINUX_SOL_SOCKET) return -LINUX_EOPNOTSUPP;
    int option = (int)args[2];
    uint32_t length = (uint32_t)args[4];
    if (option == LINUX_SO_DOMAIN || option == LINUX_SO_PROTOCOL)
        return guest_socket_identity_option(sockets, args, 0, LINUX_AF_UNIX, 0);
    if (option == LINUX_SO_RCVTIMEO_OLD || option == LINUX_SO_SNDTIMEO_OLD || option == LINUX_SO_RCVTIMEO_NEW ||
        option == LINUX_SO_SNDTIMEO_NEW)
        return unix_timeout_option(file, sockets, args, 0);
    if (option == LINUX_SO_LINGER) {
        KernelSocketLinger linger;
        int error = guest_socket_linger_read(sockets, args, &linger);
        return error ? error : kernel_unix_linger(file->view, file->ref, &linger, NULL);
    }
    int32_t value;
    if (length < sizeof(value)) return -LINUX_EINVAL;
    if (guest_copy_in(sockets->memory, args[3], &value, sizeof(value))) return -LINUX_EFAULT;
    switch (option) {
    case LINUX_SO_SNDBUF: return kernel_unix_set_option(file->view, file->ref, KERNEL_UNIX_OPTION_SNDBUF, value);
    case LINUX_SO_RCVBUF: return kernel_unix_set_option(file->view, file->ref, KERNEL_UNIX_OPTION_RCVBUF, value);
    // Past the maximum: CAP_NET_ADMIN in the initial user namespace (sock_setsockopt's capable()).
    case LINUX_SO_SNDBUFFORCE: case LINUX_SO_RCVBUFFORCE:
        if (!kernel_cred_capable(kernel_cred_current(), CAP_NET_ADMIN)) return -LINUX_EPERM;
        return kernel_unix_set_option(file->view, file->ref,
                                      option == LINUX_SO_SNDBUFFORCE ? KERNEL_UNIX_OPTION_SNDBUF_FORCE
                                                                     : KERNEL_UNIX_OPTION_RCVBUF_FORCE,
                                      value);
    case LINUX_SO_DEBUG:
        if (value && !kernel_cred_capable(kernel_cred_current(), CAP_NET_ADMIN)) return -LINUX_EACCES;
        // fall through
    case LINUX_SO_REUSEADDR: case LINUX_SO_KEEPALIVE: case LINUX_SO_BROADCAST: case LINUX_SO_DONTROUTE:
    case LINUX_SO_OOBINLINE: case LINUX_SO_NO_CHECK: {
        int flag = kernel_unix_sock_flag(file->view, file->ref, (unsigned)option, value != 0);
        return flag < 0 ? flag : 0;
    }
    case LINUX_SO_PASSCRED: return kernel_unix_set_option(file->view, file->ref, KERNEL_UNIX_OPTION_PASSCRED, value != 0);
    case LINUX_SO_RCVLOWAT:
        return kernel_unix_set_option(file->view, file->ref, KERNEL_UNIX_OPTION_RCVLOWAT,
                                      guest_socket_receive_low_water(value));
    case LINUX_SO_REUSEPORT: case LINUX_SO_PRIORITY:
        return 0;
    default: return -LINUX_ENOPROTOOPT;
    }
}

// ---- Socket calls -------------------------------------------------------------------------------

typedef struct {
    uint32_t accepted;
} AcceptTry;

static int64_t try_accept(UnixFile *file, void *context, uint32_t *wait) {
    (void)wait;
    return kernel_unix_accept(file->view, file->ref, &((AcceptTry *)context)->accepted);
}

typedef struct {
    const KernelUnixName *name;
    KernelUnixCredentials credentials;
} ConnectTry;

static int64_t try_connect(UnixFile *file, void *context, uint32_t *wait) {
    ConnectTry *connect = context;
    return kernel_unix_connect(file->view, file->ref, connect->name, &connect->credentials, wait);
}

static int64_t do_bind(UnixFile *file, const GuestSockets *sockets, uint64_t address_value, uint64_t length) {
    Address address;
    int error = read_address(sockets, address_value, length, &address);
    if (error) return error;
    if (address.unspecified) return -LINUX_EINVAL;
    if (address.autobind || address.abstract) {
        error = guest_socket_sandbox_address(1, NULL);
        if (error) return error;
    }
    // As Linux: a path's node is made first (EADDRINUSE before EINVAL for a bound socket), and
    // goes again when the bind fails.
    if (address.autobind) {
        KernelUnixName none = {.kind = KERNEL_UNIX_NAME_NONE}, current;
        // A socket that has a name keeps it (Linux's unix_autobind).
        if (!kernel_unix_name(file->view, file->ref, 0, &current) && current.kind != KERNEL_UNIX_NAME_NONE) return 0;
        return kernel_unix_bind(file->view, file->ref, &none);
    }
    if (!address.abstract && (error = path_node(sockets, &address, 1))) return error;
    error = kernel_unix_bind(file->view, file->ref, &address.name);
    if (error && !address.abstract) path_unmake(sockets, &address);
    return error;
}

static int64_t do_connect(UnixFile *file, const GuestSockets *sockets, uint64_t address_value, uint64_t length) {
    Address address;
    int error = read_address(sockets, address_value, length, &address);
    if (error) return error;
    ConnectTry connect = {.name = NULL};
    kernel_unix_credentials(&connect.credentials, 0);
    if (address.unspecified) {
        if (file->type != KERNEL_UNIX_DGRAM) return -LINUX_EINVAL;
    } else {
        if ((error = target_name(sockets, &address))) return error;
        connect.name = &address.name;
    }
    return wait_for(file, nonblocking(file, 0), timeout_of(file, 1), GUEST_EVENT_OUT, try_connect, &connect, NULL);
}

static int64_t do_accept(UnixFile *file, const GuestSockets *sockets, const uint64_t args[6]) {
    unsigned flags = (unsigned)args[3];
    if (flags & ~(unsigned)LINUX_SOCK_TYPE_FLAGS) return -LINUX_EINVAL;
    AcceptTry accept = {0};
    int64_t result = wait_for(file, nonblocking(file, 0), timeout_of(file, 0), GUEST_EVENT_IN, try_accept, &accept,
                              NULL);
    if (result < 0) return result;
    int fd = install(file->view, sockets->files, accept.accepted, flags & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0,
                     (flags & GUEST_EVENT_CLOEXEC) != 0);
    if (fd < 0 || !args[1]) return fd;
    // The connecting socket's name, as getpeername of the new one.
    KernelUnixName name;
    int none = kernel_unix_name(file->view, accept.accepted, 1, &name) != 0;
    int error = write_name(sockets, args[1], args[2], none ? NULL : &name, 0);
    if (error) {
        guest_fd_close(sockets->files, fd);
        return error;
    }
    return fd;
}

static int64_t unix_socket_call(void *obj, const struct GuestSockets *sockets, unsigned operation,
                                const uint64_t args[6]) {
    UnixFile *file = obj;
    switch ((KernelSocketCall)operation) {
    case KSOCK_BIND: return do_bind(file, sockets, args[1], args[2]);
    case KSOCK_CONNECT: return do_connect(file, sockets, args[1], args[2]);
    case KSOCK_LISTEN: {
        KernelUnixCredentials credentials;
        kernel_unix_credentials(&credentials, 0);
        int backlog = (int)(int32_t)args[1];
        if (backlog < 0) backlog = 0;
        if (file->type != KERNEL_UNIX_DGRAM) {
            // Linux binds nothing for listen; an unbound listener is EINVAL.
        }
        return kernel_unix_listen(file->view, file->ref, backlog, &credentials);
    }
    case KSOCK_ACCEPT4: return do_accept(file, sockets, args);
    case KSOCK_GETSOCKNAME: case KSOCK_GETPEERNAME: {
        KernelUnixName name;
        int error = kernel_unix_name(file->view, file->ref, operation == KSOCK_GETPEERNAME, &name);
        return error ? error : write_name(sockets, args[1], args[2], &name, 0);
    }
    case KSOCK_SHUTDOWN: return kernel_unix_shutdown(file->view, file->ref, (int)(int32_t)args[1]);
    case KSOCK_SETSOCKOPT: return set_option(file, sockets, args);
    case KSOCK_GETSOCKOPT: return get_option(file, sockets, args);
    case KSOCK_SENDTO: {
        GuestIOVec vector = {.base = {args[1]}, .length = args[2] > INT32_MAX ? INT32_MAX : args[2]};
        return send_message(file, sockets, &vector, 1, (size_t)vector.length, args[4], (uint32_t)args[5], 0, 0,
                            (unsigned)args[3]);
    }
    case KSOCK_SENDMSG: return unix_sendmsg(file, sockets, args[1], (uint32_t)args[2], NULL);
    case KSOCK_RECVFROM: {
        unsigned flags = (unsigned)args[3];
        if (flags & LINUX_MSG_OOB) return -LINUX_EINVAL;
        GuestIOVec vector = {.base = {args[1]}, .length = args[2] > INT32_MAX ? INT32_MAX : args[2]};
        Transfer transfer = {.memory = sockets->memory, .vectors = &vector, .count = 1, .total = (size_t)vector.length,
                             .flags = flags};
        int64_t result = receive_transfer(file, &transfer,
                                         nonblocking(file, flags & LINUX_MSG_DONTWAIT ? KOPEN_NONBLOCK : 0), 1);
        if (result < 0) return result;
        if (args[4]) {
            int none = transfer.info.from.kind == KERNEL_UNIX_NAME_NONE;
            int error = write_name(sockets, args[4], args[5], &transfer.info.from, none);
            if (error) return error;
        }
        if ((flags & LINUX_MSG_TRUNC) && file->type != KERNEL_UNIX_STREAM) return transfer.info.length;
        return result;
    }
    case KSOCK_RECVMSG: return receive_message(file, sockets, args[1], (unsigned)args[2]);
    default: return -LINUX_EOPNOTSUPP;
    }
}

// ---- Making sockets -----------------------------------------------------------------------------

static int socket_type(uint32_t type, unsigned *kind) {
    *kind = type & ~(uint32_t)LINUX_SOCK_TYPE_FLAGS;
    if (*kind == LINUX_SOCK_RAW) *kind = KERNEL_UNIX_DGRAM; // as Linux's unix_create
    if (*kind != KERNEL_UNIX_STREAM && *kind != KERNEL_UNIX_DGRAM && *kind != KERNEL_UNIX_SEQPACKET)
        return -LINUX_ESOCKTNOSUPPORT;
    return 0;
}

int64_t kernel_unix_socket(const struct GuestSockets *sockets, KernelUnix *view, uint32_t type, uint32_t protocol) {
    unsigned kind;
    int error = socket_type(type, &kind);
    if (error) return error;
    if (protocol && protocol != LINUX_AF_UNIX) return -LINUX_EPROTONOSUPPORT;
    uint32_t ref;
    if ((error = kernel_unix_open(view, kind, &ref))) return error;
    return install(view, sockets->files, ref, type & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0,
                   (type & GUEST_EVENT_CLOEXEC) != 0);
}

int kernel_unix_socketpair_files(KernelUnix *view, GuestFdTable *files, uint32_t type, int fds[2]) {
    unsigned kind;
    int error = socket_type(type, &kind);
    if (error) return error;
    KernelUnixCredentials credentials;
    kernel_unix_credentials(&credentials, 0);
    uint32_t refs[2];
    if ((error = kernel_unix_pair(view, kind, &credentials, refs))) return error;
    unsigned open_flags = type & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0;
    int cloexec = (type & GUEST_EVENT_CLOEXEC) != 0;
    fds[0] = install(view, files, refs[0], open_flags, cloexec);
    if (fds[0] < 0) {
        kernel_unix_drop(view, refs[1], view->table->self);
        return fds[0];
    }
    fds[1] = install(view, files, refs[1], open_flags, cloexec);
    if (fds[1] < 0) {
        guest_fd_close(files, fds[0]);
        return fds[1];
    }
    return 0;
}

int64_t kernel_unix_socketpair(const struct GuestSockets *sockets, KernelUnix *view, const uint64_t args[6]) {
    if (args[0] != LINUX_AF_UNIX) return -LINUX_EAFNOSUPPORT;
    if (args[2] && args[2] != LINUX_AF_UNIX) return -LINUX_EPROTONOSUPPORT;
    int32_t probe[2];
    if (guest_memory_prefix(sockets->memory, (GuestAddress){args[3]}, sizeof(probe), GUEST_WRITE) != sizeof(probe))
        return -LINUX_EFAULT;
    int fds[2];
    int error = kernel_unix_socketpair_files(view, sockets->files, (uint32_t)args[1], fds);
    if (error) return error;
    int32_t out[2] = {fds[0], fds[1]};
    if (guest_copy_out(sockets->memory, args[3], out, sizeof(out))) {
        guest_fd_close(sockets->files, fds[0]);
        guest_fd_close(sockets->files, fds[1]);
        return -LINUX_EFAULT;
    }
    return 0;
}

// ---- A service of the instance --------------------------------------------------------------------

static const GuestSockets *service_sockets(const KernelUnixService *service, GuestSockets *out) {
    *out = (GuestSockets){.files = service->files};
    return out;
}

static UnixFile *service_file(const KernelUnixService *service, int fd, GuestFileDescription **description) {
    *description = guest_fd_acquire(service->files, fd);
    if (!*description) return NULL;
    const GuestFdResource *resource = guest_file_resource(*description);
    uint32_t ref;
    unsigned flags;
    if (kernel_unix_file(resource, &ref, &flags) && ((UnixFile *)resource->metadata)->view == service->view)
        return resource->metadata;
    guest_file_release(*description);
    return NULL;
}

int64_t kernel_unix_service_listen(const KernelUnixService *service, KernelFiles *names, const char *path) {
    size_t length = strlen(path);
    if (!length || length >= KERNEL_UNIX_PATH) return -LINUX_ENAMETOOLONG;
    GuestSockets sockets = {.files = service->files, .kernel_files = names};
    Address address = {.name.kind = KERNEL_UNIX_NAME_PATH, .name.length = (uint8_t)(length + 1)};
    memcpy(address.path, path, length);
    memcpy(address.name.bytes, path, length + 1);
    uint32_t ref;
    int error = kernel_unix_open(service->view, KERNEL_UNIX_STREAM, &ref);
    if (error) return error;
    int fd = install(service->view, service->files, ref, KOPEN_NONBLOCK, 1);
    if (fd < 0) return fd;
    KernelUnixCredentials credentials;
    kernel_unix_credentials(&credentials, 0);
    if (!(error = path_node(&sockets, &address, 1))) {
        error = kernel_unix_bind(service->view, ref, &address.name);
        if (!error) error = kernel_unix_listen(service->view, ref, 128, &credentials);
        if (error) path_unmake(&sockets, &address);
    }
    if (error) {
        guest_fd_close(service->files, fd);
        return error;
    }
    return fd;
}

int64_t kernel_unix_service_accept(const KernelUnixService *service, int listener) {
    GuestFileDescription *description;
    UnixFile *file = service_file(service, listener, &description);
    if (!file) return -LINUX_ENOTSOCK;
    uint32_t accepted;
    int64_t result = kernel_unix_accept(file->view, file->ref, &accepted);
    if (!result) result = install(file->view, service->files, accepted, KOPEN_NONBLOCK, 1);
    guest_file_release(description);
    return result;
}

int64_t kernel_unix_service_send(const KernelUnixService *service, int fd, const void *buffer, size_t length,
                                 const int32_t *fds, unsigned count) {
    if (count > KERNEL_UNIX_SCM_MAX) return -LINUX_EINVAL;
    GuestFileDescription *description;
    UnixFile *file = service_file(service, fd, &description);
    if (!file) return -LINUX_ENOTSOCK;
    GuestSockets sockets;
    KernelUnixRight rights[KERNEL_UNIX_SCM_MAX];
    GuestFileDescription *source_files[KERNEL_UNIX_SCM_MAX] = {0};
    int64_t result = count ? collect_rights(file, service_sockets(service, &sockets), service->instance, fds, count,
                                            rights, source_files)
                           : 0;
    if (!result) {
        Transfer transfer = {.buffer = (void *)buffer, .total = length, .flags = LINUX_MSG_DONTWAIT,
                             .rights = rights, .right_count = count};
        uint32_t wait;
        result = try_send(file, &transfer, &wait);
        if (!transfer.rights_handed) release_rights(service->instance, rights, count);
        for (unsigned index = 0; index < count; ++index)
            if (source_files[index]) guest_file_release(source_files[index]);
    }
    guest_file_release(description);
    return result;
}

int64_t kernel_unix_service_receive(const KernelUnixService *service, int fd, void *buffer, size_t length,
                                    int32_t *fds, unsigned capacity, unsigned *count) {
    *count = 0;
    if (capacity > KERNEL_UNIX_SCM_MAX) capacity = KERNEL_UNIX_SCM_MAX;
    GuestFileDescription *description;
    UnixFile *file = service_file(service, fd, &description);
    if (!file) return -LINUX_ENOTSOCK;
    KernelUnixRight rights[KERNEL_UNIX_SCM_MAX];
    Transfer transfer = {.buffer = buffer, .total = length, .receive_target = 1, .flags = LINUX_MSG_DONTWAIT,
                         .received = rights, .capacity = capacity};
    uint32_t wait;
    int64_t result = try_receive(file, &transfer, &wait);
    if (result >= 0) {
        GuestSockets sockets;
        service_sockets(service, &sockets);
        for (unsigned index = 0; index < transfer.info.right_count; ++index) {
            int installed = install_right(file, &sockets, service->instance, &rights[index], 0, 1);
            if (installed >= 0) fds[(*count)++] = installed; // one that cannot be had is lost, as MSG_CTRUNC
        }
    }
    guest_file_release(description);
    return result;
}

int kernel_unix_service_snapshot_save(const KernelUnixService *service, int fd, SnapshotWriter *out) {
    if (!service || !service->files || !out) return -LINUX_EINVAL;
    GuestFileDescription *description;
    UnixFile *file = service_file(service, fd, &description);
    if (!file) return -LINUX_ENOTSOCK;
    int error = unix_snapshot(file, out);
    guest_file_release(description);
    return error;
}

static int service_snapshot_restore(const KernelUnixService *service, KernelProcess *proc,
                                    struct KernelSnapshotObject **shared_objects, SnapshotReader *in, int *out_fd) {
    *out_fd = -1;
    uint32_t kind = snapshot_get_u32(in);
    if (in->error) return in->error;
    if ((kind & 0xffffu) != KERNEL_SNAPSHOT_FILE_UNIX) return -LINUX_EINVAL;
    uint32_t version = kind >> 16;
    size_t body_pos = in->position;

    KernelSnapshotRestore fake = {
        .process = proc,
        .objects = shared_objects ? *shared_objects : NULL,
    };
    GuestFdResource res = {0};
    int error = unix_snapshot_restore(&fake, version, in, &res);
    if (error) {
        if (shared_objects) *shared_objects = fake.objects;
        else kernel_snapshot_objects_release(&fake.objects);
        return error;
    }
    int fd = guest_fd_add(service->files, res, 0);
    if (fd < 0) {
        if (res.ops && res.ops->close) res.ops->close(res.metadata);
        if (shared_objects) *shared_objects = fake.objects;
        else kernel_snapshot_objects_release(&fake.objects);
        return fd;
    }
    in->position = body_pos;
    error = unix_snapshot_link(&fake, version, in, fd);
    if (!error) {
        in->position = body_pos;
        UnixSnapshotHeader h;
        if (!read_unix_header(in, version, &h) && h.state == KERNEL_TRANSPORT_CONNECTED && h.old_peer) {
            RestoredUnix *self_kept = kernel_snapshot_object(&fake, unix_snapshot_key(h.old_ref));
            RestoredUnix *peer_kept = kernel_snapshot_object(&fake, unix_snapshot_key(h.old_peer));
            if (self_kept && peer_kept) {
                KernelTransportOp op;
                kernel_transport_begin(&op, service->view);
                KernelTransportEndpoint *peer_ep = kernel_transport_open(&op, peer_kept->new_ref);
                if (peer_ep && peer_ep->state == KERNEL_TRANSPORT_CONNECTED && !peer_ep->peer) {
                    peer_ep->peer = self_kept->new_ref;
                    peer_ep->shutdown &= (uint8_t)~KERNEL_UNIX_SHUT_WR;
                }
                kernel_transport_end(&op);
            }
        }
        // Advance `in` to the end of this unix record.
        in->position = body_pos;
        UnixSnapshotHeader skip_h;
        if (!read_unix_header(in, version, &skip_h)) {
            uint32_t qcount = snapshot_get_u32(in);
            for (uint32_t i = 0; i < qcount && !in->error; ++i) {
                uint32_t rem = snapshot_get_u32(in);
                snapshot_get_u32(in);
                KernelUnixCredentials creds;
                get_unix_creds(in, &creds);
                if (rem) snapshot_get_view(in, rem);
            }
        }
    }
    if (shared_objects) *shared_objects = fake.objects;
    else kernel_snapshot_objects_release(&fake.objects);
    if (error) {
        guest_fd_close(service->files, fd);
        return error;
    }
    *out_fd = fd;
    return 0;
}

int kernel_unix_service_snapshot_restore(const KernelUnixService *service,
                                         struct KernelSnapshotObject **shared_objects,
                                         SnapshotReader *in, int *out_fd) {
    if (!service || !service->instance || !service->files || !in || !out_fd) return -LINUX_EINVAL;
    // The process the restore is for: nothing but the instance. On the heap, never the stack: a
    // KernelProcess is over a megabyte (core/task/task.h).
    KernelProcess *proc = calloc(1, sizeof(*proc));
    if (!proc) return -LINUX_ENOMEM;
    proc->instance = service->instance;
    int error = service_snapshot_restore(service, proc, shared_objects, in, out_fd);
    free(proc);
    return error;
}
