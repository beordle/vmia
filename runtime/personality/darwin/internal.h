#ifndef VMIA_CORE_DARWIN_INTERNAL_H
#define VMIA_CORE_DARWIN_INTERNAL_H

// Internal interfaces shared across Darwin personality compilation units in core/task/
// (darwin_syscall.c, darwin_iokit.c, darwin_socket.c, ...). Not part of the public kernel API.

#include "personality/darwin/state.h"
#include "core/event/kernel_lock.h"
#include "core/instance/channel.h"
#include "core/task/task.h"

struct Instance;

enum {
    MACH_SEND = 1, MACH_RECEIVE = 2, MACH_RECEIVE_LARGE = 4, MACH_SEND_TIMEOUT = 0x10,
    MACH_SEND_INTERRUPT = 0x40, MACH_RECEIVE_TIMEOUT = 0x100,
    MACH_RECEIVE_INTERRUPT = 0x400,
    MACH_SEND_INVALID_DATA = 0x10000002, MACH_SEND_INVALID_DEST = 0x10000003, MACH_SEND_TIMED_OUT = 0x10000004,
    MACH_SEND_INTERRUPTED = 0x10000007,
    MACH_SEND_INVALID_RIGHT = 0x1000000a, MACH_RECEIVE_INVALID_NAME = 0x10004002,
    MACH_RECEIVE_TIMED_OUT = 0x10004003, MACH_RECEIVE_TOO_LARGE = 0x10004004,
    MACH_RECEIVE_INTERRUPTED = 0x10004005, MACH_RECEIVE_PORT_CHANGED = 0x10004006, MACH_RECEIVE_INVALID_DATA = 0x10004008,
    MACH_RECEIVE_PORT_DIED = 0x10004009, MACH_RECEIVE_IN_SET = 0x1000400a,
    MACH_MOVE_RECEIVE = 16, MACH_MOVE_SEND = 17, MACH_MOVE_SEND_ONCE = 18,
    MACH_COPY_SEND = 19, MACH_MAKE_SEND = 20, MACH_MAKE_SEND_ONCE = 21,
    // Inline fast-path limit inside a KernelChannelSlot; larger Mach messages (up to
    // MACH_MESSAGE_MAX, XNU-style dynamic kmsg) spill into a shared-memory object, and
    // OOL descriptors coalesce into a single page-aligned shared-memory arena.
    MACH_INLINE_MAX = 64 * 1024, MACH_MESSAGE_MAX = 16 * 1024 * 1024,
    MACH_DESCRIPTORS_MAX = 4096, MACH_CHANNEL_DESCRIPTORS = KERNEL_CHANNEL_OBJECTS,
    MACH_CHANNEL_SERVICE_PROXY = 248, // private descriptor type for a cross-process host service/fence port right
    MACH_CHANNEL_BOOTSTRAP = 249, // private descriptor type for a sent bootstrap port right
    MACH_CHANNEL_TASK_SELF = 250, // distinguish direct self transfers from name-only rights
    MACH_CHANNEL_TASK_ID_TOKEN = 251, // private descriptor type for a task identity token
    MACH_CHANNEL_IOKIT = 252, // private descriptor type for a sent IOKit service/accelerator port (payload = iokit_object)
    MACH_CHANNEL_AUDIT_SESSION = 253, // private descriptor type for a sent audit_session_t (payload = asid)
    MACH_CHANNEL_TASK_NAME = 254, // private descriptor type for a sent task_name_t (payload = pid)
    MACH_CHANNEL_OBJECT = 255, // private descriptor type for a queued shared memory receipt
};

enum {
    DARWIN_MPO_CONTEXT_AS_GUARD = 1,
    DARWIN_MPO_STRICT = 0x20,
    DARWIN_MPO_IMMOVABLE_RECEIVE = 0x80,
    DARWIN_MPO_SERVICE_PORT = 0x400,
    DARWIN_MPO_CONNECTION_PORT = 0x800,
    DARWIN_MPO_ENFORCE_REPLY_PORT = 0x2000,
    DARWIN_MPO_CONNECTION_PORT_WITH_PORT_ARRAY = 0x10000,
    DARWIN_MPO_PORT_TYPE = 0x1dc00,
    DARWIN_MACH_PORT_QLIMIT_MAX = 1024,
};

