#ifndef ELF_RUNTIME_CORE_INSTANCE_H
#define ELF_RUNTIME_CORE_INSTANCE_H

// The kernel state every process of one instance shares (refactor/07-instance.md, 7.2;
// refactor/ARCHITECTURE.md, "Instance"): the process table, which holds pids and tids, parents,
// process groups, sessions and controlling terminals (core/instance/process_table.h), its AF_UNIX sockets
// (core/net/unix.h, refactor/14-unix-sockets.md), the names of TCP and UDP sockets on the guest's own addresses (its loopback
// network, core/net/loopback.h), and where other network traffic goes (refactor/10-network.md). A process reaches it only through
// KernelProcess.instance: memory every process of the instance maps (core/instance/instance_local.c,
// with the table in memory the host shares between its processes), with what only a trusted
// process can do behind its operations (the broker, macOS's supervisor).
//
// Operations return what the system call returns: a value, or a negative Linux errno.

#include "abi/cpu_model.h"
#include "core/instance/channel.h"
#include "core/instance/camera.h"
#include "core/instance/screen.h"
#include "core/instance/binder_state.h"
#include "core/instance/code_share.h"
#include "core/ipc/sysvipc.h"
#include "core/fs/dcache.h"
#include "core/fd/fd_table.h"
#include "core/fd/file_lock.h"
#include "core/fs/fuse/conn.h"
#include "core/fs/tmpfs.h"
#include "core/event/futex.h"
#include "core/perf/perf.h"
#include "core/event/shared_events.h"
#include "core/event/shared_pipe.h"
#include "core/host_sync.h"
#include "core/instance/lease.h"
#include "core/fs/mount_space.h"
#include "core/net/dns_cache.h"
#include "core/net/dns_map.h"
#include "core/net/loopback.h"
#include "core/net/socket_state.h"
#include "core/net/unix.h"
#include "core/net/uevent.h"
#include "core/fs/kmsg.h"
#include "core/fs/trace.h"
#include "core/instance/object.h"
#include "core/instance/image_table.h"
#include "core/instance/process_table.h"
#include "core/instance/darwin_ptable.h"
#include "core/event/wake.h"
#include "core/tty/pty.h"
#include "core/snapshot/session_coord.h"
#include "core/fs/binfmt_misc.h"
#include "core/fs/cgroup.h"
#include "core/instance/power.h"
#include "core/task/clock.h"

#include <stddef.h>
#include <stdint.h>

struct KernelEgress;
struct KernelNetEndpoint;

// ---- Keepers ------------------------------------------------------------------------------------
//
// A keeper is a host process that keeps the memory of a member host process after that process
// ends (the Linux worker's, which shares its address space: host/linux/host_process.h), so that what the
// process left in its memory can still be done: its robust futex lists walked when SIGKILL or a
// crash ended it (core/task/sys_process.h, "Who walks a robust list"). The process registers its keeper
// here once it has memory another process can see, before it runs guest code that could put a
// robust futex there (kernel_instance_keep); the keeper says when its walk is done
// (kernel_instance_kept); whoever reaps the process waits for that before it reaps
// (kernel_instance_process_ending), so the walk ends before the parent's wait returns, and before
// the process's tids and its host process's id can be handed out again. Keepers are host state:
// a snapshot saves none, and a restored process registers a new one.
typedef struct {
    _Atomic int64_t host;   // the member's host process; 0 for a free entry
    // Its keeper's host process; negated while the keeper walks (kernel_instance_keeping); 0 once
    // the keeper is done, or gone.
    _Atomic int64_t keeper;
} KernelKeeper;

typedef struct {
    _Atomic uint32_t active;     // currently claimed keeper entries
    _Atomic uint32_t high_water; // max slot index + 1 ever claimed
    KernelKeeper entries[KERNEL_PID_SLOTS]; // at most one per process, as the table holds them
} KernelKeepers;

typedef struct {
    _Atomic uint32_t lock;
    KernelObjectId surface; // An instance-owned reference keeps the last frame after the publisher exits.
    uint64_t publisher;
    uint64_t pixel_offset;
    uint32_t width, height, stride;
} KernelDarwinScanout;

enum { KERNEL_DARWIN_CLIPBOARD_MAX = 16384 };
typedef struct {
    _Atomic uint32_t lock;
    uint32_t length;
    uint32_t origin; // 1 = host, 2 = guest
    uint32_t reserved;
    _Atomic uint64_t serial;
    char text[KERNEL_DARWIN_CLIPBOARD_MAX];
} KernelDarwinClipboard;

