#ifndef VMIA_CORE_DARWIN_SYSCALL_H
#define VMIA_CORE_DARWIN_SYSCALL_H

#include <stdatomic.h>

#include "core/gpu/gpu.h"
#include "core/guest.h"
#include "core/host.h"
#include "core/host_sync.h"
#include "personality/darwin/ptable.h"
#include "abi/darwin/bootstrap.h"
#include "abi/darwin/cache.h"
#include "abi/darwin/iokit.h"
#include "abi/darwin/wire.h"
#include "abi/darwin/sandbox.h"
#include "abi/guest_abi.h"

// A successful directory label operation precedes fchflags, which carries no label.
typedef struct {
    uint64_t dev, ino;
    uint32_t owner;
    char name[DARWIN_SANDBOX_STORAGE_LABEL_SIZE];
    char root_path[DARWIN_PATH_MAX];
} DarwinVaultLabel;

struct DarwinSemaphoreWait;
struct DarwinWorkqueueWait;
struct DarwinMachPacket;
struct DarwinMachWait;
struct KernelChannels;
struct KernelProcess;
struct DarwinMutexWait;
struct DarwinRwlockWait;
struct DarwinSurface;
struct DarwinSandboxReference;
struct MmSource;
struct KernelThreadBlocker;
struct SnapshotWriter;
struct SnapshotReader;
enum { DARWIN_PORT_PAGE = 64, DARWIN_PORT_PAGES = 256, DARWIN_PORTS = DARWIN_PORT_PAGE * DARWIN_PORT_PAGES,
       DARWIN_PORT_WORDS = DARWIN_PORTS / 64 };
enum {
    DARWIN_PORT_RECEIVE, DARWIN_PORT_SEMAPHORE, DARWIN_PORT_VOUCHER, DARWIN_PORT_SERVICE,
    DARWIN_PORT_THREAD, DARWIN_PORT_SET, DARWIN_PORT_REMOTE, DARWIN_PORT_IOKIT, DARWIN_PORT_SURFACE, DARWIN_PORT_DEAD,
    DARWIN_PORT_MEMORY_ENTRY, DARWIN_PORT_TASK_NAME, DARWIN_PORT_AUDIT_SESSION, DARWIN_PORT_FILEPORT,
    DARWIN_PORT_TASK_ID_TOKEN, DARWIN_PORT_CONFIGD, DARWIN_PORT_NWI, DARWIN_PORT_DNSSD, DARWIN_PORT_CFPREFSD,
    DARWIN_PORT_LIBINFO, DARWIN_PORT_LSD, DARWIN_PORT_XPC_STUB, DARWIN_PORT_PASTEBOARD, DARWIN_PORT_FSEVENTS,
    DARWIN_PORT_TRUSTD, DARWIN_PORT_RUNNINGBOARD, DARWIN_PORT_SECINITD, DARWIN_PORT_CONTAINERMANAGERD,
    DARWIN_PORT_DIRHELPER, DARWIN_PORT_WINDOWSERVER, DARWIN_PORT_CARENDERSERVER,
};

typedef struct {
    uint64_t pc, sp, tls, registers[6];
} DarwinThreadStart;

enum { DARWIN_TRACE_RING = 32 };

typedef struct {
    int64_t number;
    int64_t ret;
    int64_t enter_ns;
    int64_t dur_ns;
    uint64_t arg0, arg1, pc;
} DarwinTraceEntry;

typedef struct {
    uint8_t failed, readable, mapped;
} DarwinGuardFault;

// What the system call a thread is in returns beside its value (kernel_darwin_call).
typedef struct {
    int64_t number;
    uint64_t second;         // x1
    DarwinThreadStart start; // where the thread goes on instead, unless pc is 0
} DarwinCallEnd;

typedef struct {
    uint64_t stack_bottom, pthread;
    uint64_t workloop;
    uint32_t self_port, special_reply_port, priority, voucher;
    unsigned restart_pending, event_manager;
    uint8_t mach_send_done;
    // Live diagnostic snapshot & per-thread lock-free syscall flight recorder.
    int64_t trace_syscall;
    int64_t trace_enter_ns;
    uint64_t trace_arg0, trace_arg1, trace_arg5, trace_pc, trace_fp;
    // Last syscall-entry registers (updated atomically for cross-thread thread_get_state).
    uint64_t last_pc, last_sp, last_fp, last_lr;
    unsigned trace_in_syscall;
    uint32_t trace_ring_pos;
    DarwinTraceEntry trace_ring[DARWIN_TRACE_RING];
    // The most recent workqueue error receipt, keyed by absolute syscall
    // sequence so it cannot be attributed to a reused ring slot.
    uint32_t receipt_pos, receipt_fflags;
    int16_t receipt_filter;
    uint16_t receipt_flags;
    int receipt_error;
    DarwinGuardFault receipt_guard;
    // A failed kevent syscall has no error receipt. Keep its copy stage
    // separate from a successfully delivered EV_ERROR.
    uint32_t kevent_fault_pos;
    char kevent_fault_stage[24];
    int abi_lock_held;
    // pthread_setugid_np changes this thread's view, never the process credential.
    uint8_t has_thread_ids;
    KernelCredentials thread_cred;
    uint8_t cancel_state; // bit 0: canceled, bit 1: cancel disabled
    struct KernelThreadBlocker *wait_blocker; // reusable per-thread blocker for mach_msg/kevent
    uint32_t suspend_count;
    void *suspend_blocker; // KernelThreadBlocker * when self-suspended via thread_suspend
    DarwinCallEnd call_end;
} DarwinAbiThread;