typedef struct DarwinMachPacket {
    struct DarwinMachPacket *next;
    uint64_t record_sequence;
    unsigned char *forwarded;
    int from_channel;
    uint8_t pooled;
    DarwinMachHeader header;
    uint32_t audit[8];
    uint32_t backup_name;
    uint64_t backup_guard;
    KernelChannelObjects objects;
    KernelObjectId *ext_objects;
    uint32_t ext_obj_count;
    uint32_t ool_inline_offset;
    uint32_t ool_inline_size;
    unsigned char body[];
} DarwinMachPacket;

// IOKit registry and user-client object kinds.
enum {
    IO_MAIN, IO_ITERATOR, IO_REGISTRY_ROOT, IO_PLATFORM, IO_RESOURCES, IO_SURFACE_ROOT,
    IO_ARM_IO, IO_DISPLAY_CONTROLLER, IO_FRAMEBUFFER, IO_POINTER, IO_KEYBOARD, IO_HID_SYSTEM, IO_ACCELERATOR,
    IO_DIAGNOSTIC_DATA, IO_PM_ROOT_DOMAIN, IO_NVRAM, IO_POWER_SOURCE, IO_SMC,
    IO_NET_CONTROLLER, IO_NET_INTERFACE, IO_BACKLIGHT, IO_ALS, IO_VIRTIO_SOUND,
    IO_STORAGE_DEVICE, IO_MEDIA, IO_USB_CONTROLLER, IO_BLUETOOTH, IO_MEDIA_KEYS, IO_WATCHDOG, IO_CHOSEN,
    IO_MANIFEST_PROPS, IO_LIFS, IO_APFS_CONTAINER, IO_APPLE_KEYSTORE, IO_APPLE_CREDENTIAL_MANAGER,
    IO_CHOSEN_ASMB, IO_PRODUCT, IO_BOOT_POLICY, IO_ENDPOINT_SECURITY,
    IO_REGISTRY_END, IO_CLOSED_CLIENT = IO_REGISTRY_END,
    IO_HID_CLIENT, IO_HID_OPEN_CLIENT, IO_HID_KBD_CLIENT, IO_HID_KBD_OPEN_CLIENT,
    IO_HID_EVENT_POINTER_CLIENT, IO_HID_EVENT_KBD_CLIENT, IO_HID_EVENT_CONSUMER_CLIENT,
    IO_HID_SYSTEM_CLIENT, IO_PM_ROOT_DOMAIN_CLIENT, IO_ACCELERATOR_CLIENT, IO_SMC_CLIENT,
    IO_BACKLIGHT_CLIENT, IO_VIRTIO_SOUND_CLIENT, IO_WATCHDOG_CLIENT, IO_REGISTRY_ITERATOR,
    IO_SURFACE_CLIENT, IO_LIFS_CLIENT, IO_FRAMEBUFFER_CLIENT, IO_APFS_CLIENT,
    IO_APPLE_KEYSTORE_CLIENT, IO_APPLE_CREDENTIAL_MANAGER_CLIENT, IO_BOOT_POLICY_CLIENT,
    IO_ENDPOINT_SECURITY_CLIENT,
};
enum { IO_SERVICE_PLANE, IO_DEVICE_TREE_PLANE, IO_POWER_PLANE, IO_PLANE_COUNT };

_Static_assert(IO_REGISTRY_END < 64, "registry entries fit in the iterator mask");
#define IO_ENTRY_BIT(entry) (UINT64_C(1) << (entry))

// ---- IOKit Subsystem (defined in darwin_iokit.c) ------------------------------------------------

void darwin_hid_poll(KernelTask *task, const DarwinHost *darwin);
uint32_t darwin_iokit_import_port(DarwinAbiState *state, const DarwinHost *darwin, uint16_t object);
int darwin_iokit_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address,
                     uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity);
uint32_t darwin_shared_event_signal(KernelTask *task, const DarwinHost *darwin, uint32_t event_port,
                                    uint64_t new_value);
uint32_t darwin_shared_event_wait(KernelTask *task, uint32_t event_port, uint64_t target_value,
                                  uint64_t timeout_ms);

