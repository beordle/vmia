#ifndef ELF_RUNTIME_CORE_CHANNEL_H
#define ELF_RUNTIME_CORE_CHANNEL_H

// Message channels between the processes of one instance (refactor/12-fuse.md, section 4).
//
// A guest process is a host process, so a request one process makes of another (a FUSE client
// of its daemon) cannot travel through pointers or in-process queues. A channel is a queue of
// messages in the instance's shared memory (KernelInstanceShared): any process of the instance
// may call (send a message and sleep until it is answered) or send one-way; the processes that
// hold the channel's receiving end receive messages and reply to them. FUSE is the first user;
// the same area serves anything that needs request/reply or one-way messages between guest
// processes that did not inherit a host channel from each other.
//
// Storage. The records (KernelChannelArea) are fixed-size and hold no pointers, so they can be
// saved as bytes. The message bytes (KernelChannelPayloads) are a region of their own, attached
// beside the records (kernel_channels_attach) and kept last in KernelInstanceShared: they are
// transient, and no snapshot ever saves them, because freezing drains or requeues every message
// first (12-fuse.md, section 10). Today's snapshot saves neither: it refuses while the instance
// has a runtime mount, whose connection is a channel (core/snapshot/snapshot.c).
//
// Locking and sleeping. One lock word guards the records, taken with kernel_ptable_lock_word, so
// a process that died holding it does not wedge the instance; it is never held across a copy of
// a payload or a sleep. Sleeps and wake-ups go through the process table's host
// (KernelProcessTableHost.wait and .notify): a waiter sleeps on a 32-bit event word in the
// records, and whoever changes what it waits for bumps the word and notifies the waiter's host
// process. A sleeping caller holds no kernel lock (the host's wait lets go of them).
//
// Death. kernel_channel_process_gone forgets a process that ended without letting go: its holds
// (a channel whose last receiving process is gone is aborted: its calls fail with ENOTCONN) and
// its messages.
//
// Readiness. kernel_channel_ready says whether a receive would not sleep. A receiving process
// that sleeps in poll or epoll rather than in receive is woken through its listener
// (kernel_channel_listen) when the message comes from a thread of its own process.
//
// Readiness across processes: the hook is wake_receivers (channel.c). Every change a receiver
// waits for (a message queued, an abort, a shut) bumps the channel's event word
// (KernelChannel.event) and notifies the host process of every holder through
// KernelProcessTableHost.notify, with the lock released. A blocking receive sleeps on that word,
// so it is woken from any process. A poll or epoll in a holder's process sleeps on its own
// KernelThreadBlocker, which another process cannot signal: waking it needs the host's notify to
// reach that process's pollers as well (a host thread per process that sleeps on the event words
// of the channels the process holds and calls its listener, or a poll that also waits on the
// word, as futex_waitv can). No host does that yet, so such a poll learns of a message from
// another process only at its next look (refactor/90-known-defects.md). FUSE daemons (libfuse,
// go-fuse, rclone) read /dev/fuse with blocking reads.
//
// Every operation returns a value, or a negative Linux errno.

#include "core/instance/instance_limits.h"
#include "core/instance/object.h"
#include "core/instance/process_table.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct SnapshotWriter;
struct SnapshotReader;

typedef enum {
    KERNEL_SLOT_FREE = 0,
    KERNEL_SLOT_FILLING,   // a caller is copying its message in
    KERNEL_SLOT_QUEUED,    // waiting to be received
    KERNEL_SLOT_TAKING,    // a receiver is copying it out
    KERNEL_SLOT_TAKEN,     // received; waiting for the reply
    KERNEL_SLOT_REPLYING,  // a receiver is copying the reply in
    KERNEL_SLOT_REPLIED,   // the caller may take the reply
} KernelChannelSlotState;

typedef struct {
    uint32_t count;
    KernelObjectId ids[KERNEL_CHANNEL_OBJECTS];
} KernelChannelObjects;

typedef struct {
    uint32_t state;      // KernelChannelSlotState
    uint32_t channel;    // the channel's handle
    uint64_t id;         // the caller's id for the message (FUSE's unique)
    uint64_t sequence;   // order of queueing
    uint32_t priority;   // receive takes the highest first
    uint32_t one_way;    // no reply: freed once received
    int32_t sender;      // the caller's guest pid; 0 for one-way or once the caller is gone
    uint32_t abandoned;  // the caller is gone: the reply frees the slot
    int64_t sender_host; // the caller's host process, for notify
    _Atomic uint32_t event; // the caller sleeps on it
    uint32_t length;     // the message's length, then the reply's
    int32_t error;       // the channel's own outcome: 0, or -ENOTCONN when aborted
    uint32_t reply_channel; // optional Darwin SEND_ONCE reply channel to notify on abort
    KernelChannelObjects objects; // in-flight instance objects owned by the slot
} KernelChannelSlot;