enum {
    KERNEL_DARWIN_OPEN_URL_MAX = 2048,
    KERNEL_DARWIN_URL_SCHEMES_MAX = 16,
};
typedef struct {
    _Atomic uint32_t lock;
    uint32_t length;
    uint32_t scheme_count;
    uint32_t reserved;
    _Atomic uint64_t serial;
    char url[KERNEL_DARWIN_OPEN_URL_MAX];
    struct {
        char scheme[32];
        char bundle_id[96];
    } schemes[KERNEL_DARWIN_URL_SCHEMES_MAX];
} KernelDarwinLaunchServices;

enum { KERNEL_DARWIN_HOST_PORTS = 36, KERNEL_DARWIN_CALENDAR_WATCHES = 256 };
typedef struct {
    _Atomic uint32_t channels[KERNEL_DARWIN_HOST_PORTS];
    _Atomic uint32_t calendar_mask;
    // One send-once right per receive channel, protected by the instance channel lock.
    struct { uint32_t channel, type; } calendar[KERNEL_DARWIN_CALENDAR_WATCHES];
} KernelDarwinHostPorts;

enum {
    KERNEL_DARWIN_NVRAM_MAX = 32,
    KERNEL_DARWIN_NVRAM_KEY_MAX = 64,
    KERNEL_DARWIN_NVRAM_VAL_MAX = 256,
    KERNEL_DARWIN_SMC_KEYS_MAX = 24,
    KERNEL_DARWIN_VSND_STREAMS = 2,
    KERNEL_DARWIN_POINTER_HISTORY = 64,
};

typedef struct {
    uint8_t used;
    uint8_t pad[3];
    uint32_t type;
    uint32_t size;
    char key[KERNEL_DARWIN_NVRAM_KEY_MAX];
    uint8_t value[KERNEL_DARWIN_NVRAM_VAL_MAX];
} KernelDarwinNvramEntry;

typedef struct {
    uint32_t sample_rate; // 0 = default (48000)
    uint32_t channels;    // 0 = default (2)
    uint32_t host_stream;
    int32_t running;
} KernelDarwinVsndStream;

// Published by the supervisor before the first worker attaches. Immutable until shutdown.
typedef struct KernelDarwinIdentity {
    uint8_t platform[16];
    char platform_string[37];
    char boot_session[37];
} KernelDarwinIdentity;

enum {
    KERNEL_DARWIN_HID_RING_SIZE = 64,
    KERNEL_DARWIN_HID_EV_SCROLL = 1,       // High-precision smooth trackpad scroll (x/y = 16.16 fixed px, flags = phase|(momentum<<8)|(is_pixel<<16))
    KERNEL_DARWIN_HID_EV_SCALE = 2,        // Pinch zoom (x = 16.16 fixed magnification, flags = phase)
    KERNEL_DARWIN_HID_EV_ROTATION = 3,     // Two-finger rotation (y = 16.16 fixed degrees, flags = phase)
    KERNEL_DARWIN_HID_EV_SWIPE = 4,        // 3/4-finger swipe (z = swipeMask, x = 16.16 fixed progress, flags = phase|(is_dock<<16))
    KERNEL_DARWIN_HID_EV_ZOOM_TOGGLE = 5,  // Smart magnify (two-finger double-tap)
    KERNEL_DARWIN_HID_EV_CONSUMER_KEY = 6, // Media / consumer key (x = usage_page, y = usage, flags = down)
};

typedef struct KernelDarwinHidEvent {
    uint32_t kind;
    uint32_t flags;
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t reserved;
} KernelDarwinHidEvent;

// Pointer-free, zero-initialized = default mutable state for virtual Darwin IOKit devices
// (AppleARMBacklight, AppleVirtIOSound, IODTNVRAM, AppleSMC), shared across all guest processes.
typedef struct KernelDarwinDevices {
    KernelDarwinIdentity identity;
    _Atomic uint32_t lock;
    uint32_t bl_initialized; // 0 = defaults (brightness=512, nits=300)
    uint64_t bl_brightness;
    uint64_t bl_nits_current;
    KernelDarwinVsndStream vsnd_streams[KERNEL_DARWIN_VSND_STREAMS];
    KernelDarwinNvramEntry nvram[KERNEL_DARWIN_NVRAM_MAX];
    uint8_t smc_override_valid[KERNEL_DARWIN_SMC_KEYS_MAX];
    uint8_t smc_override_value[KERNEL_DARWIN_SMC_KEYS_MAX][8];
    // Transient. The display control loop is the sole producer.
    _Atomic uint64_t pointer_sequence;
    _Atomic uint64_t pointer_reports[KERNEL_DARWIN_POINTER_HISTORY];
    _Atomic uint64_t hid_event_seq;
    KernelDarwinHidEvent hid_events[KERNEL_DARWIN_HID_RING_SIZE];
} KernelDarwinDevices;