enum { DARWIN_WORKQ_WORKLOOPS_MAX = 1024 };

typedef struct {
    uint64_t id;
    uint64_t dq_addr;
    unsigned spawning;
    uint32_t event_count;
    uint16_t hash_next; // 1-based next slot in workloop_head (or workloop_free_head when id == 0)
} DarwinWorkloop;

typedef struct {
    DarwinKevent event;
    uint64_t workloop;
    unsigned enabled, pending, dispatching, subscribed_notes;
    uint8_t suppressed, vanished;
    unsigned process_watch;
    KernelProcessLifecycle lifecycle;
    struct KernelThreadBlocker *sync_waiter;
    int64_t timer_deadline_ns;
    int64_t timer_interval_ns;
} DarwinWorkqueueEvent;

enum {
    DARWIN_WORKQ_EVENTS_MAX = 8192,
    DARWIN_WORKQ_HASH_SIZE = 16384,
    DARWIN_WORKQ_BITSET_WORDS = DARWIN_WORKQ_EVENTS_MAX / 64,
    DARWIN_WORKQ_NORMAL = 0,
    DARWIN_WORKQ_OVERCOMMIT = 1,
    DARWIN_WORKQ_COOPERATIVE = 2,
    DARWIN_WORKQ_POOLS = 3,
};

typedef struct {
    uint64_t pthread_entry, workqueue_entry;
    DarwinPthreadRegistration registration;
    DarwinWorkqueueConfig config;
    unsigned pthread_size, opened, workers;
    unsigned memory_pressure_started;
    uint32_t event_manager_dispatching;
    uint32_t pending[DARWIN_WORKQ_POOLS][7];
    struct DarwinWorkqueueWait *idle;
    struct DarwinWorkqueueWait *timer_waiter;
    int64_t timer_waiter_deadline;
    DarwinWorkloop workloops[DARWIN_WORKQ_WORKLOOPS_MAX];
    uint16_t workloop_head[DARWIN_WORKQ_WORKLOOPS_MAX]; // 1-based hash head into workloops[]
    uint16_t workloop_free_head;                        // 1-based free list of workloops[]
    uint16_t workloop_high;                             // high-water mark in workloops[]
    DarwinWorkqueueEvent events[DARWIN_WORKQ_EVENTS_MAX];
    size_t event_high_water;
    uint64_t pending_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint64_t timer_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint64_t proc_watch_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint64_t fd_watch_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint64_t suppressed_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint64_t sync_wait_bits[DARWIN_WORKQ_BITSET_WORDS];
    uint32_t pending_count, timer_count, proc_watch_count, fd_watch_count, suppressed_count, sync_wait_count;
    int64_t earliest_timer_ns; // 0 = unknown/dirty, >0 = min active timer deadline, -1 = none
    uint16_t event_hash[DARWIN_WORKQ_HASH_SIZE]; // 0 = empty, idx + 1 = events[idx]
    uint16_t mach_hash[DARWIN_WORKQ_HASH_SIZE];  // 0 = empty, idx + 1 = EVFILT_MACHPORT events[idx]
    uint16_t free_slots[DARWIN_WORKQ_EVENTS_MAX];
    uint16_t free_count;
    // Lock-free signal staging for kernel_signal_post (called under KSYS_LOCK_SIGNALS).
    _Atomic uint64_t signal_pending_bits;
    _Atomic uint32_t signal_pending_counts[64];
} DarwinWorkqueue;

typedef struct {
    int32_t type, fd;
    union {
        struct {
            int32_t flags_or_target;
            uint16_t mode;
            char path[1024];
        };
        char directory[1024];
    };
} DarwinSpawnFileAction;

typedef struct {
    uint32_t channel;
    int cleared;
} DarwinBootstrapPort;

typedef struct {
    uint64_t exec[6];
    KernelDarwinCoalitionMembership coalitions;
    DarwinBootstrapPort bootstrap;
    uint32_t registered_channels[3];
    uint32_t registered_count;
    int set_bootstrap, set_registered, set_exec, disclaim_responsibility;
    uint16_t flags;
    uint32_t default_signals, signal_mask;
    int32_t pgroup, audit_session;
    int set_uid, set_gid, set_groups, set_login;
    uint32_t uid, gid, ngroups, groups[16];
    char login[KERNEL_DARWIN_LOGIN_BYTES];
    uint32_t file_count;
    DarwinSpawnFileAction *files;
} DarwinSpawnRequest;