// ---- BSD Socket Translation (defined in darwin_socket.c) ----------------------------------------

int64_t darwin_socket_call(KernelTask *task, int64_t number, const uint64_t args[8]);

// ---- BSD Filesystem & Attrlist (defined in darwin_fs.c) ----------------------------------------

int64_t darwin_chflags_at(KernelTask *task, int dirfd, uint64_t path, uint32_t flags, int nofollow);
int64_t darwin_chmod_extended(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int by_fd);
int darwin_fchflags(KernelTask *task, int fd, uint32_t flags);
int darwin_fgetattrlist(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[8]);
int64_t darwin_file_status(KernelTask *task, GuestSyscall *call);
int64_t darwin_fsctl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int by_fd);
int darwin_fstatfs(KernelTask *task, const GuestMemory *memory, int fd, uint64_t output);
int darwin_getattrlist(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[8]);
int64_t darwin_getattrlistbulk(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]);
int64_t darwin_getdirentries64(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]);
int64_t darwin_getfsstat(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]);
int darwin_fd_guest_path(KernelTask *task, int fd, char *path, size_t cap);
int darwin_getpath(KernelTask *task, const GuestMemory *memory, const uint64_t args[6]);
int darwin_has_entitlement(KernelTask *task, const char *name);
int64_t darwin_ioctl(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]);
int darwin_iopolicy(KernelTask *task, const uint64_t args[6]);
int64_t darwin_mk_extended(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int is_mkdir);
int64_t darwin_fsgetpath(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
int64_t darwin_open(KernelTask *task, const DarwinHost *darwin, GuestSyscall *call, uint64_t guard, unsigned guard_flags);
int64_t darwin_open_extended(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[6]);
void darwin_opened_paths_destroy(struct DarwinOpenedPaths *paths);
int32_t darwin_mount_fsid0(const KernelMount *mount, const char *mounted_on, const KernelStatfs *status, uint64_t dev);
int darwin_open_flags(uint64_t guest, uint64_t *common);
int64_t darwin_priority(KernelTask *task, const uint64_t args[6], int set);
int64_t darwin_resource_limit(KernelTask *task, GuestSyscall *call, int set);
int64_t darwin_setattrlist(KernelTask *task, const GuestMemory *memory, int fd, uint64_t path, const uint64_t attributes[4]);
int darwin_shm(KernelTask *task, const uint64_t args[8], int unlink);
int darwin_stat(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int64_t syscall);
int64_t darwin_stat_extended(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int64_t syscall);
int darwin_statfs(KernelTask *task, const GuestMemory *memory, uint64_t name, uint64_t output);
int darwin_user_vault(KernelTask *task, const char *path, const KernelStat *status, const char *label);
int64_t darwin_utimes(KernelTask *task, const GuestMemory *memory, uint64_t object, uint64_t address, int by_fd);
void darwin_volume_identity(KernelStat *st, const KernelMount *mount);
int darwin_validate_xsecurity(const GuestMemory *memory, uint64_t xsec_addr);

// ---- Kqueue / Poll / Select (defined in darwin_kqueue.c) ----------------------------------------

enum { DARWIN_EVFILT_READ = -1, DARWIN_EVFILT_WRITE = -2, DARWIN_EVFILT_PROC = -5, DARWIN_EVFILT_SOCK = -13 };

int64_t darwin_kevent(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int is_64);
void darwin_kevent_detach(KernelTask *task, int fd, const uint64_t *guard);
void darwin_kevent_wake_all(DarwinAbiState *state, int kq);
void darwin_kevent_wake_machport(DarwinAbiState *state, const DarwinPort *port);
int64_t darwin_poll(KernelTask *task, const uint64_t args[8]);
int64_t darwin_select(KernelTask *task, const uint64_t args[8], int is_pselect);
void darwin_wait_mask_end(KernelTask *task, int64_t result);
void kevent_deactivate(DarwinAbiState *state, size_t slot);
uint16_t kevent_ident_bucket(uint64_t ident);

// ---- Bootstrap / Built-in XPC / Service RPC (defined in darwin_bootstrap.c) ---------------------

int darwin_bootstrap_deliver_reply(KernelTask *task, const DarwinHost *darwin, DarwinPort *reply, uint64_t address, uint32_t capacity, uint32_t options, const unsigned char *message);
int darwin_bootstrap_error(KernelTask *task, const DarwinHost *darwin, uint64_t address, DarwinPort *reply, uint32_t capacity, uint32_t options, int status);
int darwin_bootstrap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t send_address, uint64_t receive_address, DarwinPort *reply, uint32_t sent, uint32_t capacity, uint32_t options);
int darwin_cfprefsd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_clock_time_rpc(const GuestMemory *memory, uint64_t address, uint32_t clock, uint32_t local, uint32_t sent, uint32_t capacity);
uint32_t darwin_configd_port(DarwinAbiState *state);
uint32_t darwin_nwi_port(DarwinAbiState *state);
uint32_t darwin_dnssd_port(DarwinAbiState *state);
int darwin_configd_rpc(KernelTask *task, uint64_t send_address, uint64_t receive_address, uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity);
int darwin_nwi_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_dnssd_send(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint32_t sent, uint32_t bits, uint32_t id, uint32_t local);
int darwin_fsevents_rpc(KernelTask *task, uint64_t receive_address, uint32_t local, uint32_t id, uint32_t capacity);
int darwin_dirhelper_rpc(KernelTask *task, uint64_t receive_address, uint32_t local, uint32_t id, uint32_t capacity);
int darwin_libinfo_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_lsd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int64_t darwin_map_shareable(KernelTask *task, const DarwinHost *darwin, uint64_t size);
int darwin_make_entry_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t request_address, uint64_t response_address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_memory_entry_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t request_address, uint64_t response_address, uint32_t local, uint32_t sent, uint32_t capacity);
int64_t darwin_necp_client_action(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[8]);
int darwin_pasteboard_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
void darwin_process_remote_maps(KernelTask *task, const DarwinHost *darwin);
int darwin_remap_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_remote_map_rpc(KernelTask *task, const DarwinHost *darwin, const DarwinPort *server, uint64_t request_address, uint64_t response_address, uint32_t local, uint32_t sent, uint32_t capacity);
int darwin_restartable_rpc(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t local, uint32_t id, uint32_t sent, uint32_t capacity);
int darwin_service_reply(KernelTask *task, const DarwinHost *darwin, uint32_t service_flags, unsigned char *native, uint32_t local, uint64_t address, uint32_t capacity);
int darwin_service_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, DarwinPort *reply, uint64_t address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id);
int darwin_trustd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_runningboard_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_secinitd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_containermanagerd_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);
int darwin_xpc_stub_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *server, uint64_t send_address, uint64_t receive_address, uint32_t sent, uint32_t capacity, uint32_t bits, uint32_t options, uint32_t id, uint32_t local, uint32_t timeout_arg);

