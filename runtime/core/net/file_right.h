#ifndef ELF_RUNTIME_CORE_NET_FILE_RIGHT_H
#define ELF_RUNTIME_CORE_NET_FILE_RIGHT_H

// A file in flight between guest processes (refactor/14-unix-sockets.md, section 6): what an
// AF_UNIX SCM_RIGHTS message and a Binder transaction (core/fs/binder.c, BINDER_TYPE_FD and
// BINDER_TYPE_FDA) carry from the process that sent a descriptor to the one that receives it, as
// Linux's struct file pointer is in both. One record, pointer-free but for LOCAL_DESC, kept in the
// instance's shared memory by whoever carries it; this module takes a descriptor's file as one and
// installs one as a descriptor again, the same for both carriers.
//
// What keeps the file alive while it travels is the carrier's: an AF_UNIX queue counts its rights
// (core/net/unix.c: the endpoint's in-flight count, kernel_object_inflight_take of the
// description, the collector of cycles), and Binder holds each right of a transaction from its
// send to its delivery (kernel_file_right_hold, kernel_file_right_release).

#include "core/types.h"

#include <stdint.h>

struct Instance;
struct GuestSockets;
struct GuestFileDescription;
struct KernelTransport;

enum {
    KERNEL_FILE_RIGHT_ENDPOINT = 1, // an AF_UNIX socket of the instance: `endpoint`
    KERNEL_FILE_RIGHT_HANDLE = 2,   // a host file: the broker's `hold` (core/instance/broker.h)
    KERNEL_FILE_RIGHT_SOCKET = 3,   // a host TCP or UDP socket the instance exported: `description`
    KERNEL_FILE_RIGHT_TMPFS = 4,
    KERNEL_FILE_RIGHT_EVENT = 5,    // eventfd, epoll, timerfd, signalfd, ... (core/event/shared_events.h)
    KERNEL_FILE_RIGHT_FIFO = 6,
    // A file that is nothing but what it is and its status flags (core/fd/shared_status.h).
    KERNEL_FILE_RIGHT_STATUS = 7,
    // A virtio-gpu PRIME dma-buf fd (core/gpu/virtgpu.h): endpoint holds the GPU resource id.
    KERNEL_FILE_RIGHT_DMABUF = 8,
    // A retained GuestFileDescription* in a single-host-process instance (no cross-process handle).
    KERNEL_FILE_RIGHT_LOCAL_DESC = 9,
};

typedef struct {
    uint8_t kind;
    uint8_t maker;       // STATUS: what makes the file again (KERNEL_REMADE_BY_*)
    uint8_t inet;        // HANDLE: adopt the shared INET state together with the broker handle
    uint8_t read_only;   // HANDLE: GuestFdResource.read_only
    uint32_t open_flags; // the open file's status flags (O_ACCMODE, O_APPEND, O_NONBLOCK)
    uint32_t endpoint;   // ENDPOINT: the socket; DMABUF: the GPU resource
    // HANDLE, STATUS: the mount whose file system opened it (kernel_files_mount_key), or 0
    uint32_t mount;
    int64_t hold;        // HANDLE: the broker's hold; LOCAL_DESC: the GuestFileDescription
    // The open file description the file is, which the carrier holds a reference to while the right
    // is in flight: every instance-backed object's, and a host file's (HANDLE) whose description is
    // the instance's (KernelFileOps.description); {0, 0} for none.
    KernelObjectId description;
    uint64_t identity; // STATUS: what the file is, where its description does not say (KernelFileOps.share)
} KernelFileRight;

// Where a right is taken from or installed: the calling process's descriptors and mounts
// (`sockets`: files, kernel_files; its memory is not used), its instance, and the AF_UNIX view whose
// endpoints may travel (an endpoint of another view cannot: EOPNOTSUPP). Descriptions the instance
// keeps (EVENT, FIFO, STATUS, TMPFS, LOCAL_DESC) travel only where `unix_view` is the instance's own.
typedef struct {
    struct Instance *instance;
    const struct GuestSockets *sockets;
    struct KernelTransport *unix_view;
} KernelFilePlace;

// Whether the right carries an open file description the carrier must keep alive.
static inline int kernel_file_right_has_description(const KernelFileRight *right) {
    return right->kind != KERNEL_FILE_RIGHT_ENDPOINT && kernel_object_valid(right->description);
}

// The kinds (bits of 1 << kind) a description that went with `right` retires, for the instance's
// reaper (KernelTransport.reap_descriptions): a broker handle carrying an INET description also
// owns its transport endpoint.
unsigned kernel_file_right_retired_kinds(const KernelFileRight *right);

// Takes the file `description` (a descriptor's, which the caller acquired) as a right. What it
// takes: a broker hold (HANDLE), a reference to a local description (LOCAL_DESC); nothing else is
// held yet, so the caller keeps `description` until the carrier holds the right, and *keep says
// it must (SOCKET and the instance's descriptions: their export is only good while the file is
// open). On failure nothing is held. A descriptor guarded as a socket's is refused (EPERM).
int kernel_file_right_take(const KernelFilePlace *place, struct GuestFileDescription *description,
                           KernelFileRight *right, int *keep);
// Lets go of what kernel_file_right_take took, for a right that was never handed on.
void kernel_file_right_untake(struct Instance *instance, const KernelFileRight *right);

// A process's descriptor of `right`, with `fd_flags` (GUEST_FD_CLOEXEC): the descriptor, or a
// negative errno. The carrier keeps its hold of the right, but for an ENDPOINT, whose hold the
// receiving process takes here (kernel_unix_install_right). A HANDLE's broker hold is consumed
// when `take_hold` asks and the fetch succeeds: *hold_taken says so.
int kernel_file_right_install(const KernelFilePlace *place, const KernelFileRight *right, unsigned fd_flags,
                              int take_hold, int *hold_taken);

// A carrier that holds a right by itself, process-independently, from its send to its delivery
// (Binder): the endpoint held for KERNEL_TRANSPORT_OWNER_PID, the description in flight. Release
// lets go of that and of what kernel_file_right_take took, and reaps what retired.
int kernel_file_right_hold(struct Instance *instance, const KernelFileRight *right);
void kernel_file_right_release(struct Instance *instance, const KernelFileRight *right);

#endif