typedef struct {
    uint32_t mount_flags, volume_format, volume_format_valid;
    uint64_t extended_flags;
} DarwinFileVolume;

enum {
    DARWIN_SERVICE_FLAG_NONE = 0,
    DARWIN_SERVICE_FLAG_WRITABLE_MEM = 1u << 0, // memory entries returned by this service may map RW
    DARWIN_SERVICE_FLAG_GRAPHICS = 1u << 1,     // graphics-capable external service
    DARWIN_SERVICE_FLAG_CONNECTIONS = 1u << 2,    // accepts a new connection receive right
    DARWIN_SERVICE_FLAG_NOTIFY = 1u << 3,         // host notification center, separate shared memory namespace
    DARWIN_SERVICE_FLAG_IMMOVABLE_SEND = 1u << 4, // host send right cannot be transferred in a message descriptor
    DARWIN_SERVICE_FLAG_SINK = 1u << 5,           // in-kernel null-sink service (e.g. com.apple.diagnosticd)
};

typedef struct {
    int64_t (*spawn)(struct KernelTask *task, const DarwinSpawnRequest *request);
    void (*coalition_write_limit_exceeded)(uint64_t id, uint64_t threshold_bytes);
    int (*sysctl_mib)(const char *name, int *mib, size_t *count);
    int (*sysctl_read)(const char *name, void *data, size_t *size);
    int (*read_host_info)(int32_t flavor, int32_t result[12]);
    int (*read_host_statistics)(int wide, int32_t flavor, int32_t *words, uint32_t *count);
    int (*timebase)(uint32_t result[2]);
    uint64_t (*absolute_ticks)(void); // Same clock and units as the guest's mach_absolute_time.
    uint64_t (*continuous_ticks)(void); // Same clock and units as the guest's mach_continuous_time.
    void (*entropy)(void *data, size_t size);
    int (*register_signature)(const GuestMemory *memory, int fd, uint64_t address);
    int (*validate_library)(const GuestMemory *memory, int fd, uint64_t address);
    int64_t (*fsgetpath)(int32_t fsid0, int32_t fsid1, uint64_t objid, char *buf, size_t size);
    int (*immutable_code)(const GuestFdResource *file);
    int (*file_volume)(const GuestFdResource *file, DarwinFileVolume *volume);
    int (*root_device_status)(uint64_t *status);
    int (*sandbox_builtin)(const char *name, uint8_t *output, size_t *size);
    int (*map_shared_cache)(GuestMemory *memory, const CacheFile *files, size_t file_count,
                            uint64_t mappings, size_t mapping_count, uint64_t *base, int *protected_code);
    int64_t (*map_shared_object)(const struct MmSource *source, uint64_t offset, uint64_t size, unsigned protection);
    void (*unlock_before_wait)(void);
    void (*lock_after_wait)(void);
    // Optional external Mach service transport (host bridge in host/darwin/ or built-in
    // compositor in display/). core/ owns guest Mach names, rights, queues, and wakeups and
    // stays agnostic to display protocols.
    int (*service_activity_ids)(int count, uint64_t *first);
    int (*service_lookup)(const char *name, uint32_t user, uint32_t *endpoint, uint32_t *flags);
    int (*service_has_graphics)(void);
    int (*service_trace_enabled)(void);
    void (*trace_stderr)(const char *data, size_t size);
    int (*service_exchange)(uint32_t endpoint, uint32_t service_flags, void *message, uint32_t sent,
                            uint32_t capacity, uint32_t options);
    void (*service_discard)(void *message);
    int (*service_receiver_open)(uint32_t name, int reply, uint32_t *endpoint, uintptr_t *receiver);
    int (*service_receiver_adopt)(uint32_t name, uint32_t endpoint, uintptr_t *receiver);
    void (*service_receiver_close)(uintptr_t receiver);
    int (*map_memory_entry)(uint32_t endpoint, uint64_t address, uint64_t size, uint64_t offset,
                              uint32_t protection, uint32_t maximum);
    int (*reserve_guard_at)(const GuestMemory *memory, uint64_t address, uint64_t size); // exact, with no replacement
    void (*release_guard_at)(const GuestMemory *memory, uint64_t address, uint64_t size);
    int (*remap_private)(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size);
    int (*remap_shared)(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size,
                        uint32_t *maximum);
    int (*iokit_accelerator_enabled)(void);
    int (*iokit_open_accelerator)(uint32_t *endpoint);
    const KernelGpuBackend *gpu_backend;
    uint32_t (*iokit_trap)(uint32_t endpoint, uint32_t index, uint64_t p1, uint64_t p2,
                           uint64_t p3, uint64_t p4, uint64_t p5, uint64_t p6);
    uint32_t (*host_task_port)(void);
    // One owned send right for the current worker, released after the service exchange.
    int (*service_self_identity)(uint32_t *endpoint);
    int (*remap_host_into_guest)(const GuestMemory *memory, uint64_t target, uint64_t host_source,
                                 uint64_t size, uint32_t *maximum);
    int (*query_host_iokit_region)(uint64_t host_address, uint64_t *region_base, uint64_t *region_size);
    void (*unmap_host)(uint64_t host_address, uint64_t size);
    int (*surface_create_host)(DarwinSurfaceLayout *layout,
                               uint32_t *host_id, void **host_ref, uint64_t *host_base, uint64_t *host_alloc_size);
    int (*surface_lookup_host)(uint32_t host_id, void **host_ref, uint64_t *host_base, uint64_t *host_alloc_size);
    int (*surface_copy_host_pixels)(void *host_ref, uint8_t *dst, uint32_t width, uint32_t height,
                                    uint32_t dst_stride);
    void (*surface_release_host)(void *host_ref);
    void (*service_release)(uint32_t endpoint);
    int (*thread_start)(struct KernelTask *parent, const DarwinThreadStart *start,
                        const DarwinAbiThread *thread);
    int (*thread_rendezvous)(struct KernelTask *caller);
    int (*memory_pressure_subscribe)(void);
    void (*diag_log)(const char *tag, int64_t a, int64_t b, int64_t c);
    // Create a fresh connection with both rights. After a successful move of
    // its receive right, the service table owns the remaining send right.
    int (*service_connection_create)(uint32_t service, uint32_t *endpoint);
    void (*service_connection_cancel)(uint32_t endpoint);
    int (*service_surface)(const DarwinSurfaceLayout *layout, const uint8_t *pixels, uint32_t *endpoint);
    int (*service_memory_entry)(void *view, uint64_t size, int writable, uint32_t *endpoint);
    void (*scanout_present)(const uint8_t *bgra, uint32_t width, uint32_t height, uint32_t bpr);
    int (*scanout_present_gpu)(const void *pixels_va, uint32_t width, uint32_t height);
} DarwinHost;