enum { KERNEL_DARWIN_FILEPORTS = 256, KERNEL_DARWIN_FILEPORT_PATH = 1024 };
// Path-describable kernel files (e.g. merged overlayfs directories) serialized into fileports.
typedef struct {
    _Atomic uint32_t lock;
    uint32_t next_seq;
    struct {
        uint32_t seq;
        uint32_t open_flags;
        KernelObjectId object;
        char path[KERNEL_DARWIN_FILEPORT_PATH];
    } slots[KERNEL_DARWIN_FILEPORTS];
} KernelDarwinFileports;

// What a process sees of its instance. Every process of every worker has one
// (kernel_local_instance_init): the members that are the instance's shared state are always set;
// the host's functions are NULL where no broker serves them, and the loopback network and egress
// where the instance has none.
typedef struct Instance Instance;
// vm.mmap_rnd_bits and vm.mmap_rnd_compat_bits (core/fs/procfs.c): the instance's policy, as
// Linux's sysctls hold it, in the range Linux's configuration gives the guest's architecture
// (CONFIG_ARCH_MMAP_RND_[COMPAT_]BITS_MIN and _MAX). Its minimum is what it reads before anyone
// writes it. AArch64 is 4 KiB pages' with a 48-bit address space; its minimum is the most macOS's
// window (host/darwin/window_memory.c) keeps, which is what honours it. x86-64's is Linux's.
enum { KERNEL_ASLR_BITS_DEFAULT = 24, KERNEL_ASLR_BITS_MAX = 33 };
typedef struct {
    uint32_t min, max, compat_min, compat_max;
} KernelAslrRange;
static inline KernelAslrRange kernel_aslr_range(int aarch64) {
    return aarch64 ? (KernelAslrRange){KERNEL_ASLR_BITS_DEFAULT, KERNEL_ASLR_BITS_MAX, 16, 16}
                   : (KernelAslrRange){28, 32, 8, 16};
}
struct Instance {
    struct KernelRecording *record;
    // Instance membership and the owners of shared objects (core/instance/process_table.h).
    // Darwin's supervisor also holds a private table for authenticated host process control
    // (host/darwin/instance_jobs.c). On restore the logical PID stays bound to that worker.
    KernelProcessTable *processes;
    KernelCamera *camera;
    KernelScreen *screen; // the framebuffer and its touchscreen (core/instance/screen.h)
    KernelBinder *binder;
    KernelPower *power;
    KernelAttribute *pressure_attr;
    // The options of the /proc every process starts with (core/fs/kernfs.h, KERNEL_PROC_*): what
    // mount -o remount of it sets, for every process of the instance.
    _Atomic uint64_t *proc_options;
    int psi_legacy; // pre-5.16 Linux PSI trigger windows
    _Atomic uint32_t *mmap_rnd_bits; // system-wide ASLR policy, or the default when zero
    _Atomic uint32_t *mmap_rnd_compat_bits; // the same for 32-bit programs
    KernelClockShare *clock; // the instance's clock offset, which a restore publishes (core/task/clock.h)
    KernelDarwinScanout *darwin_scanout;
    _Atomic uint64_t *darwin_pointer; // x, y, buttons and scroll deltas
    _Atomic uint64_t *darwin_keyboard; // 8-byte standard USB HID Boot Keyboard report
    _Atomic uint64_t *darwin_display_mode; // width | (height << 16) | (scale << 32)
    KernelDarwinClipboard *darwin_clipboard;
    KernelDarwinLaunchServices *darwin_lsd;
    KernelDarwinHostPorts *darwin_host_ports;
    KernelDarwinDevices *darwin_devices;
    KernelDarwinFileports *darwin_fileports;
    // The GPU (core/gpu/virtgpu.h), host state of this process that the worker made: NULL where the
    // instance has none, and then there is no /dev/dri.
    struct KernelGpu *gpu;
    // The second instruction set its processes may run code of (/dev/vmia-isa, core/fs/isa_dev.h): NULL
    // where it was not asked for (vmia run --isa), and then there is no such device.
    const struct KernelIsa *isa;
    // Audio playback device (/dev/dsp, core/audio/dsp.h): NULL where the instance has none.
    struct KernelAudio *audio;
    // Transactional cloud workspace (core/fs/cloudfs.h): NULL where none is attached.
    struct KernelCloudFs *workspace;
    KernelUevents *uevents;
    KernelNetlinkShared *netlink; // its netlink sockets (core/net/uevent.h)
    KernelKmsg *kmsg;             // the kernel's log, /dev/kmsg's (core/fs/kmsg.h)
    KernelTrace *trace;           // tracefs's ring buffer (core/fs/trace.h)
    // One operation on the instance's loopback network (core/net/loopback.h), which the
    // implementation applies to its table (kernel_loopback_apply) under its lock. NULL where the
    // instance has none: internet sockets are then the host's as they are, on its loopback.
    int64_t (*loopback)(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                        KernelLoopbackName *other);
    // Where guest AF_INET and AF_INET6 traffic goes (core/net/egress.h), as the launcher
    // configured it; NULL sends every destination directly.
    const struct KernelEgress *egress;
    // The instance's table of names and the addresses its DNS strategies gave them
    // (core/net/dns_map.h), one operation at a time under its lock. The egress handler reaches it through what it was given (kernel_egress_attach), and a
    // snapshot saves it.
    const KernelDnsMapAccess *dns_map;
    // The instance's answer cache (core/net/dns_cache.h), likewise under its lock, which the egress
    // handler is given too; and the wake point rung when one of its pending exchanges settles, which
    // a query that waits for an identical one in flight watches (core/net/socket.c). A snapshot
    // saves neither.
    const KernelDnsCacheAccess *dns_cache;
    KernelWakePoint *dns_settled;
    // The instance's message channels (core/instance/channel.h), its mount namespace (core/fs/mount_space.h)
    // and the open files of its FUSE mounts (core/fs/fuse/conn.h): state its processes share, in
    // memory they all map.
    KernelChannels *channels;
    KernelMountSpace *mounts;
    KernelBinfmtMisc *binfmt;
    KernelCgroups *cgroups; // the instance's control groups (core/fs/cgroup.h)
    KernelFuseShared *fuse;
    // This process's opens of /dev/fuse (core/fs/fuse/dev.h), which the listener of its view of
    // the channels wakes. NULL: the device does not open.
    KernelFuseDevices *fuse_devices;
    // The keepers of the instance's host processes (above).
    KernelKeepers *keepers;
    // The instance's file leases (core/instance/lease.h), under the lock word in the table.
    KernelLeaseTable *leases;
    // Served by the instance broker (refactor/13-broker.md): makes the host handle `handle`, open
    // in the host process of guest process `from_guest_pid`, a handle of this process (*out):
    // close-on-exec, not inheritable, the same open file (shared offset and status flags), but
    // for the Linux broker's /proc fallback (13-broker.md, section 6), which opens the same file
    // anew. 0, or -ESRCH (not a live process of the instance), -EBADF (no such handle in it),
    // -EPERM (the broker refused), -EIO (no broker answered). NULL where there is no broker: what needs it (FUSE passthrough,
    // refactor/12-fuse.md, section 9) is then not offered, and FUSE_DEV_IOC_BACKING_OPEN fails
    // with EOPNOTSUPP.
    int (*import_handle)(Instance *instance, int32_t from_guest_pid, int64_t handle, int64_t *out);
    // Served by the broker too (13-broker.md, "Holding a handle"): the broker keeps a copy of this
    // process's host handle `handle` (the same open file) under the id *id, until a fetch that
    // releases it or a release; any process of the instance fetches a copy of it for itself (*out,
    // as import_handle's). What a host file in flight in an AF_UNIX socket and a FUSE passthrough
    // backing file are. 0, or -ENOBUFS (the broker holds too many), -EBADF (no such hold), -EIO.
    // NULL where there is no broker: host files do not travel in SCM_RIGHTS (EOPNOTSUPP).
    int (*hold_handle)(Instance *instance, int64_t handle, int64_t *id);
    int (*fetch_handle)(Instance *instance, int64_t id, int release, int64_t *out);
    int (*release_handle)(Instance *instance, int64_t id);
    // Makes `handle`, a host handle this process owns (what import_handle and fetch_handle give),
    // an open file of the host's own kind (GUEST_FILE_NATIVE) with open flags `kflags` (KOPEN_*:
    // the access mode and status flags): what FUSE passthrough does its I/O with
    // (refactor/12-fuse.md, section 9) and what a host file received in SCM_RIGHTS becomes. Takes
    // `handle` in every case. 0 or a negative Linux errno. Set with import_handle.
    int (*open_handle)(Instance *instance, int64_t handle, uint64_t kflags, GuestFdResource *out);
    // Host-backed files eligible for the native fallback on this instance's Unix queues.
    // A negative result means the file must use the core description transport.
    int64_t (*unix_host_handle)(const GuestFdResource *resource);
    // This process's view of the instance's AF_UNIX sockets (core/net/unix.h) and of its wake-ups
    // (core/event/wake.h).
    KernelUnix *unix_sockets;
    KernelWake *wake;
    // Notified when a thread or a process of the instance ends, or its host process is gone
    // (kernel_task_exit, kernel_process_exit, kernel_instance_process_gone): what pidfds wait for
    // (core/task/pidfd.h). NULL where the instance has no shared memory.
    KernelWakePoint *task_exits;
    // The tmpfs records every process of the instance shares (core/fs/tmpfs.h): every tmpfs the
    // workers mount is one of its mounts, by name.
    KernelTmpStore *tmpfs;
    KernelTmpFs *tmpfs_rights_views;
    // The instance's System V IPC records (core/ipc/sysvipc.h). NULL where the instance has no
    // shared memory: the process then keeps records of its own.
    KernelSysvArea *sysv; // local views by store mount index, for descriptors received by ID
    // The journal of changes to names the directory entry cache keeps (core/fs/dcache.h), through
    // which a process hears of what the others changed.
    KernelDcacheJournal *dcache;
    // The instance's objects (core/instance/object.h), which its processes' shared mappings hold, and the
    // table where the futexes of those mappings wait (core/event/futex.h).
    KernelObjects *objects;
    // The program images its processes share (core/task/image.h). NULL where the instance has no
    // shared memory: each process copies its programs into its own memory.
    KernelImageTable *images;
    KernelFutexShared *futexes;
    KernelInstanceLocks *file_locks;
    KernelSharedEvents *events;
    KernelHostReadyLocal *host_ready;
    KernelSharedSockets *inet_sockets;
    struct KernelImageFs *root_image; // local view of the instance pack, including under an overlay
    GuestDescriptionFiles *description_files; // this process's wrappers by object index (core/fd/fd_table.h)
    int (*export_socket)(Instance *instance, KernelObjectId description, uintptr_t socket);
    int (*fetch_socket)(Instance *instance, KernelObjectId description, uintptr_t *socket);
    // Asks the broker to make description `description`'s connection (guest family `family`)
    // through the instance's proxy, as attempt `serial` (core/net/dialer.h): `command` CONNECT to
    // `destination`, or UDP_ASSOCIATE (`destination` unused); the end comes in the description's
    // shared state. NULL where there is no broker, and -ENOSYS from a broker without a proxy of its
    // own: the process makes the handshake itself.
    int (*dial)(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                const struct KernelNetEndpoint *destination);
    // Native transports retained by the broker for an open socket description's lifetime.
    int (*pin_socket)(Instance *instance, KernelObjectId description, uintptr_t socket);
    void (*reap_sockets)(Instance *instance);
    // The broker this host process runs itself, where every process of the instance lives in it
    // (core/instance/broker_role.h, the in-process transport): what the members above reach. NULL
    // where the broker is a host process of its own, or there is none.
    struct KernelBroker *broker;
    KernelSharedFifos *fifos;
    // Its pseudo-terminals (core/tty/pty.h).
    KernelPtyArea *ptys;
    // Multi-host-process snapshot session coordinator (core/snapshot/session_coord.h).
    KernelSnapshotCoord *snapshot_coord;
    // This process's view of the instance's perf events (core/perf/perf.h).
    KernelPerf *perf;
    const KernelFifoInodeOps *fifo_inodes;
    KernelPipePayloads *pipe_payloads;
    // Optional: makes [bytes, bytes + size) of the instance's memory usable, where the host reserves
    // the part after KernelInstanceShared.payloads and commits it as it is used (Windows): the pipe
    // buffers, the transfer blocks (KernelTransferBlocks). Committing what is committed keeps it.
    int (*commit_reserved)(void *bytes, size_t size);
    // signal_send (ARCHITECTURE.md) joins when its caller moves here: the macOS worker's signals
    // with its remote implementation.
};