typedef struct {
    int32_t pid;
    uint32_t count;
    int64_t host;
} KernelChannelHolder;

enum {
    KERNEL_CHANNEL_BACKUP_MAX = 96,
    KERNEL_CHANNEL_PID_BUCKETS = 256,
    KERNEL_CHANNEL_WORDS = (KERNEL_CHANNELS + 63) / 64,
};

enum {
    KERNEL_CHANNEL_FREE = 0,
    KERNEL_CHANNEL_OPEN,
    KERNEL_CHANNEL_ABORTED, // calls fail with ENOTCONN; receive answers shut_error
    KERNEL_CHANNEL_SEND_ONCE_NOTIFY_BYTES = 80, // wire size of a send-once loss notification envelope
};

typedef struct {
    _Atomic uint32_t state;
    uint32_t generation;  // part of the handle, so a stale handle is not another channel's
    _Atomic uint32_t event; // receivers sleep on it
    _Atomic uint32_t queued_count; // number of KERNEL_SLOT_QUEUED slots for this channel
    _Atomic uint32_t send_count; // active remote Mach send-right holders + in-flight send rights
    _Atomic uint32_t make_send_count; // cumulative remote send rights created on this channel
    _Atomic uint32_t has_dead_watcher; // non-zero if any process armed dead_name/send_possible on this channel
    uint32_t references;  // holds that are not processes (a FUSE mount)
    int32_t shut_error;   // what receive answers once shut or aborted and empty; 0 while open
    uint32_t receive_in;  // carrier channel while a message holds this channel's receive right
    int32_t receive_owner; // guest pid holding the staged message in its private queue, or 0
    uint32_t backup, backup_length, pending_backups;
    int32_t send_once_holder; // guest pid holding the active Darwin SEND_ONCE right to this reply channel
    uint64_t backup_sequence;
    unsigned char backup_message[KERNEL_CHANNEL_BACKUP_MAX];
    KernelChannelHolder holders[KERNEL_CHANNEL_HOLDERS];
} KernelChannel;

typedef struct {
    uint32_t magic, version, size, reserved;
    _Atomic uint32_t lock;       // kernel_ptable_lock_word
    // Moves when a slot is freed or a user record changes (kernel_channel_user_changed): callers
    // waiting for a free slot, or for their user's record, sleep on it.
    _Atomic uint32_t change_event;
    _Atomic uint32_t used_slots; // number of slots with state != KERNEL_SLOT_FREE
    _Atomic uint64_t activity_seq; // bumped on any queue/abort/space/no-senders change
    _Atomic uint64_t notify_seq;   // bumped on channel abort (dead_name) or slot free (send_possible)
    _Atomic uint64_t dead_seq;     // bumped ONLY on channel abort (dead_name)
    _Atomic uint64_t pid_activity_seq[KERNEL_CHANNEL_PID_BUCKETS]; // per-pid bucket queue/no-senders seq
    _Atomic uint64_t pid_ready_bits[KERNEL_CHANNEL_PID_BUCKETS][KERNEL_CHANNEL_WORDS]; // per-pid bucket ready channels
    uint64_t sequence;
    uint32_t free_hint;
    uint32_t in_transit_count; // number of channels with receive_in != 0
    uint64_t queued_bitmap[(KERNEL_CHANNEL_SLOTS + 63) / 64];
    uint64_t used_bitmap[(KERNEL_CHANNEL_SLOTS + 63) / 64];
    uint64_t channel_used_bitmap[(KERNEL_CHANNELS + 63) / 64];
    KernelChannel channels[KERNEL_CHANNELS];
    // Only the channels opened with a user record consume this space (core/fs/fuse/conn.h).
    uint64_t users[KERNEL_CHANNEL_USER_SLOTS][KERNEL_CHANNEL_USER / 8];
    KernelChannelSlot slots[KERNEL_CHANNEL_SLOTS];
    struct {
        int64_t host;
        uint32_t count;
        uint32_t reserved;
    } slot_waiters[KERNEL_CHANNEL_SLOT_WAITERS];
    // Instance-local bindings. A stale handle cannot resolve to a reused channel.
    struct {
        uint32_t handle;
        char name[128];
    } bindings[128];
} KernelChannelArea;