// The guest name and rights are owned by VMIA. Only service entries carry an opaque host endpoint.
typedef struct {
    uint64_t guard;
    // A spawn watchport associates this receive right with a child task before
    // check-in. Its identity distinguishes a later task using the same PID.
    uint64_t watch_identity;
    uint32_t task_policy_version; // only after delivery of a guest self right
    int32_t watch_pid;
    uint32_t name, options, queue_limit, send_refs, send_once_refs;
    uint32_t kind, slot, dead_refs;
    uint32_t endpoint, sequence;
    uint32_t channel;
    KernelObjectId object; // shared memory referenced by a surface or named memory port
    int32_t channel_owner;
    uint64_t *members; // Allocated for a port set on its first insertion.
    uint32_t sets;    // Receive rights count the sets that contain them.
    uint32_t timer;
    uint64_t timer_expiration;
    int64_t timer_deadline;
    uintptr_t receiver;
    uint32_t service_flags;
    uint16_t iokit_object;
    union {
        struct { uint64_t iokit_matches, iokit_remaining; };
        struct { uint32_t configured, notification; } lifs;
    };
    uint32_t framebuffer_completed_swap, framebuffer_pending_swap;
    int32_t count;
    void *semaphore_view;  // cached MAP_SHARED view of KERNEL_OBJECT_BACKED_SEMAPHORE page
    size_t semaphore_size;
    struct DarwinSemaphoreWait *waiters;
    struct DarwinMachPacket *messages, *last_message;
    struct DarwinMachWait *receivers, *senders;
    unsigned message_count, make_send_count;
    uint32_t dead_name_notify; // MACH_NOTIFY_DEAD_NAME target port name in this task
    uint32_t no_senders_notify; // MACH_NOTIFY_NO_SENDERS target port name in this task
    uint32_t no_senders_sync;
    uint32_t send_possible_notify; // MACH_NOTIFY_SEND_POSSIBLE target port name in this task
    uint8_t send_possible_armed;
    uint8_t counted_sender; // 1 if this remote port incremented channel->send_count
    uint32_t dnssd_reply_port; // client receive port for built-in com.apple.dnssd.service XPC events
    uint8_t cfprefsd_daemon;   // 1 for com.apple.cfprefsd.daemon, 0 for com.apple.cfprefsd.agent
    uint16_t name_next;        // 1-based next slot in port_name_head (or free_port_head when name == 0)
    uint16_t channel_next;     // 1-based next slot in channel_head (when channel != 0)
    uint16_t set_next;         // 1-based next slot in port_set_head (when members != NULL)
    uint16_t kind_next;        // 1-based next slot in object/service/iokit/task port list
    uint16_t active_channel_pos; // 1-based index in state->active_channel_ports (0 = not tracked)
} DarwinPort;