// ---- Psynch Mutex / CV / RWLock and Ulock (defined in psynch.c) ---------------------------------

int64_t darwin_cond_clrprepost(KernelTask *task, const uint64_t args[8]);
int64_t darwin_cond_signal(KernelTask *task, const uint64_t args[8], int broadcast);
int64_t darwin_cond_wait(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
int64_t darwin_mutex_wait_or_drop(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int drop);
int darwin_psynch_validate(KernelTask *task, const DarwinHost *darwin, int64_t number, const uint64_t args[8]);
int64_t darwin_rwlock_op(KernelTask *task, const DarwinHost *darwin, int64_t number, const uint64_t args[8]);
int64_t darwin_ulock(KernelTask *task, int64_t number, const uint64_t args[8]);
int darwin_ulock_owner_error(KernelTask *task, uint64_t address, uint32_t expected);

// ---- Sysctl (defined in darwin_sysctl.c) -------------------------------------------------------

int darwin_sysctl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6], int byname);

// ---- Process / Audit Helpers (defined in darwin_syscall.c) --------------------------------------

DarwinAuditInfo darwin_audit_info(const KernelTask *task);
void darwin_audit_token(KernelTask *task, uint32_t token[8]);
int darwin_external_service_allowed(const KernelTask *task);
uint32_t darwin_process_version(KernelProcessTable *table, int32_t pid);
void darwin_audit_sync_initial_flag(DarwinAuditInfo *info);
int darwin_translate_access_mode(KernelTask *task, uint64_t darwin_mode, int eaccess, uint64_t *out_mode);