// The message bytes, one buffer per slot. Transient: never part of a snapshot.
typedef struct {
    unsigned char bytes[KERNEL_CHANNEL_SLOTS][KERNEL_CHANNEL_PAYLOAD];
} KernelChannelPayloads;

// A process's view of the instance's channels.
typedef struct KernelChannels {
    KernelChannelArea *area;
    KernelChannelPayloads *payloads;
    KernelProcessTable *table; // the lock's owner names, liveness, wait and notify
    KernelObjects *objects;
    // This process's listener (kernel_channel_listen).
    void (*listener)(void *context, uint32_t channel);
    void *listener_context;
    // This view's notification for senders waiting for shared queue space.
    void (*space_changed)(void *context, int aborted);
    void *space_context;
} KernelChannels;

// A part of a message, gathered in order.
typedef struct {
    const void *data;
    size_t length;
} KernelChannelPart;

typedef struct {
    const KernelChannelPart *parts;
    size_t count;
    const KernelChannelObjects *objects;
    uint32_t reply_channel;
} KernelChannelMessage;

typedef struct {
    uint32_t channel;
    const KernelChannelMessage *prefix; // messages already read into the sender's private queue
    size_t count;
} KernelChannelMove;

enum { KERNEL_CHANNEL_AREA_MAGIC = 0x4e48434b, KERNEL_CHANNEL_AREA_VERSION = 11 }; // "KCHN"
enum {
    KERNEL_CHANNEL_HANDLE_INDEX_BITS = 15,
    KERNEL_CHANNEL_HANDLE_INDEX_MASK = (1u << KERNEL_CHANNEL_HANDLE_INDEX_BITS) - 1,
};

// Formats zeroed memory as an empty area: writes the header only (core/instance/instance.h, "Zeroed is
// empty").
void kernel_channel_format(KernelChannelArea *area);
int kernel_channel_check(const KernelChannelArea *area);
void kernel_channels_attach(KernelChannels *channels, KernelChannelArea *area, KernelChannelPayloads *payloads,
                            KernelProcessTable *table);

// A new channel with a user record and a receiving hold from `pid` (host `host`).
// Returns a handle (> 0), or -ENFILE when every channel of this kind is in use.
int64_t kernel_channel_open(KernelChannels *channels, int32_t pid, int64_t host);
// A receiving hold on a message-only channel, which requires no user record.
int kernel_channel_bind(KernelChannels *channels, uint32_t handle, const char *name);
uint32_t kernel_channel_lookup(KernelChannels *channels, const char *name);
int64_t kernel_channel_open_message(KernelChannels *channels, int32_t pid, int64_t host);
// Another hold of the receiving end by `pid` (a dup, a fork child): 0, -ENFILE when the channel
// has KERNEL_CHANNEL_HOLDERS holders, -EBADF for a channel that is gone.
int kernel_channel_hold(KernelChannels *channels, uint32_t channel, int32_t pid, int64_t host);
// Gives back one hold of `pid`. The channel is aborted when its last holder goes, and freed when
// nothing references it either.
void kernel_channel_release(KernelChannels *channels, uint32_t channel, int32_t pid);
// A hold that is not a process (a FUSE mount), and giving it back.
int kernel_channel_reference(KernelChannels *channels, uint32_t channel);
void kernel_channel_unreference(KernelChannels *channels, uint32_t channel);

// Aborts the channel: every queued or received call ends with -ENOTCONN, later calls too, and
// receive answers `shut_error` (a negative errno; FUSE: -ENODEV).
void kernel_channel_abort(KernelChannels *channels, uint32_t channel, int shut_error);
// Shuts the receiving end without failing calls in flight: once nothing is queued, receive
// answers `shut_error` (FUSE: -ENODEV after umount).
void kernel_channel_shut(KernelChannels *channels, uint32_t channel, int shut_error);
// Whether the channel is aborted.
int kernel_channel_aborted(KernelChannels *channels, uint32_t channel);
int kernel_channel_set_backup(KernelChannels *channels, uint32_t channel, uint32_t backup,
                              const void *message, size_t length);

// What a caller does when a signal interrupts its wait for a message that was already received:
// `interrupted` is called once (FUSE sends INTERRUPT), and the wait goes on without signals.
typedef struct {
    void (*interrupted)(void *context, uint64_t id);
    void *context;
} KernelChannelCall;