enum { DARWIN_MUTEX_GRANTS_MAX = 16 };

typedef struct {
    uint64_t address;
    struct DarwinMutexWait *waiters;
    uint32_t grant_tickets[DARWIN_MUTEX_GRANTS_MAX];
    uint32_t grant_count, extra_grants;
} DarwinMutexQueue;

typedef struct {
    uint64_t address;
    struct DarwinCondWait *waiters;
    uint32_t lword, sword, preposts, prepost_seq;
} DarwinCondQueue;

typedef struct {
    uint64_t address;
    struct DarwinRwlockWait *waiters;
    uint32_t useq;
    uint32_t max_lseq;
    uint32_t writer_lseq;
    int has_useq;
    int writer_active;
    int read_mode;
} DarwinRwlockQueue;

enum DarwinPlatformCode {
    DARWIN_PLATFORM_CODE_UNKNOWN, DARWIN_PLATFORM_CODE_EXEC, DARWIN_PLATFORM_CODE_VERIFIED,
};

enum {
    DARWIN_CACHE_BACKINGS_MAX = 256,
    DARWIN_SHARED_EVENTS_MAX = 64,
    DARWIN_SHARED_EVENT_LISTENERS_MAX = 32,
    DARWIN_SHARED_EVENT_WAITERS_MAX = 64,
};

typedef struct {
    uint32_t active;
    uint32_t port_name;
    uint32_t options;
    uint32_t reserved;
    uint64_t trace_id;
    uint64_t value_va;
} DarwinSharedEvent;

typedef struct {
    uint32_t active;
    uint32_t wake_port;
    uint64_t listener_obj;
    uint64_t refs[8];
} DarwinSharedEventListener;

typedef struct {
    uint32_t active;
    uint32_t event_port;
    uint64_t listener_obj;
    uint64_t event_obj;
    uint64_t block_copy;
    uint64_t target_value;
} DarwinSharedEventWaiter;

typedef struct {
    uint64_t guest_start;
    uint64_t size;
    uint64_t file_offset;
    uint64_t slide_info_offset;
    uint64_t slide_info_size;
    uint64_t cache_first;
    uint64_t cache_guest_base;
    uint64_t cache_span;
    uint8_t writable;
    char path[256];
    char slide_info_path[256];
} DarwinCacheBacking;

// Short-lived MNT_NOWAIT view of the auxiliary volumes in an overlay.
// Store only guest paths and device IDs, never open resources or space counts.
typedef struct {
    int busy;
    unsigned count;
    uint32_t space, mount_id, uid, gid;
    int64_t expires;
    uint64_t generation, root_device;
    struct { uint64_t device; char path[64]; } entries[16];
} DarwinVolumeCache;

// Bounded process diagnostics. No message bodies, property values or client buffers.
typedef struct {
    uint64_t options;
    uint32_t count, destination, id;
    int kind;
} DarwinSendFailure;

enum { DARWIN_IO_MISSES = 8 };
typedef struct {
    char provider[DARWIN_IO_NAME_MAX];
    uint32_t count;
} DarwinIOMiss;

typedef struct {
    uint32_t count, selector, scalar_count, input_size, output_size, output_scalars, status;
    uint32_t command;
    uint64_t first_scalar;
} DarwinVPCall;

enum { DARWIN_VP_CALLS = 16 };

enum { DARWIN_WS_WINDOWS = 32, DARWIN_WS_CA_CLIENTS = 32, DARWIN_WS_COLOR_SPACES = 16 };

typedef struct {
    int active;
    uint32_t wid;
    uint32_t ca_client_id;
    double x, y, w, h;
    char title[256];
} DarwinWindowServerWindow;

typedef struct {
    uint32_t id;
    uint32_t len;
    unsigned char *bytes; // malloc'd
} DarwinWindowServerColorSpace;

// The built-in window server as one program sees it (darwin_windowserver.h): its windows, its
// layer contexts, and what tells its clicks and its pointer's movements from their predecessors.
typedef struct {
    DarwinWindowServerWindow windows[DARWIN_WS_WINDOWS];
    struct { uint32_t port, client_id; } ca_clients[DARWIN_WS_CA_CLIENTS];
    DarwinWindowServerColorSpace color_spaces[DARWIN_WS_COLOR_SPACES];
    uint32_t next_wid; // 0: not used yet (darwin_windowserver_init)
    uint32_t active_wid;
    uint32_t next_surface_id;
    uint32_t last_cs_id;
    uint32_t event_port;
    uint32_t next_ca_client_id;
    uint32_t next_ca_context_id;
    int16_t mouse_event_number;
    uint32_t click_state;
    uint64_t last_click_ns;
    double last_click_x, last_click_y;
    uint32_t last_click_button, last_click_wid;
    int last_pointer_valid;
    double last_pointer_x, last_pointer_y;
    uint32_t last_pointer_wid;
} DarwinWindowServer;