// ---- Mach ---------------------------------------------------------------------------------------
// What the rest of the personality calls; what the mach files share is in personality/darwin/mach.h.

// mach_port.c: the port name space.
DarwinPort *darwin_port(DarwinAbiState *state, uint32_t name);
DarwinPort *darwin_port_at(DarwinAbiState *state, size_t index);
void darwin_port_clear(DarwinAbiState *state, DarwinPort *port);
int darwin_port_reply(const GuestMemory *memory, uint64_t address, uint32_t local, uint32_t port, int32_t id);
void darwin_port_set_kind(DarwinAbiState *state, DarwinPort *port, uint32_t kind);
uint32_t darwin_receive_port(DarwinAbiState *state, uint32_t options, uint32_t limit, uint64_t guard);
uint32_t darwin_import_object_port(DarwinAbiState *state, struct Instance *instance, KernelObjectId object);
void darwin_rebuild_port_indices(DarwinAbiState *state);
DarwinPort *darwin_import_service(DarwinAbiState *state, const DarwinHost *darwin, uint32_t service_flags, uint32_t endpoint);
int darwin_mach_export(KernelTask *task, DarwinPort *port);
void darwin_mach_forget_unreferenced(DarwinAbiState *state, DarwinPort *port);
uint32_t darwin_mach_import_send(DarwinAbiState *state, uint32_t channel);
void darwin_object_port_drop(DarwinAbiState *state, DarwinPort *port);
uint32_t darwin_mach_import(DarwinAbiState *state, uint32_t channel, int once);
int darwin_object_port(const DarwinPort *port);
uint32_t *darwin_system_send_refs(DarwinAbiState *state, uint32_t name);
DarwinPort *darwin_task_send_right(DarwinAbiState *state, uint32_t kind, int32_t pid, uint64_t identity);
void darwin_task_send_rollback(DarwinAbiState *state, DarwinPort *port);
DarwinPort *darwin_thread_right(DarwinAbiState *state, uint32_t name);

// mach_right.c: operations on rights.
int darwin_port_mod_refs(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[6]);
int darwin_iokit_port_mod_refs(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6]);
int darwin_port_construct(KernelTask *task, const uint64_t args[6]);
int darwin_port_deallocate_name(KernelTask *task, const DarwinHost *darwin, uint64_t target_task, uint32_t name);
int darwin_port_destruct(DarwinAbiState *state, const DarwinHost *darwin, const uint64_t args[8]);
int darwin_port_get_attributes_trap(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[6]);
int darwin_port_guard(DarwinAbiState *state, const uint64_t args[8], int guard);
int darwin_port_insert_send(DarwinAbiState *state, const uint64_t args[8]);
int darwin_port_move_member(DarwinAbiState *state, const uint64_t args[8]);
int darwin_port_set_member(DarwinAbiState *state, const uint64_t args[8], int insert);
int darwin_port_type(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]);
int darwin_receive_port_create(const GuestMemory *memory, DarwinAbiState *state, uint64_t address, uint32_t options, uint32_t limit, uint64_t guard, int kind);

// mach_message.c: messages in one process.
DarwinMachPacket *darwin_mach_packet_alloc(DarwinAbiState *state, size_t body_bytes);
void darwin_mach_enqueue(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, DarwinMachPacket *packet);
DarwinPort *darwin_mach_ready_port(DarwinAbiState *state, DarwinPort *port);
KernelThreadBlocker *darwin_task_blocker(KernelTask *task);
void darwin_mach_clear(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port);
int darwin_mach_receive_wait(KernelTask *task, const DarwinHost *darwin, uint32_t name, uint64_t address, uint32_t capacity, uint32_t options, uint32_t timeout);

// mach_channel.c: messages between processes.
void darwin_mach_send_once_notify(DarwinAbiState *state, DarwinPort *port);

// mach_notify.c: port notifications.
int darwin_port_request_notification(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);

// mach_timer.c: timers.
int64_t darwin_timer_trap(KernelTask *task, const DarwinHost *darwin, int64_t number, const uint64_t args[8]);