// The view of the instance's perf events that the hooks of `process` read (core/perf/perf.h):
// NULL for a process without an instance (a test's).
static inline KernelPerf *kernel_process_perf(const KernelProcess *process) {
    return process->instance ? process->instance->perf : NULL;
}

// ---- The instance in memory its processes map (core/instance/instance_local.c) ---------------------------

// What every process of the instance maps: its process table, and its loopback network's table and
// DNS name table, each with the lock word that guards it (kernel_ptable_lock_word). Fixed-size
// and without pointers,
// as the process table is: Linux maps it MAP_SHARED before the first fork, Windows puts it in the
// section each fork child inherits.
//
// Layout: every record first (among them the engine's shared translations' lock word and host
// record, KernelCodeShare), then the channel and pipe payloads, then the index of those
// translations (KernelCodeShareArea). Both are host state of the live instance: no snapshot saves
// or restores them, so they never hold another instance's lock word or the broker's hold ids of
// another broker; a restored process does not share, and its fork children find what this
// instance's own processes recorded, or nothing. The channels' message bytes
// (KernelChannelPayloads) are attached separately by kernel_channels_attach. Both payload areas
// are transient: no snapshot ever saves them. Today a snapshot saves `processes`, `dns` and the
// files of the tmpfs mounts of `tmpfs` (not the records' bytes), and refuses while a runtime mount
// exists (core/snapshot/snapshot.c); one that saves more records stops
// before `payloads`, because freezing drains or requeues every message first
// (refactor/12-fuse.md, section 10), and a restored instance starts with them zeroed.
//
// Zeroed is empty. The host gives a new instance's memory zeroed, as fresh shared memory is (an
// anonymous MAP_SHARED mapping on Linux, a new section on Windows), and every table here reads
// all zeroes as empty but for a few header words: formatting writes those only
// (kernel_local_instance_init), and a page of a table is first touched when something is put in
// it. The tables are sized for the most an instance may hold (instance_limits.h), tens of
// megabytes, of which a process that starts and ends touches a few pages; memset would fault in
// every one of them. A format function that is given memory that held something (a snapshot's
// table, a test's) is given it zeroed again by its caller.
typedef struct {
    // First, on the page the process table's header is on, which every process touches: the
    // word each system call reads (core/perf/perf.h, kernel_perf_tasks).
    KernelPerfGate perf_gate;
    // Monotonic exit counter updated by the supervisor whenever a member ends (death_epoch);
    // workers read it lock-free before polling JOB_INSTANCE_DEATH_EPOCH.
    _Alignas(64) _Atomic uint32_t death_epoch;
    KernelPidTable processes;
    _Atomic uint32_t loopback_lock;
    _Atomic uint32_t dns_lock;
    _Atomic uint32_t dns_cache_lock;
    KernelLoopbackTable loopback;
    KernelDnsMap dns;
    KernelDnsCache dns_cache;  // transient: no snapshot saves it
    KernelWakePoint dns_settled; // transient, as the wake area
    KernelChannelArea channels;
    KernelMountSpace mounts[KERNEL_MOUNT_NAMESPACES];
    KernelBinfmtMisc binfmt;
    KernelCgroups cgroups;
    KernelFuseShared fuse;
    KernelWakeArea wake;
    KernelWakePoint task_exits; // transient, as the wake area
    KernelUnixArea unix_sockets;
    KernelUnixData unix_data;
    KernelKeepers keepers; // host state, which no snapshot saves
    KernelLeaseTable leases;
    KernelTmpStore tmpfs;
    KernelDcacheJournal dcache; // host state too: what the directory entry caches forget
    GuestHostCpu host_cpu;      // host state too: the host's CPU, read once (abi/cpu_model.h)
    KernelObjectTable objects;      // host state too: a snapshot records what a mapping maps
    KernelImageTable images;        // host state too: program images (core/task/image.h)
    KernelSharedFutexTable futexes; // transient: waiters (core/event/futex.h)
    KernelInstanceLocks file_locks;
    KernelSharedEvents events;
    KernelSharedFifos fifos;
    KernelPtyArea ptys; // transient: a snapshot refuses while a terminal is open
    KernelSharedSockets inet_sockets;
    KernelCamera camera;
    KernelScreen screen; // transient: a snapshot refuses while one of its files is open
    KernelBinder binder;
    int64_t boot_mono_ns, boot_continuous_ns;
    KernelClockShare clock; // host state too: the offset a restore set (core/task/clock.h)
    KernelPower power;
    KernelAttribute pressure_attr;
    _Atomic uint64_t proc_options; // transient: a snapshot does not keep a remount of /proc
    _Atomic uint32_t mmap_rnd_bits;
    _Atomic uint32_t mmap_rnd_compat_bits;
    KernelDarwinScanout darwin_scanout; // transient display contents
    _Atomic uint64_t darwin_pointer;   // transient virtual HID input state
    _Atomic uint64_t darwin_keyboard;  // transient virtual USB HID keyboard report
    _Atomic uint64_t darwin_display_mode; // transient requested display mode (w, h, scale)
    KernelDarwinClipboard darwin_clipboard; // transient bidirectional host<->guest clipboard
    KernelDarwinLaunchServices darwin_lsd; // transient URL scheme registry and openURL requests
    KernelDarwinHostPorts darwin_host_ports; // transient Mach names resolved via instance channels
    KernelDarwinDevices darwin_devices; // virtual IOKit device mutable state (backlight, audio, NVRAM, SMC)
    KernelDarwinFileports darwin_fileports; // transient path-describable Darwin fileports
    KernelUevents uevents;
    KernelNetlinkShared netlink; // transient, as the uevents
    KernelKmsg kmsg;             // transient: the kernel's log (core/fs/kmsg.h)
    KernelTrace trace;           // transient: tracefs's ring buffer (core/fs/trace.h)
    KernelPerfShared perf; // transient: a snapshot refuses while it holds an event
    KernelCodeShare code_share; // host state too: the engine's shared translations (core/instance/code_share.h)
    KernelSysvArea sysv;        // System V IPC (core/ipc/sysvipc.h)
    KernelSnapshotCoord snapshot_coord; // transient: multi-host-process checkpoint/restore coordinator
    // Transient, and last: see above.
    KernelChannelPayloads payloads;
    // Last so a Windows instance can commit everything before the pipe buffers at startup.
    KernelPipePayloads pipe_payloads;
    // Transient too, reserved as the pipe buffers: the bytes of requests to another process
    // (core/instance/process_table.h, KernelRemoteRequest), committed a block at a time.
    KernelTransferBlocks transfers;
    // Host state, after the pipe buffers so that a Windows instance leaves it reserved, and commits
    // it only when its processes share translations: their index (core/instance/code_share.h).
    KernelCodeShareArea code_share_area;
    // Darwin's part of the process table (core/instance/darwin_ptable.h), last: a host that runs no
    // Darwin program never commits it, and says nothing of it (kernel_ptable_darwin_add).
    KernelDarwinProcessArea personality_processes;
} KernelInstanceShared;