// Sends a message made of `parts` and sleeps until it is answered; copies the reply (at most
// `capacity` bytes) to `reply`. `task` is the calling thread (signals end the wait), or NULL
// for a call that signals do not interrupt. Returns the reply's full length, -ENOTCONN when the
// channel is or becomes aborted, -EINTR when a signal came before the message was received (it
// is then withdrawn), -EMSGSIZE for a message larger than KERNEL_CHANNEL_PAYLOAD.
int64_t kernel_channel_call(KernelChannels *channels, uint32_t channel, uint64_t id, uint32_t priority,
                            const KernelChannelPart *parts, size_t count, void *reply, size_t capacity,
                            struct KernelTask *task, const KernelChannelCall *call);
// A message without a reply. 0, -ENOTCONN, -EMSGSIZE.
int kernel_channel_send(KernelChannels *channels, uint32_t channel, uint64_t id, uint32_t priority,
                        const KernelChannelPart *parts, size_t count);
// The same one-way send without waiting for a slot. Returns -EAGAIN if all slots are in use.
int kernel_channel_try_send(KernelChannels *channels, uint32_t channel, const KernelChannelPart *parts, size_t count);
// One-way send that also records an optional Darwin SEND_ONCE reply channel handle so that
// channel abort or receiver death delivers MACH_NOTIFY_SEND_ONCE (71) to `reply_channel`.
int kernel_channel_try_send_reply(KernelChannels *channels, uint32_t channel, const KernelChannelPart *parts,
                                  size_t count, uint32_t reply_channel);
// One-way send for Darwin SEND_ONCE replies and notifications: per XNU ipc_mqueue_send,
// SEND_ONCE rights bypass per-port qlimit and may consume the global reply slot reserve.
int kernel_channel_try_send_urgent(KernelChannels *channels, uint32_t channel, const KernelChannelPart *parts,
                                   size_t count, uint32_t reply_channel);
// Atomically queue a message and transfer the named receive holds from this
// process to that message. Each private prefix precedes the channel's existing
// shared queue. On error the receive holds and both queues are unchanged.
int kernel_channel_send_moves(KernelChannels *channels, uint32_t carrier, KernelChannelMessage message,
                              const KernelChannelMove *moves, size_t count);
// Claim all the message's receive holds, or none. Only the process receiving on
// the carrier may claim or discard a hold. Discarding destroys its receive end.
void kernel_channel_stage_moves(KernelChannels *channels, uint32_t carrier, const uint32_t *handles, size_t count);
int kernel_channel_claim_moves(KernelChannels *channels, uint32_t carrier, const uint32_t *handles, size_t count);
void kernel_channel_discard_move(KernelChannels *channels, uint32_t carrier, uint32_t handle);
// A message whose receiver replies, with nobody waiting for the reply: it frees the slot (FUSE's
// RELEASE, which Linux sends in the background). 0, -ENOTCONN, -EMSGSIZE. Never sleeps on the
// receiver, only for a free slot.
int kernel_channel_post(KernelChannels *channels, uint32_t channel, uint64_t id, uint32_t priority,
                        const KernelChannelPart *parts, size_t count);
// Takes the next message, highest priority first and in order within one: copies it to
// `buffer` and returns its length. Sleeps when none is queued, unless `nonblock` (-EAGAIN);
// returns the channel's shut_error once it is shut or aborted and empty, -EINTR for a signal. A
// message longer than `capacity` fails its caller with -EIO and the receive with -EINVAL.
int64_t kernel_channel_receive(KernelChannels *channels, uint32_t channel, void *buffer, size_t capacity,
                               int nonblock, struct KernelTask *task);
// Receives a Mach message together with one process receipt per attached object.
int64_t kernel_channel_receive_objects(KernelChannels *channels, uint32_t channel, void *buffer, size_t capacity,
                                       struct KernelTask *task, KernelChannelObjects *objects);
// Also returns the sequence of the channel packet, for correlation with its eventual receiver.
int64_t kernel_channel_receive_tracked(KernelChannels *channels, uint32_t channel, void *buffer, size_t capacity,
                                       struct KernelTask *task, KernelChannelObjects *objects, uint64_t *sequence);
// Answers message `id`: 0, or -ENOENT when no received message has that id (it was withdrawn,
// answered, or never was), -EINVAL for a reply longer than KERNEL_CHANNEL_PAYLOAD.
int kernel_channel_reply(KernelChannels *channels, uint32_t channel, uint64_t id, const KernelChannelPart *parts,
                         size_t count);