typedef struct {
    uint64_t shared_cache_base;
    DarwinSendFailure missing_destination, unsupported_send, unsupported_rpc;
    int32_t unsupported_host_flavor, unsupported_task_port;
    DarwinIOMiss io_misses[DARWIN_IO_MISSES];
    unsigned io_miss_next;
    DarwinVPCall vp_calls[2][DARWIN_VP_CALLS];
    uint32_t vp_call_counts[2];
    DarwinVolumeCache volume_cache;
    DarwinCacheBacking cache_backings[DARWIN_CACHE_BACKINGS_MAX];
    uint32_t cache_backing_count;
    enum DarwinPlatformCode platform_code;
    uint8_t executable_signer[32];
    int executable_signer_verified;
    uint32_t next_port, host_refs, bootstrap_refs;
    DarwinBootstrapPort bootstrap;
    uint32_t task_access_channel, debug_control_channel;
    uint32_t clock_refs[2];
    uint32_t registered_ports[3];
    struct KernelChannels *channels;
    unsigned char *poll_mach_buf;
    unsigned char *xpc_out_buf;
    // Cached 4096-byte guest scratch pages for socket sockaddr/msghdr translation (avoids per-call mmap/munmap).
    uint64_t scratch_pages[4];
    uint32_t scratch_count;
    unsigned polling_mach, poll_mach_again, mach_poll_dirty, mach_refill, mach_bitmap_dirty;
    uint16_t free_port_head;    // 1-based head of free port slot list (0 = empty)
    uint16_t port_set_head;     // 1-based head of active port sets with members != NULL (0 = empty)
    uint16_t object_port_head;  // 1-based head of active surface/memory/fileport/semaphore slots (0 = empty)
    uint16_t service_port_head; // 1-based head of active DARWIN_PORT_SERVICE slots (0 = empty)
    uint16_t iokit_port_head;   // 1-based head of active DARWIN_PORT_IOKIT slots (0 = empty)
    uint16_t task_port_head;    // 1-based head of active DARWIN_PORT_TASK_NAME slots (0 = empty)
    uint64_t last_mach_poll_seq;
    uint64_t last_mach_notify_seq;
    uint64_t last_proc_watch_seq;
    uint32_t notify_watch_count;
    uint8_t channel_notify_armed, channel_writable_armed;
    struct DarwinKeventWait *kevent_waiters;
    uint32_t *active_channel_ports;
    size_t active_channel_count, active_channel_cap;
    uint64_t ready_ports[DARWIN_PORT_WORDS];  // bit set iff port[slot].messages != NULL
    uint64_t armed_timers[DARWIN_PORT_WORDS]; // bit set iff port[slot].timer == DARWIN_TIMER_ARMED
    // Lock-free cache of live DARWIN_PORT_THREAD names and per-bucket ulock waiter counts.
    uint32_t live_thread_cache[64];
    uint32_t ulock_waiters[512];
    // Lock-free caches for hot Mach IPC fast paths (one-way sink sends, self task_info reply ports).
    uint32_t sink_port_cache[32];
    uint32_t receive_port_cache[32];
    uint32_t ready_port_count, armed_timer_count;
    uint32_t restartable_count, restartable_sync;
    uint32_t audit_graphics, audit_refs;
    uint32_t last_activity_id;
    struct Instance *memory_instance;
    struct DarwinSurface *surfaces;
    KernelGpuContext gpu;
    int gpu_ready;
    struct {
        uint32_t wake_port;
        uint32_t queue_size;
        uint64_t queue_addr;
        uint64_t last_raw;
        int has_last;
    } hid_queues[3]; // [0] = pointer/trackpad, [1] = keyboard, [2] = consumer/media keys
    uint64_t hid_event_cursor;
    int hid_event_cursor_init;
    uint64_t shared_event_page;
    uint64_t shared_event_next_trace_id;
    DarwinSharedEvent shared_events[DARWIN_SHARED_EVENTS_MAX];
    DarwinSharedEventListener shared_event_listeners[DARWIN_SHARED_EVENT_LISTENERS_MAX];
    DarwinSharedEventWaiter shared_event_waiters[DARWIN_SHARED_EVENT_WAITERS_MAX];
    struct DarwinSandboxReference *sandbox_references;
    uint64_t last_sandbox_reference;
    unsigned sandbox_reference_count;
    int storage_folders;
    DarwinVaultLabel pending_vault;
    uint8_t executable_uuid[16];
    DarwinRestartableRange restartable[64];
    DarwinMutexQueue mutexes[64];
    DarwinCondQueue conds[256];
    DarwinRwlockQueue rwlocks[64];
    struct {
        int kq;
        uintptr_t kq_file;
        int16_t filter;
        uint16_t active;
        uint16_t flags;
        uint32_t fflags;
        uint64_t ident, udata;
        uint64_t ext[2];
        int64_t deadline_ns;
        union {
            int64_t period_ns;
            unsigned process_watch;
        };
        uint8_t triggered;
        uint16_t ident_next;   // 1-based next slot in kevent_ident_head bucket (0 = end)
        uint16_t ident_bucket; // 1-based bucket index when linked (0 = unlinked)
        uint16_t virt_next;    // 1-based next slot in kevent_virtual_head list (0 = end)
        uint16_t virt_prev;    // 1-based prev slot in kevent_virtual_head list (0 = head)
        uint32_t fd_generation;
    } kevents[1024];
    struct {
        uint64_t host_base, guest_base, size;
    } host_remaps[128];
    uint32_t host_remap_count;
    uint32_t kevent_epoch;
    uint32_t kevent_epoll_waiters;
    uint32_t kevent_proc_count;
    uint16_t kevent_high;
    uint16_t kevent_free_hint;
    uint16_t kevent_virtual_count;
    uint16_t kevent_virtual_head; // 1-based head of active virtual-filter slots (0 = empty)
    uint16_t kevent_fd_count;     // active non-virtual (FD) filter slots
    uint16_t kevent_ident_head[256]; // 1-based head slot per ident hash bucket (0 = empty)
    uint32_t port_slots;
    struct DarwinMachPacket *pkt_pool;
    uint32_t pkt_pool_count;
    uint16_t port_name_head[2048]; // 1-based head slot per port name hash bucket (0 = empty)
    uint16_t channel_head[256];    // 1-based head slot per channel hash bucket (0 = empty)
    uint16_t channel_owner_slot[KERNEL_CHANNELS]; // 1-based port slot for channel index when channel_owner != 0
    DarwinPort *port_pages[DARWIN_PORT_PAGES]; // Stable slots while files, messages and waiters refer to them.
    KernelDarwinTaskPolicy local_policy; // standalone tasks without a process table
    DarwinWorkqueue workqueue;
    void (*workqueue_signal)(struct KernelProcess *process, int linux_signal);
    KernelMutex abi_lock;
    int abi_lock_ready;
    KernelMutex gpu_lock;
    int gpu_lock_ready;
    KernelMutex psynch_lock;
    int psynch_lock_ready;
    struct DarwinCfprefsdState *cfprefsd;
    struct DarwinPasteboardState *pasteboard;
    struct DarwinTrustdState *trustd;
    DarwinWindowServer windowserver;
    // Numbers of the assertions and of the processors' load samples this process has been given.
    _Atomic uint64_t assertion_sequence;
    _Atomic uint32_t cpu_sample_sequence;
    struct DarwinOpenedPaths *opened_paths; // fsgetpath without the host's (darwin_fs.c)
    uint8_t active; // 1 when running a Darwin Mach-O guest image
    char home[256];
    char xpc_service_name[256];
    char env_user[64];
    char env_tmpdir[256];
    struct {
        char name[128];
        uint64_t launched_ns;
    } xpc_launched[16];
    struct {
        char name[64];
        uint64_t until_ns;
        uint32_t reply_len;
        unsigned char reply[256];
    } neg_lookups[32];
    uint32_t neg_lookup_next;
    // Cached own Darwin process version (valid for the current image; cleared on exec/fork/restore
    // since execve advances pid_version in the process table).
    int32_t cached_pid_version_pid;
    uint32_t cached_pid_version;
    // From here on, what an exec and a fork leave as it is (darwin_restore_registered).
    struct KernelProcess *process; // whose state this is
    DarwinAuditInfo audit; // the guest audit session
    uint32_t task_qos[2];  // base latency and throughput policies of the task
    // While the process runs a Mach-O program that kernel_darwin_activate_process started,
    // KernelProcess.abi is `abi`, which kernel_darwin_abi_from makes of the architecture's Linux one,
    // kept in linux_abi.
    GuestAbi abi;
    const GuestAbi *linux_abi;
} DarwinAbiState;