// An instance whose state this process reaches directly: what is in `shared`, which the host maps
// in every process of the instance (or which is this process's own, when it is the instance's
// only one), and this process's views of it.
typedef struct KernelLocalInstance {
    Instance instance;
    KernelInstanceShared *shared;
    KernelDnsMapAccess dns_map; // Instance.dns_map: shared->dns under shared->dns_lock
    KernelDnsCacheAccess dns_cache; // Instance.dns_cache: shared->dns_cache under shared->dns_cache_lock
    KernelProcessTable processes;
    KernelChannels channels;
    KernelFuseDevices fuse_devices;
    KernelWake wake;
    KernelUnix unix_sockets;
    KernelObjects objects;
    KernelFutexShared futexes;
    KernelHostReadyLocal host_ready;
    KernelPerf perf;
    GuestDescriptionFiles description_files;
    GuestFileDescription *description_entries[KERNEL_OBJECTS];
    KernelTmpFs tmpfs_rights_views[KERNEL_TMPFS_MOUNTS];
} KernelLocalInstance;

// Sets up `local` over the shared state at `shared`: formatted first when `format` (a new
// instance, whose memory the host gives zeroed: see "Zeroed is empty" above, and whose host CPU it
// reads), else the one another process of the instance formatted (a fork child's). Either way the
// process takes the instance's host CPU as its own (guest_host_cpu_adopt). `host` and `context`
// are the host's part of the process table, `wake` its wake-ups (core/event/wake.h; NULL: none but
// within a process). 0 or a negative Linux errno. `local` is given zeroed (a static's,
// kernel_local_instance_alloc's, or as kernel_local_instance_destroy leaves it): its views of
// shared descriptions and of tmpfs mounts are not written here, so that their pages (more than half
// a megabyte) are touched only as they are used.
int kernel_local_instance_init(KernelLocalInstance *local, KernelInstanceShared *shared, int format,
                               const KernelProcessTableHost *host, const KernelWakeHost *wake, void *context);