// Poll hint only. A positive result requires a nonblocking receive to recheck
// the handle and ownership under the channel lock. Never use it for notifications.
int kernel_channel_may_receive(KernelChannels *channels, uint32_t channel);
// Whether a receive would not sleep: a message is queued, or the channel is shut or aborted.
int kernel_channel_ready(KernelChannels *channels, uint32_t channel);
int kernel_channel_is_dead(KernelChannels *channels, uint32_t channel);
void kernel_channel_sender_add(KernelChannels *channels, uint32_t channel);
void kernel_channel_sender_drop(KernelChannels *channels, uint32_t channel);
int kernel_channel_no_senders(const KernelChannels *channels, uint32_t channel, uint32_t *mscount);
// O(1) lock-free check: whether a non-blocking send to `channel` currently has room.
int kernel_channel_can_send(const KernelChannels *channels, uint32_t channel);
// O(1) lock-free monotonic counter bumped on any channel queue/abort/space/no-senders change.
uint64_t kernel_channels_activity_seq(const KernelChannels *channels);
// O(1) lock-free per-PID bucket counter bumped when a channel held by `pid` queues a message or hits no-senders.
uint64_t kernel_channels_pid_activity_seq(const KernelChannels *channels, int32_t pid);
uint64_t kernel_channels_pid_ready_word(const KernelChannels *channels, int32_t pid, size_t word);
void kernel_channels_pid_ready_clear(KernelChannels *channels, int32_t pid, size_t cidx);
void kernel_channels_pid_ready_set(KernelChannels *channels, int32_t pid, size_t cidx);
// O(1) lock-free counter bumped when any channel aborts (dead-name) or frees queue space (send-possible).
uint64_t kernel_channels_notify_seq(const KernelChannels *channels);
uint64_t kernel_channels_dead_seq(const KernelChannels *channels);
void kernel_channel_mark_dead_watch(KernelChannels *channels, uint32_t handle);
static inline const _Atomic uint64_t *kernel_channels_pid_ready_words(const KernelChannels *channels, int32_t pid) {
    if (!channels || !channels->area || pid <= 0) return NULL;
    return channels->area->pid_ready_bits[(unsigned)pid & (KERNEL_CHANNEL_PID_BUCKETS - 1)];
}
// O(1) lock-free lookup of the root-namespace PID (process->pid) currently holding the receive
// right (holders[0]) on `channel`, or 0 if unowned/invalid.
int32_t kernel_channel_receiver_pid(const KernelChannels *channels, uint32_t channel);
// O(1) lock-free diagnostic snapshot of a channel's ownership/queue state.
void kernel_channel_debug_info(const KernelChannels *channels, uint32_t channel, uint32_t *state,
                               uint32_t *receive_in, int32_t *receive_owner, uint32_t *queued,
                               int32_t *send_once_holder);
// O(1) lock-free check: whether root-namespace `pid` currently holds the receive right on `channel`.
int kernel_channel_held_by(const KernelChannels *channels, uint32_t channel, int32_t pid);
// Updates holder/sender host PIDs after multi-process snapshot restore.
void kernel_channels_rebind_host(KernelChannels *channels, int32_t pid, int64_t new_host);
// Serializes/restores active channels, holders, and queued message slots/payloads.
void kernel_channels_snapshot_save(struct SnapshotWriter *out, const KernelChannels *channels);
int kernel_channels_snapshot_restore(struct SnapshotReader *in, KernelChannels *channels);
// This process's listener, told after a thread of this process queued a message on any channel
// (and after an abort or shut): a receiver's poll in this process wakes from it.
void kernel_channel_listen(KernelChannels *channels, void (*listener)(void *context, uint32_t channel),
                           void *context);

// Process `pid` (host process `host`) is gone: its holds go (a channel left without holders is
// aborted), its queued calls are withdrawn and its received ones abandoned.
void kernel_channel_process_gone(KernelChannels *channels, int32_t pid, int64_t host);

// The area's lock, for the channel's user record, and the user record itself (NULL if absent).
void kernel_channel_lock(KernelChannels *channels);
void kernel_channel_unlock(KernelChannels *channels);
void *kernel_channel_user(KernelChannels *channels, uint32_t channel);
// Under the lock: the user changed its record; unlocks, and wakes kernel_channel_wait_user.
void kernel_channel_user_changed(KernelChannels *channels);
// Sleeps until `ready` (called under the lock with the channel's user record) is true: 0, or
// -ENOTCONN when the channel is aborted, -EBADF when it is gone, -EINTR for a signal (`task`).
int kernel_channel_wait_user(KernelChannels *channels, uint32_t channel, int (*ready)(const void *user),
                             struct KernelTask *task);

#endif