// mach_semaphore.c: semaphores.
int darwin_semaphore_trap(const DarwinHost *darwin, DarwinAbiState *state, int64_t number, const uint64_t args[8]);
int darwin_semwait_signal(const DarwinHost *darwin, DarwinAbiState *state, const uint64_t args[8]);

// mach_task.c: task and thread ports.
int darwin_activity_ids(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
int darwin_resolve_bootstrap(KernelTask *task, uint32_t name, DarwinBootstrapPort *bootstrap);
int darwin_resolve_special_channel(KernelTask *task, uint32_t name, uint32_t *channel);
int darwin_task_voucher(const GuestMemory *memory, DarwinAbiState *state, const uint64_t args[8]);

// mach_vm.c: memory.
int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size);
int darwin_mach_vm(KernelTask *task, int64_t number, const uint64_t args[6]);

// mach.c: the message trap.
int darwin_mach_rpc(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
int darwin_mach_rpc_try_fast(KernelTask *task, const uint64_t args[8], int *out_ret);
int darwin_workqueue_ctl_try_fast(KernelTask *task, const uint64_t args[8], int64_t *out_ret);

static inline void darwin_port_cache_evict(DarwinAbiState *state, uint32_t name) {
    uint32_t idx = (name >> 2) & 31u;
    if (__atomic_load_n(&state->sink_port_cache[idx], __ATOMIC_RELAXED) == name)
        __atomic_store_n(&state->sink_port_cache[idx], 0, __ATOMIC_RELEASE);
    if (__atomic_load_n(&state->receive_port_cache[idx], __ATOMIC_RELAXED) == name)
        __atomic_store_n(&state->receive_port_cache[idx], 0, __ATOMIC_RELEASE);
}

// ---- Spawn / Signals / Fileports (defined in darwin_spawn.c) ------------------------------------

int64_t darwin_fileport_makefd(KernelTask *task, const uint64_t args[8]);
int64_t darwin_fileport_makeport(KernelTask *task, const uint64_t args[8]);
int darwin_mac_syscall(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
void darwin_sandbox_references_clear(DarwinAbiState *state);
int darwin_sigaction(KernelTask *task, const uint64_t args[8]);
int darwin_sigprocmask(KernelTask *task, const uint64_t args[8]);
int64_t darwin_spawn(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);
int darwin_sysv_ipc(KernelTask *task, enum KernelDarwinSandboxSysVOp kind);

// Direct Darwin calls enter without the BSD syscall locks (locks->mm). Protect the
// guest VMA tree (memory->region_root) against concurrent mmap/munmap/mprotect edits
// by sibling threads during validation and copy.
static inline int darwin_guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int err = guest_copy_in(memory, address, out, size);
    if (took) kernel_lock_release(task);
    return err;
}
static inline int darwin_guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int err = guest_copy_out(memory, address, data, size);
    if (took) kernel_lock_release(task);
    return err;
}
static inline int darwin_guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int err = guest_copy_string(memory, address, out, capacity);
    if (took) kernel_lock_release(task);
    return err;
}
static inline size_t darwin_guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    size_t n = guest_memory_prefix(memory, start, size, required);
    if (took) kernel_lock_release(task);
    return n;
}
static inline int darwin_guest_memory_access_at(const GuestMemory *memory, uint64_t address) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int acc = guest_memory_access_at(memory, address);
    if (took) kernel_lock_release(task);
    return acc;
}
static inline int darwin_guest_memory_region_near(const GuestMemory *memory, uint64_t address, size_t *index) {
    KernelTask *task = kernel_current;
    int took = task && task->process && task->process->memory == memory && !task->locks_held && !task->block_depth;
    if (took) kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int found = guest_memory_region_near(memory, address, index);
    if (took) kernel_lock_release(task);
    return found;
}
#define guest_copy_in darwin_guest_copy_in
#define guest_copy_out darwin_guest_copy_out
#define guest_copy_string darwin_guest_copy_string
#define guest_memory_prefix darwin_guest_memory_prefix
#define guest_memory_access_at darwin_guest_memory_access_at
#define guest_memory_region_near darwin_guest_memory_region_near

#endif