// Lets go of what kernel_local_instance_init set up, and zeroes `local`.
void kernel_local_instance_destroy(KernelLocalInstance *local);
// A KernelLocalInstance of its own on the heap, zeroed, for a process whose view is not a static
// (a test, a supervisor's short-lived view): its alignment is a cache line's (KernelPerf keeps its
// hot words apart), more than malloc gives, and a compiler may store to it with aligned vector
// instructions. NULL without memory. kernel_local_instance_free releases it (after
// kernel_local_instance_destroy, when it was set up).
KernelLocalInstance *kernel_local_instance_alloc(void);
void kernel_local_instance_free(KernelLocalInstance *local);
// In a fork child whose memory the host's fork copied (Linux): what of this process's views a
// thread of the parent may have held at the fork (kernel_wake_forked), and the instance's clock,
// which a restore may have set after the parent was forked (kernel_clock_join).
void kernel_local_instance_forked(KernelLocalInstance *local);

// The host process `host` of the instance ended with wait status `status`, as whoever the host told
// saw it: the worker that reaped it, or the instance's broker (refactor/13-broker.md, section 7).
// The one place a dead process is reported. The process table claims it first
// (kernel_ptable_host_exited), and before the table makes it waitable, the instance lets go of what
// it held, as Linux's do_exit does before exit_notify: its file locks, the instance's channels' holds
// and messages (core/instance/channel.h), the channels' users (the FUSE open files it held,
// core/fs/fuse/conn.h), its AF_UNIX sockets (core/net/unix.h), its futex waiters
// (core/event/futex.h), its holds on objects (core/instance/object.h: the open file descriptions
// among them, so that a pipe's reader sees end of file) and its doorbell (core/event/wake.h). Not
// after: the caller is often a thread of the parent's host process, which may end as soon as its
// wait returns. Workers call this, never the table alone. A host process that was not one
// of the instance's is ignored, but for its part as a keeper: a keeper that is gone keeps nothing.
// Returns the guest pid when this caller performed reaping, or 0 when already reported.
void kernel_instance_reap_darwin_backings(Instance *instance);
int kernel_instance_register_darwin_backing(Instance *instance, uint32_t kind, int64_t handle, uint64_t size,
                                           KernelObjectKey *key, KernelObjectId *object);
