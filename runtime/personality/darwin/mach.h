#ifndef VMIA_PERSONALITY_DARWIN_MACH_H
#define VMIA_PERSONALITY_DARWIN_MACH_H

// What the files of the Mach subsystem (mach.c and mach_*.c) share among themselves. What the rest of
// the Darwin personality calls is in personality/darwin/internal.h.

#include "personality/darwin/internal.h"

// ---- The port name space (mach_port.c) ----------------------------------------------------------

// DarwinPort.timer.
enum { DARWIN_TIMER_IDLE = 1, DARWIN_TIMER_ARMED };

void darwin_port_link_set(DarwinAbiState *state, DarwinPort *set);
void darwin_port_unlink_set(DarwinAbiState *state, DarwinPort *set);
void darwin_port_mark_ready(DarwinAbiState *state, uint32_t slot);
void darwin_port_clear_ready(DarwinAbiState *state, uint32_t slot);
void darwin_port_mark_timer_armed(DarwinAbiState *state, uint32_t slot);
void darwin_port_clear_timer_armed(DarwinAbiState *state, uint32_t slot);
void darwin_track_channel_port(DarwinAbiState *state, DarwinPort *port);
void darwin_drop_active_channel(DarwinAbiState *state, size_t pos);
void darwin_untrack_channel_port(DarwinAbiState *state, DarwinPort *port);
void darwin_port_replace_keep_name(DarwinAbiState *state, DarwinPort *port, DarwinPort replacement);
DarwinPort *darwin_mach_send_alias(DarwinAbiState *state, uint32_t channel);
void darwin_rebuild_active_channel_ports(DarwinAbiState *state, int32_t pid);
int darwin_channel_reply(KernelTask *task, uint64_t address, uint32_t local, int32_t id, uint32_t channel);

// ---- Operations on rights (mach_right.c) --------------------------------------------------------