void kernel_darwin_set_env_meta(DarwinAbiState *state, char *const *envp, size_t envc);
void kernel_darwin_initial_session(struct KernelTask *task, int32_t session);
void kernel_darwin_abi_lock(struct KernelProcess *process);
void kernel_darwin_abi_unlock(struct KernelProcess *process);
void kernel_darwin_wait_unlock(struct KernelTask *task, const DarwinHost *darwin);
void kernel_darwin_wait_lock(struct KernelTask *task, const DarwinHost *darwin);
GuestSyscallResult kernel_darwin_linux_syscall(struct KernelTask *task, const GuestSyscall *call);
GuestSyscallResult kernel_darwin_syscall(struct KernelTask *task,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls,
                                        uint64_t *second_result, DarwinThreadStart *continuation);
// System call `call` of a thread of a Darwin program, its registers in call->regs: kernel_darwin_syscall
// with what the call returns beside its value kept for the call's end (DarwinAbiThread.call_end). The
// host gives the result to core's end of the call (kernel_thread_syscall_end) and writes no register
// itself.
GuestSyscallResult kernel_darwin_call(struct KernelTask *task, const DarwinHost *darwin, const GuestSyscall *call,
                                      uint64_t *tls);
// KernelPersonality.syscall_return: x0, x1, the carry flag, or the thread's start in its workqueue.
void kernel_darwin_syscall_return(struct KernelTask *task, GuestContext *regs, int64_t value);
// The ABI of a process that runs a Darwin program: the architecture's Linux one with Darwin's signal
// frame and restart of an interrupted call.
void kernel_darwin_abi_from(GuestAbi *abi, const GuestAbi *linux_abi);
// Portable XNU ARM64 signal frame push & sigreturn(184) shared by every worker.
int kernel_darwin_signal_frame(const GuestMemory *memory, GuestContext *regs,
                               const KernelSignalDelivery *d);