int32_t kernel_instance_process_gone(Instance *instance, int64_t host, int status, uint64_t user_ns,
                                     uint64_t system_ns);

// The instance is ending: its first process (pid 1) has ended, which the broker reports to the
// table (kernel_instance_process_gone) before it ends the other members, as a pid namespace's
// end kills its members. A process that ends after this ended with the instance, and whoever reports
// its end to a client of the control channel (vmia exec) says that instead: the client reads the
// connection's close ("the instance ended before the process did", 31-cli.md section 5.1), however
// the host's teardown orders the member's end and the reporter's.
int kernel_instance_ending(Instance *instance);

// Host process `keeper` keeps the memory of host process `host`, which calls this once it has
// memory another process can see, before it runs guest code on it. 0, or -ENOSPC (no entry
// left: the process goes without a keeper).
int kernel_instance_keep(Instance *instance, int64_t host, int64_t keeper);

// The keeper `keeper` of host process `host`, which is gone, starts on what its memory still holds
// (kernel_instance_keeping), and is done with it (kernel_instance_kept): the process's reaper may
// go on. kernel_process_robust_gone calls both. kernel_instance_keeping answers whether the keeper
// may walk: not once the reaper went on without it (the process left nothing to walk, and its host
// id may be another's by now), nor when another keeper keeps that host id.
int kernel_instance_keeping(Instance *instance, int64_t host, int64_t keeper);
void kernel_instance_kept(Instance *instance, int64_t host, int64_t keeper);

// Host process `host` ended, and its reaper is about to reap it: returns once its keeper has done
// its walk, is gone, or has nothing to walk. A host whose reaping frees its host process's id
// calls it first, then reaps, then reports the death (kernel_instance_process_gone): until then
// the id stays the dead process's, so nothing the keeper reads is another's.
void kernel_instance_process_ending(Instance *instance, int64_t host);

// Host process `reaper`, which reaps its own host children, is about to reap host child `child`,
// which ended with host wait status `status`, and to report it (kernel_instance_process_gone);
// kernel_instance_reap_end once it has. Should `reaper` be killed between the two (a cgroup's
// processes are killed together), the report of its own end finishes the child's
// (kernel_ptable_reap_begin): reaped, the child's host process can be seen ending by no one else.
void kernel_instance_reap_begin(Instance *instance, int64_t reaper, int64_t child, int status);
void kernel_instance_reap_end(Instance *instance, int64_t reaper);

// The host process of live guest process `pid` (not a zombie, its host process not gone), as a
// broker request names it: 0 with *host, or -ESRCH. What every import_handle starts with.
int kernel_instance_process_host(Instance *instance, int32_t pid, int64_t *host);

#endif
