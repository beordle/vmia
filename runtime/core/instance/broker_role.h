#ifndef ELF_RUNTIME_CORE_INSTANCE_BROKER_ROLE_H
#define ELF_RUNTIME_CORE_INSTANCE_BROKER_ROLE_H

// The instance broker as a role (refactor/13-broker.md, section 13): what a broker holds and does,
// once, whatever runs it. A host runs the role either as a host process of its own (the process
// transport: the Linux broker process, the Windows launcher), which members reach on a channel
// and whose requests come through kernel_broker_serve and the functions below, or as a thread of
// the one host process that runs every guest process of the instance (the in-process transport:
// window mode with in-process fork, iOS), whose members call the role directly
// (kernel_broker_inprocess_install).
//
// The host brings only primitives: its KernelBrokerHost (membership, moving a handle, a copy, a
// close), how a socket closes, and how its waiting loop is woken. The role holds no guest state.

#include "core/instance/broker.h"
#include "core/net/dialer.h"
#include "core/net/egress.h"

#include <stdatomic.h>
#include <stdint.h>

struct Instance;
struct KernelObjects;

typedef struct KernelBroker {
    // The broker's view of the instance, which it reports deaths and dials into: its own, in a
    // broker process; the host process's, in-process.
    struct Instance *instance;
    const KernelBrokerHost *host;
    void *context; // the host's, passed to `host`
    void (*close_socket)(uintptr_t socket);
    // Wakes the host's waiting loop: a dial started, so there is a socket more to wait on; pid 1
    // stopped or went on (kernel_broker_follow). NULL where the loop wakes by itself.
    void (*wake)(struct KernelBroker *broker);
    // The broker's own host process: a member's in-process requests name it as their sender.
    int64_t self;
    // Guest pid 1's host process: its end is the instance's (kernel_broker_gone).
    int64_t first;
    int followed; // kernel_broker_follow followed pid 1's current stop
    KernelBrokerHolds holds;
    KernelBrokerSockets sockets;
    // The connections the broker makes through the proxy (KERNEL_BROKER_DIAL), with the proxy of
    // its own egress setting, under `dial_lock`: requests start dials, the waiting loop steps them.
    KernelEgressConfig egress;
    KernelDialerHost dial_host;
    KernelDialer dialer;
    int dials; // the egress setting names a proxy: the broker dials
    _Atomic uint32_t dial_lock;
} KernelBroker;

// Sets up `broker` over the view `instance`, with the host's primitives. `broker` may be large and
// is zeroed first. `self` is the broker's own host process.
void kernel_broker_init(KernelBroker *broker, struct Instance *instance, const KernelBrokerHost *host, void *context,
                        void (*close_socket)(uintptr_t socket), int64_t self);

// Reads the egress setting `setting` (core/net/egress.h; NULL: direct) and makes the dialer with
// the host's socket calls `dial_host`, whose `done` is replaced by kernel_broker_dial_done. NULL, or
// a message for a setting that is wrong (the broker then refuses every destination).
const char *kernel_broker_set_egress(KernelBroker *broker, const char *setting, const KernelDialerHost *dial_host);

// KernelDialerHost.done: a dial ended. Its connection becomes the description's data socket, which
// its holders fetch, or a UDP association's control socket; the end is published in the
// description's shared state, whether it was made or not.
void kernel_broker_dial_done(void *broker, const KernelDialEnd *end);

// KERNEL_BROKER_DIAL from member `sender`, which must hold the description: 0 when the dial
// started (the host's loop has a socket more to wait on), or a negative errno.
int kernel_broker_dial(KernelBroker *broker, int64_t sender, KernelObjectId description, const KernelDialRequest *dial);
// What the host's loop waits on for the dials, and a step of the one whose socket is ready.
size_t kernel_broker_dial_waits(KernelBroker *broker, KernelDialerWait *out, size_t capacity);
void kernel_broker_dial_step(KernelBroker *broker, uintptr_t socket);

// The socket requests (KERNEL_BROKER_PIN_SOCKET to _FETCH_SOCKET), already checked in form
// (kernel_broker_socket_request), from member `sender`: `received` is the socket that came with a
// PIN or an EXPORT, which the broker keeps on success (*kept set) and the host closes otherwise;
// FETCH makes the requester's copy with `copy`. 0 or a negative errno.
int kernel_broker_socket(KernelBroker *broker, int64_t sender, const KernelBrokerRequest *request, uintptr_t received,
                         int *kept, int (*copy)(uintptr_t socket, void *context), void *copy_context);

// Lets go of the sockets no description holds any more, and of the dials none needs.
void kernel_broker_reap(KernelBroker *broker);

// Instance.release_handle of the broker's own view: a hold it lets go of (a dead process's queued
// message carried one).
int kernel_broker_release_own(KernelBroker *broker, int64_t id);

// Host process `host`, a member, ended with host wait status *status and the given CPU times, as
// the host told the broker: reported to the instance (kernel_instance_process_gone). Returns 1 when
// it was guest pid 1's: the instance ends with it, and the host ends every other member
// (kernel_broker_end_members) and itself with *status, which is then the instance's: as killed by
// SIGHUP or SIGINT when the guest rebooted it (reboot(2), core/task/sys_process.h).
int kernel_broker_gone(KernelBroker *broker, int64_t host, int *status, uint64_t user_ns, uint64_t system_ns);

// The instance ends: `end` for each host process the process table names, as the host ends a
// member (it checks membership itself, as for any request).
void kernel_broker_end_members(KernelBroker *broker, void (*end)(void *context, int64_t host), void *context);

// Pid 1 stopped or went on (the host was told: HostProc.job_stopped, a host SIGCHLD): returns the
// stop signal when pid 1 is stopped by the terminal (SIGTSTP, SIGTTIN, SIGTTOU) and the broker has
// not followed this stop yet, for the host to stop what the caller's shell waits for (the broker
// process, or the one host process) as the host stops a job; 0 otherwise.
int kernel_broker_follow(KernelBroker *broker);

// ---- The in-process transport -------------------------------------------------------------------

// Makes `instance` (the host process's view, which every guest process of the host process uses)
// reach `broker` directly: its import, hold, fetch, release, socket, dial and reap members are
// the role's, as the process transport's members are messages to it. The requests are built and
// checked as on the wire (kernel_broker_serve), with the broker's own host process as the sender.
void kernel_broker_inprocess_install(KernelBroker *broker, struct Instance *instance);

#endif