int kernel_darwin_sigreturn(struct KernelTask *task, GuestContext *regs, uint64_t ucontext_addr);
// Unified Darwin process activation (reset state, active flag, env_meta, and PID 1 -> client PID
// transition when starting a standalone Mach-O so dyld does not enter launchd/initproc mode).
#include "core/event/wake.h"
struct KernelProcessTable;
int kernel_darwin_activate_process(struct KernelProcess *process, struct KernelTask *main_task,
                                   const DarwinHost *darwin,
                                   char *const *envp, size_t envc,
                                   struct KernelProcessTable *ptable, KernelWake *wake,
                                   int start_client);
int darwin_abi_errno(int error);
int32_t kernel_darwin_wait_status(int32_t status);
uint64_t kernel_darwin_signal_mask(uint64_t value, int encode);
int kernel_darwin_spawn_apply(struct KernelTask *task, const DarwinSpawnRequest *request);
uint64_t kernel_darwin_recover_pc(struct KernelTask *task, uint64_t pc);
// Terminal cleanup only for a process-owned worker. Leaves the ABI locked until _exit.
void kernel_darwin_worker_exit(struct KernelProcess *process, const DarwinHost *darwin);
void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin, int preserve_registered);
void kernel_darwin_fork(DarwinAbiState *state);
// The one thread of a fork's child: a new thread, with none of the forking thread's Darwin state.
void kernel_darwin_thread_forked(struct KernelTask *task);
// What the host's relay, which is no guest thread, calls core as for `process`: with the credentials
// of one of its threads and `thread` as its Darwin state. For the time the process's ABI lock is held.
void kernel_darwin_relay_task(struct KernelTask *holder, DarwinAbiThread *thread, struct KernelProcess *process);
void kernel_darwin_set_platform_code(struct KernelProcess *process, enum DarwinPlatformCode code);
void kernel_darwin_kevent_proc_ready(struct KernelProcess *process);
void kernel_darwin_kevent_proc_reset(struct KernelProcess *process);
void kernel_darwin_calendar_changed(struct Instance *instance, unsigned type);
void kernel_darwin_poll_mach(struct KernelTask *task, const DarwinHost *darwin);
int kernel_darwin_needs_mach_poll(struct KernelProcess *process);
uint32_t kernel_darwin_thread_port(DarwinAbiState *state);
void kernel_darwin_discard_thread_port(DarwinAbiState *state, uint32_t name);
int kernel_darwin_voucher_valid(DarwinAbiState *state, uint32_t name);
DarwinPort *kernel_darwin_receive_port(DarwinAbiState *state, uint32_t name);
DarwinPort *kernel_darwin_machport_target(DarwinAbiState *state, uint32_t name);
DarwinPort *kernel_darwin_machport_ready(DarwinAbiState *state, uint32_t name);
int kernel_darwin_machport_has_messages(DarwinAbiState *state, uint32_t name);
uint32_t kernel_darwin_peek_message_size(const DarwinPort *port, uint32_t options);
int kernel_darwin_receive_message(struct KernelTask *task, const DarwinHost *darwin,
                                   DarwinPort *port, uint64_t address,
                                   uint32_t capacity, uint32_t options, uint32_t *size);
int kernel_darwin_ingest_mach(struct KernelTask *task, const DarwinHost *darwin,
                              uint32_t name, uintptr_t receiver, const void *message, uint32_t capacity);
void kernel_darwin_workqueue_rebuild_index(DarwinWorkqueue *queue);
extern const struct KernelPtableSnapshot kernel_darwin_ptable_snapshot; // personality/darwin/ptable_snapshot.c
extern const struct KernelSnapshotPersonality kernel_darwin_snapshot; // core/snapshot/personality.h

void kernel_darwin_snapshot_save(struct SnapshotWriter *out, const struct KernelProcess *process);
int kernel_darwin_snapshot_restore(struct SnapshotReader *in, unsigned version, struct KernelProcess *process,
                                   struct KernelTask *const *tasks, size_t task_count);

#endif