int darwin_manages_service_ports(KernelTask *task);
int darwin_port_get_refs(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                         uint32_t capacity);
int darwin_port_peek(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_port_extract_right(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                              uint32_t capacity);
int darwin_port_context_reply(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                              uint32_t capacity);
int darwin_port_set_context(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                            uint32_t capacity);
int darwin_port_set_attributes(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t local,
                               uint32_t sent, uint32_t capacity);
int darwin_port_is_connection_for_service(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                          uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_port_assert_guard(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                             uint32_t local, uint32_t sent, uint32_t capacity);

// ---- Messages in one process (mach_message.c) ---------------------------------------------------

// A thread waiting on a port's DarwinPort.receivers or senders.
typedef struct DarwinMachWait {
    struct DarwinMachWait *next;
    KernelThreadBlocker *blocker;
    int result;
} DarwinMachWait;

void darwin_mach_packet_free(DarwinAbiState *state, DarwinMachPacket *packet);
void darwin_mach_pop(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port);
void darwin_mach_drop_reply(DarwinAbiState *state, const DarwinMachHeader *header, int notify);
void darwin_mach_signal_receivers(DarwinAbiState *state, DarwinPort *port);
int darwin_mach_send_wait(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address,
                          DarwinMachHeader header, uint32_t options, uint32_t timeout);
int darwin_mach_send_local(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address,
                           DarwinMachHeader header, uint32_t options, uint32_t timeout);

// ---- Messages between processes (mach_channel.c) ------------------------------------------------

// Channel messages have no host pointers or guest-local port names. The receiving
// space assigns those names and supplies its own receive name and sequence number.
// Messages whose body exceeds MACH_INLINE_MAX spill their body into a shared-memory
// object referenced by 1-based ext_body_obj in the channel slot's objects[] table.
typedef struct {
    DarwinMachHeader header;
    uint32_t audit[8], reply_channel;
    uint32_t backup_name;
    uint64_t backup_guard;
    uint32_t ext_body_obj; // 0 = inline body follows envelope; >0 = 1-based objects[] index
    uint32_t ext_objs_obj; // 0 = no overflow objects; >0 = 1-based objects[] index of KernelObjectId[]
} DarwinMachEnvelope;

_Static_assert(sizeof(DarwinMachEnvelope) == KERNEL_CHANNEL_SEND_ONCE_NOTIFY_BYTES,
               "DarwinMachEnvelope size must match core channel.c MACH_NOTIFY_SEND_ONCE");

// Private receive-right metadata in the shared Mach queue's descriptor padding.
static const uint32_t MACH_CHANNEL_SERVICE_RECEIVE = UINT32_C(0x80000000);
static const uint32_t MACH_CHANNEL_ENFORCE_REPLY = UINT32_C(0x40000000);
static const uint32_t MACH_CHANNEL_SERVICE_RETURN = UINT32_C(0x20000000);

void darwin_mach_release_objects(DarwinAbiState *state, const KernelChannelObjects *objects);
void darwin_mach_send_once_notify_channel(KernelChannels *channels, uint32_t channel);
void darwin_mach_discard_moves(DarwinAbiState *state, uint32_t carrier, const void *body, size_t length);
int darwin_mach_drain_channel_send_once(DarwinAbiState *state, uint32_t channel);
int darwin_mach_copyout_channel(KernelTask *task, const DarwinHost *darwin, uint32_t carrier,
                                DarwinMachPacket *packet, uint64_t address, uint32_t padded,
                                const uint32_t *trailer);
int darwin_mach_send_channel(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                             DarwinMachHeader header, void *body, size_t length);

// ---- Port notifications (mach_notify.c) ---------------------------------------------------------

void darwin_deliver_no_senders(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                               uint32_t mscount);
void darwin_deliver_send_possible(KernelTask *task, const DarwinHost *darwin, DarwinPort *port);
void darwin_watch_writable(KernelTask *task, DarwinAbiState *state, int enable);
void darwin_sync_channel_notify_arm(KernelTask *task, DarwinAbiState *state);
void darwin_deliver_dead_name(KernelTask *task, const DarwinHost *darwin, DarwinPort *port);

// ---- Timers (mach_timer.c) ----------------------------------------------------------------------

int64_t darwin_mach_check_timers(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                                 int64_t deadline);

// ---- Semaphores (mach_semaphore.c) --------------------------------------------------------------

void darwin_semaphore_finish(DarwinPort *port, int result);
int darwin_semaphore_promote_shared(KernelTask *task, DarwinAbiState *state, DarwinPort *port);
int darwin_semaphore_create(KernelTask *task, const GuestMemory *memory, DarwinAbiState *state,
                            uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_semaphore_destroy(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                             uint32_t local, uint32_t sent, uint32_t capacity);

// ---- The host port (mach_host.c) ----------------------------------------------------------------

int darwin_calendar_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address, uint32_t local,
                        uint32_t sent, uint32_t capacity);
int darwin_host_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
                         uint64_t receive_address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_host_processor_info_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address,
                                   uint64_t receive_address, uint32_t local, uint32_t sent,
                                   uint32_t capacity);
int darwin_host_statistics_rpc(const GuestMemory *memory, const DarwinHost *darwin, uint64_t address,
                               uint64_t receive_address, uint32_t local, uint32_t sent, uint32_t capacity,
                               int32_t id);
int darwin_host_clock_rpc(const GuestMemory *memory, DarwinAbiState *state, uint64_t address, uint32_t local,
                          uint32_t sent, uint32_t capacity);
uint32_t darwin_host_port_channel(const KernelTask *task, unsigned which);
int darwin_host_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                             uint32_t capacity);
int darwin_set_host_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                                 uint32_t capacity);

// ---- Task and thread ports (mach_task.c) --------------------------------------------------------

int darwin_exception_ports_get(const GuestMemory *memory, uint64_t address, uint32_t local, uint32_t sent,
                               uint32_t capacity, uint32_t id);
int darwin_exception_ports_set(const GuestMemory *memory, uint64_t address, uint32_t local, uint32_t capacity,
                               uint32_t id);
int darwin_voucher_rpc(const GuestMemory *memory, uint64_t address, uint32_t local, uint32_t sent,
                       uint32_t capacity);
int darwin_register_ports(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                          uint32_t capacity);
int darwin_lookup_registered_ports(const GuestMemory *memory, DarwinAbiState *state, uint64_t address,
                                   uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_task_identity_token_rpc(KernelTask *task, const DarwinPort *server, uint64_t address,
                                   uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity);
int darwin_task_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                             uint32_t capacity);
int darwin_set_special_port(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent,
                            uint32_t capacity);
int darwin_task_info(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                     uint32_t sent, uint32_t capacity);
int darwin_task_policy(KernelTask *task, const DarwinPort *target, uint64_t address, uint32_t local,
                       uint32_t sent, uint32_t capacity, uint32_t id);
int darwin_thread_policy(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity,
                         uint32_t id);
int darwin_task_threads(KernelTask *task, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity);

// ---- Memory (mach_vm.c) -------------------------------------------------------------------------

int darwin_mach_vm_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address, uint32_t local,
                       uint32_t id, uint32_t sent, uint32_t capacity);

#endif
