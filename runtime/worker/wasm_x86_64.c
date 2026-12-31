// Linux x86-64 guest processes in a WebAssembly module (refactor/34-wasm.md, M2): `vmia.wasm`.
//
// It is what the WebAssembly build of `vmia run` starts (instance_start, core/instance/launch.h):
// everything it is told comes in a RunSpec, which the command line filled in (cli/command.h,
// cli/embed.c); it reads no environment variable. The embedder (runtime/embed/js/) instantiates
// the module, hands it the root file system's image and runs the instance a step at a time
// (instance_step) from its own event loop, which never blocks: a page's, or Node's.
//
// Execution (34-wasm.md section 6): one wasm thread runs every guest thread of every guest process
// of the instance, on core's M:1 scheduler (core/sched/sched.h). The host cannot block, and has no
// threads: KernelSchedCaps is all zero. A thread runs for a slice of at most SLICE_BLOCKS blocks of
// guest code through the IR's x86-64 front end and its interpreter (arch/x86_64/lift.h,
// arch/ir/ir_interp.h), the engine host/linux/interp_x86_64.c runs on Linux, and a system call that
// has to wait parks (core/event/park.h) and is made again, the same, when the scheduler runs the
// thread next. The kernel's own threads are scheduler entries too: a process's timers are the time
// queue's, the instance's relay a word watch (36-scheduler.md section 3). A block of a file the
// embedder has an image of code made ahead of time for (vmia_aot_index; refactor/39-aot.md) runs as
// that image's WebAssembly function instead of in the interpreter, with the same exits.
//
// Processes: every guest process is in this module (core/task/inprocess.h). fork copies the
// parent's address space into a new one (mm_fork_copy: no copy on write in a wasm memory); execve
// replaces the program in the process's own; a vfork child is a fork child (CLONE_VM is dropped:
// the child has its own copy, which POSIX allows and correct programs cannot tell). The instance
// ends with its first process, whose status is the instance's.
//
// Memory (host/wasm/memory.h): each process's address space is a linear guest window in the
// module's memory, without page protection. Files (refactor/34-wasm.md section 8.2): the root is an
// ELFROOT image the embedder registered by name (`vmia run IMAGE ...`), read through imagefs's
// data source from the module's memory, under a tmpfs upper layer that keeps what the guest
// changes while the instance runs; /proc, /sys and /dev are core's. Standard streams:
// host/wasm/guest_stdio.h. Network: the instance's loopback is core's; outside, only what the
// egress setting sends through a Wisp relay (--egress wss://..., refactor/40-wisp.md), whose
// streams the embedder opens (host/wasm/host_net.c); the guest's names go to a name server through
// the relay too, unless --dns says otherwise. Without the setting nothing leaves the instance.
//
// The guest's CPU: x86-64-v2 unless --cpu says otherwise (fresh programs take their SSE paths,
// which the interpreter runs fastest); the interpreter executes all of x86-64-v3-crypto, so a
// snapshot of the native workers' default baseline restores here (refactor/34-wasm.md section 5.4).
//
// What it does not do yet: instructions beyond x86-64-v3-crypto (AVX-512 etc. -> SIGILL); snapshots;
// shared memory between processes (MAP_SHARED is private); shared futexes between processes;
// threads' CPU time beyond the slices they ran; translating hot blocks at once (a JIT: 34-wasm.md
// section 5.6; what ran is translated a region at a time by another module, vmia_aot_build, and
// handed back as one more image, refactor/39-aot.md section 10).

#include "core/instance/launch.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "arch/ir/ir_cache.h"
#include "arch/ir/wasm.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/lift.h"
#include "core/event/epoll.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/event/wake.h"
#include "core/fd/sys_file.h"
#include "core/fs/imagefs.h"
#include "core/fs/mount_plan.h"
#include "host/wasm/hostfs.h"
#include "core/host.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/dns.h"
#include "core/net/egress.h"
#include "core/net/inet_local.h"
#include "core/net/socket.h"
#include "core/sched/sched.h"
#include "core/task/clock.h"
#include "core/task/exec_hooks.h"
#include "core/task/inprocess.h"
#include "core/task/program.h"
#include "core/task/process_set.h"
#include "core/task/sys_cred.h"
#include "core/syscall_compat.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/vdso.h"
#include "core/task/vfork.h"
#include "core/task/execve.h"
#include "core/util/debug_options.h"
#include "core/util/sha256.h"
#include "display/display_wasm.h"
#include "display/gui.h"
#include "display/wayland_kernel.h"
#include "display/x11_kernel.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "host/gles/host_gles.h"
#include "host/common/gpu_home.h"
#include "host/virgl/host_gpu_virgl.h"
#include "host/wasm/audio.h"
#include "host/wasm/swap.h"
#include "core/fs/swap_dev.h"
#include "host/wasm/gl.h"
#include "host/wasm/vk.h"
#include "engine/aot/ir_wasm.h"
#include "engine/shadow/share_aot.h"
#include "host/nommu/events.h"
#include "core/snapshot/snapshot.h"
#include "core/tty/pty.h"
#include "host/wasm/memory.h"
#include "host/nommu/snapshot_lazy.h"
#include "host/nommu/guest_stdio.h"
#include "host/nommu/map_file.h"
#include "host/nommu/mem_ops.h"
#include "host/nommu/memory_object.h"
#include "worker/nommu_x86_64.h"
#include "worker/wasm_cross.h"
#include "worker/wasm_aot_rt.h"
#include "worker/wasm_fast_path.h"
#include "host/nommu/host_system.h"
#include "host/nommu/linear_memory.h"
#include "host/wasm/home.h"
#include "host/wasm/slices.h"
#include "host/wasm/net_look.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__wasm__)
#define WASM_EXPORT(name) __attribute__((export_name(name)))
#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
#else
#define WASM_EXPORT(name)
#define WASM_IMPORT(name)
#endif

enum {
    SLICE_BLOCKS = 16384,  // the most blocks of guest code a thread runs in one slice
    // A native wasm guest is not preempted: it yields at its first system call once it has run this
    // long in a slice (vmia_native_wasm_syscall), or at sched_yield (54-native-wasm-guest.md, 2.6).
    NATIVE_WASM_SLICE_NS = 10 * 1000 * 1000,
    // Reading the clock costs a fair part of a system call on wasm, so a guest's calls read it about
    // once in this long: every call while they come slower, every so many (at most the stride's
    // cap) while they come faster.
    NATIVE_WASM_CLOCK_NS = 1000 * 1000,
    NATIVE_WASM_CLOCK_STRIDE_MAX = 256,
    CACHE_BITS = 15,       // a worker keeps 2^15 blocks, by guest address
    AOT_TABLE_SLOTS = 1 << 12,      // of a process's first table of images' blocks (AotTable): a short fork's child fills it
    AOT_TABLE_SLOTS_MAX = 1 << 18,  // and of its largest
    USER_CS = 0x33,
    USER_SS = 0x2b,
    HOST_PROCESS = 1, // the one host process, as the process table knows it
    SIGSEGV_ = 11,
    SIGKILL_ = 9,
    NR_EXIT_GROUP = 231,
};

// ---- Guest threads and processes ------------------------------------------------------------------

typedef struct WasmProcess WasmProcess;

typedef struct {
    int32_t signal;
    uint32_t handler;
    uint32_t flags;
    int32_t si_errno;
    int32_t si_code;
    uint32_t si_pid;
    uint32_t si_uid;
    uint32_t _pad;
    uint64_t saved_mask;
} NativeWasmSignal;

// A guest thread. `sched` is first: the scheduler's record is the thread's.
enum { UNHELD_SLOTS = 256 }; // WasmThread.unheld
typedef struct WasmThread {
    KernelSchedThread sched;
    KernelTask task;
    WasmProcess *process;
    X86CpuState s;
    _Alignas(64) unsigned char xsave[X86_CPU_XSAVE_BYTES];
    WasmCross *cross; // an AArch64 or ARM program's CPU
    IrInterp interp;
    // The system call the last slice parked in (its registers in `regs`), made again next.
    int parked;
    int lazy_retry;    // syscall touched a missing async lazy page; replay once JS fetch finishes
    int io_parked;     // thread parked on worker.io_seq for async snapshot/rootfs block fetch
    uint32_t io_seq_seen;
    GuestSyscall call;
    GuestContext regs;
    int held;          // the last slice held at a safe point (kernel_signal_hold): asks again next
    WasmHostThread host; // interrupted (a safe point before it runs on), and its CPU time
    uint64_t clear_child_tid;
    IrWasmContext aot_ctx;
    // What ran since it began (vmia_threads): blocks in compiled code, the entries of it from here,
    // and blocks interpreted.
    uint64_t compiled_blocks, compiled_runs, interpreted_blocks;
    // Addresses (with the mode in bit 63) no image had a block for as of `as_of` (aot_as_of): most are
    // blocks of the live JIT, entered again and again, and asking every image takes longer than many
    // a block runs.
    struct { uint64_t pc, as_of; int awaited; } unheld[UNHELD_SLOTS];
    uint32_t looked_up_as_of; // aot.generation before the last look for an image's block (name_ahead)
    X86Misfits misfits;
    uint64_t aot_ctx_gen;
    int aot_ctx_valid;
    int quiescing; // its fork keeps the process's other threads out of guest code (fork_quiesce)
    NativeWasmSignal native_wasm_sigs[32];
    uint8_t native_wasm_sig_top;
    int native_wasm_restart;
    int64_t native_wasm_ret;
    uint32_t native_wasm_fn;
    uint32_t native_wasm_arg;
    uint32_t native_wasm_sp;
    uint32_t native_wasm_tp;
    uint32_t native_wasm_async_base;
    uint64_t ifunc_ret_pc;
    uint8_t ifunc_kind;
    struct WasmThread *next_gone;
} WasmThread;

typedef struct {
    uint32_t off;
    uint8_t native_fn;
} AotIntrinsic;

typedef struct {
    const unsigned char *text;
    size_t size;
    AotIntrinsic entries[32];
    uint8_t first[256], next[32]; // one-based chains by page offset, zero ends a chain
} MuslEntries;

// The modes x86-64 runs user code in (X86CpuState.compat): 64-bit code, which a cross guest's code
// goes with, and 32-bit code (CS 0x23).
enum { CODE_64, CODE_32, CODE_MODES };
enum { MAP_HINT_SLOTS = 256 }; // WasmProcess.aot_map_hint

// What there is translated of a process's code in one mode. A translation is known by its address and
// its mode: the same bytes are other instructions in the other mode, and Wine's 32-bit programs
// change mode with every system call, so each mode has its tables and its own count of what is hot.
// Translated code goes on into the other mode's by itself, with that one's jump table
// (IrWasmContext.other_jumps); the dispatcher looks in the tables of the mode the thread is in
// (thread_mode).
typedef struct WasmCode {
    // Of the images made ahead of time (aot_function), as they were when aot.generation was table_gen:
    // read by any worker without a lock, changed under aot_mt_lock.
    struct AotTable *_Atomic table;
    _Atomic uint32_t table_gen;
    uint32_t table_retire_gen, table_images;
    WasmAotJumps live_jumps; // of the live JIT
    WasmAotLiveState live_aot;
} WasmCode;

struct WasmProcess {
    KernelProcess process;
    WasmSpace space;
    GuestFdTable files;
    KernelEpollRegistry epolls;
    KernelFiles kernel_files;
    GuestSockets sockets;
    KernelFutexTable futexes; // its private futexes
    uint64_t serial;          // which process it is to the block cache (IrCacheHost.owner)
    _Atomic uint64_t generation; // the changes of its mappings (exec_invalidate), for the blocks kept
    WasmQuiesce quiesce;      // its threads in guest code, and a fork that keeps them out (fork_quiesce)
    _Atomic uint32_t aot_changes; // of its mappings the images are looked up by (WasmThread.unheld)
    uint64_t ro_gen;          // bumped only when a mapping change overlaps an active RO dependency
    // Its code that the image made ahead of time has (or a profile records): mappings of files
    // known by their content, and where the blocks of the image are in the table (the jump cache).
    struct AotMapping *aot_maps;
    size_t aot_map_count, aot_map_capacity;
    // Which of them mapping_at found last for the addresses of a slot: looked at first, and no more
    // than a hint, so that who changes the list need not know of it.
    uint32_t aot_map_hint[MAP_HINT_SLOTS];
    uint64_t aot_chunk_miss[64]; // negative cache of unmatched 64 KiB lazy chunks (pc & ~0xffffULL)
    uint8_t has_ifunc_resolvers;
    WasmCode code[CODE_MODES]; // by the mode its threads run in (code_of)
    uint64_t jit_tried[32]; // per-process bitset of DeferredJit modules already attempted (up to 2048)
    size_t musl_inputs[2]; // index hint only, rechecked on every call
    uint64_t musl_text; // verified immutable musl text in this process, zero on remap
    WasmThread main_thread;
    unsigned live_threads;
    unsigned pending_gone; // threads on worker.gone awaiting scheduler detach + let_go()
    KernelProgram program; // the program it runs, prepared, until loaded
    int ended, exit_code;  // its last thread ended (a process that ends alone), with this status
    SnapshotLazy *fork_lazy; // zero-pull lazy chunk descriptors inherited on fork (freed on exit/exec)
    WasmSnapshotLazyHost fork_lazy_host;
    SnapshotLazyOps fork_lazy_ops;
    int native_wasm;
    int native_wasm_shared;
    _Atomic uint64_t native_wasm_mem_bytes;
    struct WasmProcess *native_wasm_fork_child;
    NativeWasmSignal native_wasm_sigs[32];
    uint8_t native_wasm_sig_top;
    int native_wasm_restart;
    int64_t native_wasm_ret;
    uint32_t native_wasm_exec_gen;
    // When the native wasm guest's current slice began (NATIVE_WASM_SLICE_NS), when its calls last
    // read the clock, every how many calls they do (NATIVE_WASM_CLOCK_NS) and how many are left.
    int64_t native_wasm_slice_began;
    int64_t native_wasm_clock_read;
    uint32_t native_wasm_clock_stride;
    uint32_t native_wasm_clock_left;
};

// Whether it runs an AArch64 or ARM program (WasmThread.cross), and which.
static inline int is_cross(const WasmProcess *p) { return p && p->process.machine == GUEST_AARCH64; }

// The mode `t` runs in, and its process's code in that mode.
static inline int thread_mode(const WasmThread *t) {
    return !is_cross(t->process) && t->s.compat ? CODE_32 : CODE_64;
}
static inline const CrossGuest *process_cross(const WasmProcess *p) { return cross_guest(p->process.abi->machine); }

static struct {
    const RunSpec *spec;
    KernelInstanceShared *shared;
    KernelLocalInstance instance;
    KernelMountTable mounts; // the guest's mount table, core's (core/fs/mount_plan.h)
    WasmHostFs hostfs;       // optional native hostfs mount at /workspace (VmiaSandboxKit)
    WasmHostFs upper_hostfs; // optional persistent upper overlay backed by hostfs (__upper__/)
    KernelTmpFs run_tmpfs;   // in-memory /run tmpfs (Wayland sockets, PID/lock files) when upper is hostfs
    KernelImageFs image;
    MuslEntries musl;
    KernelImageBlockCache image_cache;
    int image_lazy;
    KernelInprocess inprocess;
    KernelEgressConfig egress; // where the guest's traffic outside goes (Instance.egress)
    KernelSched sched;
    WasmStdio stdio;
    GuestCpuModel cpu;
    GuestCpuModel executes; // what the interpreter executes: x86-64-v3-crypto, the "host" of restores
    GuestCpuAux cpu_aux;
    char cpu_features[1024];
    GuestIsaPolicy isa;
    X86CpuEnv env;
    WasmProcess *first;
    WasmAotHitTable live_hits;
    WasmAotGlobalCache live_gcache;
    unsigned char path_digest[SHA256_DIGEST_BYTES];
    struct DeferredJit *deferred;
    WasmProcess *replay_target; // process currently requesting on-demand vmia_jit_replay()
    uint32_t *jit_dispatch;
    uint32_t jit_slots;
    WasmThread *gone; // threads whose last slice ended them, let go of after the step
    DisplayGui *display; // --gui: the compositor on the instance's sockets, the screen (display/gui.h)
    X11Kernel *x11;      // --gui: in-host X11 server on /tmp/.X11-unix/X0
    HostDisplayCallbacks wl_cb;
    HostDisplayCallbacks x11_cb;
    HostGles *gles; // --gpu: GLES 3.0 command-stream forwarding (WebGL2 / WebGPU)
    HostVk *vk;     // --gpu: Vulkan 1.1 compute command-stream forwarding (WebGPU)
    HostGpuHome *gpu_home; // --gpu: what the guest asks of the GPU goes to the first worker
    // --gui: how the display shows a window's texture, once the GPU has carried out what drew it.
    void (*present_gpu)(void *ctx, uint32_t win_id, uint32_t resource, int32_t width, int32_t height, int32_t scale,
                        int has_alpha);
    void (*present_argb)(void *ctx, uint32_t win_id, const void *pixels, int32_t width, int32_t height, int32_t stride,
                         int32_t scale, int has_alpha);
    void (*present_argb_damage)(void *ctx, uint32_t win_id, const void *pixels, int32_t width, int32_t height,
                                int32_t stride, int32_t scale, int has_alpha, int32_t x, int32_t y, int32_t dirty_width,
                                int32_t dirty_height);
    unsigned pictures_waiting; // in the GPU's queue (present_gpu)
    // The interpreted blocks of every process (one wasm thread runs them all: no lock). A block is
    // made from code bytes alone, so a process uses one another lifted (a forked shell, a program
    // that another process runs too) once its own code there is the same (IrCacheHost.owner).
    IrCache cache;
    WasmCachePressure cache_pressure[MAX_WASM_WORKERS]; // of each worker's cache
    IrCache helper_caches[MAX_WASM_WORKERS];
    int helper_cache_ready[MAX_WASM_WORKERS];
    KernelMutex gone_lock;
    KernelMutex mt_lock;
    KernelMutex aot_lock;
    KernelCond mt_start_cond;
    _Atomic int mt_ready;
    _Atomic int mt_pause_req;
    int mt_pauses; // helpers_pause calls without their helpers_resume
    _Atomic int mt_active_helpers;
    uint32_t mt_worker_count;
    _Atomic uint32_t mt_aot_sync_gen;
    _Atomic uint32_t mt_jit_gen;
    _Atomic uint32_t mt_jit_ack[MAX_WASM_WORKERS];
    _Atomic int mt_jit_mutating;
    _Atomic int mt_live_active;
    struct {
        _Atomic uint32_t head;
        _Atomic uint32_t tail;
        _Atomic uint32_t ready[64];
        uint64_t serial[64];
        uint64_t pc[64];
        uint8_t compat[64], flush[64];
    } mt_jit_req;
    _Atomic uint32_t preempt[MAX_WASM_WORKERS];
    uint64_t processes_made; // for WasmProcess.serial
    int started;
    _Atomic int finished;
    int status;
    SnapshotLazy lazy;
    SnapshotSource lazy_source;
    SnapshotBlockCache lazy_cache;
    int lazy_cache_ready;
    SnapshotSourceTrace lazy_trace; // over the cache, when `lazy_traced` (vmia_snapshot_trace)
    int lazy_traced;
    SnapshotLazyOps lazy_ops;
    WasmSnapshotLazyHost lazy_host;
    WasmSnapshotImportSource lazy_src;
    int lazy_active;
    _Atomic uint32_t io_seq; // bumped by vmia_lazy_resume() to wake threads parked on async block I/O
    size_t lazy_head_cap; // optional cap for kernel_snapshot_restore_source offset-0 read (0 = 1 MiB default)
    char lazy_primary_url[1024];
    char lazy_primary_etag[256];
    int snapshot_incremental; // the snapshots taken now name what is not loaded where it is (vmia_snapshot_incremental)
    char snapshot_error[256]; // why the last vmia_snapshot_take gave nothing (vmia_snapshot_error)
    WasmProcess *stream_procs[SNAPSHOT_SESSION_LIMIT];
    uint32_t stream_pids[SNAPSHOT_SESSION_LIMIT];
    unsigned stream_count;
} worker;

static WasmThread *thread_of(KernelTask *task) {
    return (WasmThread *)((char *)task - offsetof(WasmThread, task));
}

static WasmProcess *process_of(const KernelProcess *process) {
    return (WasmProcess *)((char *)process - offsetof(WasmProcess, process));
}

static void aot_finish(void);

static _Thread_local uint32_t tls_worker_id;
static _Thread_local int tls_parked_native; // the slice parked its thread on host sockets
static _Thread_local int tls_lazy_pending; // per-worker: async snapshot_read or image_read returned -LINUX_EAGAIN

// The instance is over: its first process ended with `status` (as a shell reports it).
static void finish(int status) {
    if (atomic_exchange_explicit(&worker.finished, 1, memory_order_acq_rel)) return;
    aot_finish();
    worker.status = status;
    kernel_sched_notify(&worker.sched);
}

// ---- Code made ahead of time (refactor/39-aot.md, section 6) -----------------------------------------
//
// The embedder hands the module images of modules (vmia_aot_index; engine/aot/ir_wasm.h) made for
// this build: the one shipped beside the root file system (vmia-aot-build), and those the embedder
// had made since of what ran here (section 10: the page's, made in the browser by this module's
// own translator, vmia_aot_build), before the instance starts or while it runs. Their modules stay
// where the embedder keeps them until a block of one is about to run. A process knows which of its
// mappings are regions of an image (the space's code watch: a file's executable private mapping,
// known by its content's SHA-256 and its place); a block at an address of such a region with an
// entry in an image runs as the module's function once the embedder has put the module into the
// blocks' table (the import "aot_load", at once or later: until then the interpreter runs it). From
// there the module's blocks go from one to the next themselves (wasm.h), and through the process's
// jump cache to the other modules' it has seen. A mapping that changes (unmapped, mapped over,
// made writable) is forgotten, and the jump cache with it.
//
// Recording (vmia_aot_record, --debug aot-profile): the blocks the interpreter ran that no image
// has, by region, for a profile (vmia_aot_profile) or for the embedder to have translated a region
// at a time (vmia_aot_pending, then vmia_aot_build in a module that need not run anything).

enum {
    AOT_MAPPING_IMAGES = 256, // the images a mapping looks in: base + incremental JIT chunks
};

typedef struct AotMapping {
    ShadowShareRegionKey key;
    // Its bytes as the guest maps them, where they stay unchanged while the instance runs (an image
    // the embedder handed over, or a copy): `source_size` of them, zeros after. NULL: not known.
    const unsigned char *source;
    uint64_t source_size;
    AotIntrinsic intrinsics[32];
    uint8_t intrinsic_count;
    AotIntrinsic ifunc_resolvers[16];
    uint8_t ifunc_count;
    // The images that have it (as of aot.generation): which, and its region's number there.
    uint32_t generation, found_count;
    struct {
        uint32_t image, region;
    } found[AOT_MAPPING_IMAGES];
    size_t profiled; // which of aot.regions it was last (mapping_profile): a hint
    // Per-64 KiB chunk lazy verification state (lazy_chunks == 1): avoids faulting/hashing cold pages.
    uint8_t lazy_chunks;
    uint32_t chunk_count;
    uint8_t *chunk_state; // [chunk_count]: 0=unverified, 1=verified OK, 2=mismatch
    uint32_t mod_verified_cap;
    uint8_t *mod_verified; // [mod_verified_cap]: 0=unchecked, 1=verified OK, 2=mismatch (O(1) fast path)
} AotMapping;

// Runs of a region's new blocks, for each block it already has code of, that are worth translating
// that one again: a block takes the translator some 30 us, and the interpreter 100 ns or so a run.
enum { AOT_REBUILD_HEAT = 256 };

// What a slice that runs now may still use and no later one will: the slots of a module that no jump
// table will name again, or (functions == 0) the table that begins with it. malloc's.
typedef struct AotLeaving {
    struct AotLeaving *next;
    uint32_t base, functions;
} AotLeaving;

// Where a process's blocks of one mode are that the images have (IrWasmJump), for the workers' threads
// and for the blocks themselves (IrWasmContext.jumps). An entry is put in a free cell and never changed
// (ir_wasm_jump_publish); a table that is full, or that names what is gone, is replaced.
typedef struct AotTable {
    AotLeaving leaving;
    uint32_t mask, count;
    IrWasmJump cells[]; // ir_wasm_jump_cells(mask)
} AotTable;
_Static_assert(offsetof(AotTable, cells) % 8 == 0, "blocks load the cells' addresses whole");

enum { MODULE_NONE = 0, MODULE_WANT, MODULE_LOADING, MODULE_READY, MODULE_FAILED };

typedef struct {
    ShadowAotImage image;
    void *bytes;      // vmia_alloc's, which the module keeps while the image is in use
    uint32_t fingerprint; // this worker's in the image (once the instance started), 0: none
    uint32_t first_module, module_count; // its modules' numbers in the import "aot_load"
    int retired;      // replaced by the embedder (vmia_aot_retire): nothing is looked up in it
    uint8_t has_ro_deps; // 1 when image.regions[] contains 0-entry read-only data dependencies
    uint8_t *ro_region_flags; // [region_count]: 1 for read-only data regions (0 code entries)
    struct {
        uint64_t serial;
        uint64_t gen;
        uint8_t ok;
    } ro_cache[16]; // per-process (positive & negative) cache for RO SHA-256 validation
    struct {
        uint8_t state;
        uint8_t multi_region; // 1 when module packs blocks from >1 distinct regions
        uint8_t region_count; // distinct code regions referenced by this module (<= 32)
        uint8_t region_overflow;
        uint32_t base;        // MODULE_READY: where its function 0 is in the blocks' table
        uint32_t functions;   // its slots there, from base
        uint32_t regions[32]; // precomputed distinct 1-based region indices for O(1) mapping checks
    } *modules;
} AotImage;

// A region of the profile: the offsets of the blocks of it the interpreter ran, in the order they
// ran first, and a set of them; those before `handed` were handed to the embedder (vmia_aot_pending).
typedef struct {
    ShadowShareRegionKey key;
    const unsigned char *source; // as AotMapping's
    uint64_t source_size;
    unsigned char *copy; // the source, when it is the module's copy
    uint32_t *units;
    size_t count, capacity, handed;
    uint32_t hits; // runtime interpreter heat since last JIT handoff
    uint32_t *set; // open addressing: offset + 1, 0 empty; set_mask + 1 slots
    size_t set_mask;
    struct {
        uint32_t site_off;
        uint32_t target_off;
        uint32_t hits;
    } ic[64]; // monomorphic indirect-call/jump target feedback
    AotIntrinsic intrinsics[32];
    uint8_t intrinsic_count;
    uint64_t owner_serial; // process serial that recorded this region (prevents cross-process super-module mixing)
} AotProfileRegion;

// Which blocks the profile has (vmia_aot_record). What is recorded changes nothing of how they run.
typedef enum AotRecord {
    AOT_RECORD_NONE,
    AOT_RECORD_RUN, // every block the interpreter or the live JIT took up
    AOT_RECORD_HOT, // those the live JIT chose to make code of
} AotRecord;

static struct {
    int off, stats, started, has_ro_deps;
    int jit_off;          // --debug jit=off: no code is made while the guest runs
    AotRecord record;     // which blocks the profile takes; never whether the live JIT runs
    WasmProcess *last_process;
    uint64_t last_pending_owner;
    AotImage *images;
    size_t image_count;
    uint32_t module_count; // of every image
    _Atomic uint32_t generation;   // bumped when an image comes or goes: mappings look again
    _Atomic uint32_t changes; // modules that came (WasmThread.unheld)
    uint32_t retire_gen;   // bumped only on retire: forces jump-cache clear across processes
    WasmGrace grace; // what was replaced or retired, each an AotLeaving (aot_leave)
    uint64_t slots_freed; // modules whose slots went back
    // Digests of files mapped as code, by their bytes (an image's files stay where they are).
    struct {
        const void *contents;
        uint64_t length;
        unsigned char sha256[32];
    } digests[16];
    unsigned next_digest;
    AotProfileRegion *regions; // the profile
    size_t region_count;
    uint64_t musl_hits[MUSL_COUNT];
    _Atomic uint64_t blocks, misses; // scheduling fuel charged to compiled code, and interpreter blocks
    uint64_t calls, cross_jumps, accesses, helpers, ops; // diagnostic & adaptive JIT counters
    uint64_t loaded;         // modules put into the blocks' table
    _Atomic uint32_t page_gen_seq; // monotonic nonzero (process, mapping-gen) token for Wasm stub cache persistence
    _Atomic uint32_t mt_want_loads; // helper workers requested Worker 0 to instantiate AOT modules
    // Zero-overhead per-process hot working-set seeds sampled at cross-module jumps (+2) and fuel expiry (+1).
    struct {
        uint64_t owner;
        uint64_t pc;
        uint32_t score;
        uint8_t compat;
    } seeds[2048];
} aot;

static void aot_seed_record(uint64_t owner, uint64_t pc, int compat, uint32_t weight) {
    if (!pc || !owner) return;
    uint32_t slot = (uint32_t)((pc ^ (pc >> 12) ^ (owner * UINT64_C(0x9e3779b97f4a7c15))) & 2047u);
    if (aot.seeds[slot].owner == owner && aot.seeds[slot].pc == pc && aot.seeds[slot].compat == (uint8_t)compat) {
        if (aot.seeds[slot].score < UINT32_MAX - weight) aot.seeds[slot].score += weight;
    } else if (aot.seeds[slot].score <= weight) {
        aot.seeds[slot].owner = owner;
        aot.seeds[slot].pc = pc;
        aot.seeds[slot].score = weight;
        aot.seeds[slot].compat = (uint8_t)compat;
    } else {
        aot.seeds[slot].score -= weight;
    }
}

// The embedder owns this buffer from before vmia_step until execution stops.
// Training counters must never be retained in another instance's cache.
WASM_EXPORT("vmia_jit_paths")
void vmia_jit_paths(IrWasmEdge *edges, uint32_t count, uint32_t capacity) {
    _Static_assert(sizeof(IrWasmEdge) == 32 && offsetof(IrWasmEdge, hits) == 16, "JS path format");
    // Hash the immutable plan once, before the compiler fills in its statistics.
    if (count) sha256((const unsigned char *)edges, sizeof(*edges) * count, worker.path_digest);
    worker.live_gcache.paths = (IrWasmPaths){.edges = edges, .count = count, .capacity = capacity};
}

WASM_EXPORT("vmia_jit_path_stats")
uint32_t vmia_jit_path_stats(uint32_t field) {
    const IrWasmPaths *p = &worker.live_gcache.paths;
    return field == 0 ? p->count : field == 1 ? p->batches : field == 2 ? p->specialized : p->promoted;
}

WASM_EXPORT("vmia_jit_set_codegen")
void vmia_jit_set_codegen(uint32_t edge_regs) {
    uint32_t *flags = &worker.live_gcache.wasm_flags;
    *flags &= ~(uint32_t)IR_WASM_F_EDGE_REGS;
    if (edge_regs) *flags |= IR_WASM_F_EDGE_REGS;
}

WASM_EXPORT("vmia_aot_set_cross_tail")
void vmia_aot_set_cross_tail(uint32_t on) {
    if (on) worker.live_gcache.wasm_flags |= IR_WASM_F_CROSS_TAIL;
    else worker.live_gcache.wasm_flags &= ~(uint32_t)IR_WASM_F_CROSS_TAIL;
}

WASM_EXPORT("vmia_aot_cross_jumps") uint64_t vmia_aot_cross_jumps(void) { return aot.cross_jumps; }

WASM_EXPORT("vmia_aot_active_process") uint64_t vmia_aot_active_process(void) {
    return aot.last_process ? aot.last_process->serial : 0;
}

WASM_EXPORT("vmia_aot_pending_owner") uint64_t vmia_aot_pending_owner(void) { return aot.last_pending_owner; }

WASM_EXPORT("vmia_aot_hot_reset") void vmia_aot_hot_reset(void) {
    memset(aot.seeds, 0, sizeof(aot.seeds));
}

// Formats sampled cross-module hot seeds (score >= 2) belonging to `owner` (or active process
// when 0) into profile lines so Tier-2 Super-Module builds prioritize hot call-graph closures.
WASM_EXPORT("vmia_aot_hot_profile") char *vmia_aot_hot_profile(uint64_t owner) {
    uint64_t want_owner = owner ? owner : (aot.last_process ? aot.last_process->serial : 0);
    if (!want_owner || !aot.region_count) return NULL;
    enum { MAX_SEED_UNITS = 1024 };
    ShadowAotProfileUnit *units = malloc(MAX_SEED_UNITS * sizeof(*units));
    if (!units) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < 2048 && n < MAX_SEED_UNITS; ++i) {
        if (aot.seeds[i].owner != want_owner || aot.seeds[i].score < 2 || !aot.seeds[i].pc) continue;
        uint64_t pc = aot.seeds[i].pc;
        uint64_t want = aot.seeds[i].compat ? 1 : 0;
        for (size_t r = 0; r < aot.region_count; ++r) {
            if (aot.regions[r].owner_serial != want_owner) continue;
            const ShadowShareRegionKey *k = &aot.regions[r].key;
            if (pc >= k->start && pc < k->end && k->identity[5] == want) {
                uint64_t off = pc - k->start;
                uint32_t reps = aot.seeds[i].score >= 32 ? 4 : aot.seeds[i].score >= 8 ? 3 : 2;
                for (uint32_t rep = 0; rep < reps && n < MAX_SEED_UNITS; ++rep)
                    units[n++] = (ShadowAotProfileUnit){.key = *k, .offset = off};
                break;
            }
        }
    }
    if (!n) {
        free(units);
        return NULL;
    }
    size_t need = shadow_aot_profile_format(units, n, NULL, 0);
    if (!need) {
        free(units);
        return NULL;
    }
    char *text = malloc(need + 1);
    if (!text) {
        free(units);
        return NULL;
    }
    shadow_aot_profile_format(units, n, text, need + 1);
    free(units);
    return text;
}

// The embedder's: asks for module `module` (`sha256`, its file's name; `functions` blocks) of image
// `image` (vmia_aot_index's number) to be put into the blocks' table. Returns where its function 0
// went (at once), 0 (later: vmia_aot_ready), or -1 (it cannot be had).
WASM_IMPORT("aot_load") int32_t aot_load_import(uint32_t module, const unsigned char *sha256, uint32_t functions,
                                                uint32_t image);
// Calls function `function` of the blocks' table (IrWasmBlockFn) with `context` and `fuel`.
WASM_IMPORT("aot_call") uint32_t aot_call_import(uint32_t function, IrWasmContext *context, int32_t fuel);

#if !defined(__wasm__)
int32_t aot_load_import(uint32_t module, const unsigned char *sha256, uint32_t functions, uint32_t image) {
    (void)module, (void)sha256, (void)functions, (void)image;
    return -1;
}
uint32_t aot_call_import(uint32_t function, IrWasmContext *context, int32_t fuel) {
    (void)function, (void)context, (void)fuel;
    return IR_EXIT_JUMP;
}
#endif

// The fingerprint of this worker's code in image `im`: known once the instance has its CPU.
static void aot_image_fingerprint(AotImage *im) {
    ShadowShareFingerprint fingerprint;
    x86_64_wasm_fingerprint(&worker.isa, &fingerprint);
    im->fingerprint = shadow_aot_fingerprint(&im->image, &fingerprint); // another baseline's: 0, none runs
}

// The image of modules of `size` bytes at `bytes` (vmia_alloc's, which the module keeps), before
// `vmia run` or while it runs: its number (for vmia_aot_retire), or -1 when it is not an image this
// build made (said on stderr; nothing of it is used then) or without memory.
static inline void aot_mt_lock(void) {
#ifdef __wasm_atomics__
    kernel_mutex_lock(&worker.aot_lock);
#endif
}

static inline void aot_mt_unlock(void) {
#ifdef __wasm_atomics__
    kernel_mutex_unlock(&worker.aot_lock);
#endif
}

WASM_EXPORT("vmia_aot_index") int vmia_aot_index(void *bytes, size_t size) {
    const char *why = NULL;
    ShadowAotImage image;
    if (shadow_aot_open(&image, bytes, size, &why) || !x86_64_wasm_accepts(&image)) {
        fprintf(stderr, "vmia: the image made ahead of time is not for this build%s%s\n", why ? ": " : "",
                why ? why : "");
        return -1;
    }
    aot_mt_lock();
    AotImage *grown = realloc(aot.images, (aot.image_count + 1) * sizeof(*grown));
    if (!grown) {
        aot_mt_unlock();
        return -1;
    }
    aot.images = grown;
    AotImage *im = &aot.images[aot.image_count];
    *im = (AotImage){.image = image, .bytes = bytes, .first_module = aot.module_count,
                     .module_count = image.header->module_count};
    im->modules = calloc(im->module_count ? im->module_count : 1, sizeof(*im->modules));
    if (!im->modules) {
        aot_mt_unlock();
        return -1;
    }
    for (uint32_t m = 0; m < im->module_count; ++m) im->modules[m].functions = image.modules[m].entry_count;
    // Detect multi-region super-modules, precompute per-module region lists, and mark RO deps.
    if (image.header->region_count) {
        uint8_t *has_entries = calloc(image.header->region_count, sizeof(*has_entries));
        if (has_entries) {
            for (uint32_t e = 0; e < image.header->entry_count; ++e) {
                uint32_t m = (uint32_t)image.entries[e].code;
                uint32_t r = image.entries[e].region;
                if (r && r <= image.header->region_count) has_entries[r - 1] = 1;
                if (m < im->module_count && r) {
                    uint8_t rc = im->modules[m].region_count;
                    int seen = 0;
                    for (uint8_t c = 0; c < rc; ++c)
                        if (im->modules[m].regions[c] == r) {
                            seen = 1;
                            break;
                        }
                    if (!seen) {
                        if (rc < 32) im->modules[m].regions[im->modules[m].region_count++] = r;
                        else im->modules[m].region_overflow = 1;
                        if (im->modules[m].region_count > 1 || im->modules[m].region_overflow)
                            im->modules[m].multi_region = 1;
                    }
                }
            }
            for (uint32_t r = 0; r < image.header->region_count; ++r) {
                if (!has_entries[r]) {
                    if (!im->ro_region_flags) im->ro_region_flags = calloc(image.header->region_count, 1);
                    if (im->ro_region_flags) im->ro_region_flags[r] = 1;
                    im->has_ro_deps = 1;
                    aot.has_ro_deps = 1;
                }
            }
            free(has_entries);
        }
    }
    if (aot.started) aot_image_fingerprint(im);
    aot.module_count += im->module_count;
    ++aot.generation;
    int id = (int)aot.image_count++;
    aot_mt_unlock();
    return id;
}

// ---- What goes when the slices that run now are over (refactor/39-aot.md, 10.18) -------------------
//
// Code finds a block of an image only through its process's jump table, and a slice looks at
// aot.generation (aot_function) before it runs any: one that begins after an image was retired
// has forgotten the table that named it. So a retired image's slots of the blocks' table are nobody's
// once the slices that ran when it was retired are over: they go back to the embedder. Under M:1 none
// runs while the embedder calls: at once. A process's jump table that was replaced goes the same way.

// Takes back what may go now. Under aot_mt_lock, on worker 0, whose table is the embedder's.
static void aot_leaving_collect(void) {
    for (AotLeaving *s, *after; (s = (AotLeaving *)wasm_grace_take(&aot.grace));)
        for (; s; s = after) {
            after = s->next;
            if (s->functions) wasm_aot_jit_free_import(s->base, s->functions), ++aot.slots_freed;
            free(s);
        }
}

// `s` is nothing's that begins from now on. Under aot_mt_lock.
static void aot_leave(AotLeaving *s) { s->next = (AotLeaving *)wasm_grace_put(&aot.grace, (uintptr_t)s); }

// Module `local` of `im`, which is retired: its slots are given back. Under aot_mt_lock, after
// aot.generation has changed. Without memory they stay as they are, unused.
static void aot_slots_retire(AotImage *im, uint32_t local) {
    AotLeaving *s = im->modules[local].state == MODULE_READY ? malloc(sizeof(*s)) : NULL;
    if (!s) return;
    *s = (AotLeaving){.base = im->modules[local].base, .functions = im->modules[local].functions};
    im->modules[local].state = MODULE_FAILED;
    aot_leave(s);
}

// The embedder replaced image `number` (with one that has all of it and more): nothing more is
// looked up in it, its bytes are freed, and its modules' slots go back.
WASM_EXPORT("vmia_aot_retire") void vmia_aot_retire(int number) {
    aot_mt_lock();
    if (number < 0 || (size_t)number >= aot.image_count || aot.images[number].retired) {
        aot_mt_unlock();
        return;
    }
    AotImage *im = &aot.images[number];
    im->retired = 1;
    im->image = (ShadowAotImage){0};
    free(im->bytes);
    im->bytes = NULL;
    free(im->ro_region_flags);
    im->ro_region_flags = NULL;
    im->has_ro_deps = 0;
    ++aot.retire_gen;
    ++aot.generation;
    for (uint32_t m = 0; m < im->module_count; ++m) aot_slots_retire(im, m);
    aot_leaving_collect();
    aot_mt_unlock();
}

// The image module `module` (of every image's) is of, or NULL.
static AotImage *image_of_module(uint32_t module, uint32_t *local) {
    for (size_t i = 0; i < aot.image_count; ++i)
        if (module >= aot.images[i].first_module && module - aot.images[i].first_module < aot.images[i].module_count) {
            *local = module - aot.images[i].first_module;
            return &aot.images[i];
        }
    return NULL;
}

// Module `module` (from 0) of image `number`: its SHA-256 into `sha256` (32 bytes, its file's name),
// and how many blocks it has; -1 when the image has no such module. For an embedder that fetches an
// image's modules before they are asked for.
WASM_EXPORT("vmia_aot_module") int64_t vmia_aot_module(int number, uint32_t module, unsigned char *sha256) {
    if (number < 0 || (size_t)number >= aot.image_count || aot.images[number].retired ||
        module >= aot.images[number].module_count)
        return -1;
    const ShadowAotModule *m = &aot.images[number].image.modules[module];
    memcpy(sha256, m->sha256, 32);
    return m->entry_count;
}

// The embedder has put module `module` into the blocks' table at `base` (0: it could not).
static void aot_module_set_ready(AotImage *im, uint32_t local, uint32_t base, int async_ready) {
    ++aot.changes;
    im->modules[local].state = base ? MODULE_READY : MODULE_FAILED;
    im->modules[local].base = base;
    if (base) {
        ++aot.loaded;
        if (im->retired) { // while it was being compiled: no block of it was ever looked up
            aot_slots_retire(im, local);
            aot_leaving_collect();
            return;
        }
        if (async_ready && im != &aot.images[0]) {
            // Async WebAssembly.compile() finished after jumps[] may have been refilled with older
            // Tier-1 fragments: bump generation + retire_gen so the new Tier-2 module takes over.
            ++aot.generation;
            ++aot.retire_gen;
        }
    }
}

WASM_EXPORT("vmia_aot_ready") void vmia_aot_ready(uint32_t module, uint32_t base) {
    aot_mt_lock();
    uint32_t local;
    AotImage *im = image_of_module(module, &local);
    if (im) aot_module_set_ready(im, local, base, 1);
    aot_mt_unlock();
}

typedef struct {
    unsigned prev_held;
    int changed; // 0 = already covered, 1 = acquired fresh, 2 = widened MM_READ -> MM_WRITE
} SpaceMmGuard;

static inline SpaceMmGuard space_mm_lock(KernelTask *task, KernelLockClass cls) {
#ifdef __wasm_atomics__
    if (task && !task->block_depth) {
        unsigned prev = task->locks_held;
        if (!prev) {
            kernel_lock_acquire(task, cls);
            return (SpaceMmGuard){0, 1};
        }
        if (cls == KSYS_LOCK_MM_WRITE && !(prev & KERNEL_HELD_MM_WRITE)) {
            unsigned saved = kernel_lock_widen(task, KSYS_LOCK_MM_WRITE);
            return (SpaceMmGuard){saved, 2};
        }
    }
#else
    (void)task;
    (void)cls;
#endif
    return (SpaceMmGuard){0, 0};
}

static inline void space_mm_unlock(KernelTask *task, SpaceMmGuard g) {
#ifdef __wasm_atomics__
    if (task && g.changed == 1) kernel_lock_release(task);
    else if (task && g.changed == 2) kernel_lock_narrow(task, g.prev_held);
#else
    (void)task;
    (void)g;
#endif
}

static _Thread_local WasmProcess *aot_running; // the process whose code runs now (aot_run)
static _Thread_local WasmThread *aot_running_thread; // the thread whose code runs now (aot_run)

// What a thread's host addresses of the process's memory were read under: the changes of its mappings
// and the moves of its memory. Neither goes down, so that no two states have one sum.
static inline uint64_t proc_ctx_gen(const WasmProcess *p) {
    return atomic_load_explicit(&p->generation, memory_order_acquire) + wasm_space_moves(&p->space);
}

// In-module zero-exit syscall fast path (Wasm FN_HELPER id=0x2000):
// Dispatches pure non-blocking 64-bit syscalls directly through core/'s linux_x86_64_syscall()
// without exiting the Wasm module or reloading hot registers / G_STK / G_TLS / G_RAS.
// Returns 1 on in-place completion (rax + rip updated), or 0 to fall back to IR_EXIT_SYSCALL.
static uint64_t aot_fast_syscall(WasmThread *t, uint64_t next_pc) {
    if (!t || tls_lazy_pending || wasm_host_kick_waits(&t->host) || t->task.exiting)
        return 0;
    // Multi-thread soft-TLB shootdown: if another core ran munmap/mprotect/dedup_ro, exit so
    // stub_function refreshes page_gen and invalidates G_STK / G_TLS / G_RAS.
    if (proc_ctx_gen(t->process) != t->aot_ctx_gen)
        return 0;
    if (atomic_load_explicit(&t->task.seccomp, memory_order_relaxed) != NULL) return 0;
    if (is_cross(t->process)) {
        if (!t->cross) return 0;
        return wasm_cross_fast_syscall(t->cross, &t->task, &t->process->files, next_pc, &tls_lazy_pending,
                                          &t->host.kicked);
    }
    if (t->s.compat) return 0;
    uint64_t nr = t->s.gpr[0];
    // Lock-free / MM_READ-safe fast syscalls: safe under vmia-mt.wasm while aot_call_import holds
    // KSYS_LOCK_MM_READ (no lock widening, no module exit, no register spill).
    if (nr == 39) { // getpid
        t->s.gpr[0] = (uint64_t)(int64_t)t->process->process.pid;
        t->s.rip = next_pc;
        return 1;
    }
    if (nr == 186) { // gettid
        t->s.gpr[0] = (uint64_t)(int64_t)t->task.tid;
        t->s.rip = next_pc;
        return 1;
    }
    if (nr == 228 && t->s.gpr[6]) { // clock_gettime
        int32_t clk = (int32_t)t->s.gpr[7];
        if (clk == 0 || clk == 1 || clk == 4 || clk == 5 || clk == 6 || clk == 7) {
            int64_t ns = (clk == 0 || clk == 5) ? kernel_clock_realtime_ns() : kernel_clock_monotonic_ns();
            int64_t ts[2] = {ns / 1000000000LL, ns % 1000000000LL};
            if (ts[1] < 0) { ts[0] -= 1; ts[1] += 1000000000LL; }
            void *held = wasm_memory_hold(&t->process->process);
            int wr = guest_copy_out(&t->process->space.memory, t->s.gpr[6], ts, sizeof(ts));
            wasm_memory_release(held);
            if (wr == 0 && !tls_lazy_pending) {
                t->s.gpr[0] = 0;
                t->s.rip = next_pc;
                return 1;
            }
        }
        return 0;
    }
    if (nr == 96 && t->s.gpr[7] && !t->s.gpr[6]) { // gettimeofday(tv, NULL)
        int64_t ns = kernel_clock_realtime_ns();
        int64_t tv[2] = {ns / 1000000000LL, (ns % 1000000000LL) / 1000LL};
        if (tv[1] < 0) { tv[0] -= 1; tv[1] += 1000000LL; }
        void *held = wasm_memory_hold(&t->process->process);
        int wr = guest_copy_out(&t->process->space.memory, t->s.gpr[7], tv, sizeof(tv));
        wasm_memory_release(held);
        if (wr == 0 && !tls_lazy_pending) {
            t->s.gpr[0] = 0;
            t->s.rip = next_pc;
            return 1;
        }
        return 0;
    }
    if (nr == 201) { // time
        int64_t sec = kernel_clock_realtime_ns() / 1000000000LL;
        if (t->s.gpr[7]) {
            void *held = wasm_memory_hold(&t->process->process);
            int wr = guest_copy_out(&t->process->space.memory, t->s.gpr[7], &sec, sizeof(sec));
            wasm_memory_release(held);
            if (wr != 0 || tls_lazy_pending) return 0;
        }
        t->s.gpr[0] = (uint64_t)sec;
        t->s.rip = next_pc;
        return 1;
    }
    // Try-Fast uncontended FUTEX_WAIT / FUTEX_WAIT_BITSET and private FUTEX_WAKE / FUTEX_WAKE_BITSET.
    if (nr == 202 && (t->s.gpr[7] & 3u) == 0) {
        uint32_t fop = (uint32_t)t->s.gpr[6];
        uint32_t cmd = fop & 0x7fu;
        if (cmd == 0u || cmd == 9u) {
            uint32_t cur = 0;
            void *held = wasm_memory_hold(&t->process->process);
            int read = guest_copy_in(&t->process->space.memory, t->s.gpr[7], &cur, 4);
            wasm_memory_release(held);
            if (read == 0 && !tls_lazy_pending && cur != (uint32_t)t->s.gpr[2]) {
                t->s.gpr[0] = (uint64_t)(int64_t)-11; // -EAGAIN
                t->s.rip = next_pc;
                return 1;
            }
            return 0;
        }
        if ((fop == 129u || fop == 138u) && (int32_t)t->s.gpr[2] >= 0) {
            uint32_t mask = (fop == 129u) ? UINT32_MAX : (uint32_t)t->s.gpr[9];
            if (mask != 0) {
                int woken = kernel_futex_wake(&t->process->futexes, t->s.gpr[7], (int)(int32_t)t->s.gpr[2], mask);
                t->s.gpr[0] = (uint64_t)(int64_t)woken;
                t->s.rip = next_pc;
                return 1;
            }
        }
        return 0;
    }
#ifdef __wasm_atomics__
    // Under vmia-mt.wasm, aot_call_import holds KSYS_LOCK_MM_READ; exit to system_call() so
    // syscalls acquire their exact lock class cleanly without lock-order conflicts.
    if (t->task.locks_held) return 0;
#endif
    int rootfs_fd = 0;
#ifndef __wasm_atomics__
    if (nr == 0 || nr == 1 || nr == 19 || nr == 20) {
        const GuestFdResource *res = guest_fd_get(&t->process->files, (int)(int32_t)t->s.gpr[7]);
        rootfs_fd = (res && res->kind == GUEST_FILE_ROOTFS);
    }
#endif
    if (!wasm_aot_fast_syscall_ok_x86_64(nr, t->s.gpr[7], t->s.gpr[6], t->s.gpr[2], t->s.gpr[10], rootfs_fd)) return 0;
    GuestSyscall call = {
        .number = nr,
        .args = {t->s.gpr[7], t->s.gpr[6], t->s.gpr[2], t->s.gpr[10], t->s.gpr[8], t->s.gpr[9]},
    };
    GuestSyscallResult result = linux_x86_64_syscall(&t->task, &call);
    if (tls_lazy_pending || result.exited || result.value == KERNEL_PARK) {
        if (!result.exited && result.value != KERNEL_PARK) kernel_lock_release(&t->task);
        return 0;
    }
    if (kernel_syscall_exit(&t->task, nr, result.value)) atomic_store(&t->host.kicked, 1);
    kernel_lock_release(&t->task);
    t->s.gpr[0] = (uint64_t)result.value;
    t->s.rip = next_pc;
    return 1;
}

static int musl_call(WasmProcess *self, X86CpuState *s, uint64_t pc);

// Return 1 after committing the ABI return value and popping the return address.
// On a miss the generated function executes the original x86 instructions.
static uint64_t native_intrinsic(WasmProcess *self, X86CpuState *s, uint32_t kind, unsigned abi, uint64_t pc) {
    if (!self || !s || tls_lazy_pending) return 0;
    KernelTask *task = aot_running_thread ? &aot_running_thread->task : kernel_current;
    // Fast path: intrinsics only access already-mapped memory (fallback returns 0 on unmapped/COW).
    SpaceMmGuard lk = space_mm_lock(task, KSYS_LOCK_MM_READ);
    const GuestMemory *mm = &self->space.memory;
    if (kind == IR_NATIVE_MUSL) {
        uint64_t r = abi == (IR_NATIVE_ABI_SYSV64 >> 4) && musl_call(self, s, pc);
        space_mm_unlock(task, lk);
        return r;
    }
    uint64_t a0 = 0, a1 = 0, a2 = 0, ret_pc = 0, new_sp = 0;
    if (abi == (IR_NATIVE_ABI_SYSV64 >> 4)) {
        a0 = s->gpr[7], a1 = s->gpr[6], a2 = s->gpr[2];
        if (guest_copy_in(mm, s->gpr[4], &ret_pc, 8)) { space_mm_unlock(task, lk); return 0; }
        new_sp = s->gpr[4] + 8;
    } else if (abi == (IR_NATIVE_ABI_CDECL32 >> 4)) {
        uint32_t stk[4] = {0};
        size_t need = (kind == IR_NATIVE_STRLEN || kind == IR_NATIVE_WCSLEN) ? 8
                    : (kind == IR_NATIVE_STRCMP) ? 12 : 16;
        if (guest_copy_in(mm, (uint32_t)s->gpr[4], stk, need)) { space_mm_unlock(task, lk); return 0; }
        ret_pc = stk[0], a0 = stk[1], a1 = stk[2], a2 = stk[3];
        new_sp = (uint32_t)(s->gpr[4] + 4);
    } else if (abi == (IR_NATIVE_ABI_WIN64 >> 4)) {
        a0 = s->gpr[1], a1 = s->gpr[2], a2 = s->gpr[8];
        if (guest_copy_in(mm, s->gpr[4], &ret_pc, 8)) { space_mm_unlock(task, lk); return 0; }
        new_sp = s->gpr[4] + 8;
    } else {
        space_mm_unlock(task, lk);
        return 0;
    }

    uint64_t ret_val = a0;
    size_t wchar_bytes = (abi == (IR_NATIVE_ABI_SYSV64 >> 4)) ? 4u : 2u;
    int ok = wasm_native_intrinsic_eval(mm, kind, a0, a1, a2, wchar_bytes, &tls_lazy_pending, &ret_val);
    space_mm_unlock(task, lk);
    if (!ok) return 0;
    s->gpr[0] = (abi == (IR_NATIVE_ABI_CDECL32 >> 4)) ? (uint32_t)ret_val : ret_val;
    s->gpr[4] = new_sp;
    s->rip = ret_pc;
    return 1;
}

// What the address space maps, held as it is while it is read (wasm_memory_hold).
static uint64_t aot_native_intrinsic(WasmProcess *self, X86CpuState *s, uint32_t kind, unsigned abi, uint64_t pc) {
    void *held = wasm_memory_hold(self ? &self->process : NULL);
    uint64_t done = native_intrinsic(self, s, kind, abi, pc);
    wasm_memory_release(held);
    return done;
}

// After what may have written the guest's memory for code that goes on.
static void forget_moved(WasmThread *t) {
    if (t && proc_ctx_gen(t->process) != t->aot_ctx_gen) wasm_aot_ctx_forget_pages(&t->aot_ctx);
}

// The modules' imports "vmia" "helper", "vmia" "op" and "vmia" "access" (arch/ir/wasm.h).
static uint64_t aot_special_helper(uint32_t id, uint32_t state, uint64_t a, uint64_t b, uint64_t c);

WASM_EXPORT("vmia_aot_helper") uint64_t vmia_aot_helper(uint32_t id, uint32_t state, uint64_t a, uint64_t b, uint64_t c) {
    if (aot.stats) ++aot.helpers;
    if (id >= x86_ir_guest.helper_count || (aot_running && is_cross(aot_running)))
        return aot_special_helper(id, state, a, b, c);
    return x86_ir_guest.helpers[id]->fn((void *)(uintptr_t)state, a, b, c);
}
// What is not one of the x86-64 front end's: apart, so that those stay cheap to call.
__attribute__((noinline)) static uint64_t aot_special_helper(uint32_t id, uint32_t state, uint64_t a, uint64_t b, uint64_t c) {
    if (id == 0x2000) {
        uint64_t done = aot_fast_syscall(aot_running_thread, a);
        forget_moved(aot_running_thread);
        return done;
    }
    if (aot_running && is_cross(aot_running)) {
        const IrGuest *g = process_cross(aot_running)->ir;
        const IrHelper *helper = id < g->helper_count ? g->helpers[id] : NULL;
        return helper ? helper->fn((void *)(uintptr_t)state, a, b, c) : 0;
    }
    if (id >= 0x1000 && id < 0x1010) {
        uint64_t done = aot_native_intrinsic(aot_running, (X86CpuState *)(uintptr_t)state, id - 0x1000, (unsigned)a, b);
        forget_moved(aot_running_thread);
        return done;
    }
    return 0;
}
WASM_EXPORT("vmia_aot_op") uint64_t vmia_aot_op(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    if (aot.stats) ++aot.ops;
    return ir_wasm_op(opcode, a, b, c);
}
WASM_EXPORT("vmia_aot_access") uint32_t vmia_aot_access(uint32_t context, uint64_t address, uint32_t size) {
    if (aot.stats) ++aot.accesses;
    void *held = wasm_memory_hold(aot_running ? &aot_running->process : NULL);
    uint32_t access = wasm_aot_access_common((IrWasmContext *)(uintptr_t)context,
                                             aot_running ? &aot_running->space : NULL, address, size);
    wasm_memory_release(held);
    return access;
}

// The translator's digest (engine/aot/ir_wasm.h) into `out` (32 bytes): what an image this module
// takes was made by, and what the embedder keys the images it keeps by.
WASM_EXPORT("vmia_aot_translator") void vmia_aot_translator(unsigned char *out) { x86_64_wasm_translator(out); }

// Compiled fuel, interpreter blocks, loaded modules and recorded blocks.
// Spin loops can spend multiple fuel units per iteration (arch/ir/wasm.c).
WASM_EXPORT("vmia_aot_counts") void vmia_aot_counts(uint64_t *out) {
    uint64_t units = 0;
    for (size_t r = 0; r < aot.region_count; ++r) units += aot.regions[r].count;
    out[0] = atomic_load_explicit(&aot.blocks, memory_order_relaxed);
    out[1] = atomic_load_explicit(&aot.misses, memory_order_relaxed);
    out[2] = aot.loaded;
    out[3] = units;
}

// Whether hot blocks are made into code while the guest runs.
static int live_jit(void) { return !aot.off && !aot.jit_off; }

// Records the blocks that run and no image has, from now on (as --debug aot-profile), or with `hot`
// those the live JIT makes code of (as --debug aot-profile-hot).
WASM_EXPORT("vmia_aot_record") void vmia_aot_record(int hot) { aot.record = hot ? AOT_RECORD_HOT : AOT_RECORD_RUN; }

static int in_image(const void *contents, uint64_t length);

// The SHA-256 of a file's `length` bytes at `contents`. Kept only of a file of an image the embedder
// handed over, whose bytes never change; another (the upper layer's) may change where it is, or be
// freed and its memory be another file's.
static void digest_of(const void *contents, uint64_t length, unsigned char sha256_out[32]) {
    if (!in_image(contents, length)) {
        sha256(contents, (size_t)length, sha256_out);
        return;
    }
    for (unsigned i = 0; i < sizeof(aot.digests) / sizeof(aot.digests[0]); ++i)
        if (aot.digests[i].contents == contents && aot.digests[i].length == length) {
            memcpy(sha256_out, aot.digests[i].sha256, 32);
            return;
        }
    sha256(contents, (size_t)length, sha256_out);
    unsigned at = aot.next_digest++ % (sizeof(aot.digests) / sizeof(aot.digests[0]));
    aot.digests[at].contents = contents;
    aot.digests[at].length = length;
    memcpy(aot.digests[at].sha256, sha256_out, 32);
}

// Whether an image has a region of a file of `length` bytes (before its digest is worth making).
static int image_has_size(uint64_t length) {
    for (size_t i = 0; i < aot.image_count; ++i)
        for (uint32_t r = 0; !aot.images[i].retired && r < aot.images[i].image.header->region_count; ++r)
            if (aot.images[i].image.regions[r].identity[0] == length) return 1;
    return 0;
}

static AotProfileRegion *profile_region(const ShadowShareRegionKey *key) {
    for (size_t r = 0; r < aot.region_count; ++r)
        if (!memcmp(&aot.regions[r].key, key, sizeof(*key))) return &aot.regions[r];
    return NULL;
}

// The same of a mapping, which remembers where it was.
static AotProfileRegion *mapping_profile(AotMapping *m) {
    if (m->profiled < aot.region_count && !memcmp(&aot.regions[m->profiled].key, &m->key, sizeof(m->key)))
        return &aot.regions[m->profiled];
    AotProfileRegion *region = profile_region(&m->key);
    if (region) m->profiled = (size_t)(region - aot.regions);
    return region;
}

static const AotProfileRegion *profile_region_by_content(const ShadowShareRegionKey *key) {
    for (size_t r = 0; r < aot.region_count; ++r) {
        const ShadowShareRegionKey *a = &aot.regions[r].key;
        if (aot.regions[r].source && a->kind == key->kind &&
            !memcmp(a->identity, key->identity, sizeof(a->identity)) &&
            (a->end - a->start) == (key->end - key->start) &&
            (a->start - a->origin) == (key->start - key->origin))
            return &aot.regions[r];
    }
    return NULL;
}

static AotProfileRegion *profile_region_add(const ShadowShareRegionKey *key) {
    AotProfileRegion *grown = realloc(aot.regions, (aot.region_count + 1) * sizeof(*grown));
    if (!grown) return NULL;
    aot.regions = grown;
    AotProfileRegion *region = &aot.regions[aot.region_count++];
    *region = (AotProfileRegion){.key = *key};
    return region;
}

static uint16_t rd_u16(const unsigned char *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_u64(const unsigned char *p) { return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32); }

static const char *const musl_names[MUSL_COUNT] = {
    [MUSL_STRTOF] = "strtof", [MUSL_STRTOD] = "strtod", [MUSL_STRTOL] = "strtol", [MUSL_STRTOUL] = "strtoul",
    [MUSL_STRCMP] = "strcmp", [MUSL_STRNCMP] = "strncmp", [MUSL_STRCHR] = "strchr",
    [MUSL_MEMCPY] = "memcpy", [MUSL_MEMMOVE] = "memmove", [MUSL_MEMSET] = "memset",
    [MUSL_MEMCMP] = "memcmp", [MUSL_MEMCHR] = "memchr", [MUSL_STRLEN] = "strlen", [MUSL_WCSLEN] = "wcslen",
    [MUSL_SIN] = "sin", [MUSL_COS] = "cos", [MUSL_SQRT] = "sqrt", [MUSL_SNPRINTF] = "snprintf",
    [MUSL_SSCANF] = "sscanf",
};

static uint8_t musl_kind(const char *name) {
    for (unsigned i = 1; i < MUSL_COUNT; ++i)
        if (!strcmp(name, musl_names[i])) return (uint8_t)i;
    // musl's _l variants ignore their locale argument.
    if (!strcmp(name, "strtof_l")) return MUSL_STRTOF;
    if (!strcmp(name, "strtod_l")) return MUSL_STRTOD;
    return MUSL_NONE;
}

static uint8_t match_intrinsic_name(const char *name) {
    if (!strcmp(name, "memcpy") || !strcmp(name, "__memcpy_sse2_unaligned") ||
        !strcmp(name, "__memcpy_sse2_unaligned_erms"))
        return IR_NATIVE_MEMCPY;
    if (!strcmp(name, "memset") || !strcmp(name, "__memset_sse2_unaligned") ||
        !strcmp(name, "__memset_sse2_unaligned_erms"))
        return IR_NATIVE_MEMSET;
    if (!strcmp(name, "memmove") || !strcmp(name, "__memmove_sse2_unaligned") ||
        !strcmp(name, "__memmove_sse2_unaligned_erms"))
        return IR_NATIVE_MEMMOVE;
    if (!strcmp(name, "memcmp") || !strcmp(name, "__memcmpeq") || !strcmp(name, "__memcmp_sse2") ||
        !strcmp(name, "__memcmp_sse4_1"))
        return IR_NATIVE_MEMCMP;
    if (!strcmp(name, "strlen") || !strcmp(name, "__strlen_sse2")) return IR_NATIVE_STRLEN;
    if (!strcmp(name, "wcslen")) return IR_NATIVE_WCSLEN;
    if (!strcmp(name, "memchr") || !strcmp(name, "__memchr_sse2")) return IR_NATIVE_MEMCHR;
    if (!strcmp(name, "strcmp") || !strcmp(name, "__strcmp_sse2_unaligned")) return IR_NATIVE_STRCMP;
    return IR_NATIVE_NONE;
}

// Scans ELF64 .dynsym or PE32/PE32+ Export Directory in a mapped file to locate standard libc/msvcrt
// memcpy/memset/memmove/memcmp/strlen entry points inside [start, start + size).
static void scan_native_intrinsics(const unsigned char *f, uint64_t flen, uint64_t start, uint64_t size,
                                   uint64_t offset, AotMapping *mapping, int musl_only) {
    if (!f || flen < 64) return;
    if (f[0] == 0x7f && f[1] == 'E' && f[2] == 'L' && f[3] == 'F' && f[4] == 2 && f[5] == 1 && rd_u16(f + 18) == 62) {
        // ELF64 x86-64: compute load bias from PT_LOAD containing `offset`, then scan SHT_DYNSYM.
        uint64_t phoff = rd_u64(f + 32), shoff = rd_u64(f + 40);
        uint16_t phent = rd_u16(f + 54), phnum = rd_u16(f + 56), shent = rd_u16(f + 58), shnum = rd_u16(f + 60);
        if (!shoff || shent < 64 || shoff > flen || (uint64_t)shnum * shent > flen - shoff) return;
        uint64_t bias = start - offset;
        if (phoff && phent >= 56 && phoff <= flen && (uint64_t)phnum * phent <= flen - phoff) {
            for (uint16_t i = 0; i < phnum; ++i) {
                const unsigned char *ph = f + phoff + (uint64_t)i * phent;
                if (rd_u32(ph) != 1) continue; // PT_LOAD
                uint64_t po = rd_u64(ph + 8), pv = rd_u64(ph + 16), pf = rd_u64(ph + 32);
                if (offset >= po && offset - po < pf) {
                    bias = start - (pv + (offset - po));
                    break;
                }
            }
        }
        for (uint16_t i = 0; i < shnum; ++i) {
            const unsigned char *sh = f + shoff + (uint64_t)i * shent;
            if (rd_u32(sh + 4) != 11) continue; // SHT_DYNSYM
            uint64_t sym_off = rd_u64(sh + 24), sym_sz = rd_u64(sh + 32), entsz = rd_u64(sh + 56);
            uint32_t link = rd_u32(sh + 40);
            if (entsz < 24 || sym_off > flen || sym_sz > flen - sym_off || link >= shnum) continue;
            const unsigned char *str_sh = f + shoff + (uint64_t)link * shent;
            uint64_t str_off = rd_u64(str_sh + 24), str_sz = rd_u64(str_sh + 32);
            if (str_off > flen || str_sz > flen - str_off) continue;
            const char *strs = (const char *)(f + str_off);
            for (uint64_t pos = 0; pos + 24 <= sym_sz; pos += entsz) {
                const unsigned char *sym = f + sym_off + pos;
                uint32_t name_off = rd_u32(sym);
                uint8_t st_type = sym[4] & 0xf;
                uint64_t val = rd_u64(sym + 8);
                if ((st_type != 2 && (musl_only || st_type != 10)) || !val || !rd_u16(sym + 6) || name_off >= str_sz)
                    continue; // STT_FUNC (2) or glibc STT_GNU_IFUNC (10)
                if (!memchr(strs + name_off, 0, (size_t)(str_sz - name_off))) continue;
                uint8_t kind = musl_only ? musl_kind(strs + name_off) : match_intrinsic_name(strs + name_off);
                if (!kind) continue;
                uint64_t pc = bias + val;
                if (pc >= start && pc < start + size) {
                    if (st_type == 2 && mapping->intrinsic_count < 32) {
                        mapping->intrinsics[mapping->intrinsic_count++] =
                            (AotIntrinsic){.off = (uint32_t)(pc - start), .native_fn = (uint8_t)(kind | IR_NATIVE_ABI_SYSV64)};
                    } else if (st_type == 10 && mapping->ifunc_count < 16) {
                        mapping->ifunc_resolvers[mapping->ifunc_count++] =
                            (AotIntrinsic){.off = (uint32_t)(pc - start), .native_fn = kind};
                    }
                }
            }
        }
        return;
    }
    if (f[0] == 'M' && f[1] == 'Z') {
        // PE32 / PE32+: parse Export Directory and map RVAs to guest addresses.
        uint32_t pe = rd_u32(f + 0x3c);
        if (pe + 24 > flen || memcmp(f + pe, "PE\0\0", 4) != 0) return;
        uint16_t machine = rd_u16(f + pe + 4), nsec = rd_u16(f + pe + 6), optsz = rd_u16(f + pe + 20);
        uint8_t abi = (machine == 0x014c) ? IR_NATIVE_ABI_CDECL32
                    : (machine == 0x8664) ? IR_NATIVE_ABI_WIN64
                                          : 0xff;
        if (abi == 0xff || pe + 24 + optsz + (uint64_t)nsec * 40 > flen) return;
        uint32_t opt = pe + 24;
        uint16_t magic = rd_u16(f + opt);
        uint32_t exp_dd = (magic == 0x10b) ? (opt + 96) : (magic == 0x20b) ? (opt + 112) : 0;
        if (!exp_dd || exp_dd + 8 > opt + optsz) return;
        uint32_t exp_rva = rd_u32(f + exp_dd);
        if (!exp_rva) return;
        const unsigned char *secs = f + opt + optsz;
        uint64_t bias = start - offset;
        uint64_t exp_foff = 0;
        for (uint16_t i = 0; i < nsec; ++i) {
            const unsigned char *sc = secs + (uint64_t)i * 40;
            uint32_t va = rd_u32(sc + 12), rsz = rd_u32(sc + 16), raw = rd_u32(sc + 20);
            if (offset >= raw && offset < (uint64_t)raw + rsz) bias = start - ((uint64_t)va + (offset - raw));
            if (exp_rva >= va && exp_rva < va + rsz) exp_foff = (uint64_t)raw + (exp_rva - va);
        }
        if (!exp_foff || exp_foff + 40 > flen) return;
        uint32_t nnames = rd_u32(f + exp_foff + 24), f_rva = rd_u32(f + exp_foff + 28),
                 n_rva = rd_u32(f + exp_foff + 32), o_rva = rd_u32(f + exp_foff + 36);
        uint64_t f_off = 0, n_off = 0, o_off = 0;
        for (uint16_t i = 0; i < nsec; ++i) {
            const unsigned char *sc = secs + (uint64_t)i * 40;
            uint32_t va = rd_u32(sc + 12), rsz = rd_u32(sc + 16), raw = rd_u32(sc + 20);
            if (f_rva >= va && f_rva < va + rsz) f_off = (uint64_t)raw + (f_rva - va);
            if (n_rva >= va && n_rva < va + rsz) n_off = (uint64_t)raw + (n_rva - va);
            if (o_rva >= va && o_rva < va + rsz) o_off = (uint64_t)raw + (o_rva - va);
        }
        if (!f_off || !n_off || !o_off || n_off + (uint64_t)nnames * 4 > flen || o_off + (uint64_t)nnames * 2 > flen)
            return;
        for (uint32_t i = 0; i < nnames && mapping->intrinsic_count < 32; ++i) {
            uint32_t nm_rva = rd_u32(f + n_off + (uint64_t)i * 4);
            uint64_t nm_off = 0;
            for (uint16_t s = 0; s < nsec; ++s) {
                const unsigned char *sc = secs + (uint64_t)s * 40;
                uint32_t va = rd_u32(sc + 12), rsz = rd_u32(sc + 16), raw = rd_u32(sc + 20);
                if (nm_rva >= va && nm_rva < va + rsz) {
                    nm_off = (uint64_t)raw + (nm_rva - va);
                    break;
                }
            }
            if (!nm_off || nm_off >= flen) continue;
            const char *nm = (const char *)(f + nm_off);
            if (!memchr(nm, 0, (size_t)(flen - nm_off))) continue;
            uint8_t kind = match_intrinsic_name(nm);
            if (!kind) continue;
            uint16_t ord = rd_u16(f + o_off + (uint64_t)i * 2);
            if (f_off + (uint64_t)ord * 4 + 4 > flen) continue;
            uint32_t fn_rva = rd_u32(f + f_off + (uint64_t)ord * 4);
            uint64_t pc = bias + fn_rva;
            if (pc >= start && pc < start + size) {
                mapping->intrinsics[mapping->intrinsic_count++] =
                    (AotIntrinsic){.off = (uint32_t)(pc - start), .native_fn = (uint8_t)(kind | abi)};
            }
        }
    }
}

// One symbol registry for profile recording, live compilation and execution.
// Only an entry in the matching immutable RX segment can use a musl helper.
static void musl_init(MuslEntries *d, const KernelImageFs *image) {
    *d = (MuslEntries){0};
    size_t len;
    const unsigned char *f = kernel_imagefs_resident_file(image, "/lib/ld-musl-x86_64.so.1", &len);
    if (!f || len < 64 || len > 16 * 1024 * 1024 ||
        memcmp(f, "\177ELF\2\1", 6) || rd_u16(f + 18) != 62) return;
    uint64_t phoff = rd_u64(f + 32);
    unsigned ent = rd_u16(f + 54), n = rd_u16(f + 56);
    if (ent < 56 || phoff > len || (uint64_t)n * ent > len - phoff) return;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned char *ph = f + phoff + (size_t)i * ent;
        if (rd_u32(ph) != 1 || rd_u32(ph + 4) != 5) continue; // RX PT_LOAD
        uint64_t off = rd_u64(ph + 8), size = rd_u64(ph + 32);
        if (off > len || size > len - off || size > 4 * 1024 * 1024 || (rd_u64(ph + 16) & 4095)) return;
        AotMapping mapping = {0};
        scan_native_intrinsics(f, len, 0, size, off, &mapping, 1);
        if (!mapping.intrinsic_count) return;
        d->text = f + off;
        d->size = (size_t)size;
        // RX bases are page aligned. The same index works after relocation.
        for (unsigned j = 0; j < mapping.intrinsic_count; ++j) {
            d->entries[j] = mapping.intrinsics[j];
            unsigned slot = (d->entries[j].off >> 4) & 255;
            d->next[j] = d->first[slot];
            d->first[slot] = (uint8_t)(j + 1);
        }
        return;
    }
}

// Under aot_mt_lock. 0, or -1 without memory.
static int add_mapping(WasmProcess *self, const AotMapping *mapping) {
    ++self->aot_changes;
    if (self->aot_map_count == self->aot_map_capacity) {
        size_t capacity = self->aot_map_capacity ? 2 * self->aot_map_capacity : 8;
        AotMapping *grown = realloc(self->aot_maps, capacity * sizeof(*grown));
        if (!grown) return -1;
        self->aot_maps = grown, self->aot_map_capacity = capacity;
    }
    if (mapping->ifunc_count) self->has_ifunc_resolvers = 1;
    self->aot_maps[self->aot_map_count++] = *mapping;
    return 0;
}

static void code_mapped(void *context, uint64_t start, uint64_t size, const void *contents, uint64_t length,
                        uint64_t offset) {
    WasmProcess *self = context;
    aot_mt_lock();
    if (!aot.record && (aot.off || !image_has_size(length))) {
        aot_mt_unlock();
        return;
    }
    for (size_t i = 0; i < self->aot_map_count; ++i) // known already (the loader's mapping, watch_image)
        if (self->aot_maps[i].key.start == start && self->aot_maps[i].key.end == start + size &&
            self->aot_maps[i].key.origin == start - offset) {
            aot_mt_unlock();
            return;
        }
    ShadowContentIdentity content = {.size = length};
    digest_of(contents, length, content.sha256);
    AotMapping mapping = {.key = shadow_share_content_key(&content, start, size, offset),
                          .generation = aot.generation - 1};
    // Leave this loader to native_entry, including when verification fails.
    if (!worker.musl.text || (uintptr_t)worker.musl.text - (uintptr_t)contents >= length)
        scan_native_intrinsics((const unsigned char *)contents, length, start, size, offset, &mapping, 0);
    // Its bytes, for a translation of it made while the instance runs: an image's stay where they are;
    // another file's are copied, once a content and place (a file of the upper layer may change).
    if (aot.record) {
        uint64_t have = offset < length ? length - offset : 0;
        if (have > size) have = size;
        if (in_image(contents, length)) {
            mapping.source = (const unsigned char *)contents + offset;
            mapping.source_size = have;
        } else {
            AotProfileRegion *region = profile_region(&mapping.key);
            if (!region && (region = profile_region_add(&mapping.key)) && have) {
                const AotProfileRegion *shared = profile_region_by_content(&mapping.key);
                if (shared && shared->source_size >= have) {
                    region->source = shared->source;
                    region->source_size = have;
                } else if ((region->copy = malloc((size_t)have))) {
                    memcpy(region->copy, (const unsigned char *)contents + offset, (size_t)have);
                    region->source = region->copy;
                    region->source_size = have;
                }
            }
            if (region) mapping.source = region->source, mapping.source_size = region->source_size;
        }
    }
    (void)add_mapping(self, &mapping); // without memory not known: interpreted
    aot_mt_unlock();
}

// Without memory NULL.
static AotTable *aot_table_new(uint32_t slots) {
    const uint32_t cells = ir_wasm_jump_cells(slots - 1);
    AotTable *made = malloc(sizeof(*made) + cells * sizeof(made->cells[0]));
    if (!made) return NULL;
    made->leaving = (AotLeaving){0};
    made->mask = slots - 1, made->count = 0;
    for (uint32_t i = 0; i < cells; ++i) made->cells[i] = (IrWasmJump){.pc = ir_wasm_jump_empty(i)};
    return made;
}

// `table` (NULL: none) is the one that is read from now on. Under aot_mt_lock.
static void aot_table_replace(WasmCode *code, AotTable *table) {
    AotTable *old = atomic_exchange_explicit(&code->table, table, memory_order_acq_rel);
    if (old) aot_leave(&old->leaving);
}

// Enters the block of `jump`, which the table does not have. Under aot_mt_lock. Not entered, it is
// looked for each time: without memory, or where the largest table is full.
static void aot_table_put(WasmCode *code, IrWasmJump jump) {
    AotTable *table = atomic_load_explicit(&code->table, memory_order_relaxed);
    if (!table) {
        if (!(table = aot_table_new(AOT_TABLE_SLOTS))) return;
        aot_table_replace(code, table);
    }
    IrWasmJump *cell = 2 * table->count < table->mask ? ir_wasm_jump_cell(table->cells, table->mask, jump.pc) : NULL;
    for (uint32_t slots = 2 * (table->mask + 1); !cell && slots <= AOT_TABLE_SLOTS_MAX; slots *= 2) {
        AotTable *grown = aot_table_new(slots);
        if (!grown) break;
        int fits = 1;
        for (uint32_t i = 0; fits && i < ir_wasm_jump_cells(table->mask); ++i) {
            if (!table->cells[i].function) continue;
            IrWasmJump *to = ir_wasm_jump_cell(grown->cells, grown->mask, table->cells[i].pc);
            if (to) *to = table->cells[i], ++grown->count;
            else fits = 0;
        }
        cell = fits ? ir_wasm_jump_cell(grown->cells, grown->mask, jump.pc) : NULL;
        if (!cell) {
            free(grown);
            continue;
        }
        table = grown;
        aot_table_replace(code, table);
    }
    if (!cell) cell = ir_wasm_jump_cell(table->cells, table->mask, jump.pc); // the largest, more than half full
    if (!cell || !jump.pc) return;
    ir_wasm_jump_publish(cell, jump);
    ++table->count;
}

// The tables name no block of an image: what changed is not theirs. Under aot_mt_lock.
static void code_forget_jumps(WasmCode *code) {
    aot_table_replace(code, NULL);
    wasm_aot_jumps_forget_ahead(&code->live_jumps);
}

static void code_changed(void *context, uint64_t start, uint64_t size) {
    WasmProcess *self = context;
    aot_mt_lock();
    ++self->aot_changes;
    uint64_t end = start + size;
    if (start < self->musl_text + worker.musl.size && end > self->musl_text) self->musl_text = 0;
    size_t kept = 0;
    for (size_t i = 0; i < self->aot_map_count; ++i) {
        AotMapping *m = &self->aot_maps[i];
        if (m->key.end <= start || m->key.start >= end) {
            self->aot_maps[kept++] = *m;
        } else {
            free(m->chunk_state);
            free(m->mod_verified);
            m->chunk_state = NULL;
            m->mod_verified = NULL;
        }
    }
    memset(self->aot_chunk_miss, 0, sizeof self->aot_chunk_miss);
    int code_hit = kept != self->aot_map_count;
    int ro_hit = 0;
    if (aot.has_ro_deps) {
        size_t cs = (size_t)(self->serial & 15u);
        for (size_t i = 0; i < aot.image_count; ++i) {
            AotImage *im = &aot.images[i];
            if (im->retired || !im->has_ro_deps || !im->ro_region_flags) continue;
            if (im->ro_cache[cs].serial != self->serial) continue;
            for (uint32_t r = 0; r < im->image.header->region_count; ++r) {
                if (!im->ro_region_flags[r]) continue;
                const ShadowShareRegionKey *rk = &im->image.regions[r];
                if (!(rk->end <= start || rk->start >= end)) {
                    im->ro_cache[cs].serial = 0;
                    ro_hit = 1;
                    break;
                }
            }
        }
    }
    if (!code_hit && !ro_hit) {
        aot_mt_unlock();
        return;
    }
    self->aot_map_count = kept;
    if (ro_hit) ++self->ro_gen;
    for (int mode = 0; mode < CODE_MODES; ++mode)
        if (atomic_load_explicit(&self->code[mode].table, memory_order_relaxed)) code_forget_jumps(&self->code[mode]);
    aot_mt_unlock();
}

static const WasmCodeWatch code_watch = {.mapped = code_mapped, .changed = code_changed};

// The mapping `known` for its code in the other mode: its content is what it is (a file is mapped
// before anything says in which mode its code runs), its translations and its intrinsics are not.
static AotMapping *mapping_in_mode(WasmProcess *self, const AotMapping *known, uint64_t mode) {
    AotMapping mapping = {.key = known->key, .generation = aot.generation - 1,
                          .source = known->source, .source_size = known->source_size};
    mapping.key.identity[5] = mode;
    if (mapping.source) {
        AotProfileRegion *region = profile_region(&mapping.key);
        if (!region && (region = profile_region_add(&mapping.key))) {
            region->source = mapping.source;
            region->source_size = mapping.source_size;
        }
    }
    return add_mapping(self, &mapping) ? NULL : &self->aot_maps[self->aot_map_count - 1];
}

// The mapping at `pc`, with the images that have its region as they are now.
static AotMapping *mapping_at(WasmProcess *self, uint64_t pc, int compat) {
    uint64_t want = compat ? 1 : 0;
    uint32_t *hint = &self->aot_map_hint[(pc >> 16 ^ pc >> 24 ^ want) % MAP_HINT_SLOTS];
    AotMapping *m = *hint < self->aot_map_count ? &self->aot_maps[*hint] : NULL;
    if (m && (pc < m->key.start || pc >= m->key.end || m->key.identity[5] != want)) m = NULL;
    const AotMapping *other = NULL;
    for (size_t i = 0; i < self->aot_map_count && !m; ++i) {
        AotMapping *at = &self->aot_maps[i];
        if (pc < at->key.start || pc >= at->key.end) continue;
        if (at->key.identity[5] == want) m = at, *hint = (uint32_t)i;
        else if (!at->lazy_chunks) other = at; // of which only some chunks are known yet
    }
    if (!m && other) m = mapping_in_mode(self, other, want);
    if (!m || m->generation == aot.generation) return m;
    m->generation = aot.generation;
    m->found_count = 0;
    // Populate newest images first so consolidated Tier-2 modules are never evicted by >256 older T1 fragments.
    for (size_t i = aot.image_count; i-- > 0 && m->found_count < AOT_MAPPING_IMAGES;) {
        if (aot.images[i].retired || !aot.images[i].fingerprint) continue;
        uint32_t region = shadow_aot_region_content(&aot.images[i].image, &m->key);
        if (region) m->found[m->found_count++].image = (uint32_t)i, m->found[m->found_count - 1].region = region;
    }
    return m;
}

// The entry of an image for the block at `pc` of mapping `m`: which image's (in *image), NULL when
// none has it.
static const ShadowShareEntry *image_entry(const AotMapping *m, uint64_t pc, size_t k, AotImage **image) {
    AotImage *im = &aot.images[m->found[k].image];
    *image = im;
    if (pc < m->key.start || pc >= m->key.end) return NULL;
    const ShadowShareEntry *entry = shadow_aot_find_offset(&im->image, m->found[k].region, (uint32_t)(pc - m->key.start), im->fingerprint);
    return entry && entry->code < im->module_count ? entry : NULL;
}

static void unit_set_add(AotProfileRegion *region, uint32_t offset) {
    size_t slot = ((offset * UINT32_C(0x9e3779b9)) >> 7) & region->set_mask;
    while (region->set[slot]) slot = (slot + 1) & region->set_mask;
    region->set[slot] = offset + 1;
}

static int unit_set_has(const AotProfileRegion *region, uint32_t offset) {
    if (!region->set) return 0;
    for (size_t slot = ((offset * UINT32_C(0x9e3779b9)) >> 7) & region->set_mask; region->set[slot];
         slot = (slot + 1) & region->set_mask)
        if (region->set[slot] == offset + 1) return 1;
    return 0;
}

// Keep existing small-region keys. Large anonymous or restored executable
// mappings are profiled one window at a time, including a short final window.
// No translation may depend on instruction bytes outside its content key.
static void profile_window(const GuestRegion *r, uint64_t pc, uint64_t *start, size_t *length) {
    const uint64_t window = 4u << 20;
    uint64_t offset = 0, size = r->size;
    if (size > (16u << 20)) {
        offset = (pc - r->start.value) / window * window;
        size -= offset;
        if (size > window) size = window;
    }
    *start = r->start.value + offset;
    *length = (size_t)size;
}

static int aot_images_cover_window(uint64_t pc, int compat) {
    uint64_t want = compat ? 1 : 0;
    for (size_t i = aot.image_count; i-- > 0;) {
        const AotImage *im = &aot.images[i];
        if (im->retired || !im->fingerprint) continue;
        for (uint32_t j = 0; j < im->image.header->region_count; ++j) {
            const ShadowShareRegionKey *k = &im->image.regions[j];
            if (k->kind == SHADOW_SHARE_CONTENT && k->origin == k->start &&
                k->identity[5] == want && pc >= k->start && pc < k->end)
                return 1;
        }
    }
    return 0;
}

// Registers an anonymous/JIT executable region so its hot blocks can be compiled by AOT/JIT.
static AotMapping *jit_register_region(WasmProcess *self, uint64_t pc, int compat) {
    size_t idx = 0;
    const GuestMemory *memory = &self->space.memory;
    if (!mm_find_region(memory, pc, &idx)) return NULL;
    const GuestRegion *r = guest_region_at(memory, idx);
    if (!(r->permissions & GUEST_EXEC) || !r->size) return NULL;
    if (r->size > (16u << 20) && (r->permissions & (GUEST_WRITE | GUEST_SHARED))) return NULL;
    uint64_t start;
    size_t size;
    profile_window(r, pc, &start, &size);
    aot_mt_unlock();
    if (guest_memory_ready(memory, start, size) || tls_lazy_pending) {
        aot_mt_lock();
        return NULL;
    }
    unsigned char *copy = malloc(size);
    if (!copy) {
        aot_mt_lock();
        return NULL;
    }
    guest_memory_read(memory, start, copy, size);
    ShadowContentIdentity content = {.size = size};
    sha256(copy, size, content.sha256);
    aot_mt_lock();
    AotMapping *existing = mapping_at(self, pc, compat);
    if (existing) {
        free(copy);
        return existing;
    }
    AotMapping mapping = {.key = shadow_share_content_key(&content, start, size, 0),
                          .generation = aot.generation - 1};
    mapping.key.identity[5] = compat ? 1 : 0;
    AotProfileRegion *region = profile_region(&mapping.key);
    if (!region && (region = profile_region_add(&mapping.key))) {
        const AotProfileRegion *shared = profile_region_by_content(&mapping.key);
        if (shared && shared->source_size >= size) {
            region->source = shared->source;
            region->source_size = size;
            free(copy);
        } else {
            region->copy = copy;
            region->source = copy;
            region->source_size = size;
        }
    } else {
        free(copy);
    }
    if (!region) return NULL;
    mapping.source = region->source;
    mapping.source_size = region->source_size;
    if (add_mapping(self, &mapping)) return NULL;
    return mapping_at(self, pc, compat);
}

static int aot_has_chunk_digests(void) {
    for (size_t i = aot.image_count; i-- > 0;) {
        const AotImage *im = &aot.images[i];
        if (!im->retired && im->fingerprint && im->image.chunk_digests) return 1;
    }
    return 0;
}

// Lazily hashes an anonymous executable VMA (e.g. PE/JIT image) on first execution so
// content-addressed PIC AOT images can match it across ASLR base addresses.
// For lazy-restored address spaces with format-2 (per-64 KiB chunk digest) AOT images, only the
// single 64 KiB chunk containing `pc` is faulted and hashed; remaining chunks stay cold until a
// module referencing them is actually executed.
static AotMapping *aot_register_anon_region(WasmProcess *self, uint64_t pc, int compat) {
    if (aot.off || !aot.image_count) return NULL;
    if (self->space.memory.lazy && tls_worker_id != 0) return NULL;
    size_t idx = 0;
    const GuestMemory *memory = &self->space.memory;
    if (!mm_find_region(memory, pc, &idx)) return NULL;
    const GuestRegion *r = guest_region_at(memory, idx);
    if (!(r->permissions & GUEST_EXEC) || !r->size) return NULL;
    if (r->size > (16u << 20) && (r->permissions & (GUEST_WRITE | GUEST_SHARED))) return NULL;
    uint64_t start;
    size_t size;
    profile_window(r, pc, &start, &size);
    if (!image_has_size(size)) return NULL;

    // Fast path for lazy snapshots when loaded AOT images carry per-64 KiB chunk SHA-256 digests:
    // fault & hash ONLY the 64 KiB chunk containing `pc` (zero cold-page cascade).
    if (memory->lazy && aot_has_chunk_digests()) {
        uint32_t chunk_idx = (uint32_t)((pc - start) / SHADOW_AOT_CHUNK_BYTES);
        uint64_t chunk_start = start + (uint64_t)chunk_idx * SHADOW_AOT_CHUNK_BYTES;
        uint64_t miss_key = chunk_start | 1ull;
        uint32_t miss_slot = (uint32_t)((chunk_start >> 16) * UINT32_C(2654435761)) & 63u;
        if (self->aot_chunk_miss[miss_slot] == miss_key) return NULL;
        size_t chunk_len = (size_t)(start + size - chunk_start);
        if (chunk_len > SHADOW_AOT_CHUNK_BYTES) chunk_len = SHADOW_AOT_CHUNK_BYTES;
        aot_mt_unlock();
        if (guest_memory_ready(memory, chunk_start, chunk_len) || tls_lazy_pending) {
            aot_mt_lock();
            return NULL;
        }
        unsigned char *buf = malloc(chunk_len);
        if (!buf) {
            aot_mt_lock();
            return NULL;
        }
        guest_memory_read(memory, chunk_start, buf, chunk_len);
        unsigned char digest[32];
        sha256(buf, chunk_len, digest);
        free(buf);
        aot_mt_lock();
        AotMapping *existing = mapping_at(self, pc, compat);
        if (existing) return existing;
        const ShadowShareRegionKey *matched_key = NULL;
        uint32_t matched_chunks = 0;
        for (size_t i = aot.image_count; i-- > 0;) {
            const AotImage *im = &aot.images[i];
            if (im->retired || !im->fingerprint || !im->image.chunk_digests) continue;
            uint32_t reg = shadow_aot_find_region_by_chunk(&im->image, size, chunk_idx, digest, compat ? 1u : 0u);
            if (reg) {
                matched_key = &im->image.regions[reg - 1];
                matched_chunks = shadow_aot_region_chunks(&im->image, reg);
                break;
            }
        }
        if (!matched_key || !matched_chunks) {
            self->aot_chunk_miss[miss_slot] = miss_key;
            return NULL;
        }
        uint8_t *cstate = calloc(matched_chunks, 1);
        if (!cstate) return NULL;
        cstate[chunk_idx] = 1;
        AotMapping mapping = {.key = *matched_key,
                              .generation = aot.generation - 1,
                              .lazy_chunks = 1,
                              .chunk_count = matched_chunks,
                              .chunk_state = cstate};
        mapping.key.start = start;
        mapping.key.end = start + size;
        mapping.key.origin = start;
        mapping.key.identity[5] = compat ? 1 : 0;
        if (add_mapping(self, &mapping)) {
            free(cstate);
            return NULL;
        }
        return mapping_at(self, pc, compat);
    }

    // Release aot_mt_lock before faulting lazy pages or hashing large regions (avoids AB-BA
    // deadlock with mm/lazy locks and prevents blocking helper workers during SHA-256).
    aot_mt_unlock();
    if (guest_memory_ready(memory, start, size) || tls_lazy_pending) {
        aot_mt_lock();
        return NULL;
    }
    unsigned char *copy = malloc(size);
    if (!copy) {
        aot_mt_lock();
        return NULL;
    }
    guest_memory_read(memory, start, copy, size);
    ShadowContentIdentity content = {.size = size};
    sha256(copy, size, content.sha256);
    free(copy);
    aot_mt_lock();
    AotMapping *existing = mapping_at(self, pc, compat);
    if (existing) return existing;
    AotMapping mapping = {.key = shadow_share_content_key(&content, start, size, 0),
                          .generation = aot.generation - 1};
    mapping.key.identity[5] = compat ? 1 : 0;
    if (add_mapping(self, &mapping)) return NULL;
    return mapping_at(self, pc, compat);
}

static WasmMuslFn musl_entry(WasmProcess *self, uint64_t pc);

static uint8_t native_entry(WasmProcess *self, uint64_t pc) {
    return musl_entry(self, pc) ? IR_NATIVE_MUSL : IR_NATIVE_NONE;
}

static void record_resolved_ifunc(WasmProcess *self, uint64_t target_pc, uint8_t kind) {
    if (!self || !target_pc || !kind) return;
    AotMapping *tm = mapping_at(self, target_pc, 0);
    if (!tm) return;
    uint32_t off = (uint32_t)(target_pc - tm->key.start);
    uint8_t tag = (uint8_t)(kind | IR_NATIVE_ABI_SYSV64);
    int exists = 0;
    for (unsigned i = 0; i < tm->intrinsic_count; ++i)
        if (tm->intrinsics[i].off == off) { exists = 1; break; }
    if (!exists && tm->intrinsic_count < 32)
        tm->intrinsics[tm->intrinsic_count++] = (AotIntrinsic){.off = off, .native_fn = tag};
    AotProfileRegion *reg = mapping_profile(tm);
    if (reg) {
        int rexists = 0;
        for (unsigned i = 0; i < reg->intrinsic_count; ++i)
            if (reg->intrinsics[i].off == off) { rexists = 1; break; }
        if (!rexists && reg->intrinsic_count < 32)
            reg->intrinsics[reg->intrinsic_count++] = (AotIntrinsic){.off = off, .native_fn = tag};
    }
}

// A block at `pc` the interpreter is to run, for the profile: unless an image has it.
static void profile_block(WasmProcess *self, uint64_t pc, int compat) {
    aot.last_process = self;
    AotMapping *m = mapping_at(self, pc, compat);
    if (!m && !(m = jit_register_region(self, pc, compat))) return;
    for (size_t k = 0; k < m->found_count; ++k) {
        AotImage *im;
        if (image_entry(m, pc, k, &im)) return;
    }
    uint32_t offset = (uint32_t)(pc - m->key.start);
    AotProfileRegion *region = mapping_profile(m);
    if (!region && !(region = profile_region_add(&m->key))) return;
    if (!region->source) region->source = m->source, region->source_size = m->source_size;
    region->owner_serial = self->serial;
    if (!region->intrinsic_count && m->intrinsic_count) {
        memcpy(region->intrinsics, m->intrinsics, m->intrinsic_count * sizeof(m->intrinsics[0]));
        region->intrinsic_count = m->intrinsic_count;
    }
    ++region->hits;
    if (unit_set_has(region, offset)) return;
    // Use the same verified tag as live compilation. It takes precedence over
    // older name-only tags, and also works for restored mappings without a file.
    uint8_t tag = compat ? IR_NATIVE_NONE : native_entry(self, pc);
    if (tag) {
        unsigned k = 0;
        while (k < region->intrinsic_count && region->intrinsics[k].off != offset) ++k;
        if (k < sizeof region->intrinsics / sizeof region->intrinsics[0]) {
            region->intrinsics[k] = (AotIntrinsic){offset, tag};
            if (k == region->intrinsic_count) ++region->intrinsic_count;
        }
    }
    if (region->count == region->capacity) {
        size_t capacity = region->capacity ? 2 * region->capacity : 256;
        uint32_t *units = realloc(region->units, capacity * sizeof(*units));
        uint32_t *set = calloc(2 * capacity, sizeof(*set));
        if (!units || !set) {
            if (units) region->units = units;
            free(set);
            return;
        }
        region->units = units;
        region->capacity = capacity;
        free(region->set);
        region->set = set;
        region->set_mask = 2 * capacity - 1;
        for (size_t i = 0; i < region->count; ++i) unit_set_add(region, region->units[i]);
    }
    region->units[region->count++] = offset;
    unit_set_add(region, offset);
}

static void profile_ic(WasmProcess *self, uint64_t site_pc, uint64_t target_pc, int compat) {
    AotMapping *m = mapping_at(self, site_pc, compat);
    if (!m || target_pc < m->key.start || target_pc >= m->key.end) return;
    AotProfileRegion *region = mapping_profile(m);
    if (!region) return;
    uint32_t site_off = (uint32_t)(site_pc - m->key.start);
    uint32_t target_off = (uint32_t)(target_pc - m->key.start);
    if (!target_off) return;
    uint32_t slot = (site_off >> 2) & 63u;
    if (region->ic[slot].site_off == site_off && region->ic[slot].target_off == target_off) {
        if (region->ic[slot].hits < 255) ++region->ic[slot].hits;
    } else if (region->ic[slot].site_off == site_off) {
        // Polymorphic site: clear specialization
        region->ic[slot].target_off = 0;
        region->ic[slot].hits = 0;
    } else if (region->ic[slot].hits < 4) {
        region->ic[slot].site_off = site_off;
        region->ic[slot].target_off = target_off;
        region->ic[slot].hits = 1;
    }
}

// The profile's units [from, to) of `region` into `out`: how many.
static size_t region_units(const AotProfileRegion *region, size_t from, size_t to, ShadowAotProfileUnit *out) {
    for (size_t i = from; i < to; ++i) {
        uint32_t off = region->units[i];
        uint32_t slot = (off >> 2) & 63u;
        uint64_t ic_target =
            (region->ic[slot].site_off == off && region->ic[slot].hits >= 4) ? region->ic[slot].target_off : 0;
        uint8_t native_fn = 0;
        for (uint8_t k = 0; k < region->intrinsic_count; ++k)
            if (region->intrinsics[k].off == off) {
                native_fn = region->intrinsics[k].native_fn;
                break;
            }
        out[i - from] = (ShadowAotProfileUnit){
            .key = region->key, .offset = off, .ic_target = ic_target, .native_fn = native_fn};
    }
    return to - from;
}

static int unit_order(const void *a, const void *b) {
    const ShadowAotProfileUnit *x = a, *y = b;
    int c = memcmp(&x->key, &y->key, sizeof(x->key));
    return c ? c : (x->offset > y->offset) - (x->offset < y->offset);
}

// The profile of what ran, as vmia-aot-build reads it (engine/shadow/share_aot.h): its length, and
// the text in `out` when it has room for it (`size` bytes, its NUL included).
WASM_EXPORT("vmia_aot_profile") size_t vmia_aot_profile(char *out, size_t size) {
    size_t total = 0;
    for (size_t r = 0; r < aot.region_count; ++r) total += aot.regions[r].count;
    ShadowAotProfileUnit *units = malloc((total ? total : 1) * sizeof(*units));
    if (!units) return 0;
    size_t count = 0;
    for (size_t r = 0; r < aot.region_count; ++r) count += region_units(&aot.regions[r], 0, aot.regions[r].count, units + count);
    // A region's units together, in the order of their addresses.
    if (count > 1) qsort(units, count, sizeof(*units), unit_order);
    size_t length = shadow_aot_profile_format(units, count, out, size);
    free(units);
    return length;
}

// The bytes of the `at`th region the profile names, into `out` (3 words): where they are, how many
// (zeros follow to its end), the region's size; 0s where they are not known. 0: there are no more.
WASM_EXPORT("vmia_aot_region") int vmia_aot_region(uint32_t at, uint32_t *out) {
    aot_mt_lock();
    const int there = at < aot.region_count;
    if (there) {
        const AotProfileRegion *region = &aot.regions[at];
        out[0] = (uint32_t)(uintptr_t)region->source;
        out[1] = region->source ? (uint32_t)region->source_size : 0;
        out[2] = region->source ? (uint32_t)(region->key.end - region->key.start) : 0;
    }
    aot_mt_unlock();
    return there;
}

// What the embedder has translated next (section 10): of the region with the most blocks the
// interpreter ran that were not handed over yet, if it has `at_least` of them and its bytes are
// known, into `out` (6 words): the profile of those blocks (text, malloc'ed: the embedder frees it),
// its length, where the region's bytes are and how many (zeros follow to its end), the region's
// size, and the name of the CPU baseline the instance runs (vmia_aot_build's `cpu`). They count as
// handed over. 1, or 0 when no region has that many.
WASM_EXPORT("vmia_aot_pending") int vmia_aot_pending(uint32_t *out, uint32_t at_least) {
    aot_mt_lock();
    uint32_t min_batch = at_least ? at_least : 1;
    AotProfileRegion *best = NULL;
    for (size_t r = 0; r < aot.region_count; ++r) {
        AotProfileRegion *region = &aot.regions[r];
        if (!region->source) continue;
        size_t pending = region->count - region->handed;
        if (!pending) continue;
        // Hot-first JIT: compile immediately if either batch threshold is reached OR a smaller
        // set of hot blocks (>= 16) has accumulated significant runtime heat (>= 2048 hits).
        // What is made is the whole region again (39-aot.md, 10.4), so it must have grown by a
        // quarter: all the images of a region together then cost at most five times the last. Or its
        // new blocks were run so often that making the old ones again pays.
        int grown = pending >= region->handed / 4u || region->hits >= AOT_REBUILD_HEAT * region->handed;
        int ready = grown && ((pending >= min_batch) || (pending >= 16 && region->hits >= 2048));
        if (!ready) continue;
        if (!best || region->hits > best->hits ||
            (region->hits == best->hits && pending > best->count - best->handed))
            best = region;
    }
    if (!best) {
        aot_mt_unlock();
        return 0;
    }
    size_t count = best->count - best->handed;
    ShadowAotProfileUnit *units = malloc(count * sizeof(*units));
    if (!units) {
        aot_mt_unlock();
        return 0;
    }
    region_units(best, best->handed, best->count, units);
    // Preserve temporal discovery order (best->units) so ir_wasm.c packs co-executed caller/callee
    // blocks into the same 4096-block Wasm module rather than scattering them by virtual address.
    size_t length = shadow_aot_profile_format(units, count, NULL, 0);
    char *text = malloc(length + 1);
    if (text) shadow_aot_profile_format(units, count, text, length + 1);
    free(units);
    if (!text) {
        aot_mt_unlock();
        return 0;
    }
    best->handed = best->count;
    best->hits = 0;
    aot.last_pending_owner = best->owner_serial;
    out[0] = (uint32_t)(uintptr_t)text;
    out[1] = (uint32_t)length;
    out[2] = (uint32_t)(uintptr_t)best->source;
    out[3] = (uint32_t)best->source_size;
    out[4] = (uint32_t)(best->key.end - best->key.start);
    out[5] = (uint32_t)(uintptr_t)guest_cpu_baseline_name((GuestCpuBaseline)worker.cpu.baseline);
    aot_mt_unlock();
    return 1;
}

// What vmia_aot_build made, for the embedder to copy out before vmia_aot_build_free.
typedef struct {
    uint32_t image, image_size; // the index
    uint32_t module_count, modules; // AotBuiltModule[module_count]
    uint32_t units, translated, refused;
    uint32_t why; // when nothing was made: a NUL-terminated reason
} AotBuilt;
typedef struct {
    unsigned char sha256[32];
    uint32_t bytes, size;
} AotBuiltModule;

// Translates in this module, with the translator vmia-aot-build has (x86_64_wasm_aot), the blocks
// of the profile `profile` (text, `profile_size` bytes; vmia_aot_pending's, several joined) in the
// region whose bytes are the `size` at `bytes` (as vmia_aot_pending gave them, zeros to the
// region's end included), for CPU baseline `cpu` (NUL-terminated, NULL: the default). The module
// need not run an instance: the page has another one do it. What it made, or NULL without memory;
// free it with vmia_aot_build_free.
WASM_EXPORT("vmia_aot_build") AotBuilt *vmia_aot_build(const char *profile, size_t profile_size,
                                                       const unsigned char *bytes, size_t size, const char *cpu) {
    AotBuilt *built = calloc(1, sizeof(*built));
    if (!built) return NULL;
    ShadowAotProfileUnit *units = NULL;
    size_t count = 0, line = 0;
    if (shadow_aot_profile_parse(profile, profile_size, &units, &count, &line) || !count) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"not a profile, or an empty one";
        return built;
    }
    // The region is the profile's first (vmia_aot_pending's have one): the bytes are its.
    AotRegion region = {.key = units[0].key, .bytes = bytes};
    if (size != region.key.end - region.key.start) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"the bytes are not the size of the profile's region";
        return built;
    }
    AotOptions options = {.cpu = cpu, .window = NULL};
    AotOutput made = {0};
    AotStats stats = {0};
    const char *why = NULL;
    int status = x86_64_wasm_aot.build(&options, &region, 1, units, count, &made, &stats, &why);
    free(units);
    built->units = (uint32_t)stats.units, built->translated = (uint32_t)stats.translated;
    built->refused = (uint32_t)stats.refused;
    if (status != AOT_BUILT) {
        built->why = (uint32_t)(uintptr_t)(why ? why : "the translator failed");
        return built;
    }
    AotBuiltModule *modules = calloc(made.module_count ? made.module_count : 1, sizeof(*modules));
    if (!modules) {
        aot_output_destroy(&made);
        built->why = (uint32_t)(uintptr_t)"out of memory";
        return built;
    }
    for (size_t m = 0; m < made.module_count; ++m) {
        memcpy(modules[m].sha256, made.modules[m].sha256, 32);
        modules[m].bytes = (uint32_t)(uintptr_t)made.modules[m].bytes;
        modules[m].size = (uint32_t)made.modules[m].size;
    }
    built->image = (uint32_t)(uintptr_t)made.image;
    built->image_size = (uint32_t)made.image_size;
    built->module_count = (uint32_t)made.module_count;
    built->modules = (uint32_t)(uintptr_t)modules;
    free(made.modules); // their bytes are the built's now
    return built;
}

// Builds a Multi-Region Super-Module image from `region_count` regions whose profiles are joined
// in `profile` and whose bytes are in `region_bytes[0..region_count-1]` (`region_sizes[k]` bytes
// each, matching the order of distinct regions as they first appear in `profile`).
WASM_EXPORT("vmia_aot_build_multi") AotBuilt *vmia_aot_build_multi(const char *profile, size_t profile_size,
                                                                   const uint32_t *region_bytes,
                                                                   const uint32_t *region_sizes, size_t region_count,
                                                                   const char *cpu) {
    AotBuilt *built = calloc(1, sizeof(*built));
    if (!built) return NULL;
    ShadowAotProfileUnit *units = NULL;
    size_t count = 0, line = 0;
    if (shadow_aot_profile_parse(profile, profile_size, &units, &count, &line) || !count || !region_count) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"not a profile, or an empty one";
        return built;
    }
    AotRegion *regions = calloc(region_count, sizeof(*regions));
    if (!regions) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"out of memory";
        return built;
    }
    size_t nreg = 0;
    for (size_t u = 0; u < count; ++u) {
        size_t r = 0;
        while (r < nreg && memcmp(&regions[r].key, &units[u].key, sizeof(units[u].key))) ++r;
        if (r < nreg) continue;
        if (nreg >= region_count) continue; // extra hot-seed unit for a region not in this batch
        if (region_sizes[nreg] != units[u].key.end - units[u].key.start) {
            free(regions), free(units);
            built->why = (uint32_t)(uintptr_t)"region bytes do not match the profile's regions";
            return built;
        }
        regions[nreg] = (AotRegion){.key = units[u].key, .bytes = (const unsigned char *)(uintptr_t)region_bytes[nreg]};
        ++nreg;
    }
    AotOptions options = {.cpu = cpu, .window = NULL};
    AotOutput made = {0};
    AotStats stats = {0};
    const char *why = NULL;
    int status = x86_64_wasm_aot.build(&options, regions, nreg, units, count, &made, &stats, &why);
    free(regions);
    free(units);
    built->units = (uint32_t)stats.units, built->translated = (uint32_t)stats.translated;
    built->refused = (uint32_t)stats.refused;
    if (status != AOT_BUILT) {
        built->why = (uint32_t)(uintptr_t)(why ? why : "the translator failed");
        return built;
    }
    AotBuiltModule *modules = calloc(made.module_count ? made.module_count : 1, sizeof(*modules));
    if (!modules) {
        aot_output_destroy(&made);
        built->why = (uint32_t)(uintptr_t)"out of memory";
        return built;
    }
    for (size_t m = 0; m < made.module_count; ++m) {
        memcpy(modules[m].sha256, made.modules[m].sha256, 32);
        modules[m].bytes = (uint32_t)(uintptr_t)made.modules[m].bytes;
        modules[m].size = (uint32_t)made.modules[m].size;
    }
    built->image = (uint32_t)(uintptr_t)made.image;
    built->image_size = (uint32_t)made.image_size;
    built->module_count = (uint32_t)made.module_count;
    built->modules = (uint32_t)(uintptr_t)modules;
    free(made.modules);
    return built;
}

// Exports immutable read-only data regions (.rodata / RELRO .got / PE .rdata) adjacent to
// executable AOT mappings of the active process so Tier-2 Super-Module builds can fold GOT/IAT
// pointers and constant pools directly into IR_CONST.
typedef struct {
    ShadowShareRegionKey key;
    uint32_t bytes;
    uint32_t size;
} AotRoItem;

typedef struct {
    uint32_t count;
    uint32_t item_size;
    uint32_t key_size;
    uint32_t items;
} AotRoList;

WASM_EXPORT("vmia_aot_ro_regions") AotRoList *vmia_aot_ro_regions(void) {
    WasmProcess *self = aot.last_process;
    if (!self || !self->aot_map_count) return NULL;
    enum { MAX_RO = 32, MAX_RO_ONE = 4u << 20, MAX_RO_TOTAL = 16u << 20 };
    AotRoList *list = calloc(1, sizeof(*list));
    AotRoItem *items = calloc(MAX_RO, sizeof(*items));
    if (!list || !items) {
        free(list), free(items);
        return NULL;
    }
    size_t n = 0, total = 0;
    const GuestMemory *mm = &self->space.memory;
    void *held = wasm_memory_hold(&self->process);
    for (size_t i = 0; i < mm->region_count && n < MAX_RO; ++i) {
        const GuestRegion *r = guest_region_at(mm, i);
        if ((r->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC | GUEST_SHARED)) != GUEST_READ) continue;
        uint64_t rstart = r->start.value, len = r->size, rend = rstart + len;
        if (!len || len > MAX_RO_ONE || total + len > MAX_RO_TOTAL) continue;
        int near_compat = -1;
        for (size_t k = 0; k < self->aot_map_count; ++k) {
            const ShadowShareRegionKey *mk = &self->aot_maps[k].key;
            uint64_t dist = rstart >= mk->end ? rstart - mk->end : mk->start >= rend ? mk->start - rend : 0;
            if (dist <= (UINT64_C(32) << 20)) {
                near_compat = mk->identity[5] ? 1 : 0;
                break;
            }
        }
        if (near_compat < 0) continue;
        unsigned char *buf = malloc((size_t)len);
        if (!buf) break;
        if (guest_copy_in(mm, rstart, buf, (size_t)len)) {
            free(buf);
            continue;
        }
        ShadowContentIdentity id = {.size = len};
        sha256(buf, (size_t)len, id.sha256);
        ShadowShareRegionKey key = shadow_share_content_key(&id, rstart, len, 0);
        key.identity[5] = near_compat ? 1 : 0;
        items[n++] = (AotRoItem){.key = key, .bytes = (uint32_t)(uintptr_t)buf, .size = (uint32_t)len};
        total += (size_t)len;
    }
    wasm_memory_release(held);
    list->count = (uint32_t)n;
    list->item_size = (uint32_t)sizeof(AotRoItem);
    list->key_size = (uint32_t)sizeof(ShadowShareRegionKey);
    list->items = (uint32_t)(uintptr_t)items;
    return list;
}

WASM_EXPORT("vmia_aot_ro_regions_free") void vmia_aot_ro_regions_free(AotRoList *list) {
    if (!list) return;
    AotRoItem *items = (AotRoItem *)(uintptr_t)list->items;
    for (uint32_t i = 0; items && i < list->count; ++i) free((void *)(uintptr_t)items[i].bytes);
    free(items);
    free(list);
}

// Builds a Multi-Region Super-Module image from `region_count` code regions plus `ro_count`
// read-only data regions (.rodata / RELRO .got / PE .rdata) for cross-segment constant folding.
WASM_EXPORT("vmia_aot_build_super") AotBuilt *vmia_aot_build_super(
    const char *profile, size_t profile_size, const uint32_t *region_bytes, const uint32_t *region_sizes,
    size_t region_count, const ShadowShareRegionKey *ro_keys, const uint32_t *ro_bytes, size_t ro_count,
    const char *cpu) {
    AotBuilt *built = calloc(1, sizeof(*built));
    if (!built) return NULL;
    ShadowAotProfileUnit *units = NULL;
    size_t count = 0, line = 0;
    if (shadow_aot_profile_parse(profile, profile_size, &units, &count, &line) || !count || !region_count) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"not a profile, or an empty one";
        return built;
    }
    AotRegion *regions = calloc(region_count + ro_count, sizeof(*regions));
    if (!regions) {
        free(units);
        built->why = (uint32_t)(uintptr_t)"out of memory";
        return built;
    }
    size_t nreg = 0;
    for (size_t u = 0; u < count; ++u) {
        size_t r = 0;
        while (r < nreg && memcmp(&regions[r].key, &units[u].key, sizeof(units[u].key))) ++r;
        if (r < nreg) continue;
        if (nreg >= region_count) continue; // extra hot-seed unit for a region not in this batch
        if (region_sizes[nreg] != units[u].key.end - units[u].key.start) {
            free(regions), free(units);
            built->why = (uint32_t)(uintptr_t)"region bytes do not match the profile's regions";
            return built;
        }
        regions[nreg] = (AotRegion){.key = units[u].key, .bytes = (const unsigned char *)(uintptr_t)region_bytes[nreg]};
        ++nreg;
    }
    for (size_t k = 0; k < ro_count; ++k)
        regions[nreg++] = (AotRegion){
            .key = ro_keys[k], .bytes = (const unsigned char *)(uintptr_t)ro_bytes[k], .read_only = 1};
    AotOptions options = {.cpu = cpu, .window = NULL};
    AotOutput made = {0};
    AotStats stats = {0};
    const char *why = NULL;
    int status = x86_64_wasm_aot.build(&options, regions, nreg, units, count, &made, &stats, &why);
    free(regions);
    free(units);
    built->units = (uint32_t)stats.units, built->translated = (uint32_t)stats.translated;
    built->refused = (uint32_t)stats.refused;
    if (status != AOT_BUILT) {
        built->why = (uint32_t)(uintptr_t)(why ? why : "the translator failed");
        return built;
    }
    AotBuiltModule *modules = calloc(made.module_count ? made.module_count : 1, sizeof(*modules));
    if (!modules) {
        aot_output_destroy(&made);
        built->why = (uint32_t)(uintptr_t)"out of memory";
        return built;
    }
    for (size_t m = 0; m < made.module_count; ++m) {
        memcpy(modules[m].sha256, made.modules[m].sha256, 32);
        modules[m].bytes = (uint32_t)(uintptr_t)made.modules[m].bytes;
        modules[m].size = (uint32_t)made.modules[m].size;
    }
    built->image = (uint32_t)(uintptr_t)made.image;
    built->image_size = (uint32_t)made.image_size;
    built->module_count = (uint32_t)made.module_count;
    built->modules = (uint32_t)(uintptr_t)modules;
    free(made.modules);
    return built;
}

WASM_EXPORT("vmia_aot_build_free") void vmia_aot_build_free(AotBuilt *built) {
    if (!built) return;
    AotBuiltModule *modules = (AotBuiltModule *)(uintptr_t)built->modules;
    for (uint32_t m = 0; modules && m < built->module_count; ++m) free((void *)(uintptr_t)modules[m].bytes);
    free(modules);
    free((void *)(uintptr_t)built->image);
    free(built);
}

// Verifies that every code region referenced by a Multi-Region Super-Module and every 0-entry
// read-only data dependency (.rodata / RELRO .got / PE .rdata) is currently mapped & unmodified.
static int module_regions_mapped(const WasmProcess *self, AotImage *im, uint32_t module) {
    if (module >= im->module_count) return 0;
    if (im->has_ro_deps && im->ro_region_flags) {
        uint64_t gen = self->ro_gen;
        size_t cs = (size_t)(self->serial & 15u);
        if (im->ro_cache[cs].serial == self->serial && im->ro_cache[cs].gen == gen) {
            if (!im->ro_cache[cs].ok) return 0;
        } else {
            const GuestMemory *mm = &self->space.memory;
            int all_ok = 1;
            for (uint32_t r = 0; r < im->image.header->region_count; ++r) {
                if (!im->ro_region_flags[r]) continue;
                const ShadowShareRegionKey *rk = &im->image.regions[r];
                size_t idx = 0;
                if (!mm_find_region(mm, rk->start, &idx)) {
                    all_ok = 0;
                    break;
                }
                const GuestRegion *mr = guest_region_at(mm, idx);
                if (mr->start.value > rk->start || mr->start.value + mr->size < rk->end ||
                    (mr->permissions & (GUEST_READ | GUEST_WRITE | GUEST_SHARED)) != GUEST_READ) {
                    all_ok = 0;
                    break;
                }
                size_t len = (size_t)(rk->end - rk->start);
                unsigned char *buf = malloc(len);
                if (!buf) {
                    all_ok = 0;
                    break;
                }
                int bad = guest_copy_in(mm, rk->start, buf, len) != 0;
                if (!bad) {
                    ShadowContentIdentity id = {.size = len};
                    sha256(buf, len, id.sha256);
                    ShadowShareRegionKey cur = shadow_share_content_key(&id, rk->start, len, 0);
                    cur.identity[5] = rk->identity[5];
                    bad = memcmp(cur.identity, rk->identity, sizeof(cur.identity)) != 0;
                }
                free(buf);
                if (bad) {
                    all_ok = 0;
                    break;
                }
            }
            im->ro_cache[cs].serial = self->serial;
            im->ro_cache[cs].gen = gen;
            im->ro_cache[cs].ok = (uint8_t)all_ok;
            if (!all_ok) return 0;
        }
    }
    if (!im->modules[module].multi_region) return 1;
    if (!im->modules[module].region_overflow) {
        uint8_t rc = im->modules[module].region_count;
        for (uint8_t c = 0; c < rc; ++c) {
            uint32_t r = im->modules[module].regions[c];
            if (!r || r > im->image.header->region_count) return 0;
            const ShadowShareRegionKey *rk = &im->image.regions[r - 1];
            int mapped = 0;
            for (size_t m = 0; m < self->aot_map_count; ++m) {
                const ShadowShareRegionKey *mk = &self->aot_maps[m].key;
                if (mk->kind == rk->kind && mk->start == rk->start && mk->end == rk->end && mk->origin == rk->origin &&
                    !memcmp(mk->identity, rk->identity, sizeof(mk->identity))) {
                    mapped = 1;
                    break;
                }
            }
            if (!mapped) return 0;
        }
        return 1;
    }
    uint32_t checked[32];
    size_t nchecked = 0;
    size_t n = im->image.header->entry_count;
    for (size_t i = 0; i < n; ++i) {
        const ShadowShareEntry *e = &im->image.entries[i];
        if (e->code != module) continue;
        uint32_t r = e->region;
        int seen = 0;
        for (size_t c = 0; c < nchecked; ++c)
            if (checked[c] == r) {
                seen = 1;
                break;
            }
        if (seen) continue;
        if (!r || r > im->image.header->region_count) return 0;
        const ShadowShareRegionKey *rk = &im->image.regions[r - 1];
        int mapped = 0;
        for (size_t m = 0; m < self->aot_map_count; ++m) {
            const ShadowShareRegionKey *mk = &self->aot_maps[m].key;
            if (mk->kind == rk->kind && mk->start == rk->start && mk->end == rk->end && mk->origin == rk->origin &&
                !memcmp(mk->identity, rk->identity, sizeof(mk->identity))) {
                mapped = 1;
                break;
            }
        }
        if (!mapped) return 0;
        if (nchecked < 32) checked[nchecked++] = r;
    }
    return 1;
}

// Returns 1 if every 64 KiB chunk touched by `module` in `region` is already verified in `m`
// (O(1), zero faulting, safe during bulk jump-cache prefill).
static int aot_module_chunks_ready(const AotMapping *m, const AotImage *im, uint32_t region, uint32_t module) {
    (void)im, (void)region;
    if (!m->lazy_chunks) return 1;
    return m->mod_verified && module < m->mod_verified_cap && m->mod_verified[module] == 1;
}

static void aot_mapping_set_mod_verified(AotMapping *m, uint32_t module, uint8_t state) {
    if (module >= m->mod_verified_cap) {
        uint32_t cap = m->mod_verified_cap ? m->mod_verified_cap : 64u;
        while (cap <= module) cap *= 2u;
        uint8_t *grown = realloc(m->mod_verified, cap);
        if (!grown) return;
        memset(grown + m->mod_verified_cap, 0, cap - m->mod_verified_cap);
        m->mod_verified = grown;
        m->mod_verified_cap = cap;
    }
    m->mod_verified[module] = state;
}

// Verifies every 64 KiB chunk touched by `module` in `region` of `im` against the trusted AOT
// chunk SHA-256 digests, faulting & hashing only unverified chunks touched by `module`.
// Caller holds aot_mt_lock(); may release and re-acquire it and re-lookup `*mp`.
static int aot_verify_module_chunks(WasmProcess *self, AotMapping **mp, uint64_t pc, int compat,
                                    const AotImage *im, uint32_t region, uint32_t module) {
    AotMapping *m = *mp;
    if (!m->lazy_chunks) return 1;
    if (m->mod_verified && module < m->mod_verified_cap && m->mod_verified[module])
        return m->mod_verified[module] == 1;
    if (!m->chunk_state || !im->image.chunk_digests) return 0;
    const ShadowShareEntry *entries = im->image.entries;
    size_t n = im->image.header->entry_count;
    size_t low = 0, high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const ShadowShareEntry *e = &entries[mid];
        if (e->fingerprint < im->fingerprint || (e->fingerprint == im->fingerprint && e->region < region))
            low = mid + 1;
        else
            high = mid;
    }
    uint64_t m_start = m->key.start;
    uint64_t m_end = m->key.end;
    const GuestMemory *memory = &self->space.memory;
    for (size_t i = low; i < n; ++i) {
        const ShadowShareEntry *e = &entries[i];
        if (e->fingerprint != im->fingerprint || e->region != region) break;
        if (e->code != module) continue;
        uint32_t c0 = e->offset / SHADOW_AOT_CHUNK_BYTES;
        uint32_t c1 = (e->offset + e->guest_bytes - 1u) / SHADOW_AOT_CHUNK_BYTES;
        for (uint32_t c = c0; c <= c1; ++c) {
            if (c >= m->chunk_count) return 0;
            if (m->chunk_state[c] == 1) continue;
            if (m->chunk_state[c] == 2) return 0;
            if (tls_worker_id != 0) return 0; // only Worker 0 faults lazy chunks
            const unsigned char *want = shadow_aot_chunk_digest(&im->image, region, c);
            if (!want) return 0;
            uint64_t cstart = m_start + (uint64_t)c * SHADOW_AOT_CHUNK_BYTES;
            size_t clen = (size_t)(m_end - cstart);
            if (clen > SHADOW_AOT_CHUNK_BYTES) clen = SHADOW_AOT_CHUNK_BYTES;
            aot_mt_unlock();
            if (guest_memory_ready(memory, cstart, clen) || tls_lazy_pending) {
                aot_mt_lock();
                *mp = mapping_at(self, pc, compat);
                return 0;
            }
            unsigned char *buf = malloc(clen);
            if (!buf) {
                aot_mt_lock();
                *mp = mapping_at(self, pc, compat);
                return 0;
            }
            guest_memory_read(memory, cstart, buf, clen);
            unsigned char got[32];
            sha256(buf, clen, got);
            free(buf);
            int match = !memcmp(got, want, 32);
            aot_mt_lock();
            m = mapping_at(self, pc, compat);
            *mp = m;
            if (!m || !m->chunk_state || c >= m->chunk_count) return 0;
            m->chunk_state[c] = match ? 1 : 2;
            if (!match) {
                aot_mapping_set_mod_verified(m, module, 2);
                return 0;
            }
        }
    }
    aot_mapping_set_mod_verified(m, module, 1);
    return 1;
}

// Bulk-populates empty jump-cache slots for ready modules in `region` of `im` (refactor/30 / 6e6a94af).
static void aot_prefill_region(WasmProcess *self, WasmCode *code, const AotMapping *m, AotImage *im, uint32_t region, uint64_t actual_start) {
    if (!region || region > im->image.header->region_count) return;
    const ShadowShareRegionKey *key = &im->image.regions[region - 1];
    const ShadowShareEntry *entries = im->image.entries;
    size_t n = im->image.header->entry_count;
    size_t low = 0, high = n;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        const ShadowShareEntry *e = &entries[mid];
        if (e->fingerprint < im->fingerprint || (e->fingerprint == im->fingerprint && e->region < region))
            low = mid + 1;
        else
            high = mid;
    }
    int8_t mod_ok[64];
    memset(mod_ok, -1, sizeof(mod_ok));
    for (size_t i = low; i < n; ++i) {
        const ShadowShareEntry *e = &entries[i];
        if (e->fingerprint != im->fingerprint || e->region != region) break;
        if (e->code >= im->module_count || im->modules[e->code].state != MODULE_READY) continue;
        int ok;
        if (e->code < 64) {
            if (mod_ok[e->code] < 0)
                mod_ok[e->code] = (int8_t)(module_regions_mapped(self, im, (uint32_t)e->code) &&
                                           aot_module_chunks_ready(m, im, region, (uint32_t)e->code));
            ok = mod_ok[e->code];
        } else {
            ok = module_regions_mapped(self, im, (uint32_t)e->code) &&
                 aot_module_chunks_ready(m, im, region, (uint32_t)e->code);
        }
        if (!ok) continue;
        uint64_t epc = actual_start + e->offset;
        AotTable *table = atomic_load_explicit(&code->table, memory_order_relaxed);
        if (table && ir_wasm_jump_find(table->cells, table->mask, epc)) continue; // another image's, before
        aot_table_put(code, (IrWasmJump){.pc = epc, .function = im->modules[e->code].base + e->code_bytes,
                                         .pc_delta = actual_start - key->start});
    }
}

static int new_images_touch_process(const WasmProcess *self, uint32_t since) {
    for (size_t i = since; i < aot.image_count; ++i) {
        const AotImage *im = &aot.images[i];
        if (im->retired || !im->fingerprint) continue;
        for (size_t m = 0; m < self->aot_map_count; ++m)
            if (shadow_aot_region_content(&im->image, &self->aot_maps[m].key)) return 1;
    }
    return 0;
}

// Changes with everything that may give an address an image's block that had none: an image or a
// module that comes, a mapping of the process that does or changes. Not 0 once there is an image.
static uint64_t aot_as_of(const WasmProcess *self) {
    return (uint64_t)(atomic_load_explicit(&aot.generation, memory_order_acquire) +
                      atomic_load_explicit(&aot.changes, memory_order_acquire)) << 32 |
           atomic_load_explicit(&self->aot_changes, memory_order_acquire);
}

#ifdef __wasm_atomics__
// Worker 0 alone makes code and binds images: another asks it to look at the block at `pc`, and to
// make what waits for company as well (`flush`). 0: the queue is full, nothing was asked.
static int ask_home_for_code(const WasmProcess *self, uint64_t pc, int compat, int flush) {
    uint32_t tail = atomic_load_explicit(&worker.mt_jit_req.tail, memory_order_relaxed);
    do {
        if (tail - atomic_load_explicit(&worker.mt_jit_req.head, memory_order_acquire) >= 64u) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&worker.mt_jit_req.tail, &tail, tail + 1u, memory_order_acq_rel,
                                                    memory_order_relaxed));
    uint32_t slot = tail & 63u;
    worker.mt_jit_req.serial[slot] = self->serial;
    worker.mt_jit_req.pc[slot] = pc;
    worker.mt_jit_req.compat[slot] = (uint8_t)compat;
    worker.mt_jit_req.flush[slot] = (uint8_t)flush;
    atomic_store_explicit(&worker.mt_jit_req.ready[slot], 1u, memory_order_release);
    // The first of what waits brings it from what it does; the others are taken with that one.
    if (tail == atomic_load_explicit(&worker.mt_jit_req.head, memory_order_acquire)) wasm_home_wanted();
    return 1;
}
#endif

// The table's function of an image's block at `pc`, or 0: none, or not loaded yet (*awaited_out: its
// module is on its way).
static uint32_t aot_function(WasmProcess *self, uint64_t pc, int compat, uint64_t *delta_out, int *awaited_out) {
    WasmCode *code = &self->code[compat];
    // Without the lock, as most are found: the table is of this generation, or newer.
    if (atomic_load_explicit(&code->table_gen, memory_order_acquire) ==
        atomic_load_explicit(&aot.generation, memory_order_relaxed)) {
        AotTable *table = atomic_load_explicit(&code->table, memory_order_acquire);
        const IrWasmJump *known = table ? ir_wasm_jump_find(table->cells, table->mask, pc) : NULL;
        if (known) {
            if (delta_out) *delta_out = known->pc_delta;
            return known->function;
        }
    }
    aot_mt_lock();
    uint32_t cur_gen = atomic_load_explicit(&aot.generation, memory_order_relaxed);
    if (atomic_load_explicit(&code->table_gen, memory_order_relaxed) != cur_gen) {
        if (code->table_retire_gen != aot.retire_gen || new_images_touch_process(self, code->table_images))
            code_forget_jumps(code);
        code->table_retire_gen = aot.retire_gen;
        code->table_images = (uint32_t)aot.image_count;
        atomic_store_explicit(&code->table_gen, cur_gen, memory_order_release);
    }
    AotTable *table = atomic_load_explicit(&code->table, memory_order_relaxed);
    const IrWasmJump *known = table ? ir_wasm_jump_find(table->cells, table->mask, pc) : NULL;
    if (known) {
        uint32_t fn = known->function;
        if (delta_out) *delta_out = known->pc_delta;
        aot_mt_unlock();
        return fn;
    }
    AotMapping *m = mapping_at(self, pc, compat);
    if (!m && tls_worker_id == 0 && self->space.memory.lazy && aot.image_count &&
        !aot_has_chunk_digests() && aot_images_cover_window(pc, compat)) {
        m = jit_register_region(self, pc, compat);
    }
    if (!m) m = aot_register_anon_region(self, pc, compat);
    if (!m) {
#ifdef __wasm_atomics__
        // Helper workers cannot fault/hash lazy anonymous regions directly; enqueue (serial, pc)
        // for Worker 0 to register the process's static AOT mapping via mt_jit_drain_requests().
        if (tls_worker_id != 0 && self->space.memory.lazy && aot.image_count) {
            static _Thread_local uint64_t last_aot_req_key;
            uint64_t req_key = (self->serial << 40) ^ (pc >> 16) ^ ((uint64_t)compat << 63);
            if (req_key != last_aot_req_key) {
                last_aot_req_key = req_key;
                (void)ask_home_for_code(self, pc, compat, 0);
            }
        }
#endif
        aot_mt_unlock();
        return 0;
    }
    // m->found[] is ordered newest-first so consolidated Tier-2 modules supersede older fragments.
    for (size_t k = 0; k < m->found_count; ++k) {
        AotImage *im;
        const ShadowShareEntry *entry = image_entry(m, pc, k, &im);
        if (!entry) continue;
        uint32_t module = entry->code;
        if (!module_regions_mapped(self, im, module)) continue;
        if (m->lazy_chunks) {
            uint32_t found_reg = m->found[k].region;
            if (!aot_verify_module_chunks(self, &m, pc, compat, im, found_reg, module)) {
                if (!m) break;
                continue;
            }
        }
        if (im->modules[module].state == MODULE_NONE || im->modules[module].state == MODULE_WANT) {
            // Only Worker 0 compiles & broadcasts AOT modules to helper workers.
            if (tls_worker_id != 0) {
                if (im->modules[module].state == MODULE_NONE) {
                    im->modules[module].state = MODULE_WANT;
                    atomic_fetch_add_explicit(&aot.mt_want_loads, 1, memory_order_release);
                }
                if (awaited_out) *awaited_out = 1;
                continue;
            }
            im->modules[module].state = MODULE_LOADING;
            uint32_t mod_id = im->first_module + module;
            unsigned char sha[32];
            memcpy(sha, im->image.modules[module].sha256, 32);
            uint32_t entry_count = im->image.modules[module].entry_count;
            int found_img = m->found[k].image;
            // Release aot_mt_lock before calling into JS (which may wait for helper workers
            // to yield and acknowledge the broadcasted WebAssembly.Module).
            aot_mt_unlock();
            int32_t base = aot_load_import(mod_id, sha, entry_count, found_img);
            aot_mt_lock();
            if (base) aot_module_set_ready(im, module, base > 0 ? (uint32_t)base : 0, 0);
        }
        if (im->modules[module].state != MODULE_READY) { // another image may have it now
            if (awaited_out && im->modules[module].state == MODULE_LOADING) *awaited_out = 1;
            continue;
        }
        uint64_t delta = m->key.start - im->image.regions[m->found[k].region - 1].start;
        uint32_t fn = im->modules[module].base + entry->code_bytes;
        aot_table_put(code, (IrWasmJump){.pc = pc, .function = fn, .pc_delta = delta});
        aot_prefill_region(self, code, m, im, m->found[k].region, m->key.start);
        if (delta_out) *delta_out = delta;
        aot_mt_unlock();
        return fn;
    }
    aot_mt_unlock();
    return 0;
}

// The live JIT let go of a module's slots: the embedder's table holds another's there next.
static void jit_released(uint32_t base, uint32_t functions) {
    for (uint32_t i = base; i < worker.jit_slots && i - base < functions; ++i)
        worker.jit_dispatch[i] = 0; // a count that stopped at UINT32_MAX too: the slot holds another module next
}

#ifdef __wasm_atomics__
static void mt_jit_quiesce_begin(void) {
    atomic_store_explicit(&worker.mt_jit_mutating, 1, memory_order_seq_cst);
    while (atomic_load_explicit(&worker.mt_live_active, memory_order_seq_cst) > 0) {}
}
static void mt_jit_quiesce_end(void) {
    atomic_store_explicit(&worker.mt_jit_mutating, 0, memory_order_release);
}
#endif

// What the instance is started with: --debug aot=off, --debug aot-profile, --debug jit-budget. 0, or
// -1 for a value not understood (said on stderr).
static int aot_start(void) {
    if (wasm_aot_live_start(&worker.live_gcache, jit_released, "vmia")) return -1;
#ifdef __wasm_atomics__
    worker.live_gcache.live.mt_quiesce_begin = mt_jit_quiesce_begin;
    worker.live_gcache.live.mt_quiesce_end = mt_jit_quiesce_end;
#endif
    worker.live_gcache.wasm_flags |= IR_WASM_F_DETACHED;
    const char *setting = debug_option("aot");
    aot.off = setting && !strcmp(setting, "off");
    aot.stats = setting && !strcmp(setting, "stats");
    if (setting && !strcmp(setting, "check-loops")) worker.live_gcache.wasm_flags |= IR_WASM_F_LOOP_CHECK;
    if (debug_option("aot-profile")) aot.record = AOT_RECORD_RUN;
    if (debug_option("aot-profile-hot")) aot.record = AOT_RECORD_HOT;
    const char *jit = debug_option("jit");
    aot.jit_off = jit && !strcmp(jit, "off");
    aot.started = 1;
    for (size_t i = 0; i < aot.image_count; ++i) aot_image_fingerprint(&aot.images[i]);
    ++aot.generation;
    return 0;
}

static int aot_process_init(WasmProcess *self) {
    for (int mode = 0; mode < CODE_MODES; ++mode) {
        // Its tables come with their first entries: a child that forks and exits pays nothing for them.
        self->code[mode] = (WasmCode){0};
        wasm_aot_jumps_attach(&self->code[mode].live_jumps, &worker.live_gcache);
    }
    self->space.watch = &code_watch;
    self->space.watch_context = self;
    return 0;
}

static void aot_process_destroy(WasmProcess *self) {
    if (aot.last_process == self) aot.last_process = NULL;
    self->space.watch = NULL;
    for (size_t i = 0; i < self->aot_map_count; ++i) {
        free(self->aot_maps[i].chunk_state);
        free(self->aot_maps[i].mod_verified);
    }
    free(self->aot_maps);
    for (int mode = 0; mode < CODE_MODES; ++mode) {
        WasmCode *code = &self->code[mode];
        free(atomic_load_explicit(&code->table, memory_order_relaxed)); // no thread of it is in a slice
        wasm_aot_jumps_destroy(&code->live_jumps);
        *code = (WasmCode){0};
    }
    self->aot_maps = NULL;
    self->aot_map_count = self->aot_map_capacity = 0;
}

// A fork's child has its parent's mappings.
static int aot_process_forked(WasmProcess *self, const WasmProcess *from) {
    if (!from->aot_map_count) return 0;
    AotMapping *maps = malloc(from->aot_map_count * sizeof(*maps));
    if (!maps) return -1;
    memcpy(maps, from->aot_maps, from->aot_map_count * sizeof(*maps));
    for (size_t i = 0; i < from->aot_map_count; ++i) {
        if (maps[i].chunk_state && maps[i].chunk_count) {
            uint8_t *dup = malloc(maps[i].chunk_count);
            if (dup) memcpy(dup, maps[i].chunk_state, maps[i].chunk_count);
            else maps[i].lazy_chunks = 0;
            maps[i].chunk_state = dup;
        }
        maps[i].mod_verified = NULL;
        maps[i].mod_verified_cap = 0;
    }
    for (size_t i = 0; i < self->aot_map_count; ++i) {
        free(self->aot_maps[i].chunk_state);
        free(self->aot_maps[i].mod_verified);
    }
    free(self->aot_maps);
    self->aot_maps = maps;
    self->aot_map_count = self->aot_map_capacity = from->aot_map_count;
    self->main_thread.aot_ctx_valid = 0;
    return 0;
}

// aot_run's: the code made ahead of time stopped at an access its window's tables and pages did not
// allow (arch/ir/wasm.h, "Memory"), with the state precise there: the interpreter runs from there,
// and says which fault it is, if any.
enum { AOT_INTERPRET = -2 };

// Whether the instruction where compiled code left is for the interpreter: it faulted there (which
// the interpreter finds out for itself), the code does not do what it needs (IR_TRAP_RETRY), or the
// guest has written it since (IR_TRAP_CHANGED).
static int aot_leaves_to_interpreter(WasmThread *t, const IrExit *exit) {
    if (exit->kind == IR_EXIT_FAULT) t->aot_ctx_valid = 0;
    if (exit->kind == IR_EXIT_FAULT) return 1;
    if (exit->kind == IR_EXIT_TRAP && exit->trap == IR_TRAP_CHANGED) {
        wasm_aot_code_changed(&t->process->code[thread_mode(t)].live_jumps, exit->pc, exit->info);
        return 1;
    }
    if (exit->kind != IR_EXIT_TRAP || exit->trap != IR_TRAP_RETRY) return 0;
    if (!is_cross(t->process)) x86_cpu_misfit(&t->s, &t->misfits, t->compiled_blocks);
    return 1;
}

// Both dispatch paths use the same guest thread and mappings. Keep their translation
// state across a change of code source, but never across a mapping change or fault.
static void prepare_context(WasmThread *t, void *state) {
    WasmProcess *self = t->process;
    uint64_t gen = proc_ctx_gen(self);
    if (!t->aot_ctx_valid || t->aot_ctx_gen != gen) {
        uint64_t saved_pc_delta = t->aot_ctx.pc_delta;
        SpaceMmGuard lk = space_mm_lock(&t->task, KSYS_LOCK_MM_READ);
        gen = proc_ctx_gen(self);
        uint32_t pg = atomic_fetch_add_explicit(&aot.page_gen_seq, 1, memory_order_relaxed) + 1;
        if (!pg) pg = atomic_fetch_add_explicit(&aot.page_gen_seq, 1, memory_order_relaxed) + 1;
        wasm_aot_ctx_prepare(&t->aot_ctx, &self->space, pg);
        space_mm_unlock(&t->task, lk);
        t->aot_ctx.pc_delta = saved_pc_delta;
        t->aot_ctx_gen = gen;
        t->aot_ctx_valid = 1;
    }
    t->aot_ctx.state = (uint32_t)(uintptr_t)state;
    t->aot_ctx.cross_depth = worker.live_gcache.wasm_flags & IR_WASM_F_CROSS_TAIL ? (uint32_t)IR_WASM_CROSS_TAILS : 0;
    wasm_aot_ctx_enter(&t->aot_ctx);
}

// Where compiled code of one mode looks up its jumps (IrWasmContext.jumps): on worker 0 the process's
// one table of the mode, so that the live JIT's code goes on in the images' and the images' in the live
// JIT's. A helper worker's (`live`: it is in live_enter) has of it what every worker's table has; or,
// while worker 0 changes that, the images' alone.
static const IrWasmJump *code_table(const WasmCode *code, int live, uint32_t *mask) {
#ifdef __wasm_atomics__
    if (tls_worker_id != 0 && live) {
        const IrWasmJump *entries = atomic_load_explicit(&code->live_jumps.mt_entries, memory_order_acquire);
        if (entries) return *mask = code->live_jumps.mt_mask, entries;
    }
#else
    (void)live;
#endif
    if (tls_worker_id == 0 && code->live_jumps.entries) return *mask = code->live_jumps.mask, code->live_jumps.entries;
    static const IrWasmJump none[2 + IR_WASM_JUMP_REACH - 1] = {{.pc = 1}}; // ir_wasm_jump_empty, of mask 1
    const AotTable *table = atomic_load_explicit(&code->table, memory_order_acquire);
    return *mask = table ? table->mask : 1, table ? table->cells : none;
}

// The tables the thread's compiled code begins with: its mode's, and the other's for a jump into it,
// unless that one still names images of before (aot_function looks it over when it is asked next).
static void give_tables(WasmThread *t, int live) {
    WasmProcess *self = t->process;
    int mode = thread_mode(t);
    const WasmCode *other = &self->code[!mode];
    uint32_t mask = 0;
    t->aot_ctx.jumps = (uint32_t)(uintptr_t)code_table(&self->code[mode], live, &mask);
    t->aot_ctx.jump_mask = mask;
    int current = atomic_load_explicit(&other->table_gen, memory_order_acquire) == atomic_load_explicit(&aot.generation, memory_order_acquire);
    const IrWasmJump *entries = current ? code_table(other, live, &mask) : NULL;
    t->aot_ctx.other_jumps = (uint32_t)(uintptr_t)entries;
    t->aot_ctx.other_mask = mask;
}

// The process's one table of the mode has the image's block at `pc` from now on; `as_of` is
// aot.generation as it was before the block was looked up.
static void name_ahead(WasmCode *code, uint64_t pc, uint32_t function, uint64_t delta, uint32_t as_of) {
#ifdef __wasm_atomics__
    if (tls_worker_id != 0) {
        wasm_aot_jumps_name_ahead_mt(&code->live_jumps, pc, function, delta, &aot.generation, as_of);
        return;
    }
#endif
    (void)as_of; // worker 0 alone retires images
    wasm_aot_jumps_name_ahead(&code->live_jumps, pc, function, delta);
}

// Whether this worker may look into the process's jump tables with the live JIT's blocks, and run
// them, until live_leave: worker 0, which alone changes them, always; a helper worker unless worker 0
// is about to (mt_jit_quiesce_begin, which waits for those that are in).
static int live_enter(void) {
    if (!live_jit()) return 0;
#ifdef __wasm_atomics__
    if (tls_worker_id != 0) {
        if (atomic_load_explicit(&worker.mt_jit_mutating, memory_order_relaxed)) return 0;
        atomic_fetch_add_explicit(&worker.mt_live_active, 1, memory_order_seq_cst);
        if (!atomic_load_explicit(&worker.mt_jit_mutating, memory_order_seq_cst)) return 1;
        atomic_fetch_sub_explicit(&worker.mt_live_active, 1, memory_order_release);
        return 0;
    }
#endif
    return 1;
}

static void live_leave(int entered) {
#ifdef __wasm_atomics__
    if (entered && tls_worker_id != 0) atomic_fetch_sub_explicit(&worker.mt_live_active, 1, memory_order_release);
#else
    (void)entered;
#endif
}

// The jump cache has the block that the code which ran had to search for (IrWasmContext.unnamed).
static void aot_name_jump(WasmThread *t) {
    WasmProcess *self = t->process;
    uint64_t pc = t->aot_ctx.unnamed, delta = 0;
    if (!pc) return;
    t->aot_ctx.unnamed = 0;
    int mode = is_cross(self) ? 0 : (int)t->aot_ctx.unnamed_compat;
    WasmCode *code = &self->code[mode];
    if (is_cross(self) || (tls_worker_id == 0 && wasm_aot_jumps_lookup(&code->live_jumps, pc))) return;
    const uint32_t as_of = atomic_load(&aot.generation);
    uint32_t function = aot_function(self, pc, mode, &delta, NULL); // the images' own table has it by this
    if (function) name_ahead(code, pc, function, delta, as_of);
}

// Runs the image's block at t->s.rip (`function`), and what it goes on in, for at most `fuel` blocks
// (*ran: how many); `live`: it is in live_enter. The X86ExitKind, or AOT_INTERPRET.
static int aot_run(WasmThread *t, uint32_t function, uint64_t pc_delta, int live, int fuel, int *ran) {
    WasmProcess *self = t->process;
    int mode = thread_mode(t);
    uint64_t entry_pc = t->s.rip;
    if (live || tls_worker_id == 0) name_ahead(&self->code[mode], entry_pc, function, pc_delta, t->looked_up_as_of);
    prepare_context(t, &t->s);
    give_tables(t, live);
    t->aot_ctx.pc_delta = pc_delta;
    aot_running = self;
    aot_running_thread = t;
    if (tls_worker_id == 0) aot.last_process = self;
    if (aot.stats && tls_worker_id == 0) ++aot.calls;
    t->aot_ctx.fuel = 0;
#ifdef __wasm_atomics__
    // Hold shared KSYS_LOCK_MM_READ across each bounded AOT burst so concurrent munmap/mprotect
    // (KSYS_LOCK_MM_WRITE) on sibling workers cannot free guest chunks while AOT reads them.
    // Multiple workers still execute AOT in full parallel under the shared read lock.
    if (fuel > 16384) fuel = 16384;
    SpaceMmGuard mm_g = space_mm_lock(&t->task, KSYS_LOCK_MM_READ);
    if (!t->aot_ctx_valid || t->aot_ctx_gen != proc_ctx_gen(self)) {
        prepare_context(t, &t->s);
        give_tables(t, live);
    }
    aot_call_import(function, &t->aot_ctx, fuel);
    space_mm_unlock(&t->task, mm_g);
#else
    aot_call_import(function, &t->aot_ctx, fuel);
#endif
    aot_running = NULL;
    aot_running_thread = NULL;
    aot_name_jump(t);
    *ran = fuel - t->aot_ctx.fuel;
    t->compiled_blocks += (uint64_t)*ran;
    atomic_fetch_add_explicit(&aot.blocks, (uint64_t)*ran, memory_order_relaxed);
    if (t->s.compat) t->s.rip = (uint32_t)t->s.rip;
    IrExit exit;
    ir_wasm_exit(&t->aot_ctx, t->s.rip, &exit);
    if (exit.kind == IR_EXIT_JUMP) {
        if (tls_worker_id == 0) {
            int out_of_fuel = t->aot_ctx.fuel <= 0;
            if (!out_of_fuel) {
                ++aot.cross_jumps;
                aot_seed_record(self->serial, entry_pc, mode, 2);
            }
            aot_seed_record(self->serial, t->s.rip, t->s.compat != 0, out_of_fuel ? 1 : 2);
        }
        return X86_EXIT_MISS;
    }
    if (aot_leaves_to_interpreter(t, &exit)) return AOT_INTERPRET;
    return x86_cpu_exit(&t->s, &exit);
}

static void aot_finish(void) {
    if (aot.stats) {
        fprintf(stderr, "vmia: aot: %llu blocks run made ahead of time, %llu in the interpreter"
                        " (calls=%llu cross=%llu access=%llu helpers=%llu ops=%llu",
                (unsigned long long)aot.blocks, (unsigned long long)aot.misses,
                (unsigned long long)aot.calls, (unsigned long long)aot.cross_jumps,
                (unsigned long long)aot.accesses,
                (unsigned long long)aot.helpers, (unsigned long long)aot.ops);
        for (unsigned i = 1; i < MUSL_COUNT; ++i)
            fprintf(stderr, " %s=%llu", musl_names[i], (unsigned long long)aot.musl_hits[i]);
        fputs(")\n", stderr);
        aot_mt_lock();
        unsigned waiting = 0; // for a worker's slice: with several, the last images' may
        for (const AotLeaving *l = (const AotLeaving *)aot.grace.leaving; l; l = l->next) waiting += l->functions != 0;
        for (const AotLeaving *l = (const AotLeaving *)aot.grace.next; l; l = l->next) waiting += l->functions != 0;
        unsigned coming = 0; // asked of the embedder, which had not put them into every worker's table
        for (size_t i = 0; i < aot.image_count; ++i)
            for (uint32_t m = 0; aot.images[i].retired && m < aot.images[i].module_count; ++m)
                coming += aot.images[i].modules[m].state == MODULE_LOADING;
        if (aot.slots_freed || waiting || coming)
            fprintf(stderr, "vmia: aot: %llu modules of retired images let go of, %u waiting, %u not in place yet\n",
                    (unsigned long long)aot.slots_freed, waiting, coming);
        aot_mt_unlock();
        const WasmAotLiveCode *live = &worker.live_gcache.live;
        fprintf(stderr, "vmia: jit: %llu modules made, %u kept (%llu bytes, at most %llu of %llu), %llu let go of"
                        " unnamed, %llu evicted, in %llu passes\n",
                (unsigned long long)live->made, live->count, (unsigned long long)live->bytes,
                (unsigned long long)live->peak, (unsigned long long)live->budget,
                (unsigned long long)live->collected, (unsigned long long)live->evicted,
                (unsigned long long)live->reclaims);
    }
}

// ---- Code ----------------------------------------------------------------------------------------

// Every read here of what the address space maps, from guest code's way past its direct path,
// the lift of its blocks and the code made of them, holds the address space as it is
// (wasm_memory_hold): another worker may be changing it for another of the process's threads.
static size_t read_code(WasmProcess *self, uint64_t pc, unsigned char *out, size_t max) {
    void *held = wasm_memory_hold(&self->process);
    size_t n = guest_memory_prefix(&self->space.memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) {
        if (guest_memory_ready(&self->space.memory, pc, n) < 0 && tls_lazy_pending) n = 0;
        else guest_memory_read(&self->space.memory, pc, out, n);
    }
    wasm_memory_release(held);
    return n;
}

static size_t fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) { return read_code(ctx, pc, out, max); }

// Whether a store can change code at [pc, pc + len) without an munmap, mmap or mprotect: it is
// writable, or another view of it may be (a shared mapping), or it is not a mapping's at all.
static int writable(void *ctx, uint64_t pc, size_t len) {
    void *held = wasm_memory_hold(&((WasmProcess *)ctx)->process);
    int result = nommu_x86_code_writable(&((WasmProcess *)ctx)->space.memory, pc, len);
    wasm_memory_release(held);
    return result;
}

// A private in-memory receipt for one live module. Only the JS embedder that
// holds the compiled module sees this data. Never read it from a guest image.
typedef struct {
    uint64_t pc;
    uint32_t len;
    uint8_t entry;  // 1 + native tag for the first range of each function
    uint8_t compat; // the mode of the module's code, the same in all its ranges
    uint16_t zero;
} JitRange;

typedef struct {
    uint32_t size, count;
    unsigned char digest[SHA256_DIGEST_BYTES];
    JitRange ranges[];
} JitReceipt;

// Keep in sync with the optional archive eviction pass in vmia.mjs.
_Static_assert(sizeof(JitReceipt) == 40 && offsetof(JitReceipt, ranges) == 40 &&
               sizeof(JitRange) == 16 && offsetof(JitRange, entry) == 12 && offsetof(JitRange, compat) == 13,
               "JIT receipt layout");

static int jit_eligible(WasmProcess *p) {
    return p && !is_cross(p) && !tls_worker_id && !worker.lazy_head_cap &&
           !tls_lazy_pending && live_jit() &&
           !aot.record && !aot.image_count; // code taken from the cache would be missing in a profile
}

// Include every run of a superblock, even if its address has no jump-table
// entry. Remember the containing mappings so a later mprotect/unmap of any
// run discards all direct links to it.
static int jit_digest(WasmProcess *p, const JitReceipt *m, uint32_t functions, WasmJitDeps *deps,
                      unsigned char digest[SHA256_DIGEST_BYTES]) {
    const GuestMemory *mem = &p->space.memory;
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, &worker.isa, sizeof worker.isa);
    sha256_update(&hash, &worker.live_gcache.wasm_flags, sizeof worker.live_gcache.wasm_flags);
    const IrWasmPaths *paths = &worker.live_gcache.paths;
    if (paths->capacity) return 0;
    if (paths->count) {
        sha256_update(&hash, &paths->count, sizeof paths->count);
        sha256_update(&hash, worker.path_digest, sizeof worker.path_digest);
    }
    sha256_update(&hash, m->ranges, m->count * sizeof(JitRange));
    uint32_t entries = 0;
    for (uint32_t i = 0; i < m->count; ++i) {
        const JitRange *r = &m->ranges[i];
        size_t index;
        if (!r->len || r->pc + r->len <= r->pc || !mm_find_region(mem, r->pc, &index)) return 0;
        const GuestRegion *region = guest_region_at(mem, index);
        uint64_t start = region->start.value, end = start + region->size;
        if (r->pc + r->len > end ||
            (region->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED)) != GUEST_EXEC) return 0;
        if (deps) {
            uint32_t k = 0;
            while (k < deps->count && deps->maps[k].start != start) ++k;
            if (k == deps->count) {
                if (k == sizeof deps->maps / sizeof deps->maps[0]) return 0;
                deps->maps[k].start = start;
                deps->maps[k].end = end;
                ++deps->count;
            }
        }
        if (r->entry) {
            if (r->entry != 1u + (r->compat ? IR_NATIVE_NONE : native_entry(p, r->pc))) return 0;
            ++entries;
        }
        if (guest_memory_ready(mem, r->pc, r->len)) return 0;
        unsigned char code[512];
        for (uint32_t off = 0; off < r->len;) {
            uint32_t n = r->len - off;
            if (n > sizeof code) n = sizeof code;
            guest_memory_read(mem, r->pc + off, code, n);
            sha256_update(&hash, code, n);
            off += n;
        }
    }
    sha256_final(&hash, digest);
    return entries == functions;
}

// Optional L1 admission hints. Only count dispatcher entries, not tail calls
// between compiled functions. Table indices are local to this instance.
WASM_EXPORT("vmia_jit_watch") uint32_t *vmia_jit_watch(uint32_t slots) {
    free(worker.jit_dispatch);
    worker.jit_dispatch = NULL;
    worker.jit_slots = 0;
    if (slots && slots <= WASM_AOT_JUMP_MAX && jit_eligible(worker.first)) {
        worker.jit_dispatch = calloc(slots, sizeof *worker.jit_dispatch);
        if (worker.jit_dispatch) worker.jit_slots = slots;
    }
    return worker.jit_dispatch;
}

// Reentered synchronously from aot_jit, before the lifted blocks are freed.
WASM_EXPORT("vmia_jit_record") JitReceipt *vmia_jit_record(uint32_t functions) {
    const WasmAotGlobalCache *gc = &worker.live_gcache;
    if (!jit_eligible(gc->emitter) || !functions || functions != gc->emitting_count) return NULL;
    uint32_t count = 0;
    for (uint32_t i = 0; i < functions; ++i) {
        const IrBlock *b = &gc->emitting[i];
        if (!b->nranges || b->pc != b->ranges[0].pc || b->compat != gc->emitting[0].compat ||
            (b->term.kind == IR_TERM_TRAP && b->term.trap == IR_TRAP_FETCH)) return NULL;
        count += b->nranges;
    }
    uint32_t size = sizeof(JitReceipt) + count * sizeof(JitRange);
    JitReceipt *m = malloc(size);
    if (!m) return NULL;
    m->size = size;
    m->count = count;
    uint32_t k = 0;
    for (uint32_t i = 0; i < functions; ++i) {
        const IrBlock *b = &gc->emitting[i];
        for (uint32_t j = 0; j < b->nranges; ++j)
            m->ranges[k++] = (JitRange){b->ranges[j].pc, b->ranges[j].len, (uint8_t)(j ? 0u : 1u + b->native_fn),
                                        b->compat != 0, 0};
    }
    if (jit_digest(gc->emitter, m, functions, NULL, m->digest)) return m;
    free(m);
    return NULL;
}

static int jit_receipt_valid(const JitReceipt *m, uint32_t size, uint32_t functions) {
    if (!functions || functions > WASM_AOT_SUPER_MAX_BLOCKS || size < sizeof *m || m->size != size || !m->count ||
        m->count > functions * IR_BLOCK_RANGES || size != sizeof *m + m->count * sizeof(JitRange)) return 0;
    for (uint32_t i = 0; i < m->count; ++i)
        if (m->ranges[i].compat >= CODE_MODES || m->ranges[i].compat != m->ranges[0].compat) return 0;
    return 1;
}

// A separate PC index for the first process. A deferred module number is
// never a callable table slot. A compiled jump to a missing target returns
// to the dispatcher, which can then request the module from the embedder.
typedef struct {
    uint64_t pc;
    uint32_t module;
    uint32_t compat;
} DeferredEntry;

typedef struct DeferredJit {
    uint32_t mask, remaining, modules;
    unsigned char tried[2048];
    DeferredEntry entries[];
} DeferredJit;

WASM_EXPORT("vmia_jit_plan") int vmia_jit_plan(uint32_t functions, uint32_t modules) {
    free(worker.deferred);
    worker.deferred = NULL;
    if (!functions || functions > WASM_AOT_JUMP_MAX || !modules || modules > 2048 ||
        !jit_eligible(worker.first)) return 0;
    uint32_t cap = 2;
    while (cap < 2 * functions) cap *= 2;
    DeferredJit *d = calloc(1, sizeof *d + cap * sizeof(DeferredEntry));
    if (!d) return 0;
    d->mask = cap - 1u;
    d->remaining = functions;
    d->modules = modules;
    worker.deferred = d;
    return 1;
}

// Index only addresses. Full validation takes place at first use, including
// after a mapping change. Modules may share a guest PC: a program that wrote over its code ran both.
WASM_EXPORT("vmia_jit_queue") int vmia_jit_queue(const JitReceipt *m, uint32_t size, uint32_t functions,
                                                 uint32_t module) {
    DeferredJit *d = worker.deferred;
    if (!d || !module || module > d->modules || functions > d->remaining ||
        !jit_receipt_valid(m, size, functions)) return 0;
    uint32_t entries = 0;
    for (uint32_t i = 0; i < m->count; ++i) entries += m->ranges[i].entry != 0;
    if (entries != functions) return 0;
    d->remaining -= functions;
    for (uint32_t i = 0; i < m->count; ++i) {
        if (!m->ranges[i].entry) continue;
        uint64_t pc = m->ranges[i].pc;
        uint32_t slot = ir_wasm_jump_slot(pc, d->mask);
        uint32_t compat = m->ranges[i].compat;
        while (d->entries[slot].module) slot = (slot + 1) & d->mask;
        d->entries[slot] = (DeferredEntry){pc, module, compat};
    }
    return 1;
}

// The newest module of those with an entry at `pc` that this process has not asked for yet, marked as
// asked for; 0: there is none.
static uint32_t jit_untried(WasmProcess *p, uint64_t pc, uint32_t compat) {
    const DeferredJit *d = worker.deferred;
    uint32_t newest = 0;
    for (uint32_t slot = ir_wasm_jump_slot(pc, d->mask); d->entries[slot].module; slot = (slot + 1) & d->mask) {
        const DeferredEntry *e = &d->entries[slot];
        const uint32_t index = e->module - 1u;
        if (e->pc == pc && e->compat == compat && e->module > newest && index < 2048u &&
            !(p->jit_tried[index >> 6] & (1ull << (index & 63u)))) newest = e->module;
    }
    if (newest) p->jit_tried[(newest - 1u) >> 6] |= 1ull << ((newest - 1u) & 63u);
    return newest;
}

static uint32_t jit_on_miss(WasmProcess *p, uint64_t pc, int compat) {
    for (uint32_t module; (module = jit_untried(p, pc, (uint32_t)compat));) {
        // Synchronous re-entry through vmia_jit_replay targeting process `p`. A module whose code is
        // not what is there now gives way to an older one; with none left the PC goes on to normal
        // interpretation and hot compilation.
        WasmProcess *prev = worker.replay_target;
        worker.replay_target = p;
        uint32_t ok = wasm_aot_jit_import(NULL, module, 0);
        worker.replay_target = prev;
        if (ok) return wasm_aot_jumps_lookup(&p->code[compat].live_jumps, pc);
    }
    return 0;
}


// Request a fresh table binding only after validating the entire module
// against current memory, never installing a partial match.
// `bytes`: the size of the module's encoding, what the live code's budget counts.
WASM_EXPORT("vmia_jit_replay") int vmia_jit_replay(const JitReceipt *m, uint32_t size, uint32_t functions,
                                                   uint32_t bytes) {
    WasmProcess *p = worker.replay_target ? worker.replay_target : worker.first;
    if (!jit_eligible(p) || !jit_receipt_valid(m, size, functions)) return 0;
    WasmCode *code = &p->code[m->ranges[0].compat];
    WasmAotJumps *jumps = &code->live_jumps;
    uint64_t *pcs = malloc(functions * sizeof *pcs);
    if (!pcs) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->count; ++i) {
        if (!m->ranges[i].entry) continue;
        if (n < functions) pcs[n] = m->ranges[i].pc;
        ++n;
    }
    // The code compared, the module bound and its entries and dependencies put in as one step with
    // respect to an mmap, munmap or mprotect of another thread (refactor/39-aot.md, section 10.14).
    WasmJitDeps deps;
    WasmAotReading reading;
    int done = 0;
    if (n == functions && !wasm_aot_reading_begin(&reading, jumps, &p->process, &deps)) {
        unsigned char digest[SHA256_DIGEST_BYTES];
        if (jit_digest(p, m, functions, &deps, digest) && !memcmp(m->digest, digest, sizeof digest) &&
            wasm_aot_live_room(&worker.live_gcache, bytes)) {
            uint32_t base = wasm_aot_jit_import(NULL, 0, functions);
            if (base) {
                wasm_aot_live_add(&worker.live_gcache, base, functions, bytes, 0, NULL);
                done = wasm_aot_jumps_install(jumps, pcs, functions, base, &deps);
            }
        }
        wasm_aot_reading_end(&reading);
    }
    free(pcs);
    if (!done) return 0;
    code->live_aot.compiled_blocks += functions;
    ++aot.loaded;
    return 1;
}

// The tables of the address space may have changed: what was read from them is read again (the
// translated code's context, the interpreter's), and the kept blocks are compared with their code
// again before they run (arch/ir/ir_cache.h). What was derived from the bytes of a range stays:
// core names the range when they change (invalidate).
static void mappings_changed(WasmProcess *self) {
    atomic_fetch_add_explicit(&self->generation, 1, memory_order_release);
}

// Core changed what is mapped, or its permissions (core/task/exec_hooks.h).
static void invalidate(void *backend, uint64_t start, size_t size) {
    WasmProcess *self = (WasmProcess *)backend;
    if (start < self->musl_text + worker.musl.size && start + size > self->musl_text) self->musl_text = 0;
    for (int mode = 0; mode < CODE_MODES; ++mode)
        wasm_aot_jumps_invalidate_range(&self->code[mode].live_jumps, start, size);
    mappings_changed(self);
}

// Compare the whole text, not just the symbol's name or entry stub. Only
// immutable private code qualifies. A reused module must pass this test too.
static WasmMuslFn musl_entry(WasmProcess *self, uint64_t pc) {
    const MuslEntries *d = &worker.musl;
    const GuestMemory *mm = &self->space.memory;
    for (unsigned k = d->first[(pc >> 4) & 255]; k; k = d->next[k - 1]) {
        unsigned i = k - 1;
        if (pc <= d->entries[i].off) continue;
        uint64_t base = pc - d->entries[i].off;
        if (base & 4095) continue;
        if (self->musl_text == base) return d->entries[i].native_fn;
        size_t idx;
        if (!mm_find_region(mm, base, &idx)) continue;
        const GuestRegion *r = guest_region_at(mm, idx);
        if (r->start.value != base || r->size < d->size ||
            (r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED)) != GUEST_EXEC) continue;
        if (guest_memory_ready(mm, base, d->size) || tls_lazy_pending) return 0;
        size_t off = 0;
        while (off < d->size) {
            size_t n = guest_memory_piece(mm, base + off, d->size - off);
            if (!n || memcmp(guest_memory_data(mm, base + off), d->text + off, n)) break;
            off += n;
        }
        if (off != d->size) continue;
        self->musl_text = base;
        return d->entries[i].native_fn;
    }
    return 0;
}

// Only commit after resolving every input and validating the whole output.
static int musl_write(WasmMuslMemory mem, uint64_t sp, uint64_t dst, const void *data, size_t count) {
    if (count > 4096 - (dst & 4095) || dst - sp < 8 || sp - dst < count ||
        guest_memory_prefix(mem.mm, (GuestAddress){dst}, count, GUEST_WRITE) != count ||
        guest_memory_ready(mem.mm, dst, count) || *mem.pending) return 0;
    guest_memory_write(mem.mm, dst, data, count);
    return 1;
}

static int musl_call(WasmProcess *self, X86CpuState *s, uint64_t pc) {
    if (s->compat || tls_worker_id != 0) return 0;
    WasmMuslFn fn = musl_entry(self, pc);
    if (!fn) return 0;
    WasmMuslMemory mem = {&self->space.memory, &tls_lazy_pending, self->musl_inputs};
    uint64_t a = s->gpr[7], b = s->gpr[6], c = s->gpr[2], sp = s->gpr[4], ret;
    if ((sp & 4095) > 4088) return 0;
    uintptr_t stack = wasm_direct_span(mem.mm, sp, 8, GUEST_WINDOW_PAGE_READ);
    if (stack) ret = rd_u64((const unsigned char *)stack);
    else if (guest_copy_in(mem.mm, sp, &ret, 8) || tls_lazy_pending) return 0;
    uint64_t result;
    switch (fn) {
    case MUSL_STRTOF: case MUSL_STRTOD: case MUSL_STRTOL: case MUSL_STRTOUL: {
        int fp = fn == MUSL_STRTOF || fn == MUSL_STRTOD;
        if (fp && (rd_u16(s->fx + X86_FX_FCW) != 0x037f || s->fx[4] ||
                   (rd_u32(s->fx + X86_FX_MXCSR) & ~63u) != 0x1f80)) return 0;
        WasmNumber number;
        if (!wasm_musl_number(mem, fn, a, (unsigned)c, &number)) return 0;
        uint64_t stop = a + number.used;
        if (b && !musl_write(mem, sp, b, &stop, sizeof stop)) return 0;
        if (fp) {
            memset(s->fx + X86_FX_XMM, 0, 16);
            memcpy(s->fx + X86_FX_XMM, &number.bits, sizeof number.bits);
            if (number.inexact) s->fx[X86_FX_FSW] |= 0x20; // x87 precision flag
        } else s->gpr[0] = number.bits;
        break;
    }
    case MUSL_STRCMP: case MUSL_STRNCMP: case MUSL_STRCHR:
        if (!wasm_musl_string(mem, fn, a, b, c, &result)) return 0;
        s->gpr[0] = result;
        break;
    case MUSL_SIN: case MUSL_COS: case MUSL_SQRT: {
        int inexact;
        if ((rd_u32(s->fx + X86_FX_MXCSR) & ~63u) != 0x1f80 ||
            !wasm_musl_math(fn, rd_u64(s->fx + X86_FX_XMM), &result, &inexact)) return 0;
        memcpy(s->fx + X86_FX_XMM, &result, sizeof result);
        if (inexact) s->fx[X86_FX_MXCSR] |= 0x20;
        break;
    }
    case MUSL_SSCANF: {
        if (s->gpr[0] & 255) return 0;
        uint64_t args[] = {c, s->gpr[1], s->gpr[8], s->gpr[9]};
        unsigned assigned = wasm_musl_scan(mem, a, b, args, sp);
        if (!assigned) return 0;
        s->gpr[0] = assigned;
        break;
    }
    case MUSL_SNPRINTF: {
        if (b > INT32_MAX || (s->gpr[0] & 255)) return 0;
        uint64_t args[] = {s->gpr[1], s->gpr[8], s->gpr[9]};
        unsigned char out[WASM_FORMAT_LIMIT];
        size_t len;
        if (!wasm_musl_format(mem, c, args, out, &len)) return 0;
        if (b) {
            size_t n = b > len ? len : (size_t)b - 1;
            out[n] = 0;
            if (!musl_write(mem, sp, a, out, n + 1)) return 0;
        }
        s->gpr[0] = len;
        break;
    }
    default: {
        // The existing portable memory helpers serve both compilers.
        static const uint8_t memory_kind[MUSL_COUNT] = {
            [MUSL_MEMCPY] = IR_NATIVE_MEMCPY, [MUSL_MEMMOVE] = IR_NATIVE_MEMMOVE,
            [MUSL_MEMSET] = IR_NATIVE_MEMSET, [MUSL_MEMCMP] = IR_NATIVE_MEMCMP,
            [MUSL_MEMCHR] = IR_NATIVE_MEMCHR, [MUSL_STRLEN] = IR_NATIVE_STRLEN,
            [MUSL_WCSLEN] = IR_NATIVE_WCSLEN,
        };
        if (fn >= MUSL_COUNT || !memory_kind[fn] ||
            !wasm_memory_eval(mem, memory_kind[fn], a, b, c, 4, &result)) return 0;
        s->gpr[0] = result;
        break;
    }
    }
    s->gpr[4] = sp + 8;
    s->rip = ret;
    if (aot.stats) ++aot.musl_hits[fn];
    return 1;
}

static void no_op(void *backend) { (void)backend; }

static const ExecHooks exec_hooks = {.invalidate = invalidate, .code_sync = invalidate, .host_block = no_op,
                                     .host_unblock = no_op};

// The block at `pc` of the process's code, for the interpreter or to be compiled: a tier's block has
// floating point as that tier runs it fastest (X86LiftOptions).
typedef enum { FOR_INTERPRETER, FOR_COMPILER } LiftTier;

static int lift_code(IrCodeCopy *code, IrBlock *b, uint64_t pc, int compat, LiftTier tier, const IrCuts *cuts) {
    WasmProcess *self = code->ctx;
    const X86LiftSource from = {code, ir_code_fetch};
    int compiled = tier == FOR_COMPILER;
    X86LiftOptions options = {.policy = &worker.isa, .superblock = 1, .writable = ir_code_writable, .compat = compat,
                              .inline_float = compiled, .may_retry = compiled, .versions = compiled, .cuts = cuts};
    void *held = wasm_memory_hold(&self->process);
    int rc = x86_lift_block(b, pc, &from, &options) || tls_lazy_pending ? -1 : 0;
    // Keep verified entries visible to the dispatcher even when reached in the
    // middle of an interpreter chain. The compiler's block has them too.
    if (!rc && !compat && live_jit() && tls_worker_id == 0) {
        b->native_fn = native_entry(self, pc);
        if (tls_lazy_pending) rc = -1;
    }
    // The profile has where each run of its code starts: where a block of the image (made
    // ahead of time, one block a run) would. And offline code is trained on the paths the live
    // compiler selects: a superblock can include several discontinuous runs, and the offline
    // lifter needs them all.
    if (!rc && (compiled ? aot.record != 0 : aot.record == AOT_RECORD_RUN)) {
        aot_mt_lock();
        for (uint32_t r = 0; r < b->nranges; ++r) profile_block(self, b->ranges[r].pc, compat);
        aot_mt_unlock();
    }
    wasm_memory_release(held);
    return rc;
}

static int lift(IrCodeCopy *code, IrBlock *b, uint64_t pc) { return lift_code(code, b, pc, CODE_64, FOR_INTERPRETER, NULL); }
static int lift_compat(IrCodeCopy *code, IrBlock *b, uint64_t pc) { return lift_code(code, b, pc, CODE_32, FOR_INTERPRETER, NULL); }

static int lift_cross_cut(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts) {
    WasmProcess *self = code->ctx;
    const CrossLift from = {.ctx = code, .fetch = ir_code_fetch, .cuts = cuts};
    void *held = wasm_memory_hold(&self->process);
    int rc = process_cross(self)->lift(b, pc, &from) || tls_lazy_pending ? -1 : 0;
    wasm_memory_release(held);
    return rc;
}
static int lift_cross(IrCodeCopy *code, IrBlock *b, uint64_t pc) { return lift_cross_cut(code, b, pc, NULL); }

// The block cache of the worker this thread runs on now: worker 0's, or a helper worker's own
// (vmia-mt.wasm), which it has before it runs a guest thread (helper_ready); a thread may run on
// another worker at its next step.
static IrCache *thread_cache(void) {
    uint32_t wid = tls_worker_id;
    return wid ? &worker.helper_caches[wid] : &worker.cache;
}

#ifdef __wasm_atomics__
// Whether helper worker `id` may run guest threads: only with a block cache of its own, never
// worker 0's, which worker 0 lifts into and lets go of blocks of without a lock. One it has no
// memory for it asks for again at its next step; until then it takes no thread, and the other
// workers run them (any worker takes any runnable thread, core/sched/sched.h).
static int helper_ready(uint32_t id) {
    if (!worker.helper_cache_ready[id] &&
        ir_cache_init(&worker.helper_caches[id], CACHE_BITS, WASM_HELPER_CACHE_MIN) == 0) {
        worker.cache_pressure[id].least = WASM_HELPER_CACHE_MIN;
        worker.cache_pressure[id].most = WASM_HELPER_CACHE_MAX;
        worker.helper_cache_ready[id] = 1;
    }
    return worker.helper_cache_ready[id];
}
#endif

// IrCacheHost.owner: whose blocks they are, and of which ISA and mode.
static uint64_t cache_owner(const WasmProcess *self, int compat) {
    return self->serial | (uint64_t)is_cross(self) << 62 | (uint64_t)compat << 63;
}

// The block at `pc` in `c` (thread_cache), kept while its code is unchanged (arch/ir/ir_cache.h).
// NULL without memory.
static const IrInterpCode *block_at(WasmProcess *self, IrCache *c, uint64_t pc, int compat) {
    int a64 = is_cross(self);
    const IrCacheHost host = {
        self, a64 ? process_cross(self)->ir : &x86_ir_guest, fetch, NULL,
        a64 ? lift_cross : (compat ? lift_compat : lift), &self->generation, writable,
        cache_owner(self, compat),
        NULL, // ir_cache compares writable code every time
    };
    uint64_t before = c->lifts;
    const IrInterpCode *code = ir_cache_block(c, &host, pc);
    if (code && c->aged && c->lifts != before) {
        // Leave half a GiB of address space for guest mappings, stacks and
        // the translator. Reclaim excess generations on subsequent misses.
        int low_memory = __builtin_wasm_memory_size(0) >= 57344;
        c->budget = wasm_cache_budget(&worker.cache_pressure[tls_worker_id], c->budget, host.owner, pc, low_memory);
    }
    return code;
}

// The interpreter's way past its direct path (IrMemory): an access the window's tables do not allow
// at once (one that runs into another chunk, or that the pages do not allow, which faults as Linux's
// would). 0, or the IrFault.
// (A write makes the memory the process's own first, guest_memory_prefix: where there is no memory
// for that, the access the mapping allows fails as one of memory gone, SIGBUS.)
static int memory_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *memory = &((WasmProcess *)ctx)->space.memory;
    void *held = wasm_memory_hold(&((WasmProcess *)ctx)->process);
    int fault = nommu_x86_access_fault(memory, addr, size, GUEST_READ);
    if (!fault) {
        if (guest_memory_ready(memory, addr, size) < 0 && tls_lazy_pending) fault = IR_FAULT_BUS;
        else guest_memory_read(memory, addr, out, size);
    }
    wasm_memory_release(held);
    return fault;
}

static int memory_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    WasmProcess *self = (WasmProcess *)ctx;
    const GuestMemory *memory = &self->space.memory;
    void *held = wasm_memory_hold(&self->process);
    int fault = nommu_x86_access_fault(memory, addr, size, GUEST_WRITE);
    if (!fault) {
        if (guest_memory_ready(memory, addr, size) < 0 && tls_lazy_pending) {
            fault = IR_FAULT_BUS;
        } else {
            guest_memory_write(memory, addr, in, size);
        }
    }
    wasm_memory_release(held);
    return fault;
}

static uint64_t read_tsc(void *ctx) {
    (void)ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

// CPUID leaf 1's EAX of the CPU the interpreter answers for, as GenuineIntel: a Haswell's (family
// 6, model 0x3c, stepping 3). A fresh guest's model records it (GuestCpuModel.signature), so it
// keeps it on another host; a restored one is shown its own.
enum { WASM_CPU_SIGNATURE = 0x000306c3 };

static void wasm_host_cpuid(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    (void)ctx;
    switch (leaf) {
    case 0:
        regs[0] = 0xd; // up to the XSAVE leaf, which guest_cpu_x86_cpuid fills from the model
        regs[1] = 0x756e6547u; // "Genu"
        regs[3] = 0x49656e69u; // "ineI"
        regs[2] = 0x6c65746eu; // "ntel"
        break;
    case 1:
        regs[0] = WASM_CPU_SIGNATURE;
        regs[1] = 0x00010800u;
        regs[2] = 0xffffffffu;
        regs[3] = 0xffffffffu;
        break;
    case 7:
        if (subleaf == 0) {
            regs[0] = 0;
            regs[1] = 0xffffffffu;
            regs[2] = 0xffffffffu;
            regs[3] = 0xffffffffu;
        }
        break;
    case 0x80000000u: regs[0] = 0x80000008u; break;
    case 0x80000001u:
        regs[2] = 0xffffffffu;
        regs[3] = 0xffffffffu;
        break;
    case 0x80000008u: regs[0] = 0x00003028u; break;
    default: break;
    }
}

// ---- Registers ------------------------------------------------------------------------------------

static void save_regs(WasmThread *t) {
    if (is_cross(t->process)) {
        if (t->cross) wasm_cross_save_regs(t->cross);
        return;
    }
    nommu_x86_save_regs(&t->s, t->xsave, sizeof t->xsave, &t->regs);
}
static void load_regs(WasmThread *t) {
    if (is_cross(t->process)) {
        if (t->cross) wasm_cross_load_regs(t->cross);
        return;
    }
    nommu_x86_load_regs(&t->s, &t->regs);
}

// ---- Threads ending -------------------------------------------------------------------------------

// The thread ends: the last of its process ends the process, which is the instance when it is the
// first. Its record goes once the scheduler is done with it (let_go).
static KernelSliceEnd end_thread(WasmThread *t, int status) {
    KernelTask *task = &t->task;
    WasmProcess *self = t->process;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_exit(task); // its robust list first, as Linux's mm_release
    if (self->live_threads == 1) {
        self->ended = 1;
        self->exit_code = status;
        if (!kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) finish(status & 0xff);
    }
    --self->live_threads;
    kernel_task_unlink(task);
    // CLONE_CHILD_CLEARTID: what pthread_join waits on.
    uint64_t word = t->clear_child_tid;
    if (word && guest_memory_prefix(&self->space.memory, (GuestAddress){word}, 4, GUEST_WRITE) == 4) {
        uint32_t zero = 0;
        guest_copy_out(&self->space.memory, word, &zero, sizeof zero);
        const uint64_t wake[6] = {word, 1 /* FUTEX_WAKE */, 1};
        kernel_futex_op_tid(&self->futexes, &self->space.memory, wake, NULL, (uint32_t)task->tid);
    }
    kernel_lock_release(task);
    kernel_mutex_lock(&worker.gone_lock);
    ++self->pending_gone;
    t->next_gone = worker.gone;
    worker.gone = t;
    kernel_mutex_unlock(&worker.gone_lock);
    return KERNEL_SLICE_GONE;
}

static KernelInprocessChild child_of(WasmProcess *self) {
    return (KernelInprocessChild){.process = &self->process, .task = &self->main_thread.task, .files = &self->files,
                                  .kernel_files = &self->kernel_files, .host = self};
}

// What the scheduler no longer has: the threads that ended in the last step, and the processes
// whose last thread they were. Under M:N, a helper worker may still be finishing
// kernel_sched_step_worker() for a thread on worker.gone; only reap threads with gone_done == 1.
static void let_go(void) {
    kernel_mutex_lock(&worker.gone_lock);
    WasmThread *ready = NULL, *keep = NULL;
    for (WasmThread *t = worker.gone, *next; t; t = next) {
        next = t->next_gone;
        if (atomic_load_explicit(&t->sched.gone_done, memory_order_acquire)) {
            t->next_gone = ready;
            ready = t;
        } else {
            t->next_gone = keep;
            keep = t;
        }
    }
    worker.gone = keep;
    kernel_mutex_unlock(&worker.gone_lock);
    while (ready) {
        WasmThread *t = ready;
        ready = t->next_gone;
        WasmProcess *self = t->process;
        ir_interp_destroy(&t->interp);
        wasm_cross_free(t->cross);
        t->cross = NULL;
        kernel_task_release(&t->task);
        kernel_mutex_lock(&worker.gone_lock);
        if (self->pending_gone) --self->pending_gone;
        int last = self->ended && !self->live_threads && !self->pending_gone;
        kernel_mutex_unlock(&worker.gone_lock);
        if (t != &self->main_thread) free(t);
        if (last && kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) {
            KernelInprocessChild child = child_of(self);
            kernel_inprocess_end(&worker.inprocess, &child, self->exit_code);
        }
    }
}

// ---- System calls ---------------------------------------------------------------------------------

static void call_from_regs(WasmThread *t) {
    if (is_cross(t->process)) wasm_cross_call_from_regs(t->cross, &t->call);
    else nommu_x86_call_from_regs(&t->s, &t->regs, &t->call);
}

static int io_word_wait_noop(void *ctx, KernelTask *task, _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns) {
    (void)ctx, (void)task, (void)word, (void)seen, (void)deadline_ns;
    return 0;
}

static int park_on_async_io(WasmThread *t) {
    tls_lazy_pending = 0;
    t->io_parked = 1;
    int was_open = kernel_park_open(&t->task);
    kernel_park_hold_word_uninterruptible(&t->task, io_word_wait_noop, NULL, &worker.io_seq, t->io_seq_seen, -1);
    kernel_park_close(&t->task, was_open);
    return KERNEL_SLICE_PARKED;
}

// ---- The first worker's calls (host/wasm/home.h) ---------------------------------------------------

int wasm_at_home(void) { return tls_worker_id == 0; }

void wasm_home_wanted(void) {
#ifdef __wasm_atomics__
    atomic_store_explicit(&worker.preempt[0], 1, memory_order_release); // a guest thread it runs
    kernel_cond_broadcast(&worker.sched.wakeup); // what an idle worker sleeps on (vmia_mt_wake_word)
#endif
}

#ifdef __wasm_atomics__
// How long a thread stays by the first worker after a call that needed it. One that draws calls the
// GPU many times a frame, and going there each time would cost more than it gains; one that has
// stopped goes where there is room.
enum { HOME_STAY_NS = 10 * 1000 * 1000 };

// Whether the call reaches what only the first worker's JavaScript has: the GPU, the relay's
// streams, or a WebAssembly program to compile. By what the descriptor is, not by the call alone: a
// program's files, pipes and local sockets are any worker's.
static int call_needs_home(WasmThread *t) {
    enum { NONE, ANY, GPU, NET, NET_SENDS, NET_PAIR } kind = NONE; // what its descriptor may be
    const GuestSyscall *call = &t->call;
    uint64_t nr = call->number;
    if (is_cross(t->process)) {
        if (t->process->process.abi->machine == GUEST_AARCH32) nr = kernel_compat_native_number(GUEST_AARCH32, nr);
        switch (nr) {
        case 221: case 281: return 1; // execve, execveat
        case 29: kind = GPU; break;   // ioctl
        case 63: case 64: case 65: case 66: case 207: case 209: case 210: case 212: case 243: kind = NET; break;
        case 203: case 206: case 211: case 269: kind = NET_SENDS; break;
        case 71: case 76: kind = NET_PAIR; break; // sendfile, splice
        default: return 0;
        }
    } else {
        switch (nr) {
        case 59: case 322: return 1; // execve, execveat
        case 16: kind = GPU; break;  // ioctl
        case 0: case 1: case 19: case 20: case 45: case 47: case 48: case 55: case 299: kind = NET; break;
        case 42: case 44: case 46: case 307: kind = NET_SENDS; break;
        case 40: case 275: kind = NET_PAIR; break; // sendfile, splice
        default: return 0;
        }
    }
    int gpu = worker.instance.instance.gpu != NULL;
    if (kind == GPU ? !gpu && !wasm_net_has_relayed() : kind != NET_SENDS && !wasm_net_has_relayed()) return 0;
    int needs = 0;
    kernel_lock_acquire(&t->task, KSYS_LOCK_FILE);
    const int fds[2] = {(int)call->args[0], nr == 71 || nr == 40 ? (int)call->args[1] : (int)call->args[2]};
    for (int i = 0; !needs && i < (kind == NET_PAIR ? 2 : 1); ++i) {
        // The file the call's park kept, whatever the descriptor has become; or a reference of this
        // one, for a close beside this call may let go of the table's.
        GuestFileDescription *kept = t->parked ? kernel_call_file_kept(&t->task, (unsigned)i) : NULL;
        GuestFileDescription *own = kept ? NULL : guest_fd_acquire(&t->process->files, fds[i]);
        if (!kept && !own) continue;
        const GuestFdResource *file = guest_file_resource(kept ? kept : own);
        const uint32_t request = (uint32_t)call->args[1];
        needs = kind == GPU && kernel_gpu_file(file)
                    ? kernel_gpu_ioctl_answers(request) ||
                          (kernel_gpu_ioctl_submits(request) && host_gpu_home_full(worker.gpu_home))
                    : wasm_net_needs_home(file, kind == NET_SENDS);
        if (own) guest_file_release(own);
    }
    kernel_lock_release(&t->task);
    return needs;
}

// Brings a thread whose call needs the first worker there, and keeps it a while. Nonzero: this is
// another worker, and the call is made there.
static int go_home(WasmThread *t) {
    if (!atomic_load_explicit(&worker.mt_ready, memory_order_relaxed) || !call_needs_home(t)) return 0;
    kernel_sched_pin_until(&t->sched, 0, kernel_clock_monotonic_ns() + HOME_STAY_NS);
    return tls_worker_id != 0;
}
#endif

// Whether the call may have changed what the process's addresses are: mmap and the like, and a clone
// or an execve, which share or replace them.
static int call_moves_memory(const WasmThread *t) {
    uint64_t nr = t->call.number;
    if (is_cross(t->process)) {
        if (t->process->process.abi->machine == GUEST_AARCH32) nr = kernel_compat_native_number(GUEST_AARCH32, nr);
        return nr == 214 || nr == 215 || nr == 216 || nr == 220 || nr == 221 || nr == 222 || nr == 226 || nr == 233;
    }
    return nr == 9 || nr == 10 || nr == 11 || nr == 12 || nr == 25 || nr == 28 || nr == 30 || nr == 56 || nr == 57 ||
           nr == 58 || nr == 59 || nr == 67 || nr == 322;
}

// A thread's exit_group: its process's other threads end as they reach the kernel.
static void end_process(KernelTask *task, int status) {
    if (!kernel_inprocess_ends_alone(&worker.inprocess, task->process)) {
        finish(status);
        return;
    }
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_process_end_request(task->process, status << 8);
    kernel_process_end_apply(task->process);
    kernel_lock_release(task);
}

// The thread's system call, made or made again: how the slice ends, or -1 when it goes on.
static int system_call(WasmThread *t) {
    KernelTask *task = &t->task;
#ifdef __wasm_atomics__
    if (!t->process->native_wasm && go_home(t)) {
        t->lazy_retry = 1; // the first worker makes it, as it stands in t->call
        return KERNEL_SLICE_YIELD;
    }
#endif
    int moves_memory = call_moves_memory(t);
    GuestSyscallResult result = is_cross(t->process) ? wasm_cross_syscall(task, &t->call)
                                                       : linux_x86_64_syscall(task, &t->call);
    if (tls_lazy_pending && !result.exited) {
        kernel_lock_release(task);
        t->lazy_retry = 1;
        return park_on_async_io(t);
    }
    if (result.value == KERNEL_PARK && !result.exited) {
        t->parked = 1;
        return KERNEL_SLICE_PARKED;
    }
    t->parked = 0;
    if (!result.exited && kernel_syscall_exit(task, t->call.number, result.value))
        atomic_store(&t->host.kicked, 1); // a stop or a freeze: asked at the next safe point
    if (!result.exited && task->exiting) result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS) end_process(task, (int)result.value & 0xff);
    if (result.exited) return end_thread(t, (int)result.value);
    if (moves_memory) mappings_changed(t->process);
    if (t->process->native_wasm) return KERNEL_SLICE_YIELD;
    load_regs(t);
    return kernel_task_take_yield(task) ? KERNEL_SLICE_YIELD : -1;
}

// A safe point: the signals the thread may take delivered, or a stop or a freeze it is held in;
// a fault of its instruction delivered when `fault` (its signal, si_code and address). How the
// slice ends, or -1 when it goes on.
static int safe_point(WasmThread *t, const int fault[2], uint64_t address) {
    KernelTask *task = &t->task;
    int a64 = is_cross(t->process);
    GuestContext *regs = (a64 && t->cross) ? wasm_cross_regs(t->cross) : &t->regs;
    save_regs(t);
    if (!t->held) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (task->exiting) {
            kernel_lock_release(task);
            return end_thread(t, 0);
        }
        task->regs = regs;
        if (fault) {
            if (!a64) {
                x86_cpu_trap_context(&t->s, &t->regs);
            }
            kernel_signal_fault(task, fault[0], fault[1], address);
        } else {
            kernel_signal_deliver(task);
        }
    }
    if (kernel_signal_hold(task, regs, &t->sched.hold)) {
        t->held = 1;
        return KERNEL_SLICE_HELD;
    }
    t->held = 0;
    task->regs = NULL;
    kernel_lock_release(task);
    if (task->exiting) return end_thread(t, 0);
    load_regs(t);
    return -1;
}

static int lift_live_64(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts) { return lift_code(code, b, pc, CODE_64, FOR_COMPILER, cuts); }
static int lift_live_32(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts) { return lift_code(code, b, pc, CODE_32, FOR_COMPILER, cuts); }

static KernelProcess *live_process(void *ctx) { return &((WasmProcess *)ctx)->process; }

static const WasmAotLiftOps x86_live_lift_ops[CODE_MODES] = {
    [CODE_64] = {.guest = &x86_ir_guest, .process = live_process, .lift = lift_live_64, .writable = writable,
                 .read_code = fetch, .fetch = fetch, .mode = CODE_64},
    [CODE_32] = {.guest = &x86_ir_guest, .process = live_process, .lift = lift_live_32, .writable = writable,
                 .read_code = fetch, .fetch = fetch, .mode = CODE_32},
};

static WasmAotLiftOps cross_live_lift_ops(const CrossGuest *guest) {
    return (WasmAotLiftOps){
        .guest = guest->ir,
        .process = live_process,
        .lift = lift_cross_cut,
        .read_code = fetch,
        .writable = writable,
        .align_mask = (1u << guest->align_shift) - 1u,
        .pc_tags = guest->pc_tags,
    };
}

static int live_aot_run(WasmThread *t, uint32_t fn, int fuel, int *ran, int fault_out[2], uint64_t *fault_addr_out) {
    WasmProcess *self = t->process;
    int a64 = is_cross(self), mode = thread_mode(t);
    WasmCode *code = &self->code[mode];
    prepare_context(t, a64 ? wasm_cross_cpu_state(t->cross) : (void *)&t->s);
    give_tables(t, 1);
    t->aot_ctx.pc_delta = 0;
    if (aot.stats && tls_worker_id == 0) ++aot.calls;
    if (fn < worker.jit_slots && self == worker.first && worker.jit_dispatch[fn] != UINT32_MAX)
        ++worker.jit_dispatch[fn];
    aot_running = self;
    aot_running_thread = t;
#ifdef __wasm_atomics__
    SpaceMmGuard mm_g = space_mm_lock(&t->task, KSYS_LOCK_MM_READ);
    if (!t->aot_ctx_valid || t->aot_ctx_gen != proc_ctx_gen(self)) {
        prepare_context(t, a64 ? wasm_cross_cpu_state(t->cross) : (void *)&t->s);
        give_tables(t, 1);
    }
    t->aot_ctx.fuel = fuel;
    wasm_aot_call(fn, &t->aot_ctx, fuel);
    space_mm_unlock(&t->task, mm_g);
#else
    t->aot_ctx.fuel = fuel;
    wasm_aot_call(fn, &t->aot_ctx, fuel);
#endif
    aot_running = NULL;
    aot_running_thread = NULL;
    int used = fuel - t->aot_ctx.fuel;
    *ran = used > 0 ? used : 1;
    t->compiled_blocks += (uint64_t)*ran;
    atomic_fetch_add_explicit(&aot.blocks, (uint64_t)*ran, memory_order_relaxed);
    aot_name_jump(t);
    IrExit exit;
    uint64_t cur_pc = a64 ? wasm_cross_pc(t->cross) : t->s.rip;
    ir_wasm_exit(&t->aot_ctx, cur_pc, &exit);
    if (aot_leaves_to_interpreter(t, &exit)) return AOT_INTERPRET;
    if (tls_worker_id == 0 && thread_mode(t) == mode && exit.kind == IR_EXIT_JUMP && t->aot_ctx.fuel > 0 &&
        wasm_aot_jumps_lookup(&code->live_jumps, cur_pc) != 0) {
        uint32_t cstride = code->live_aot.cross_stride ? code->live_aot.cross_stride : WASM_AOT_CROSS_TRIGGER;
        if (++code->live_aot.cross_exits >= cstride &&
            wasm_aot_jumps_live(&code->live_jumps) <= WASM_AOT_SUPER_MAX_BLOCKS) {
            WasmAotLiftOps ops = a64 ? cross_live_lift_ops(process_cross(self)) : x86_live_lift_ops[mode];
            wasm_aot_live_consolidate(&code->live_jumps, &code->live_aot, &worker.live_gcache, self, &ops, &aot.loaded);
        }
    }
    if (a64) return wasm_cross_exit(t->cross, &exit, fault_out, fault_addr_out);
    return exit.kind == IR_EXIT_JUMP ? X86_EXIT_MISS : x86_cpu_exit(&t->s, &exit);
}

WASM_IMPORT("native_wasm_load") uint32_t native_wasm_load_import(uint32_t proc, const void *bytes, uint32_t size);
WASM_IMPORT("native_wasm_run") int32_t native_wasm_run_import(uint32_t proc, uint32_t tid);
WASM_IMPORT("native_wasm_resume") void native_wasm_resume_import(uint32_t proc, uint32_t tid, int64_t ret_value);
WASM_IMPORT("native_wasm_drop") void native_wasm_drop_import(uint32_t proc);

// aot_function for the block the thread goes on at.
static uint32_t thread_aot_function(WasmThread *t, uint64_t pc, int compat, uint64_t *delta, int *awaited) {
    WasmProcess *self = t->process;
    const uint64_t key = pc | (uint64_t)compat << 63, as_of = aot_as_of(self);
    t->looked_up_as_of = atomic_load(&aot.generation);
    const uint32_t slot = (uint32_t)((pc * UINT64_C(0x9e3779b97f4a7c15)) >> 32) % UNHELD_SLOTS;
    if (t->unheld[slot].pc == key && t->unheld[slot].as_of == as_of) {
        *awaited = t->unheld[slot].awaited;
        return 0;
    }
    void *held = wasm_memory_hold(&self->process); // before aot_mt_lock, as a lift takes them
    uint32_t function = aot_function(self, pc, compat, delta, awaited);
    wasm_memory_release(held);
    // Memory that comes as it is touched gets its blocks as it does: nothing is known of it for good.
    if (!function && !self->space.memory.lazy && !tls_lazy_pending) {
        t->unheld[slot].pc = key;
        t->unheld[slot].as_of = as_of;
        t->unheld[slot].awaited = *awaited;
    }
    return function;
}

static KernelSliceEnd run_slice_on(void *context, KernelSchedThread *thread) {
    (void)context;
    WasmThread *t = (WasmThread *)thread;
    WasmProcess *self = t->process;
    kernel_current = &t->task;
    if (self->native_wasm) {
        if (t->task.exiting || atomic_load_explicit(&worker.finished, memory_order_acquire)) {
            int code = atomic_load_explicit(&worker.finished, memory_order_acquire) ? (worker.status & 0xff) : 128;
            KernelSliceEnd slice = end_thread(t, code);
            kernel_current = NULL;
            return slice;
        }
        self->native_wasm_slice_began = self->native_wasm_clock_read = kernel_clock_monotonic_ns();
        if (t->parked) {
            t->task.regs = &t->regs;
            GuestSyscallResult r = linux_aarch64_syscall(&t->task, &t->call);
            if (r.value == KERNEL_PARK && !r.exited) {
                t->task.regs = NULL;
                kernel_lock_release(&t->task);
                kernel_current = NULL;
                return KERNEL_SLICE_PARKED;
            }
            t->parked = 0;
            t->native_wasm_restart = 0;
            t->native_wasm_ret = r.value;
            if (!r.exited) (void)kernel_syscall_exit(&t->task, t->call.number, r.value);
            t->task.regs = NULL;
            kernel_lock_release(&t->task);
            if (r.exited || t->task.exiting || worker.finished) {
                int code = r.exited ? ((int)r.value & 0xff) : (worker.finished ? (worker.status & 0xff) : 128);
                if (!worker.finished && self->live_threads == 1 &&
                    kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) {
                    kernel_lock_acquire(&t->task, KSYS_LOCK_SIGNAL);
                    kernel_process_end_request(&self->process, (code & 0xff) << 8);
                    kernel_process_end_apply(&self->process);
                    kernel_lock_release(&t->task);
                }
                KernelSliceEnd slice = end_thread(t, code & 0xff);
                kernel_current = NULL;
                return slice;
            }
            int64_t resume_val = t->native_wasm_restart ? -512LL /* ERESTARTSYS */ : t->native_wasm_ret;
            t->native_wasm_restart = 0;
            native_wasm_resume_import((uint32_t)(uintptr_t)self, (uint32_t)t->task.tid, resume_val);
        }
#ifdef __wasm_atomics__
        // Its frames, unwound or parked, and what the JavaScript keeps of it (vmia.mjs on worker 0,
        // mt_worker.mjs on the others) are in the instance of the worker that first ran it: it
        // runs on there. Its process's other threads still run on any.
        if (!t->sched.pinned) kernel_sched_pin(&t->sched, tls_worker_id);
#endif
        int32_t code = native_wasm_run_import((uint32_t)(uintptr_t)self, (uint32_t)t->task.tid);
        if (code == -1) {
            kernel_current = NULL;
            return KERNEL_SLICE_PARKED;
        }
        t->parked = 0;
        if (code == -2) {
            kernel_current = NULL;
            return KERNEL_SLICE_YIELD;
        }
        kernel_lock_release(&t->task);
        if (self->live_threads == 1 && kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) {
            kernel_lock_acquire(&t->task, KSYS_LOCK_SIGNAL);
            kernel_process_end_request(&self->process, (code & 0xff) << 8);
            kernel_process_end_apply(&self->process);
            kernel_lock_release(&t->task);
        }
        KernelSliceEnd slice = end_thread(t, code & 0xff);
        kernel_current = NULL;
        return slice;
    }
    if (tls_lazy_pending) {
        kernel_current = NULL;
        return KERNEL_SLICE_YIELD;
    }
    t->io_seq_seen = atomic_load_explicit(&worker.io_seq, memory_order_acquire);
    if (t->io_parked) {
        t->io_parked = 0;
        if (t->lazy_retry && t->parked) kernel_park_settle(&t->task);
        else kernel_park_done(&t->task);
    }
    int end = -1;
    if (t->lazy_retry) {
        t->lazy_retry = 0;
        end = system_call(t);
    } else if (t->parked) {
        end = system_call(t);
    } else if (t->held || wasm_host_kicked(&t->host) || t->task.exiting) end = safe_point(t, NULL, 0);
    // GuestPaged marks unmaterialized lazy chunks with GUEST_WINDOW_PAGE_LAZY (load[c]=store[c]=0),
    // so hot/filled chunks stay on the direct-table & AOT fast path even while cold chunks remain on COS.
    const IrMemory memory = {self, 0, 0, memory_read, memory_write, &self->space.paged.view};
    uint32_t wid = tls_worker_id < MAX_WASM_WORKERS ? tls_worker_id : 0;
    for (int blocks = 0; end < 0 && blocks < SLICE_BLOCKS && !atomic_load_explicit(&worker.finished, memory_order_acquire) && !tls_lazy_pending; ++blocks) {
        if (atomic_load_explicit(&worker.preempt[wid], memory_order_relaxed)) {
            atomic_store_explicit(&worker.preempt[wid], 0, memory_order_relaxed);
            break;
        }
        // In guest code from here to wasm_guest_leave: a fork of another thread of the process waits
        // for it to leave, and it waits here for such a fork to end, before it reads the generation
        // its translations are checked against (fork_quiesce).
        wasm_guest_enter(&self->quiesce);
        int a64 = is_cross(self);
        int compat = a64 ? 0 : (t->s.compat != 0);
        if (compat) t->s.rip = (uint32_t)t->s.rip;
        uint64_t cur_pc = a64 ? wasm_cross_pc(t->cross) : t->s.rip;
        int a64_fault[2] = {0, 0};
        uint64_t a64_fault_addr = 0;
        uint64_t aot_delta = 0;
        uint32_t function = 0;
        int awaited = 0; // an image has the block, and its module is on its way
        if (!a64 && aot.image_count && !aot.off) {
            function = thread_aot_function(t, cur_pc, compat, &aot_delta, &awaited);
        }
        if (tls_lazy_pending) {
            wasm_guest_leave(&self->quiesce);
            break;
        }
        int kind = AOT_INTERPRET;
        const int entered = live_enter();
        if (function) {
            int ran = 1;
            kind = aot_run(t, function, aot_delta, entered, SLICE_BLOCKS - blocks, &ran);
            live_leave(entered);
            ++t->compiled_runs;
            blocks += ran > 0 ? ran - 1 : 0;
            if (tls_lazy_pending) {
                wasm_guest_leave(&self->quiesce);
                if (kind == X86_EXIT_SYSCALL) {
                    save_regs(t);
                    call_from_regs(t);
                    t->lazy_retry = 1;
                }
                break;
            }
        } else if (entered) {
            const WasmAotJumps *live = &self->code[compat].live_jumps;
            uint32_t live_fn = 0;
            if (tls_worker_id == 0) {
                live_fn = wasm_aot_jumps_lookup(live, cur_pc);
                if (!live_fn && worker.deferred && !a64)
                    live_fn = jit_on_miss(self, cur_pc, compat);
            }
#ifdef __wasm_atomics__
            else live_fn = wasm_aot_jumps_lookup_mt(live, cur_pc);
#endif
            if (live_fn) {
                int ran = 1;
                kind = live_aot_run(t, live_fn, WASM_AOT_SLICE_BLOCKS, &ran, a64_fault, &a64_fault_addr);
                ++t->compiled_runs;
                blocks += ran > 0 ? (ran < SLICE_BLOCKS ? ran - 1 : SLICE_BLOCKS - 1) : 0;
            }
            live_leave(entered);
            if (live_fn && tls_lazy_pending) {
                wasm_guest_leave(&self->quiesce);
                if (kind == X86_EXIT_SYSCALL || (a64 && kind == WASM_CROSS_SYSCALL)) {
                    save_regs(t);
                    call_from_regs(t);
                    t->lazy_retry = 1;
                }
                break;
            }
        }
        if (t->aot_ctx.spun) {
            t->aot_ctx.spun = 0;
            kernel_sched_give_up(&t->sched);
        }
        if (kind == AOT_INTERPRET) {
            compat = a64 ? 0 : (t->s.compat != 0);
            if (compat) t->s.rip = (uint32_t)t->s.rip;
            uint64_t pc = a64 ? wasm_cross_pc(t->cross) : t->s.rip;
            IrCache *cache = thread_cache();
            const IrInterpCode *code = block_at(self, cache, pc, compat);
            if (!code) {
                wasm_guest_leave(&self->quiesce);
                if (tls_lazy_pending) break;
                fprintf(stderr, "vmia: no memory for the interpreter's block at %#llx\n", (unsigned long long)pc);
                abort();
            }
            uint64_t gen = atomic_load_explicit(&self->generation, memory_order_acquire);
            // The links lead into blocks of the cache that gave `code` (not another worker's), made
            // for this process, ISA and mode, as the AOT images were (aot.generation).
            ir_cache_links(&t->interp, cache, self->serial, gen,
                           ((uint64_t)aot.generation << 2) | ((uint64_t)a64 << 1) | (uint64_t)compat);
            if (!ir_interp_linked(&t->interp, pc, code)) {
                if (!writable(self, pc, code->block->len)) {
                    int ro = 1;
                    for (uint32_t r = 1; r < code->block->nranges; ++r)
                        if (writable(self, code->block->ranges[r].pc, code->block->ranges[r].len)) {
                            ro = 0;
                            break;
                        }
                    if (ro && !code->block->native_fn) ir_interp_link(&t->interp, pc, code);
                }
            }
            int chain_fuel = SLICE_BLOCKS - blocks;
#ifdef __wasm_atomics__
            if (chain_fuel > 2048) chain_fuel = 2048;
#endif
            if (__builtin_expect(!a64 && !compat && self->has_ifunc_resolvers, 0)) {
                if (t->ifunc_ret_pc && pc == t->ifunc_ret_pc) {
                    uint64_t target = t->s.gpr[0];
                    uint8_t kind_resolved = t->ifunc_kind;
                    t->ifunc_ret_pc = 0;
                    t->ifunc_kind = 0;
                    aot_mt_lock();
                    record_resolved_ifunc(self, target, kind_resolved);
                    aot_mt_unlock();
                } else if (!t->ifunc_ret_pc) {
                    uint8_t found_kind = 0;
                    aot_mt_lock();
                    AotMapping *im = mapping_at(self, pc, 0);
                    if (im && im->ifunc_count) {
                        uint32_t off = (uint32_t)(pc - im->key.start);
                        for (unsigned k = 0; k < im->ifunc_count; ++k) {
                            if (im->ifunc_resolvers[k].off == off) {
                                found_kind = im->ifunc_resolvers[k].native_fn;
                                break;
                            }
                        }
                    }
                    aot_mt_unlock();
                    if (found_kind) {
                        uint64_t ret_pc = 0;
                        SpaceMmGuard mm_lk = space_mm_lock(&t->task, KSYS_LOCK_MM_READ);
                        int ok = guest_copy_in(&self->space.memory, t->s.gpr[4], &ret_pc, 8) == 0;
                        space_mm_unlock(&t->task, mm_lk);
                        if (ok && ret_pc) {
                            t->ifunc_ret_pc = ret_pc;
                            t->ifunc_kind = found_kind;
                        }
                    }
                }
                if (t->ifunc_ret_pc) chain_fuel = 1;
            }
            // What is interpreted on any worker is counted; of the other ISA's only here (mt_jit_drain_requests).
            int live_eligible = live_jit() && (tls_worker_id == 0 || !a64);
            if (live_eligible && chain_fuel > WASM_AOT_CHAIN)
                chain_fuel = WASM_AOT_CHAIN;
            uint64_t path[WASM_AOT_CHAIN];
            IrExit exit;
            int ran = 1;
            SpaceMmGuard interp_mm = space_mm_lock(&t->task, KSYS_LOCK_MM_READ);
            uint64_t cur_gen = proc_ctx_gen(self);
            if (t->interp.tlb_gen != cur_gen) {
                ir_interp_invalidate(&t->interp);
                t->interp.tlb_gen = cur_gen;
            }
            kind = ir_interp_exec_chain(&t->interp, code, a64 ? wasm_cross_cpu_state(t->cross) : (void *)&t->s,
                                        &memory, &exit, chain_fuel, &ran, live_eligible ? path : NULL);
            space_mm_unlock(&t->task, interp_mm);
            if (live_eligible && !kind) {
                WasmCode *made = &self->code[compat]; // the mode `path` ran in, whatever it left to
                uint64_t hit_serial = cache_owner(self, compat) ^ ((uint64_t)made->live_jumps.alloc_gen << 24);
                wasm_aot_record_path(&worker.live_hits, hit_serial, path, ran, &exit);
                int action = wasm_aot_visit(&made->live_aot, &worker.live_hits, hit_serial, pc, a64 ? process_cross(self)->align_shift : 0u, ran,
                                            awaited);
#ifdef __wasm_atomics__
                if (action != WASM_JIT_WAIT && tls_worker_id != 0) {
                    if (!ask_home_for_code(self, pc, compat, action == WASM_JIT_FLUSH))
                        wasm_aot_hit_unasked(&worker.live_hits, hit_serial, pc, 0);
                } else
#endif
                if (action != WASM_JIT_WAIT) {
                    WasmAotLiftOps ops = a64 ? cross_live_lift_ops(process_cross(self)) : x86_live_lift_ops[compat];
                    wasm_aot_live_compile_hot(&made->live_jumps, &made->live_aot, &worker.live_gcache, self, &ops,
                                              &worker.live_hits, hit_serial, pc, action == WASM_JIT_FLUSH, awaited, &aot.loaded, NULL);
                }
            }
            if (!a64 && tls_worker_id == 0 && aot.record && kind == 0 && exit.kind == IR_EXIT_JUMP && ran == 1 &&
                code->block->term.kind == IR_TERM_JUMP_IND && code->block->term.hint != IR_HINT_RETURN) {
                aot_mt_lock();
                profile_ic(self, pc, exit.pc, compat);
                aot_mt_unlock();
            }
            atomic_fetch_add_explicit(&aot.misses, (uint64_t)(ran > 0 ? ran : 1), memory_order_relaxed);
            t->interpreted_blocks += ran > 0 ? (uint64_t)ran : 1;
            blocks += ran > 0 ? ran - 1 : 0;
            if (kind == 0 && !a64 && exit.kind == IR_EXIT_FAULT && exit.fault != IR_FAULT_GENERAL) {
                nommu_x86_page_fault(&self->space.memory, &exit);
                if (compat) exit.info = (uint32_t)exit.info; // 32-bit code's go on at 0
            }
            if (kind == 0) {
                kind = a64 ? wasm_cross_exit(t->cross, &exit, a64_fault, &a64_fault_addr)
                           : (exit.kind == IR_EXIT_JUMP ? X86_EXIT_MISS : x86_cpu_exit(&t->s, &exit));
            }
            if (tls_lazy_pending) {
                wasm_guest_leave(&self->quiesce);
                if (kind == X86_EXIT_SYSCALL || (a64 && kind == WASM_CROSS_SYSCALL)) {
                    save_regs(t);
                    call_from_regs(t);
                    t->lazy_retry = 1;
                }
                break;
            }
        }
        wasm_guest_leave(&self->quiesce);
        if (a64) {
            if (kind == WASM_CROSS_SYSCALL) {
                save_regs(t);
                call_from_regs(t);
                end = system_call(t);
            } else if (kind == WASM_CROSS_TRAP) {
                end = safe_point(t, a64_fault, a64_fault_addr);
            } else if (kind < 0) {
                fprintf(stderr, "vmia: no memory for the interpreter\n");
                abort();
            }
        } else if (kind == X86_EXIT_SYSCALL) {
            uint8_t op2[2] = {0};
            void *held = wasm_memory_hold(&self->process);
            if (t->s.rip >= 2 && guest_copy_in(&self->space.memory, t->s.rip - 2, op2, 2) == 0 &&
                op2[0] == 0xcd && op2[1] == 0x80) {
                t->s.gpr[X86_RAX] = (uint64_t)nommu_x86_compat_syscall(&t->s, &self->space.memory);
                wasm_memory_release(held);
            } else {
                wasm_memory_release(held);
                save_regs(t);
                call_from_regs(t);
                end = system_call(t);
            }
        } else if (kind == X86_EXIT_TRAP) {
            if (x86_cpu_fetch_faulted(&t->s)) x86_cpu_fetch_fault(&t->s, guest_memory_access_at(&self->space.memory, t->s.exit_info[2]));
            int fault[2] = {(int)t->s.exit_info[0], (int32_t)t->s.exit_info[1]};
            end = safe_point(t, fault, t->s.exit_info[2]);
        } else if (kind < 0) {
            fprintf(stderr, "vmia: no memory for the interpreter\n");
            abort();
        }
        if (end < 0 && wasm_host_kicked(&t->host)) end = safe_point(t, NULL, 0);
    }
    if (end < 0 && tls_lazy_pending) end = park_on_async_io(t);
    kernel_current = NULL;
    return end < 0 ? KERNEL_SLICE_YIELD : (KernelSliceEnd)end;
}

// The guest thread (0: none) whose slices run below a function of their own, so that a profiler of
// the host's tells what they do from what the other threads' do, on whichever worker they run: chosen
// while the guest runs (as `vmia_threads` lists them).
// Its process's mappings go to stderr once, as /proc/PID/maps has them: what the addresses are of.
static _Atomic int32_t watched_thread, watched_maps;
WASM_EXPORT("vmia_watch_thread") void vmia_watch_thread(int32_t tid) {
    atomic_store(&watched_maps, tid != 0);
    atomic_store(&watched_thread, tid);
}

__attribute__((noinline)) static KernelSliceEnd watched_slice(void *context, KernelSchedThread *thread) {
    if (atomic_exchange(&watched_maps, 0)) {
        char *text = NULL;
        size_t length = 0;
        if (!kernel_procfs_private(thread->task->process, 1, &text, &length))
            fprintf(stderr, "vmia: the mappings of process %d:\n%.*s\n", thread->task->process->pid, (int)length, text);
        free(text);
    }
    KernelSliceEnd end = run_slice_on(context, thread);
    __asm__ volatile("" ::: "memory"); // no tail call: the profiler looks for this frame
    return end;
}

// Worker 0 reads the jump tables without their lock while it runs a slice: an entries array let go
// of meanwhile waits for the slice's end (wasm_aot_live_enter, refactor/39-aot.md section 10.14).
// And every worker says that it is in one: what it may still use of what is replaced meanwhile is let
// go of after it (host/wasm/slices.h).
static KernelSliceEnd run_slice(void *context, KernelSchedThread *thread) {
    uint32_t wid = tls_worker_id < MAX_WASM_WORKERS ? tls_worker_id : 0;
    wasm_slice_begin(wid);
    if (!wid) wasm_aot_live_enter(&worker.live_gcache);
    KernelSliceEnd end = thread->task->tid == atomic_load_explicit(&watched_thread, memory_order_relaxed)
                             ? watched_slice(context, thread) : run_slice_on(context, thread);
    if (!wid) wasm_aot_live_leave(&worker.live_gcache);
    tls_parked_native = end == KERNEL_SLICE_PARKED && thread->task->park.native_count;
    wasm_slice_end(wid);
    return end;
}

// Between two slices of the first worker: takes back what no slice uses any more.
static void take_back(void) {
    wasm_memory_take_back();
    if (!wasm_grace_waits(&aot.grace)) return;
    aot_mt_lock();
    aot_leaving_collect();
    aot_mt_unlock();
}

// ---- What the host asks of the worker (host/wasm/host_system.h) --------------------------------

static WasmHostThread *host_thread_of(KernelTask *task) { return &thread_of(task)->host; }

// The default action of a signal on the first process, whose end is the instance's: killed by it
// (a stop is not one this host carries out: the instance goes on).
static void default_action(int signal) {
    static const int stops[] = {19, 20, 21, 22};
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; ++i)
        if (signal == stops[i]) return;
    finish(128 + signal);
}

static int end_alone(KernelProcess *process, int signal) {
    return kernel_inprocess_end_signal(&worker.inprocess, process, signal);
}

static const WasmHostWorker host_worker = {
    .thread_of = host_thread_of, .default_action = default_action, .end_alone = end_alone,
};

// The scheduler's host: the embedder's event loop waits, not this (instance_step returns instead);
// it only looks at the relay's streams the parked calls wait on.
#ifndef __wasm_atomics__
static void sched_idle(void *context, const KernelSchedNative *natives, size_t count, int64_t deadline_ns) {
    (void)context, (void)deadline_ns;
    wasm_net_look(natives, count);
}
#endif

// Whether a parked call's socket is ready now (instance_step, when no thread could run).
static int sockets_moved(void) {
    size_t count;
    const KernelSchedNative *natives = kernel_sched_natives(&worker.sched, &count);
    return count && wasm_net_look(natives, count) > 0;
}

#ifdef __wasm_atomics__
static void wasm_kick_worker(void *ctx, uint32_t worker_id) {
    (void)ctx;
    if (worker_id < MAX_WASM_WORKERS)
        atomic_store_explicit(&worker.preempt[worker_id], 1, memory_order_release);
}
#endif

// What each guest thread does, on stderr: the state, where it is, and the call it waits in with
// what ends the wait. For an instance that does not go on; it changes nothing.
static void show_thread(void *context, const KernelSchedThread *sched) {
    static const char *const states[] = {"runnable", "running", "parked", "held"};
    const WasmThread *t = thread_of(sched->task);
    const KernelPark *park = &sched->task->park;
    const int64_t now = *(const int64_t *)context;
    char wait[160] = "";
    if (sched->state == KERNEL_THREAD_PARKED || t->parked) {
        unsigned category;
        const char *name = linux_syscall_name(t->process->process.machine, t->call.number, &category);
        snprintf(wait, sizeof wait, " %s(%#llx,%#llx,%#llx,%#llx) waits %zu host %zu signaled %d", name,
                 (unsigned long long)t->call.args[0], (unsigned long long)t->call.args[1],
                 (unsigned long long)t->call.args[2], (unsigned long long)t->call.args[3], park->wait_count,
                 park->native_count, park->ready ? (int)atomic_load(&park->blocker.signaled) : -1);
    }
    fprintf(stderr, "%d/%d %-15s %s worker %u pin %u at %#llx cpu %llu ms%s", sched->task->process->pid, sched->task->tid,
            sched->task->comm, states[sched->state], sched->worker_id, sched->pinned, (unsigned long long)t->s.rip,
            (unsigned long long)(sched->cpu_ns / 1000000), wait);
    if (sched->state == KERNEL_THREAD_PARKED && park->deadline_ns >= 0)
        fprintf(stderr, " until %lld ms", (long long)((park->deadline_ns - now) / 1000000));
    if (sched->state == KERNEL_THREAD_PARKED && park->wait_word)
        fprintf(stderr, " word %u seen %u", atomic_load(park->word), park->word_seen);
    fprintf(stderr, " runs %llu blocks %llu interpreted %llu\n", (unsigned long long)t->compiled_runs,
            (unsigned long long)t->compiled_blocks, (unsigned long long)t->interpreted_blocks);
}

WASM_EXPORT("vmia_threads") void vmia_threads(void) {
    int64_t now = kernel_clock_monotonic_ns();
    int locked = kernel_sched_show(&worker.sched, show_thread, &now);
    fprintf(stderr, "threads %zu running %zu runnable %zu poller %d%s\n", worker.sched.threads, worker.sched.running,
            atomic_load(&worker.sched.runnable_count), worker.sched.poller_active, locked ? "" : " (the lock was held)");
}

static const KernelSchedHost sched_host = {
#ifdef __wasm_atomics__
    .caps = {.can_block = 0, .shared_memory = 1},
    .idle = NULL,
    .kick_worker = wasm_kick_worker,
#else
    .caps = {0},
    .idle = sched_idle,
#endif
};

static int64_t process_id(void) { return kernel_current ? kernel_current->process->pid : 1; }
static int64_t parent_process_id(void) {
    int32_t parent = kernel_ptable_parent(&worker.instance.processes, (int32_t)process_id());
    return parent < 0 ? 0 : parent;
}

// ---- Native WASM guest execution (source-compiled wasm32-freestanding -> VMIA core/) --------------

static int is_native_wasm_bytes(const KernelFileBytes *b) {
    return b && b->size >= 4 && b->data[0] == 0x00 && b->data[1] == 'a' && b->data[2] == 's' && b->data[3] == 'm';
}

static int wasm_prepare_program(void *context, KernelFiles *files, KernelProgram *program) {
    (void)context;
    if (is_native_wasm_bytes(&program->exec.contents)) {
        program->machine = GUEST_AARCH64;
        return 0;
    }
    const KernelTask *task = kernel_current;
    return kernel_program_prepare(files, kernel_program_machine(task ? task->process : &worker.first->process, &program->exec),
                                  program);
}

static int native_wasm_ensure_mapped(WasmProcess *self, uint64_t need_bytes) {
    if (need_bytes <= WASM_SPACE_LOW) return 0;
    if (need_bytes > WASM_SPACE_BYTES) return -LINUX_ENOMEM;
    uint64_t aligned = (need_bytes + (WASM_CHUNK_BYTES - 1u)) & ~(uint64_t)(WASM_CHUNK_BYTES - 1u);
    if (aligned > WASM_SPACE_BYTES) return -LINUX_ENOMEM;
    if (aligned <= self->native_wasm_mem_bytes) return 0;
    uint64_t start = self->native_wasm_mem_bytes ? self->native_wasm_mem_bytes : WASM_SPACE_LOW;
    uint64_t len = aligned - start;
    const uint64_t map_args[6] = {start, len, 3 /* PROT_READ|PROT_WRITE */, 0x32 /* PRIVATE|FIXED|ANON */,
                                  (uint64_t)-1, 0};
    MmSpace view = wasm_space_view(&self->space);
    int64_t mapped = mm_map(&view, map_args, NULL);
    if (mapped < 0) return (int)mapped;
    self->native_wasm_mem_bytes = aligned;
    return 0;
}

// The guest's threads look their mirror up beside each other and beside the system calls that change
// the address space. Under the locks the caller holds already (an execve loads its program), or
// else those of `cls`; returns whether it took them.
static int native_wasm_lock_space(WasmProcess *self, KernelTask *holder, KernelLockClass cls) {
    const KernelTask *current = kernel_current;
    if (current && current->process == &self->process && current->locks_held) return 0;
    *holder = (KernelTask){.process = &self->process};
    kernel_lock_acquire(holder, cls);
    return 1;
}

static int native_wasm_grow(WasmProcess *self, uint64_t need) {
    KernelTask holder;
    int locked = native_wasm_lock_space(self, &holder, KSYS_LOCK_MM_WRITE);
    int error = native_wasm_ensure_mapped(self, need);
    if (locked) kernel_lock_release(&holder);
    return error;
}

WASM_EXPORT("vmia_native_wasm_map")
uint32_t vmia_native_wasm_map(uint32_t proc, uint32_t bytes) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm || bytes == 0) return 0;
    uint64_t need = ((uint64_t)bytes + WASM_CHUNK_BYTES - 1u) & ~((uint64_t)WASM_CHUNK_BYTES - 1u);
    if (need > WASM_SPACE_BYTES) need = WASM_SPACE_BYTES;
    return native_wasm_grow(self, need) == 0;
}

WASM_EXPORT("vmia_native_wasm_chunk")
uint32_t vmia_native_wasm_chunk(uint32_t proc, uint32_t chunk) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm || chunk == 0 || chunk >= (uint32_t)(WASM_SPACE_BYTES >> WASM_CHUNK_SHIFT))
        return 0;
    uint64_t need = ((uint64_t)chunk + 1u) << WASM_CHUNK_SHIFT;
    if (need > atomic_load_explicit(&self->native_wasm_mem_bytes, memory_order_acquire) && native_wasm_grow(self, need) < 0) return 0;
    uint64_t addr = (uint64_t)chunk << WASM_CHUNK_SHIFT;
    void *data = NULL;
    KernelTask holder;
    int locked = native_wasm_lock_space(self, &holder, KSYS_LOCK_MM_READ);
    if (guest_memory_prefix(&self->space.memory, (GuestAddress){addr}, WASM_CHUNK_BYTES, GUEST_WRITE) == WASM_CHUNK_BYTES &&
        guest_memory_ready(&self->space.memory, addr, WASM_CHUNK_BYTES) >= 0)
        data = guest_memory_data(&self->space.memory, addr);
    if (locked) kernel_lock_release(&holder);
    return (uint32_t)(uintptr_t)data;
}

static GuestAbi native_wasm_abi_storage;
static int native_wasm_abi_ready = 0;

static uint64_t native_wasm_zero_u64(const GuestContext *regs) { (void)regs; return 0; }
static void native_wasm_noop_sp(GuestContext *regs, uint64_t sp) { (void)regs; (void)sp; }
static int64_t native_wasm_syscall_value(const GuestContext *regs) {
    (void)regs;
    return kernel_current ? thread_of(kernel_current)->native_wasm_ret : 0;
}
static void native_wasm_syscall_return(GuestContext *regs, int64_t value) {
    (void)regs;
    if (kernel_current) thread_of(kernel_current)->native_wasm_ret = value;
}
static int native_wasm_signal_frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                                        uint64_t *mask, LinuxStackT *altstack) {
    (void)memory; (void)layout; (void)regs; (void)mask; (void)altstack;
    return -LINUX_ENOSYS;
}

static void native_wasm_syscall_restart(GuestContext *regs, uint64_t number) {
    (void)regs;
    (void)number;
    if (kernel_current) {
        thread_of(kernel_current)->native_wasm_restart = 1;
    }
}

static int native_wasm_signal_frame_push(const GuestMemory *memory, GuestContext *regs,
                                         const KernelSignalDelivery *delivery) {
    (void)memory;
    (void)regs;
    if (!kernel_current) return -LINUX_EFAULT;
    WasmThread *t = thread_of(kernel_current);
    if (t->native_wasm_sig_top >= 32) return -LINUX_EFAULT;
    t->native_wasm_sigs[t->native_wasm_sig_top++] = (NativeWasmSignal){
        .signal = delivery->signal,
        .handler = (uint32_t)delivery->action.handler,
        .flags = (uint32_t)delivery->action.flags,
        .si_errno = delivery->info.ssi_errno,
        .si_code = delivery->info.ssi_code,
        .si_pid = delivery->info.ssi_pid,
        .si_uid = delivery->info.ssi_uid,
        ._pad = 0,
        .saved_mask = delivery->saved_mask,
    };
    return 0;
}

static GuestContext *native_wasm_context_save(const GuestContext *regs) { (void)regs; return NULL; }
static void native_wasm_context_load(GuestContext *regs, const GuestContext *saved) { (void)regs; (void)saved; }
static void native_wasm_syscall_entry_view(GuestContext *regs) { (void)regs; }
static void native_wasm_syscall_rerun(GuestContext *regs, uint64_t number) { (void)regs; (void)number; }
static void native_wasm_ptrace_regs_get(const GuestContext *regs, const uint64_t *bases, int64_t syscall, void *out) {
    (void)regs; (void)bases; (void)syscall; (void)out;
}
static int native_wasm_ptrace_regs_set(GuestContext *regs, uint64_t *bases, int64_t *syscall, const void *in) {
    (void)regs; (void)bases; (void)syscall; (void)in; return -LINUX_EIO;
}
static void native_wasm_ptrace_fpregs_get(const GuestContext *regs, void *out) { (void)regs; (void)out; }
static int native_wasm_ptrace_fpregs_set(GuestContext *regs, const void *in) { (void)regs; (void)in; return -LINUX_EIO; }

static const GuestAbi *native_wasm_abi_get(void) {
    if (!native_wasm_abi_ready) {
        native_wasm_abi_storage = *cross_guest_aarch64.abi;
        native_wasm_abi_storage.program_counter = native_wasm_zero_u64;
        native_wasm_abi_storage.stack_pointer = native_wasm_zero_u64;
        native_wasm_abi_storage.set_stack_pointer = native_wasm_noop_sp;
        native_wasm_abi_storage.syscall_value = native_wasm_syscall_value;
        native_wasm_abi_storage.syscall_return = native_wasm_syscall_return;
        native_wasm_abi_storage.signal_frame_push = native_wasm_signal_frame_push;
        native_wasm_abi_storage.signal_frame_pop = native_wasm_signal_frame_pop;
        native_wasm_abi_storage.syscall_restart = native_wasm_syscall_restart;
        native_wasm_abi_storage.syscall_arguments = NULL;
        native_wasm_abi_storage.context_save = native_wasm_context_save;
        native_wasm_abi_storage.context_load = native_wasm_context_load;
        native_wasm_abi_storage.context_encode = NULL;
        native_wasm_abi_storage.context_decode = NULL;
        native_wasm_abi_storage.ptrace_regs_bytes = 0;
        native_wasm_abi_storage.ptrace_fpregs_bytes = 0;
        native_wasm_abi_storage.ptrace_regs_get = native_wasm_ptrace_regs_get;
        native_wasm_abi_storage.ptrace_regs_set = native_wasm_ptrace_regs_set;
        native_wasm_abi_storage.ptrace_fpregs_get = native_wasm_ptrace_fpregs_get;
        native_wasm_abi_storage.ptrace_fpregs_set = native_wasm_ptrace_fpregs_set;
        native_wasm_abi_storage.syscall_entry_view = native_wasm_syscall_entry_view;
        native_wasm_abi_storage.syscall_rerun = native_wasm_syscall_rerun;
        native_wasm_abi_ready = 1;
    }
    return &native_wasm_abi_storage;
}

WASM_EXPORT("vmia_native_wasm_arg_pack")
int32_t vmia_native_wasm_arg_pack(uint32_t proc, uint32_t which, uint8_t *buf, uint32_t cap) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm || !buf || cap == 0) return -1;
    char *const *vec = (which == 0) ? self->program.exec.argv : self->program.exec.envp;
    size_t count = (which == 0) ? self->program.exec.argc : self->program.exec.envc;
    if (!vec || count == 0) return 0;
    uint32_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        const char *s = vec[i];
        if (!s) continue;
        size_t len = strlen(s) + 1;
        if (pos + len > cap) break;
        memcpy(buf + pos, s, len);
        pos += (uint32_t)len;
    }
    return (int32_t)pos;
}

WASM_EXPORT("vmia_native_wasm_pop_signal")
int32_t vmia_native_wasm_pop_signal(uint32_t proc, NativeWasmSignal *out) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm || !out) return 0;
    WasmThread *t = (kernel_current && kernel_current->process == &self->process)
                        ? thread_of(kernel_current) : &self->main_thread;
    if (t->native_wasm_sig_top == 0) return 0;
    /* LIFO pop matches Linux signal-frame nesting so saved_mask restores in exact reverse order. */
    *out = t->native_wasm_sigs[--t->native_wasm_sig_top];
    return 1;
}

WASM_EXPORT("vmia_native_wasm_set_shared")
void vmia_native_wasm_set_shared(uint32_t proc, int32_t shared) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (self && self->native_wasm) self->native_wasm_shared = shared ? 1 : 0;
}

WASM_EXPORT("vmia_native_wasm_get_thread_ctx")
int32_t vmia_native_wasm_get_thread_ctx(uint32_t proc, uint32_t tid, uint32_t *out6) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm || !out6) return -1;
    WasmThread *t = (kernel_current && kernel_current->process == &self->process &&
                     (uint32_t)kernel_current->tid == tid)
                        ? thread_of(kernel_current) : NULL;
    if (!t) return -1;
    out6[0] = t->native_wasm_fn;
    out6[1] = t->native_wasm_arg;
    out6[2] = t->native_wasm_sp;
    out6[3] = t->native_wasm_tp;
    out6[4] = t->native_wasm_async_base;
    out6[5] = (uint32_t)t->clear_child_tid;
    return 0;
}

static int32_t native_wasm_spawn_thread_impl(uint32_t proc, uint32_t clear_child_tid,
                                             uint32_t fn, uint32_t arg, uint32_t sp,
                                             uint32_t tp, uint32_t async_base) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm) return -LINUX_ENOSYS;
    WasmThread *parent = (kernel_current && kernel_current->process == &self->process)
                             ? thread_of(kernel_current) : &self->main_thread;
    KernelTask *task = &parent->task;
    KernelProcessTable *table = kernel_process_table(&self->process);
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    int32_t id = kernel_ptable_add_thread(table, self->process.pid, task->tid, 0);
    if (id < 0) {
        kernel_lock_release(task);
        return id;
    }
    int error = kernel_ptable_establish_cred(table, id, kernel_task_cred(task));
    if (error) {
        kernel_ptable_remove_thread(table, id);
        kernel_lock_release(task);
        return error;
    }
    WasmThread *child = aligned_alloc(64, (sizeof(WasmThread) + 63) & ~(size_t)63);
    if (!child) {
        kernel_ptable_remove_thread(table, id);
        kernel_lock_release(task);
        return -LINUX_ENOMEM;
    }
    memset(child, 0, sizeof(*child));
    child->process = self;
    ir_interp_init(&child->interp);
    kernel_task_clone(&child->task, task, 1);
    int files_error = kernel_task_clone_files(&child->task, task, KERNEL_CLONE_FILES);
    if (files_error) {
        kernel_task_release(&child->task);
        ir_interp_destroy(&child->interp);
        free(child);
        kernel_ptable_remove_thread(table, id);
        kernel_lock_release(task);
        return files_error;
    }
    child->task.tid = id;
    child->clear_child_tid = clear_child_tid;
    child->native_wasm_fn = fn;
    child->native_wasm_arg = arg;
    child->native_wasm_sp = sp;
    child->native_wasm_tp = tp;
    child->native_wasm_async_base = async_base;
#ifdef __wasm_atomics__
    if (!self->native_wasm_shared) kernel_sched_pin(&child->sched, 0);
#endif
    ++self->live_threads;
    kernel_task_link(&child->task);
    kernel_ptable_set_host(table, id, 0, HOST_PROCESS);
    kernel_sched_add(&worker.sched, &child->sched, &child->task);
    kernel_lock_release(task);
    return id;
}

WASM_EXPORT("vmia_native_wasm_spawn_thread")
int32_t vmia_native_wasm_spawn_thread(uint32_t proc, uint32_t clear_child_tid) {
    return native_wasm_spawn_thread_impl(proc, clear_child_tid, 0, 0, 0, 0, 0);
}

WASM_EXPORT("vmia_native_wasm_spawn_thread_mt")
int32_t vmia_native_wasm_spawn_thread_mt(uint32_t proc, uint32_t clear_child_tid,
                                         uint32_t fn, uint32_t arg, uint32_t sp,
                                         uint32_t tp, uint32_t async_base) {
    return native_wasm_spawn_thread_impl(proc, clear_child_tid, fn, arg, sp, tp, async_base);
}

WASM_EXPORT("vmia_native_wasm_sigreturn")
int32_t vmia_native_wasm_sigreturn(uint32_t proc, uint64_t saved_mask) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm) return -1;
    WasmThread *t = (kernel_current && kernel_current->process == &self->process)
                        ? thread_of(kernel_current) : &self->main_thread;
    KernelTask *task = &t->task;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    (void)kernel_signal_swap_mask(task, saved_mask);
    /* Immediately deliver any pending signal unblocked by restoring saved_mask. */
    task->regs = &t->regs;
    kernel_signal_deliver(task);
    task->regs = NULL;
    kernel_lock_release(task);
    if (task->exiting || atomic_load_explicit(&worker.finished, memory_order_acquire)) {
        return atomic_load_explicit(&worker.finished, memory_order_acquire) ? (worker.status & 0xff) : 128;
    }
    return -1;
}

// Whether the native wasm guest's slice is over, asked at each of its system calls: the clock is
// read at a stride that keeps its reads about NATIVE_WASM_CLOCK_NS apart.
static int native_wasm_slice_over(WasmProcess *self) {
    if (self->native_wasm_clock_left > 1) {
        --self->native_wasm_clock_left;
        return 0;
    }
    int64_t now = kernel_clock_monotonic_ns();
    int64_t since = now - self->native_wasm_clock_read;
    uint32_t stride = self->native_wasm_clock_stride ? self->native_wasm_clock_stride : 1;
    if (since < NATIVE_WASM_CLOCK_NS / 2 && stride < NATIVE_WASM_CLOCK_STRIDE_MAX) stride *= 2;
    else if (since > NATIVE_WASM_CLOCK_NS && stride > 1) stride /= 2;
    self->native_wasm_clock_stride = self->native_wasm_clock_left = stride;
    self->native_wasm_clock_read = now;
    return now - self->native_wasm_slice_began >= NATIVE_WASM_SLICE_NS;
}

WASM_EXPORT("vmia_native_wasm_syscall")
int64_t vmia_native_wasm_syscall(uint32_t proc, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                 uint64_t a4, uint64_t a5, int32_t *action_out, uint32_t *child_out) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (action_out) *action_out = 0;
    if (child_out) *child_out = 0;
    if (!self || !self->native_wasm) return -LINUX_ENOSYS;
    WasmThread *t = (kernel_current && kernel_current->process == &self->process)
                        ? thread_of(kernel_current) : &self->main_thread;
    KernelTask *task = &t->task;
    uint32_t exec_gen = self->native_wasm_exec_gen;
    self->native_wasm_fork_child = NULL;
    t->native_wasm_restart = 0;
    task->regs = &t->regs;
    t->call = (GuestSyscall){.number = nr, .args = {a0, a1, a2, a3, a4, a5}, .regs = &t->regs};
    GuestSyscallResult result = linux_aarch64_syscall(task, &t->call);
    if (result.value == KERNEL_PARK && !result.exited) {
        task->regs = NULL;
        kernel_lock_release(task);
        t->parked = 1;
        if (self->native_wasm_exec_gen == exec_gen && action_out) *action_out = 2; // parked
        return 0;
    }
    t->parked = 0;
    t->native_wasm_ret = result.value;
    if (!result.exited && self->native_wasm) (void)kernel_syscall_exit(task, nr, result.value);
    task->regs = NULL;
    kernel_lock_release(task);
    if (self->native_wasm_exec_gen != exec_gen) {
        /* exec_replace dropped the old JS entry and freed action_out / child_out. */
        return 0;
    }
    int64_t out_val = t->native_wasm_restart ? -512LL /* ERESTARTSYS */ : t->native_wasm_ret;
    t->native_wasm_restart = 0;
    WasmProcess *fork_child = self->native_wasm_fork_child;
    self->native_wasm_fork_child = NULL;
    if (result.exited || task->exiting || worker.finished) {
        if (fork_child && result.value > 0 && !worker.finished) {
            /* Parent died on fork() return before JS could clone the child instance; terminate orphan cleanly. */
            KernelTask holder = {.process = &fork_child->process};
            kernel_lock_acquire(&holder, KSYS_LOCK_SIGNAL);
            kernel_process_end_request(&fork_child->process, 9 /* SIGKILL */);
            kernel_process_end_apply(&fork_child->process);
            kernel_lock_release(&holder);
        }
        if (action_out) *action_out = 1; // exited
        if (!result.exited) return worker.finished ? (worker.status & 0xff) : 128;
    } else if (fork_child && result.value > 0) {
        if (child_out) *child_out = (uint32_t)(uintptr_t)fork_child;
        if (action_out) *action_out = 3; // forked
    } else if (kernel_task_take_yield(task) || native_wasm_slice_over(self)) {
        if (action_out) *action_out = 4; // the slice is over: yield at the return
    }
    return out_val;
}

static _Atomic int32_t native_wasm_tid_seq = 10000;

WASM_EXPORT("vmia_native_wasm_thread_new")
uint32_t vmia_native_wasm_thread_new(uint32_t proc, uint32_t *tid_out) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm) return 0;
    WasmThread *child = aligned_alloc(64, (sizeof(WasmThread) + 63) & ~(size_t)63);
    if (!child) return 0;
    memset(child, 0, sizeof(*child));
    child->process = self;
    kernel_task_clone(&child->task, &self->main_thread.task, 1);
    int32_t tid = atomic_fetch_add_explicit(&native_wasm_tid_seq, 1, memory_order_relaxed);
    child->task.tid = tid;
    KernelTask holder = {.process = &self->process};
    kernel_lock_acquire(&holder, KSYS_LOCK_ALL);
    ++self->live_threads;
    kernel_task_link(&child->task);
    kernel_lock_release(&holder);
    if (tid_out) *tid_out = (uint32_t)tid;
    return (uint32_t)(uintptr_t)child;
}

WASM_EXPORT("vmia_native_wasm_syscall_on")
int64_t vmia_native_wasm_syscall_on(uint32_t proc, uint32_t thread_ptr, uint64_t nr, uint64_t a0, uint64_t a1,
                                    uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, int32_t *action_out) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    WasmThread *t = (WasmThread *)(uintptr_t)thread_ptr;
    if (action_out) *action_out = 0;
    if (!self || !self->native_wasm || !t || t->process != self) return -LINUX_ENOSYS;
    KernelTask *task = &t->task;
    KernelTask *prev_cur = kernel_current;
    kernel_current = task;
    wasm_loose_call_begin();
    task->regs = &t->regs;
    t->call = (GuestSyscall){.number = nr, .args = {a0, a1, a2, a3, a4, a5}, .regs = &t->regs};
    GuestSyscallResult result = linux_aarch64_syscall(task, &t->call);
    task->regs = NULL;
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS) end_process(task, (int)result.value & 0xff);
    wasm_loose_call_end();
    kernel_current = prev_cur;
    if (result.exited || task->exiting || atomic_load_explicit(&worker.finished, memory_order_acquire)) {
        if (action_out) *action_out = 1;
        if (!result.exited) return atomic_load_explicit(&worker.finished, memory_order_acquire) ? (worker.status & 0xff) : 128;
    }
    return result.value;
}

// The area of /dev/vmia-swap that descriptor `fd` is open on (kernel_swap_area), for JavaScript to move
// the bytes between the guest's memory and it (embed/js/swap.mjs).
WASM_EXPORT("vmia_native_wasm_swap_area")
int64_t vmia_native_wasm_swap_area(uint32_t proc, int32_t fd, int32_t writing) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    if (!self || !self->native_wasm) return 0;
    KernelTask holder = {.process = &self->process};
    kernel_lock_acquire(&holder, KSYS_LOCK_FILE);
    int64_t area = kernel_swap_area(&self->kernel_files, fd, writing);
    kernel_lock_release(&holder);
    return area;
}

WASM_EXPORT("vmia_native_wasm_thread_exit")
void vmia_native_wasm_thread_exit(uint32_t proc, uint32_t thread_ptr) {
    WasmProcess *self = (WasmProcess *)(uintptr_t)proc;
    WasmThread *t = (WasmThread *)(uintptr_t)thread_ptr;
    if (!self || !t || t->process != self || t == &self->main_thread) return;
    KernelTask *task = &t->task;
    KernelTask *prev_cur = kernel_current;
    kernel_current = task;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_exit(task);
    if (self->live_threads > 1) --self->live_threads;
    kernel_task_unlink(task);
    kernel_lock_release(task);
    kernel_current = prev_cur;
    kernel_task_release(task);
    free(t);
}

// ---- Programs -------------------------------------------------------------------------------------

static int install_program(WasmProcess *self, WasmThread *t) {
    if (is_native_wasm_bytes(&self->program.exec.contents)) {
        self->native_wasm = 1;
        self->native_wasm_mem_bytes = 0;
        t->native_wasm_sig_top = 0;
        t->native_wasm_restart = 0;
        t->native_wasm_ret = 0;
        self->native_wasm_fork_child = NULL;
#ifdef __wasm_atomics__
        kernel_sched_pin(&t->sched, 0);
#endif
        self->process.machine = GUEST_AARCH64;
        self->process.abi = native_wasm_abi_get();
        self->kernel_files.machine = GUEST_AARCH64;
        (void)kernel_signal_set_cpu(&self->process, wasm_cross_cpu_model());
        uint32_t mem_bytes = native_wasm_load_import((uint32_t)(uintptr_t)self, self->program.exec.contents.data,
                                                     (uint32_t)self->program.exec.contents.size);
        if (!mem_bytes) {
            self->native_wasm = 0;
            return -LINUX_ENOEXEC;
        }
        int err = native_wasm_ensure_mapped(self, mem_bytes);
        if (err) {
            native_wasm_drop_import((uint32_t)(uintptr_t)self);
            self->native_wasm = 0;
            return err;
        }
        kernel_program_loaded(&self->program);
        return 0;
    }
    self->native_wasm = 0;
    self->native_wasm_mem_bytes = 0;
    self->code[CODE_64].live_jumps.pc_tags = 0;
    if (self->program.machine == GUEST_AARCH64 || self->program.machine == GUEST_AARCH32) {
        if (!t->cross && !(t->cross = wasm_cross_new())) return -LINUX_ENOMEM;
        self->process.machine = GUEST_AARCH64;
        const CrossGuest *guest = cross_guest(self->program.machine);
        kernel_process_program_installed(&self->process, guest->abi, (GuestAddress){0}); // no vDSO here
        self->code[CODE_64].live_jumps.pc_tags = guest->pc_tags;
        (void)kernel_signal_set_cpu(&self->process, wasm_cross_cpu_model());
        return wasm_cross_install_program(t->cross, &self->space, &worker.instance.instance, &self->program,
                                             MM_STACK_BYTES);
    }
    self->process.machine = GUEST_X86_64;
    self->process.abi = &guest_abi_x86_64;
    (void)kernel_signal_set_cpu(&self->process, &worker.cpu);
    return nommu_x86_install_program(&self->space, &worker.instance.instance, &self->program, MM_STACK_BYTES,
                                     &worker.cpu_aux, &worker.env, &t->s);
}

// What /proc shows of the program the first process runs (another's is the process table's).
static void show_program(WasmProcess *self) {
    if (self == worker.first) kernel_program_show(&worker.mounts.vfs, &self->program);
}

// execve's last step (core/task/execve.c runs the phases of refactor/35-exec-phases.md): the old
// program's memory and translations go, the new program is loaded and starts in the call's
// registers. A vfork child is a fork child here, so no execve starts elsewhere.
static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    (void)context;
    WasmThread *t = thread_of(task);
    WasmProcess *self = t->process;
    self->musl_text = 0;
    if (self->native_wasm) {
        self->native_wasm_exec_gen++;
        native_wasm_drop_import((uint32_t)(uintptr_t)self);
        self->native_wasm = 0;
        self->native_wasm_mem_bytes = 0;
        t->native_wasm_sig_top = 0;
        t->native_wasm_restart = 0;
        t->native_wasm_ret = 0;
        self->native_wasm_fork_child = NULL;
#ifdef __wasm_atomics__
        kernel_sched_unpin(&t->sched);
#endif
    }
    if (self == worker.first && worker.deferred) vmia_jit_plan(0, 0);
    for (int mode = 0; mode < CODE_MODES; ++mode) wasm_aot_jumps_clear(&self->code[mode].live_jumps);
    wasm_space_reset(&self->space);
    if (self->fork_lazy) {
        snapshot_lazy_destroy(self->fork_lazy);
        free(self->fork_lazy);
        self->fork_lazy = NULL;
    }
    t->clear_child_tid = 0;
    kernel_program_release(&self->program);
    self->program = *program;
    *program = (KernelProgram){0};
    int error = install_program(self, t);
    if (error) return error;
    for (int mode = 0; mode < CODE_MODES; ++mode) {
        self->code[mode].live_aot = (WasmAotLiveState){0};
        if (live_jit())
            wasm_aot_global_preload(&worker.live_gcache, &self->code[mode].live_jumps, self, &x86_live_lift_ops[mode]);
    }
    show_program(self);
    t->s.fs_base = t->s.gs_base = 0;
    t->aot_ctx_valid = 0;
    if (!self->native_wasm) {
        save_regs(t);
        if (!is_cross(self)) *task->regs = t->regs; // the call's registers: the dispatcher returns 0 into the new program
    }
    return 0;
}

static const KernelExecHost exec_host = {.prepare = wasm_prepare_program, .replace = exec_replace};

static int64_t exec_program(KernelTask *task, const uint64_t args[6]) {
    WasmProcess *self = thread_of(task)->process;
    return kernel_execve(task, &self->kernel_files, &self->space.memory, args, &exec_host, NULL);
}

// ---- Processes in this module ---------------------------------------------------------------------

static const HostTask host_task;

// A guest process, empty: the first one, or one a fork makes (process_new). NULL without memory.
static WasmProcess *make_process(void) {
    WasmProcess *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    if (wasm_space_init(&self->space, guest_abi_x86_64.page_size) || aot_process_init(self)) {
        aot_process_destroy(self);
        wasm_space_destroy(&self->space);
        free(self);
        return NULL;
    }
    self->serial = ++worker.processes_made;
    self->space.memory.objects = worker.instance.instance.objects;
    exec_hooks_set(&self->space.memory, &exec_hooks, self);
    self->process.machine = GUEST_X86_64;
    self->process.dual_isa = 1;
    self->process.compat = KERNEL_COMPAT_AARCH32; // (refactor/58-aarch32.md)
    self->process.abi = &guest_abi_x86_64;
    self->process.host = wasm_host_system(&host_worker, &nommu_host_mem, &host_task);
    self->process.memory = &self->space.memory;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
    self->process.instance = &worker.instance.instance;
    self->process.sched = &worker.sched;
    kernel_locks_init(&self->process.locks);
    kernel_futex_init(&self->futexes);
    self->sockets = (GuestSockets){.memory = &self->space.memory, .files = &self->files,
                                   .kernel_files = &self->kernel_files, .unlock = kernel_block_begin_current,
                                   .lock = kernel_block_end_current};
    self->main_thread.process = self;
    self->main_thread.task = (KernelTask){.process = &self->process};
    ir_interp_init(&self->main_thread.interp);
    return self;
}

static void free_process(WasmProcess *self) {
    if (self->native_wasm) {
        self->native_wasm_exec_gen++;
        native_wasm_drop_import((uint32_t)(uintptr_t)self);
        self->native_wasm = 0;
    }
    if (self->fork_lazy) {
        self->space.memory.lazy = NULL;
        snapshot_lazy_destroy(self->fork_lazy);
        free(self->fork_lazy);
        self->fork_lazy = NULL;
    }
    aot_process_destroy(self);
    wasm_space_destroy(&self->space);
    kernel_program_release(&self->program);
    free(self);
}

static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    WasmProcess *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    if (creator) {
        WasmProcess *parent = thread_of(creator)->process;
        child->process.machine = parent->process.machine;
        child->process.abi = parent->process.abi;
        child->kernel_files.machine = parent->kernel_files.machine;
        if (parent->native_wasm) {
            child->native_wasm = 1;
            child->native_wasm_mem_bytes = parent->native_wasm_mem_bytes;
            child->main_thread.native_wasm_sig_top = 0;
            child->main_thread.native_wasm_restart = 0;
            child->main_thread.native_wasm_ret = 0;
            parent->native_wasm_fork_child = child;
#ifdef __wasm_atomics__
            kernel_sched_pin(&child->main_thread.sched, 0);
#endif
        }
        if (parent->space.full_64bit) wasm_space_enable_64bit(&child->space);
        nommu_space_set_compat32(&child->space, parent->space.compat32);
        if (live_jit()) {
            for (int mode = 0; mode < CODE_MODES; ++mode) {
                wasm_aot_jumps_clone(&child->code[mode].live_jumps, &parent->code[mode].live_jumps);
                child->code[mode].live_aot = parent->code[mode].live_aot;
            }
        }
    }
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    return wasm_space_view(&process_of(process)->space);
}

static void space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    (void)context;
    WasmProcess *self = child->host, *from = process_of(parent);
    if (self->kernel_files.table == &self->files)
        wasm_events_registry_init(&self->epolls, &self->files);
    self->space.brk_start = from->space.brk_start;
    self->space.brk = from->space.brk;
    // Zero-pull fork: inherit only the remaining MISSING chunk descriptors (0 bytes fetched).
    if (snapshot_lazy_active(from->space.memory.lazy)) {
        SnapshotLazy *fl = calloc(1, sizeof(*fl));
        if (fl) {
            wasm_snapshot_lazy_host_init(&self->fork_lazy_host, &self->space.memory, &self->fork_lazy_ops);
            if (snapshot_lazy_fork(fl, from->space.memory.lazy, &self->space.memory,
                                   &self->fork_lazy_ops, &self->fork_lazy_host) == 1) {
                self->fork_lazy = fl;
                self->space.memory.lazy = fl;
                (void)snapshot_lazy_arm_all(fl);
            } else {
                free(fl);
            }
        }
    }
    aot_process_forked(self, from); // without memory: the child interprets
}

// The child's first thread is its parent's at the fork, with fork returning 0.
static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    WasmThread *from = thread_of(parent), *first = &((WasmProcess *)child->host)->main_thread;
    if (from->process->native_wasm) {
        first->clear_child_tid = 0;
        return 0;
    }
    if (is_cross(from->process)) {
        if (!first->cross && !(first->cross = wasm_cross_new())) return -LINUX_ENOMEM;
        int error = wasm_cross_fork_state(first->cross, from->cross, request->stack,
                                          (request->flags & KERNEL_CLONE_SETTLS) != 0, request->tls);
        if (error) return error;
    } else {
        first->s = from->s;
        first->s.gpr[X86_RAX] = 0;
        if (request->stack) first->s.gpr[X86_RSP] = request->stack;
        if (request->flags & KERNEL_CLONE_SETTLS) x86_cpu_set_base(&first->s, 4, request->tls);
    }
    first->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    return 0;
}

// A vfork child's execve: core makes a new process for it (kernel_inprocess_exec). Not reached
// here, where a vfork child is a fork child (fork_process), but the operation is core's to call.
static int load_program(void *context, KernelInprocessChild *child, void *program) {
    (void)context;
    WasmProcess *self = child->host;
    self->program = *(KernelProgram *)program;
    return install_program(self, &self->main_thread);
}

// The child's first thread joins the scheduler: no host thread.
static int64_t thread_start(void *context, KernelInprocessChild *child, int at_program) {
    (void)context, (void)at_program;
    WasmProcess *self = child->host;
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);
#ifdef __wasm_atomics__
    if (self->native_wasm) kernel_sched_pin(&self->main_thread.sched, 0);
#endif
    return HOST_PROCESS;
}

static void process_release(void *context, KernelInprocessChild *child) {
    (void)context;
    free_process(child->host);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program, .thread_start = thread_start, .process_release = process_release,
};

// fork, and vfork as a fork (CLONE_VM dropped: see the top of the file).
static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {.flags = args[0] & ~(uint64_t)(KERNEL_CLONE_VM | KERNEL_CLONE_VFORK),
                               .stack = args[1], .parent_tid = args[2], .child_tid = args[3], .tls = args[4]};
    if (!task->regs) return -LINUX_ENOSYS;
    if (!thread_of(task)->process->native_wasm) save_regs(thread_of(task)); // the parent's registers as the call left them
    return kernel_inprocess_fork(&worker.inprocess, task, &request, (int32_t)args[5]);
}

// clone of a thread: a new scheduler entry with the caller's registers, clone returning 0 on its
// stack.
static int64_t clone_thread(KernelTask *task, const uint64_t args[6]) {
    WasmThread *parent = thread_of(task);
    WasmProcess *self = parent->process;
    if (self->native_wasm) return -LINUX_ENOSYS;
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2], .child_tid = args[3],
                               .tls = args[4]};
    WasmThread *child = aligned_alloc(64, (sizeof(WasmThread) + 63) & ~(size_t)63);
    if (!child) return -LINUX_ENOMEM;
    memset(child, 0, sizeof(*child));
    child->process = self;
    ir_interp_init(&child->interp);
    kernel_task_clone(&child->task, task, 1);
    int files_error = kernel_task_clone_files(&child->task, task, request.flags);
    if (files_error) {
        kernel_task_release(&child->task);
        ir_interp_destroy(&child->interp);
        free(child);
        return files_error;
    }
    child->task.tid = (int32_t)args[5]; // the table's (kernel_clone_task)
    if (is_cross(self)) {
        child->cross = wasm_cross_new();
        if (!child->cross || wasm_cross_fork_state(child->cross, parent->cross, request.stack,
                                                   (request.flags & KERNEL_CLONE_SETTLS) != 0, request.tls)) {
            wasm_cross_free(child->cross);
            kernel_task_release(&child->task);
            ir_interp_destroy(&child->interp);
            free(child);
            return -LINUX_ENOMEM;
        }
    } else {
        child->s = parent->s;
        child->s.gpr[X86_RAX] = 0;
        if (request.stack) child->s.gpr[X86_RSP] = request.stack;
        if (request.flags & KERNEL_CLONE_SETTLS) x86_cpu_set_base(&child->s, 4, request.tls);
    }
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID) child->clear_child_tid = request.child_tid;
    ++self->live_threads;
    kernel_task_link(&child->task);
    kernel_sched_add(&worker.sched, &child->sched, &child->task);
    return HOST_PROCESS;
}

static int64_t task_arch_prctl(KernelTask *task, uint64_t code, uint64_t address) {
    WasmThread *t = thread_of(task);
    return nommu_x86_arch_prctl(&t->s, &t->process->space.memory, code, address);
}

static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    WasmThread *t = thread_of(task);
    if (is_cross(t->process) && t->cross) {
        if (set) wasm_cross_set_tls(t->cross, bases[0]);
        else bases[0] = wasm_cross_get_tls(t->cross), bases[1] = 0;
    } else if (set) t->s.fs_base = bases[0], t->s.gs_base = bases[1];
    else bases[0] = t->s.fs_base, bases[1] = t->s.gs_base;
}

static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    thread_of(task)->clear_child_tid = address;
    return 0; // core answers with the guest tid
}

static int64_t task_futex(KernelTask *task, const uint64_t args[6]) {
    WasmProcess *self = thread_of(task)->process;
    return kernel_futex_op_tid(&self->futexes, &self->space.memory, args, NULL, (uint32_t)task->tid);
}

// HostTask.fork_quiesce and .fork_resume (refactor/34-wasm.md section 4.0.1): the fork shares the
// chunks the parent writes copy-on-write and clears their store entries, but the process's other
// threads, on other workers (vmia-mt.wasm), hold translations of them (the interpreter's TLB, the
// AOT context's arena and TLB) that they check against the generation only as they enter guest
// code. The fork waits, holding no lock, until none of them runs guest code, keeps them out while
// it copies, and bumps the generation before it lets them in: they drop what they hold. The
// forking thread's own go at its next entry the same way, under M:1 too.
static int fork_quiesce(KernelTask *task) {
    WasmThread *t = thread_of(task);
    if (t->process->live_threads > 1) {
        kernel_block_begin(task);
        wasm_quiesce_begin(&t->process->quiesce);
        kernel_block_end(task);
        t->quiescing = 1;
    }
    return 1;
}

static void fork_resume(KernelTask *task) {
    WasmThread *t = thread_of(task);
    atomic_fetch_add_explicit(&t->process->generation, 1, memory_order_release);
    if (t->quiescing) wasm_quiesce_end(&t->process->quiesce);
    t->quiescing = 0;
}

static const HostTask host_task = {
    .clone_thread = clone_thread, .fork = fork_process, .fork_quiesce = fork_quiesce, .fork_resume = fork_resume,
    .execve = exec_program, .futex = task_futex, .set_tid_address = task_set_tid_address,
    .arch_prctl = task_arch_prctl, .thread_bases = task_thread_bases,
};

// ---- The instance ---------------------------------------------------------------------------------

typedef struct WasmImage {
    char *name;
    unsigned char *bytes;
    size_t size;
    struct WasmImage *next;
} WasmImage;

static WasmImage *images;

static int in_image(const void *contents, uint64_t length) {
    const unsigned char *at = contents;
    for (const WasmImage *image = images; image; image = image->next)
        if (image->bytes && at >= image->bytes && at <= image->bytes + image->size &&
            length <= (uint64_t)(image->bytes + image->size - at))
            return 1;
    return nommu_imagefs_is_lasting(contents, length);
}

// The embedder's memory for what it hands over (an image, standard input): `size` bytes, or 0.
WASM_EXPORT("vmia_alloc") void *vmia_alloc(size_t size) { return malloc(size ? size : 1); }
WASM_EXPORT("vmia_free") void vmia_free(void *pointer) { free(pointer); }

WASM_IMPORT("image_sha256") int wasm_image_sha256(const unsigned char *bytes, size_t size, unsigned char digest[32]);
WASM_IMPORT("image_read") int32_t wasm_image_read_import(uint64_t offset, uint32_t length, void *dst);

// What a read of the embedder's (an image, a snapshot) came to. -EAGAIN: it is being fetched, and the
// guest thread parks until it is there (vmia_lazy_resume). -ENXIO: this worker has no way to read it
// (a source that is a function of the first worker's embedder, not a URL): the thread goes there.
static int lazy_read_ended(int err) {
#ifdef __wasm_atomics__
    if (err == -LINUX_ENXIO && tls_worker_id != 0) {
        KernelTask *task = aot_running_thread ? &aot_running_thread->task : kernel_current;
        if (!task) return -LINUX_EIO;
        kernel_sched_pin_until(&thread_of(task)->sched, 0, kernel_clock_monotonic_ns() + HOME_STAY_NS);
        atomic_fetch_add_explicit(&worker.io_seq, 1, memory_order_release); // nothing to wait for but the move
        err = -LINUX_EAGAIN;
    }
#endif
    if (err == -LINUX_EAGAIN) tls_lazy_pending = 1;
    return err;
}

static int wasm_image_range_read_cb(void *ctx, uint64_t offset, size_t length, void *out) {
    (void)ctx;
    int err = wasm_image_read_import(offset, (uint32_t)length, out);
    return lazy_read_ended(err);
}

// Registers a lazy random-access rootfs image (bytes == NULL; fetched on demand via image_read).
WASM_EXPORT("vmia_image_source") int vmia_image_source(const char *name, uint64_t size) {
    WasmImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->name = strdup(name))) {
        free(image);
        return -1;
    }
    image->bytes = NULL;
    image->size = (size_t)size;
    image->next = images;
    images = image;
    return 0;
}

// The embedder registers the root file system image `name` (NUL-terminated), an ELFROOT pack
// (runtime/tools/pack_rootfs.py) of `size` bytes at `bytes` (vmia_alloc's), which the module keeps.
// `vmia run NAME PROGRAM ...` runs in it. 0, or -1 without memory.
WASM_EXPORT("vmia_image") int vmia_image(const char *name, void *bytes, size_t size) {
    WasmImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->name = strdup(name))) {
        free(image);
        return -1;
    }
    image->bytes = bytes;
    image->size = size;
    image->next = images;
    images = image;
    return 0;
}

// Standard input from the embedder, or what is typed at the terminal with -t: how many of `size`
// bytes it took (fewer when the pipe or the terminal's input is full: the embedder offers the rest
// after a step), or a negative Linux errno when nobody reads it now.
WASM_EXPORT("vmia_stdin") int vmia_stdin(const void *data, size_t size) {
    int64_t taken = wasm_stdio_push(&worker.stdio, data, size);
    return (int)taken;
}

// The end of standard input (nothing with a terminal, at which an end of file is typed).
WASM_EXPORT("vmia_stdin_end") void vmia_stdin_end(void) { wasm_stdio_close_input(&worker.stdio); }

// Writes `size` bytes directly into the guest's /tmp/<name> (e.g. drag-and-drop ELF/EXE from browser).
WASM_EXPORT("vmia_tmp_write") int vmia_tmp_write(const char *name, const void *data, size_t size, uint32_t mode) {
    if (!name || !name[0] || strchr(name, '/')) return -LINUX_EINVAL;
    KernelOpened opened;
    int err = kernel_tmpfs_ops.open(&worker.mounts.vfs.tmp, (KernelFsNode){0}, name,
                                    KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, mode ? mode : 0755u, NULL, &opened);
    if (err) return err;
    size_t written = 0;
    const uint8_t *src = data;
    while (written < size) {
        int64_t n = opened.resource.ops->pwrite(opened.resource.metadata, src + written,
                                                size - written, (int64_t)written);
        if (n <= 0) {
            err = n < 0 ? (int)n : -LINUX_EIO;
            break;
        }
        written += (size_t)n;
    }
    kernel_opened_release(&opened);
    return err;
}

// Reads up to `cap` bytes from the guest's /tmp/<name> at `offset`.
WASM_EXPORT("vmia_tmp_read") int64_t vmia_tmp_read(const char *name, void *out, size_t cap, int64_t offset) {
    if (!name || !name[0] || strchr(name, '/') || (!out && cap) || offset < 0) return -LINUX_EINVAL;
    KernelOpened opened;
    int err = kernel_tmpfs_ops.open(&worker.mounts.vfs.tmp, (KernelFsNode){0}, name, KOPEN_RDONLY, 0, NULL, &opened);
    if (err) return err;
    int64_t n = opened.resource.ops->pread(opened.resource.metadata, out, cap, offset);
    kernel_opened_release(&opened);
    return n;
}

// Host/JS-to-guest loopback TCP bridge (reaches 127.0.0.1:<port> or [::1]:<port> listeners inside the instance).
WASM_EXPORT("vmia_loopback_ports") int32_t vmia_loopback_ports(uint16_t *out, uint32_t cap) {
    if (!out || !cap || !worker.instance.instance.loopback) return 0;
    KernelLoopbackName cursor = {0}, next = {0};
    uint32_t count = 0;
    while (worker.instance.instance.loopback(&worker.instance.instance, KERNEL_LOOPBACK_NEXT, &cursor, &next) == 0) {
        cursor.id = next.id;
        if (next.protocol != KERNEL_LOOPBACK_TCP || !(next.flags & KERNEL_LOOPBACK_LISTENING) || !next.endpoint)
            continue;
        uint16_t port = next.guest.port;
        if (!port) continue;
        int dup = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (out[i] == port) { dup = 1; break; }
        }
        if (!dup && count < cap) out[count++] = port;
    }
    return (int32_t)count;
}

WASM_EXPORT("vmia_loopback_connect") int64_t vmia_loopback_connect(uint32_t port) {
    if (!port || port > 65535u || !worker.instance.instance.loopback) return -LINUX_EINVAL;
    KernelNetSockaddr dst = {.address = kernel_net_ipv4((const uint8_t[4]){127, 0, 0, 1}), .port = (uint16_t)port};
    KernelLoopbackName target = {0}, query = {.protocol = KERNEL_LOOPBACK_TCP, .guest = dst};
    int64_t err = worker.instance.instance.loopback(&worker.instance.instance, KERNEL_LOOPBACK_CONNECT, &query, &target);
    if (err < 0 || !target.endpoint) {
        // Fallback to IPv6 loopback [::1]:port for IPv6-only listeners
        static const uint8_t lo6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        KernelNetSockaddr dst6 = {.port = (uint16_t)port};
        memcpy(dst6.address.bytes, lo6, 16);
        KernelLoopbackName query6 = {.protocol = KERNEL_LOOPBACK_TCP, .guest = dst6};
        memset(&target, 0, sizeof(target));
        int64_t err6 = worker.instance.instance.loopback(&worker.instance.instance, KERNEL_LOOPBACK_CONNECT, &query6, &target);
        if (err6 < 0 || !target.endpoint) return err < 0 ? err : -LINUX_ECONNREFUSED;
        dst = dst6;
    }
    uint32_t ref = 0;
    int open_err = kernel_inet_local_open(&worker.instance.unix_sockets, NULL, &ref);
    if (open_err < 0) return open_err;
    KernelNetSockaddr local = {.address = dst.address, .port = 0};
    int conn_err = kernel_inet_local_connect(&worker.instance.unix_sockets, ref, target.endpoint, &local, &dst, 1);
    if (conn_err < 0 && conn_err != -LINUX_EINPROGRESS) {
        kernel_inet_local_close(&worker.instance.unix_sockets, ref);
        return conn_err;
    }
    return (int64_t)ref;
}

WASM_EXPORT("vmia_loopback_send") int64_t vmia_loopback_send(uint32_t ref, const void *data, size_t size) {
    if (!ref) return -LINUX_EBADF;
    if (!size) return 0;
    KernelTransportIovec iov = {.base = (void *)data, .length = size};
    uint32_t wait = 0;
    return kernel_inet_local_send(&worker.instance.unix_sockets, ref, &iov, 1, size, KERNEL_INET_MSG_DONTWAIT, &wait);
}

WASM_EXPORT("vmia_loopback_recv") int64_t vmia_loopback_recv(uint32_t ref, void *out, size_t cap) {
    if (!ref) return -LINUX_EBADF;
    if (!cap) return 0;
    KernelTransportIovec iov = {.base = out, .length = cap};
    KernelInetReading rd = {0};
    return kernel_inet_local_receive(&worker.instance.unix_sockets, ref, &iov, 1, cap, KERNEL_INET_MSG_DONTWAIT, &rd);
}

WASM_EXPORT("vmia_loopback_close") void vmia_loopback_close(uint32_t ref) {
    if (ref) kernel_inet_local_close(&worker.instance.unix_sockets, ref);
}

// With a terminal (-t): its window's new size, which its foreground group hears of (SIGWINCH).
// 0, or a negative Linux errno (-ENOTTY without a terminal).
WASM_EXPORT("vmia_resize") int vmia_resize(unsigned cols, unsigned rows) {
    return wasm_stdio_resize(&worker.stdio, cols, rows);
}

static const WasmImage *find_image(const char *name) {
    for (const WasmImage *image = images; image; image = image->next)
        if (!strcmp(image->name, name)) return image;
    return NULL;
}

static int fail(const char *message) {
    fprintf(stderr, "vmia: %s\n", message);
    return INSTANCE_FAILED;
}

// Embedded bare-syscall x86-64 guest GLES/EGL/Vulkan drivers (generated by build_wasm.sh / embed_guest_gles.py).
extern const uint8_t vmia_guest_egl_so[];
extern const size_t vmia_guest_egl_so_size;
extern const uint8_t vmia_guest_glesv2_so[];
extern const size_t vmia_guest_glesv2_so_size;
extern const uint8_t vmia_guest_vulkan_icd_so[];
extern const size_t vmia_guest_vulkan_icd_so_size;
extern const uint8_t vmia_guest_gl_so[];
extern const size_t vmia_guest_gl_so_size;

// The root: the image, under a tmpfs that takes what the guest changes; around it, core's
// (core/fs/mount_plan.h).
static const char *mount_file_systems(WasmProcess *self) {
    const char *img_name = worker.spec->image ? worker.spec->image : worker.spec->root.host;
    const WasmImage *image = img_name ? find_image(img_name) : NULL;
    if (!image) return "no such image: the embedder registers it first (vmia_image)";
    if (image->bytes) {
        if (kernel_imagefs_init(&worker.image, image->bytes, image->size)) return "the image is not an ELFROOT pack";
        worker.image.hash_pack = wasm_image_sha256;
    } else {
        KernelImageSource src;
        // When backed by native local hostfs/VmiaLocalServer (127.0.0.1 iOS Clean Page Cache),
        // use 64 KiB blocks with a 1 MiB LRU cap (99.4% smaller than 176 MiB, zero thrashing).
        size_t blk_sz = wasm_hostfs_is_available() ? (64u * 1024u) : (1024u * 1024u);
        kernel_image_block_cache_init(&worker.image_cache, (uint64_t)image->size, blk_sz,
                                      wasm_image_range_read_cb, NULL, &src);
        if (wasm_hostfs_is_available()) {
            kernel_image_block_cache_set_limit(&worker.image_cache, 1024u * 1024u);
        } else {
            kernel_image_block_cache_set_limit(&worker.image_cache, 16u << 20);
        }
        worker.image_lazy = 1;
        if (kernel_imagefs_open(&worker.image, &src)) return "the lazy image is not an ELFROOT pack";
    }
    worker.image.source_url = worker.spec->root_source;
    if (kernel_files_init(&self->kernel_files, &self->files, GUEST_X86_64, NULL)) return "no memory for the files";
    musl_init(&worker.musl, &worker.image);
    const KernelGpuDriverBlobs gpu_blobs = {
        .egl_bytes = vmia_guest_egl_so,
        .egl_size = vmia_guest_egl_so_size,
        .glesv2_bytes = vmia_guest_glesv2_so,
        .glesv2_size = vmia_guest_glesv2_so_size,
        .vulkan_icd_bytes = vmia_guest_vulkan_icd_so,
        .vulkan_icd_size = vmia_guest_vulkan_icd_so_size,
        .gl_bytes = vmia_guest_gl_so,
        .gl_size = vmia_guest_gl_so_size,
    };
    KernelMountPlanDir hostfs_dirs[2];
    size_t hostfs_dir_count = 0;
    if (wasm_hostfs_is_available()) {
        wasm_hostfs_init(&worker.hostfs);
        hostfs_dirs[hostfs_dir_count++] = (KernelMountPlanDir){
            .path = "/workspace",
            .layer = {&wasm_hostfs_ops, &worker.hostfs, {0}},
            .flags = 0,
        };
    }
    int use_host_upper = (worker.spec->upper && worker.spec->upper[0] && wasm_hostfs_is_available());
    if (use_host_upper) {
        wasm_hostfs_init_prefix(&worker.upper_hostfs, "__upper__");
        if (kernel_tmpfs_init(&worker.run_tmpfs) == 0) {
            hostfs_dirs[hostfs_dir_count++] = (KernelMountPlanDir){
                .path = "/run",
                .layer = {&kernel_tmpfs_ops, &worker.run_tmpfs, {0, 0}},
                .flags = 0,
            };
        }
    }
    const KernelMountPlan plan = {
        .root = {kernel_indexfs_ops_of(&worker.image.index), &worker.image.index, kernel_imagefs_root(&worker.image)},
        .upper = use_host_upper ? KERNEL_MOUNT_UPPER_DIR : KERNEL_MOUNT_UPPER_TMPFS,
        .upper_dir = use_host_upper ? (KernelFsLayer){&wasm_hostfs_ops, &worker.upper_hostfs, {0}} : (KernelFsLayer){0},
        .dirs = hostfs_dir_count ? hostfs_dirs : NULL,
        .dir_count = hostfs_dir_count,
        .gpu_driver = worker.instance.instance.gpu ? &gpu_blobs : NULL,
    };
    const KernelMountProcess process = {GUEST_X86_64, &self->space.memory, &self->files, process_id, parent_process_id};
    const char *failed =
        kernel_mount_table_build(&worker.mounts, &plan, &self->kernel_files, &process, &worker.instance.instance);
    if (failed) return failed;
    worker.mounts.vfs.proc.cpu_features = worker.cpu_features;
    worker.mounts.vfs.proc.cpu = &worker.cpu;
    return NULL;
}

// --egress and --dns (core/net/egress.h), as every host reads them: direct (the default) sends
// nothing anywhere, there being no host network; deny the same, said so; a Wisp relay (ws://,
// wss://) carries the guest's TCP connections, and by default its DNS queries over TCP to a public
// name server (refactor/40-wisp.md, section 4). The rules come
// as text: this host has no files of its own to read rules:FILE from.
static const char *configure_egress(void) {
    const char *dns = worker.spec->dns;
    if (dns && kernel_dns_rules_file(dns)) return "--dns rules:FILE: this host has no files to read rules from";
    const char *message = kernel_egress_setup(&worker.egress, worker.spec->egress, dns,
                                              worker.instance.instance.dns_map, worker.instance.instance.dns_cache, 0,
                                              NULL, NULL);
    if (message) return message;
    worker.instance.instance.egress = kernel_egress_of(&worker.egress);
    return NULL;
}

// What an error of starting the program means, in the words the Linux worker prints (glibc's
// strerror): wasi-libc numbers its errors otherwise, so a Linux errno cannot go to its strerror.
static const char *exec_error_text(int error) {
    switch (-error) {
    case LINUX_ENOENT: return "No such file or directory";
    case LINUX_EACCES: return "Permission denied";
    case LINUX_ENOEXEC: return "Exec format error";
    case LINUX_ENOTDIR: return "Not a directory";
    case LINUX_EISDIR: return "Is a directory";
    case LINUX_ELOOP: return "Too many levels of symbolic links";
    case LINUX_ENAMETOOLONG: return "File name too long";
    case LINUX_ENOMEM: return "Cannot allocate memory";
    case LINUX_E2BIG: return "Argument list too long";
    case LINUX_ETXTBSY: return "Text file busy";
    case LINUX_EIO: return "Input/output error";
    default: return "error";
    }
}

// --gui: the Wayland compositor at RUN_DISPLAY_RUNTIME_DIR/RUN_DISPLAY_WAYLAND, drawing through the
// embedder (display/display_wasm.h), its node made as the first process would make it.
static void mux_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_motion) cb->on_pointer_motion(cb->ctx, win_id, x, y, time_ms);
}
static void mux_pointer_relative(void *ctx, uint32_t win_id, double dx, double dy, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_relative) cb->on_pointer_relative(cb->ctx, win_id, dx, dy, time_ms);
}
static void mux_pointer_button(void *ctx, uint32_t win_id, uint32_t btn, uint32_t pressed, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_button) cb->on_pointer_button(cb->ctx, win_id, btn, pressed, time_ms);
}
static void mux_pointer_axis(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_axis) cb->on_pointer_axis(cb->ctx, win_id, axis, value, time_ms);
}
static void mux_scroll_precise(void *ctx, uint32_t win_id, double dx, double dy, uint32_t phase,
                               uint32_t momentum_phase, int is_precise, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_scroll_precise) cb->on_scroll_precise(cb->ctx, win_id, dx, dy, phase, momentum_phase, is_precise, time_ms);
}
static void mux_pointer_leave(void *ctx, uint32_t win_id) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_leave) cb->on_pointer_leave(cb->ctx, win_id);
}
static void mux_key(void *ctx, uint32_t win_id, uint32_t keycode, uint32_t pressed,
                    uint32_t mods_dep, uint32_t mods_lat, uint32_t mods_lock, uint32_t time_ms) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_key) cb->on_key(cb->ctx, win_id, keycode, pressed, mods_dep, mods_lat, mods_lock, time_ms);
}
static void mux_focus(void *ctx, uint32_t win_id, int focused) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_focus) cb->on_focus(cb->ctx, win_id, focused);
}
static void mux_configure(void *ctx, uint32_t win_id, int32_t w, int32_t h, int max, int resizing) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_configure) cb->on_configure(cb->ctx, win_id, w, h, max, resizing);
}
static void mux_close(void *ctx, uint32_t win_id) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_close) cb->on_close(cb->ctx, win_id);
}
static void mux_webview_event(void *ctx, const char *json, size_t len) {
    (void)ctx;
    if (worker.x11_cb.on_webview_event) worker.x11_cb.on_webview_event(worker.x11_cb.ctx, json, len);
}
static void mux_scale_changed(void *ctx, int32_t scale, int32_t w, int32_t h) {
    (void)ctx;
    if (worker.wl_cb.on_scale_changed) worker.wl_cb.on_scale_changed(worker.wl_cb.ctx, scale, w, h);
    if (worker.x11_cb.on_scale_changed) worker.x11_cb.on_scale_changed(worker.x11_cb.ctx, scale, w, h);
}

// A window's picture: a resource as what was asked of the GPU before leaves it, so it waits its turn there.
typedef struct {
    void *ctx;
    uint32_t window, resource;
    int32_t width, height, scale;
    int has_alpha;
} GpuPicture;
static void show_picture(void *of) {
    GpuPicture *p = of;
    --worker.pictures_waiting;
    worker.present_gpu(p->ctx, p->window, p->resource, p->width, p->height, p->scale, p->has_alpha);
    free(p);
}
static void present_gpu(void *ctx, uint32_t win_id, uint32_t resource, int32_t width, int32_t height, int32_t scale,
                        int has_alpha) {
    GpuPicture *p = worker.gpu_home ? malloc(sizeof(*p)) : NULL; // without memory this picture is not shown
    if (!p) return;
    *p = (GpuPicture){ctx, win_id, resource, width, height, scale, has_alpha};
    if (host_gpu_home_after(worker.gpu_home, show_picture, p)) free(p);
    else ++worker.pictures_waiting;
}
// One whose pixels are the program's is shown at once, for they may change, after those that wait.
static void show_waiting_pictures(void) {
    if (worker.pictures_waiting) host_gpu_home_settle(worker.gpu_home);
}
static void present_argb(void *ctx, uint32_t win_id, const void *pixels, int32_t width, int32_t height, int32_t stride,
                         int32_t scale, int has_alpha) {
    show_waiting_pictures();
    worker.present_argb(ctx, win_id, pixels, width, height, stride, scale, has_alpha);
}
static void present_argb_damage(void *ctx, uint32_t win_id, const void *pixels, int32_t width, int32_t height,
                                int32_t stride, int32_t scale, int has_alpha, int32_t x, int32_t y, int32_t dirty_width,
                                int32_t dirty_height) {
    show_waiting_pictures();
    worker.present_argb_damage(ctx, win_id, pixels, width, height, stride, scale, has_alpha, x, y, dirty_width, dirty_height);
}

static const char *start_display(WasmProcess *self, const char *gui) {
    static char why[160];
    RunGui settings = {.wayland = true}; // without --gui: the compositor a restore's snapshot has
    if (gui && run_gui_parse(gui, &settings, why, sizeof(why))) return why;
    if (settings.display[0]) return "--gui: this host has only the embedder's display";
    HostDisplayHal hal = wasm_display_hal();
    worker.present_gpu = hal.win_present_gpu;
    worker.present_argb = hal.win_present_argb;
    worker.present_argb_damage = hal.win_present_argb_damage;
    hal.win_present_gpu = present_gpu;
    hal.win_present_argb = present_argb;
    hal.win_present_argb_damage = present_argb_damage;
    worker.display = display_gui_create(&settings, &worker.instance.instance, &self->kernel_files, &hal,
                                        debug_option("wayland") != NULL, why, sizeof(why));
    if (!worker.display) return why;
    display_gui_callbacks(worker.display, &worker.wl_cb);

    // In-host X11 server on /tmp/.X11-unix/X0 (DISPLAY=:0) sharing the same HostDisplayHal
    KernelFiles *names = &self->kernel_files;
    KernelPath path;
    if (!kernel_path_resolve(names, KERNEL_AT_FDCWD, "/tmp/.X11-unix", KERNEL_PATH_ENTRY, &path)) {
        (void)kernel_files_mkdir(&path, 0777, 0);
        kernel_path_release(&path);
    }
    if (!kernel_path_resolve(names, KERNEL_AT_FDCWD, "/tmp/.X11-unix/X0", KERNEL_PATH_ENTRY, &path)) {
        if (path.mount && path.mount->ops && path.mount->ops->unlink)
            path.mount->ops->unlink(path.mount->fs, path.node, path.rest, 0);
        kernel_path_release(&path);
    }
    int xerr = 0;
    X11Options xopt = {.debug = debug_option("x11") != NULL};
    worker.x11 = x11_kernel_create(&worker.instance.instance, names, "/tmp/.X11-unix/X0", &hal, &xopt, &xerr);
    if (worker.x11) x11_server_callbacks(x11_kernel_server(worker.x11), &worker.x11_cb);

    HostDisplayCallbacks mux = {
        .on_pointer_motion = mux_pointer_motion,
        .on_pointer_relative = mux_pointer_relative,
        .on_pointer_button = mux_pointer_button,
        .on_pointer_axis = mux_pointer_axis,
        .on_scroll_precise = mux_scroll_precise,
        .on_pointer_leave = mux_pointer_leave,
        .on_key = mux_key,
        .on_focus = mux_focus,
        .on_configure = mux_configure,
        .on_close = mux_close,
        .on_webview_event = mux_webview_event,
        .on_scale_changed = mux_scale_changed,
        .on_touch = worker.wl_cb.on_touch,
        .ctx = worker.wl_cb.ctx,
    };
    wasm_display_attach(&mux);
    return NULL;
}

// --gpu: the instance's GPU, GLES 3.0 forwarding (HOST_GPU_CAPSET_GLES) on WebGL2 or WebGPU,
// with optional virglrenderer fallback when the host supports it (refactor/42-gles.md).
static void gpu_retired(void *context) {
    (void)context;
    kernel_gpu_fence_signal(worker.instance.instance.gpu);
}

static const char *start_gpu(const char *caps) {
    static char why[160];
    const HostGpu *virgl = host_gpu_virgl_start(wasm_gl_contexts(), why, sizeof(why));
    worker.gles = host_gles_new(wasm_gles_api(), virgl);
    if (!worker.gles) {
        if (virgl) host_gpu_virgl_stop();
        return "no memory for the GLES GPU decoder";
    }
    const HostGpu *gpu = host_gles_gpu(worker.gles);
    if (wasm_vk_available()) {
        worker.vk = host_vk_new(wasm_vk_api(), gpu);
        if (worker.vk) gpu = host_vk_gpu(worker.vk);
    }
    worker.gpu_home = host_gpu_home_new(gpu, &(HostGpuHomeThread){.at_home = wasm_at_home, .wanted = wasm_home_wanted,
                                                                  .retired = gpu_retired});
    if (worker.gpu_home) worker.instance.instance.gpu = kernel_gpu_new(host_gpu_home_gpu(worker.gpu_home));
    KernelGpu *made = worker.instance.instance.gpu;
    if (made && kernel_virtgpu_caps(made, caps ? caps : RUN_GPU_CAPS_DEFAULT)) {
        kernel_gpu_free(made);
        worker.instance.instance.gpu = NULL;
    }
    if (!worker.instance.instance.gpu) {
        host_gpu_home_free(worker.gpu_home);
        worker.gpu_home = NULL;
        if (worker.vk) {
            host_vk_free(worker.vk);
            worker.vk = NULL;
        }
        host_gles_free(worker.gles);
        worker.gles = NULL;
        if (virgl) host_gpu_virgl_stop();
        return "no memory for the GPU";
    }
    return NULL;
}

WASM_EXPORT("vmia_gpu_wake") void vmia_gpu_wake(void) {
    if (!worker.instance.instance.gpu) return;
    host_gpu_home_look(worker.gpu_home);
    kernel_gpu_fence_signal(worker.instance.instance.gpu);
}

// ---- Snapshots and lazy restore in vmia.wasm ------------------------------------------------------

WASM_IMPORT("snapshot_size") uint64_t wasm_snapshot_size_import(void);
WASM_IMPORT("snapshot_read") int32_t wasm_snapshot_read_import(uint64_t offset, uint32_t length, void *dst);
WASM_IMPORT("snapshot_write") int32_t wasm_snapshot_write_import(const void *data, uint32_t length);
// The embedder's store of what a save has made (SnapshotSpool), in its own memory.
WASM_IMPORT("snapshot_keep") int32_t wasm_snapshot_keep_import(const void *data, uint32_t size);
WASM_IMPORT("snapshot_kept") int32_t wasm_snapshot_kept_import(uint32_t part, uint32_t offset, void *data, uint32_t size);
WASM_IMPORT("snapshot_drop") void wasm_snapshot_drop_import(uint32_t part); // UINT32_MAX: every part there is
WASM_IMPORT("snapshot_emit") int32_t wasm_snapshot_emit_import(const void *data, uint32_t size);
WASM_IMPORT("snapshot_base_open") int32_t wasm_base_open_import(const char *url, uint32_t url_len,
                                                                 const char *etag, uint32_t etag_len,
                                                                 uint64_t *size_out);
WASM_IMPORT("snapshot_base_read") int32_t wasm_base_read_import(int32_t handle, uint64_t offset,
                                                                 uint32_t length, void *dst);

static int wasm_snapshot_import_read_cb(void *ctx, uint64_t offset, size_t length, void *out) {
    (void)ctx;
    int err = wasm_snapshot_read_import(offset, (uint32_t)length, out);
    return lazy_read_ended(err);
}

typedef struct {
    int32_t handle;
} WasmBaseHandle;

static int wasm_base_read_cb(void *ctx, uint64_t offset, size_t length, void *out) {
    WasmBaseHandle *bh = ctx;
    int err = wasm_base_read_import(bh->handle, offset, (uint32_t)length, out);
    return lazy_read_ended(err);
}

static void wasm_base_close_cb(void *handle) { free(handle); }

static int wasm_open_base_source(void *host, const char *url, const char *etag,
                                 SnapshotSource *out_source, void **out_handle,
                                 void (**out_close)(void *handle)) {
    (void)host;
    if (!url || !out_source || !out_handle || !out_close) return -LINUX_EINVAL;
    uint64_t size = 0;
    int32_t h = wasm_base_open_import(url, (uint32_t)strlen(url), etag ? etag : "",
                                      etag ? (uint32_t)strlen(etag) : 0, &size);
    if (h < 0) return h;
    WasmBaseHandle *bh = malloc(sizeof(*bh));
    if (!bh) return -LINUX_ENOMEM;
    bh->handle = h;
    out_source->size = size;
    out_source->read = wasm_base_read_cb;
    out_source->context = bh;
    *out_handle = bh;
    *out_close = wasm_base_close_cb;
    return 0;
}

WASM_EXPORT("vmia_lazy_resume") void vmia_lazy_resume(void) {
    tls_lazy_pending = 0;
    atomic_fetch_add_explicit(&worker.io_seq, 1, memory_order_release);
#ifdef __wasm_atomics__
    kernel_mutex_lock(&worker.sched.lock);
    kernel_cond_broadcast(&worker.sched.wakeup);
    kernel_mutex_unlock(&worker.sched.lock);
#endif
}

// Fills one more piece of a process's memory, held as it is for a fault of its threads.
static int lazy_step(WasmProcess *self, SnapshotLazy *lazy) {
    void *held = wasm_memory_hold(&self->process);
    int filled = snapshot_lazy_step(lazy);
    wasm_memory_release(held);
    return filled;
}

// Before a restore: remember which parts of the snapshot are read, in order.
WASM_EXPORT("vmia_snapshot_trace") void vmia_snapshot_trace(void) { worker.lazy_traced = 1; }

// Up to `most` of those reads from the `from`th on, two u64 each (where, how much), into `out`; how many.
WASM_EXPORT("vmia_snapshot_reads") uint32_t vmia_snapshot_reads(uint32_t from, SnapshotTraceRead *out, uint32_t most) {
    return worker.lazy_trace.backing ? (uint32_t)snapshot_source_trace_reads(&worker.lazy_trace, from, out, most) : 0;
}

WASM_EXPORT("vmia_lazy_step") int vmia_lazy_step(void) {
    if (!worker.started) return -LINUX_EAGAIN;
    if (worker.finished) return 0;
    if (worker.lazy_active && snapshot_lazy_active(&worker.lazy))
        return lazy_step(worker.first, &worker.lazy);
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        WasmProcess *p = process_of(kp);
        if (p && p->fork_lazy && snapshot_lazy_active(p->fork_lazy))
            return lazy_step(p, p->fork_lazy);
    }
    return 0;
}

int instance_postcopy_serve(const char *address, const char *snapshot_file, char *message, size_t capacity) {
    (void)address; (void)snapshot_file;
    if (message && capacity) snprintf(message, capacity, "use embed/js/postcopy.mjs for Wasm postcopy serving");
    return -LINUX_ENOTSUP;
}
WASM_EXPORT("vmia_snapshot_head_cap") void vmia_snapshot_head_cap(uint32_t cap) { worker.lazy_head_cap = cap; }
WASM_EXPORT("vmia_snapshot_primary_ref") void vmia_snapshot_primary_ref(const char *url, uint32_t url_len,
                                                                         const char *etag, uint32_t etag_len) {
    size_t u = url && url_len < sizeof(worker.lazy_primary_url) ? url_len : 0;
    size_t e = etag && etag_len < sizeof(worker.lazy_primary_etag) ? etag_len : 0;
    if (u) memcpy(worker.lazy_primary_url, url, u);
    worker.lazy_primary_url[u] = 0;
    if (e) memcpy(worker.lazy_primary_etag, etag, e);
    worker.lazy_primary_etag[e] = 0;
}

static int wasm_stdio_snapshot_restore_cb(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                          GuestFdResource *out) {
    (void)restore;
    KernelSnapshotHostStream stream;
    int err = kernel_snapshot_get_host_stream(in, version, &stream);
    if (err) return err;
    return wasm_stdio_restore_stream(&worker.stdio, stream.stream, stream.flags, out);
}

static uint64_t wasm_snapshot_description_key(const GuestFdResource *file) {
    if (!file || !file->metadata) return 0;
    KernelObjectId id;
    if (kernel_tmpfs_share_file(file, NULL, 0, &id) > 0) return ((uint64_t)id.generation << 32) | id.index;
    return (uint64_t)(uintptr_t)file->metadata;
}

static int wasm_gles_dev_save(void *ctx, SnapshotWriter *out) {
    host_gpu_home_settle(worker.gpu_home);
    uint8_t *buf = NULL;
    size_t len = 0;
    int err = host_gles_snapshot_save((HostGles *)ctx, &buf, &len);
    if (err) return err;
    uint8_t codec = 0;
    uint8_t *comp = NULL;
    size_t stored = len;
    if (len >= 64) {
        comp = malloc(len);
        size_t comp_len = 0;
        if (comp && snapshot_lz4_compress(buf, len, comp, len, &comp_len) == 0 && comp_len + 16 < len) {
            codec = 1;
            stored = comp_len;
        } else {
            free(comp);
            comp = NULL;
        }
    }
    snapshot_put_u32(out, (uint32_t)len);
    snapshot_put_u32(out, (uint32_t)stored);
    snapshot_put_u8(out, codec);
    if (stored) snapshot_put_bytes(out, codec ? comp : buf, stored);
    free(comp);
    free(buf);
    return out->error;
}

static int wasm_gles_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                 struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    (void)files; (void)shared_objects;
    if (format_version != 2) return -LINUX_ENOTSUP;
    uint32_t raw_len = snapshot_get_u32(in);
    uint32_t stored_len = snapshot_get_u32(in);
    uint8_t codec = snapshot_get_u8(in);
    if (in->error || raw_len > (128u << 20) || stored_len > (128u << 20) || (codec != 0 && codec != 1))
        return -LINUX_EINVAL;
    if (codec == 0) {
        if (stored_len != raw_len) return -LINUX_EINVAL;
        uint8_t *buf = raw_len ? malloc(raw_len) : NULL;
        if (raw_len && !buf) return -LINUX_ENOMEM;
        if (raw_len) snapshot_get_bytes(in, buf, raw_len);
        int err = in->error ? in->error : host_gles_snapshot_restore((HostGles *)ctx, buf, raw_len);
        free(buf);
        return err;
    }
    uint8_t *comp = stored_len ? malloc(stored_len) : NULL;
    uint8_t *raw = raw_len ? malloc(raw_len) : NULL;
    if ((stored_len && !comp) || (raw_len && !raw)) { free(comp); free(raw); return -LINUX_ENOMEM; }
    if (stored_len) snapshot_get_bytes(in, comp, stored_len);
    int err = in->error ? in->error : snapshot_lz4_decompress(comp, stored_len, raw, raw_len);
    free(comp);
    if (!err) err = host_gles_snapshot_restore((HostGles *)ctx, raw, raw_len);
    free(raw);
    return err;
}

static KernelSnapshotDevice wasm_gles_snapshot_device(HostGles *gles) {
    return (KernelSnapshotDevice){
        .device_type = "display.gpu",
        .instance_name = "gpu-0",
        .format_version = 2,
        .flags = 0,
        .ctx = gles,
        .save = wasm_gles_dev_save,
        .restore = wasm_gles_dev_restore,
    };
}

static int wasm_extra_save_cb(void *host, SnapshotWriter *out) {
    (void)host;
    if (!display_gui_wayland(worker.display) && !worker.x11 && !worker.gles) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = 0;
    if (!err && worker.gles) {
        KernelSnapshotDevice gpu_dev = wasm_gles_snapshot_device(worker.gles);
        err = kernel_snapshot_devices_add(&devs, &gpu_dev);
    }
    if (!err && display_gui_wayland(worker.display)) {
        KernelSnapshotDevice wl_dev = wayland_kernel_snapshot_device(display_gui_wayland(worker.display), RUN_DISPLAY_WAYLAND);
        err = kernel_snapshot_devices_add(&devs, &wl_dev);
    }
    if (!err && worker.x11) {
        KernelSnapshotDevice x11_dev = x11_kernel_snapshot_device(worker.x11, "x11-0");
        err = kernel_snapshot_devices_add(&devs, &x11_dev);
    }
    if (!err) err = kernel_snapshot_devices_save(&devs, out);
    kernel_snapshot_devices_destroy(&devs);
    return err;
}

static int wasm_stream_emit(void *ctx, const void *data, size_t size);

static int wasm_snapshot_stream_emit(void *ctx, const void *data, size_t size) {
    (void)ctx;
    return size ? (int)wasm_snapshot_emit_import(data, (uint32_t)size) : 0;
}

static int save_one_wasm_process_to(WasmProcess *self, SnapshotMemberRole role,
                                    uint64_t (*desc_key)(const GuestFdResource *),
                                    SnapshotColdPoolInternFn cold_pool_intern, void *cold_pool_ctx,
                                    int (*emit)(void *, const void *, size_t), void *emit_ctx,
                                    char *err_msg, size_t err_cap) {
    size_t count = 0;
    for (KernelTask *tk = self->process.tasks; tk; tk = tk->next_task) ++count;
    if (!count) {
        snprintf(err_msg, err_cap, "pid %d has no live thread", (int)self->process.pid);
        return -LINUX_ESRCH;
    }
    KernelSnapshotThread *threads = calloc(count, sizeof(*threads));
    GuestContext *snap_regs = calloc(count, sizeof(*snap_regs));
    if (!threads || !snap_regs) {
        free(threads);
        free(snap_regs);
        return -LINUX_ENOMEM;
    }
    size_t idx = 0;
    for (KernelTask *tk = self->process.tasks; tk; tk = tk->next_task) {
        WasmThread *t = thread_of(tk);
        save_regs(t);
        // Copy registers into a snapshot-local buffer so kernel_snapshot_prepare_parked()
        // never mutates the live thread's t->regs when the process continues after snapshot.
        snap_regs[idx] = t->regs;
        // A call not made yet, which another worker or what it waits for was to make: made after the restore.
        if (t->parked) kernel_snapshot_prepare_parked(tk, self->process.abi, &snap_regs[idx], t->call.number);
        else if (t->lazy_retry && self->process.abi->syscall_restart)
            self->process.abi->syscall_restart(&snap_regs[idx], t->call.number);
        threads[idx] = (KernelSnapshotThread){
            .task = tk,
            .regs = &snap_regs[idx],
            .tls = t->s.fs_base,
            .gs_base = t->s.gs_base,
            .clear_child_tid = t->clear_child_tid,
        };
        ++idx;
    }
    SnapshotStaticHeat static_heat;
    SnapshotHeatPolicy heat_policy;
    MmSpace mm = wasm_space_view(&self->space);
    KernelSnapshotSave save = {
        .process = &self->process,
        .memory = &mm,
        .files = &self->kernel_files,
        .proc = &worker.mounts.vfs.proc,
        .cpu = &worker.cpu,
        .isa = &worker.isa,
        .brk_start = self->space.brk_start,
        .brk = self->space.brk,
        .threads = threads,
        .thread_count = count,
        .host = self,
        .session_member = role,
        .description_key = desc_key,
        .compress_blocks = 1,
        .incremental = worker.snapshot_incremental,
        .stream_direct = (emit == wasm_stream_emit || emit == wasm_snapshot_stream_emit) ? 1 : 0,
        .cold_pool_intern = cold_pool_intern,
        .cold_pool_context = cold_pool_ctx,
        .extra_save = (role != SNAPSHOT_SESSION_PEER && (worker.display || worker.x11 || worker.gles)) ? wasm_extra_save_cb : NULL,
    };
    if (!save.stream_direct) {
        snapshot_heat_static_init(&static_heat, &save, &heat_policy);
        for (KernelTask *tk = self->process.tasks; tk; tk = tk->next_task) {
            WasmThread *t = thread_of(tk);
            snapshot_heat_static_add(&static_heat, t->s.gpr[X86_RSP], UINT64_C(64) << 10);
            snapshot_heat_static_add(&static_heat, t->s.rip, UINT64_C(64) << 10);
        }
        save.heat = &heat_policy;
    }
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, emit_ctx);
    int err = kernel_snapshot_save(&save, &writer);
    snapshot_writer_release(&writer);
    free(snap_regs);
    free(threads);
    if (err) snprintf(err_msg, err_cap, "%s", save.message[0] ? save.message : "save failed");
    return err;
}

static int save_one_wasm_process(WasmProcess *self, SnapshotMemberRole role,
                                 uint64_t (*desc_key)(const GuestFdResource *),
                                 SnapshotColdPoolInternFn cold_pool_intern, void *cold_pool_ctx,
                                 SnapshotBuffer *out_buf, char *err_msg, size_t err_cap) {
    int err = save_one_wasm_process_to(self, role, desc_key, cold_pool_intern, cold_pool_ctx,
                                       snapshot_collect, out_buf, err_msg, err_cap);
    if (err) {
        if (out_buf) { free(out_buf->data); *out_buf = (SnapshotBuffer){0}; }
    }
    return err;
}

typedef struct {
    WasmProcess *procs[SNAPSHOT_SESSION_LIMIT];
    SnapshotColdPoolInternFn cold_pool_intern;
    void *cold_pool_ctx;
} WasmSessionSaveCtx;

static void wasm_set_cold_pool_cb(void *host, SnapshotColdPoolInternFn intern, void *intern_ctx) {
    WasmSessionSaveCtx *ctx = host;
    ctx->cold_pool_intern = intern;
    ctx->cold_pool_ctx = intern_ctx;
}

static int wasm_capture_member_cb(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                                  SnapshotBuffer *out_buf, char *err_msg, size_t err_cap) {
    (void)pid;
    WasmSessionSaveCtx *ctx = host;
    int err = save_one_wasm_process(ctx->procs[index], role,
                                    role == SNAPSHOT_STANDALONE ? NULL : wasm_snapshot_description_key,
                                    ctx->cold_pool_intern, ctx->cold_pool_ctx,
                                    out_buf, err_msg, err_cap);
    if (!err && out_buf->data && out_buf->size && out_buf->capacity > out_buf->size) {
        void *shrunk = realloc(out_buf->data, out_buf->size);
        if (shrunk) { out_buf->data = shrunk; out_buf->capacity = out_buf->size; }
    }
    return err;
}

// Why a snapshot was not taken, as core says it (kernel_snapshot_session_save's message): kept for
// the embedder (vmia_snapshot_error), which says it as `vmia snapshot` says it natively ("no
// snapshot: ..."), rather than written into the guest's terminal.
static void *snapshot_refused(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void *snapshot_refused(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(worker.snapshot_error, sizeof(worker.snapshot_error), format, args);
    va_end(args);
    return NULL;
}

// Whether the snapshots taken from now on are increments (KernelSnapshotSave.incremental).
WASM_EXPORT("vmia_snapshot_incremental") void vmia_snapshot_incremental(int on) { worker.snapshot_incremental = on != 0; }

// Has the helper workers stop between two slices, so that nothing changes a process's memory, files or
// tasks while they are saved. Of the first worker, and may nest.
static void helpers_pause(void) {
#ifdef __wasm_atomics__
    if (worker.mt_pauses++) return;
    atomic_store_explicit(&worker.mt_pause_req, 1, memory_order_release);
    for (int spin = 0; spin < 2000; ++spin) {
        int active = atomic_load_explicit(&worker.mt_active_helpers, memory_order_acquire);
        if (active <= 0) break;
        __builtin_wasm_memory_atomic_wait32((int *)&worker.mt_active_helpers, active, 1000000LL /* 1 ms */);
    }
#endif
}
static void helpers_resume(void) {
#ifdef __wasm_atomics__
    if (!--worker.mt_pauses) atomic_store_explicit(&worker.mt_pause_req, 0, memory_order_release);
#endif
}

// `held`: the guest stands still from now to the call with 0, and the embedder's GPU has done all it was
// asked: what the embedder keeps of it (vmia.mjs, snapshotAsync) and a snapshot taken meanwhile fit.
WASM_EXPORT("vmia_snapshot_hold") void vmia_snapshot_hold(int32_t held) {
    if (!held) {
        helpers_resume();
        return;
    }
    helpers_pause();
    if (worker.gpu_home) host_gpu_home_settle(worker.gpu_home);
}

// The reason the last vmia_snapshot_take returned NULL, NUL-terminated in `out` (at most
// `capacity` bytes): its length, 0 when it was taken.
WASM_EXPORT("vmia_snapshot_error") uint32_t vmia_snapshot_error(char *out, uint32_t capacity) {
    if (!out || !capacity) return 0;
    snprintf(out, capacity, "%s", worker.snapshot_error);
    return (uint32_t)strlen(out);
}

WASM_EXPORT("vmia_snapshot_take") void *vmia_snapshot_take(uint32_t *out_size) {
    if (out_size) *out_size = 0;
    worker.snapshot_error[0] = 0;
    if (!worker.started || worker.finished || !worker.first)
        return snapshot_refused("the guest is not running");

    helpers_pause();

    WasmSessionSaveCtx ctx = {0};
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned proc_count = 0;
    if (worker.first->process.tasks) {
        ctx.procs[proc_count] = worker.first;
        pids[proc_count++] = (uint32_t)worker.first->process.pid;
    }
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        if (kp == &worker.first->process || !kp->tasks) continue;
        if (proc_count >= SNAPSHOT_SESSION_LIMIT) {
            helpers_resume();
            return snapshot_refused("the instance has more than %u processes", (unsigned)SNAPSHOT_SESSION_LIMIT);
        }
        ctx.procs[proc_count] = process_of(kp);
        pids[proc_count++] = (uint32_t)kp->pid;
    }
    if (!proc_count) {
        helpers_resume();
        return snapshot_refused("the guest has no live process");
    }

    char err_msg[256] = {0};
    SnapshotBuffer out_buf = {0};
    const KernelSnapshotSessionSaveOps ops = {
        .capture_member = wasm_capture_member_cb,
        .set_cold_pool = wasm_set_cold_pool_cb,
    };
    int err = kernel_snapshot_session_save(snapshot_collect, &out_buf, pids, proc_count, &ops, &ctx,
                                           err_msg, sizeof(err_msg));
    helpers_resume();
    if (err || !out_buf.data) {
        free(out_buf.data);
        if (err_msg[0]) return snapshot_refused("%s", err_msg);
        return snapshot_refused("the snapshot failed (Linux errno %d)", -err);
    }
    if (out_size) *out_size = (uint32_t)out_buf.size;
    return out_buf.data;
}

static int wasm_stream_emit(void *ctx, const void *data, size_t size) {
    (void)ctx;
    const unsigned char *p = data;
    while (size > 0) {
        uint32_t chunk = size > (16u << 20) ? (16u << 20) : (uint32_t)size;
        int32_t rc = wasm_snapshot_write_import(p, chunk);
        if (rc < 0) return rc;
        p += chunk;
        size -= chunk;
    }
    return 0;
}

static int spool_keep(void *context, const void *data, uint32_t size) {
    (void)context;
    return wasm_snapshot_keep_import(data, size);
}
static int spool_read(void *context, uint32_t part, uint32_t offset, void *data, uint32_t size) {
    (void)context;
    return wasm_snapshot_kept_import(part, offset, data, size);
}
static void spool_drop(void *context, uint32_t part) {
    (void)context;
    wasm_snapshot_drop_import(part);
}
static const SnapshotSpool wasm_spool = {.keep = spool_keep, .read = spool_read, .drop = spool_drop};

static int wasm_snapshot_run_stream(int (*emit)(void *, const void *, size_t)) {
    worker.snapshot_error[0] = 0;
    if (!worker.started || worker.finished || !worker.first) {
        snapshot_refused("the guest is not running");
        return -LINUX_EINVAL;
    }
    helpers_pause();
    WasmSessionSaveCtx ctx = {0};
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned proc_count = 0;
    if (worker.first->process.tasks) {
        ctx.procs[proc_count] = worker.first;
        pids[proc_count++] = (uint32_t)worker.first->process.pid;
    }
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        if (kp == &worker.first->process || !kp->tasks) continue;
        if (proc_count >= SNAPSHOT_SESSION_LIMIT) {
            helpers_resume();
            snapshot_refused("the instance has more than %u processes", (unsigned)SNAPSHOT_SESSION_LIMIT);
            return -LINUX_ENOSPC;
        }
        ctx.procs[proc_count] = process_of(kp);
        pids[proc_count++] = (uint32_t)kp->pid;
    }
    if (!proc_count) {
        helpers_resume();
        snapshot_refused("the guest has no live process");
        return -LINUX_ESRCH;
    }
    char err_msg[256] = {0};
    int err;
    if (proc_count == 1 && emit == wasm_stream_emit) {
        err = save_one_wasm_process_to(ctx.procs[0], SNAPSHOT_STANDALONE, NULL, NULL, NULL,
                                       emit, NULL, err_msg, sizeof(err_msg));
    } else {
        const KernelSnapshotSessionSaveOps ops = {
            .capture_member = wasm_capture_member_cb,
            .set_cold_pool = wasm_set_cold_pool_cb,
            .spool = &wasm_spool,
        };
        err = kernel_snapshot_session_save(emit, NULL, pids, proc_count, &ops, &ctx,
                                           err_msg, sizeof(err_msg));
        wasm_snapshot_drop_import(UINT32_MAX);
    }
    helpers_resume();
    if (err) {
        if (err_msg[0]) snapshot_refused("%s", err_msg);
        else snapshot_refused("the snapshot failed (Linux errno %d)", -err);
        return err;
    }
    return 0;
}

WASM_EXPORT("vmia_snapshot_take_stream") int32_t vmia_snapshot_take_stream(void) {
    return wasm_snapshot_run_stream(wasm_stream_emit) ? -1 : 0;
}

WASM_EXPORT("vmia_snapshot_stream") int32_t vmia_snapshot_stream(void) {
    return wasm_snapshot_run_stream(wasm_snapshot_stream_emit);
}

WASM_EXPORT("vmia_snapshot_members_begin") int32_t vmia_snapshot_members_begin(void) {
    worker.snapshot_error[0] = 0;
    worker.stream_count = 0;
    if (!worker.started || worker.finished || !worker.first) {
        snapshot_refused("the guest is not running");
        return -LINUX_EINVAL;
    }
    if (worker.first->process.tasks) {
        worker.stream_procs[worker.stream_count] = worker.first;
        worker.stream_pids[worker.stream_count++] = (uint32_t)worker.first->process.pid;
    }
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        if (kp == &worker.first->process || !kp->tasks) continue;
        if (worker.stream_count >= SNAPSHOT_SESSION_LIMIT) {
            snapshot_refused("the instance has more than %u processes", (unsigned)SNAPSHOT_SESSION_LIMIT);
            return -LINUX_ENOSPC;
        }
        worker.stream_procs[worker.stream_count] = process_of(kp);
        worker.stream_pids[worker.stream_count++] = (uint32_t)kp->pid;
    }
    if (!worker.stream_count) {
        snapshot_refused("the guest has no live process");
        return -LINUX_ESRCH;
    }
    return (int32_t)worker.stream_count;
}

WASM_EXPORT("vmia_snapshot_member_pid") uint32_t vmia_snapshot_member_pid(uint32_t idx) {
    return idx < worker.stream_count ? worker.stream_pids[idx] : 0;
}

WASM_EXPORT("vmia_snapshot_member_stream") int32_t vmia_snapshot_member_stream(uint32_t idx) {
    worker.snapshot_error[0] = 0;
    if (idx >= worker.stream_count) return -LINUX_EINVAL;
    SnapshotMemberRole role = worker.stream_count == 1 ? SNAPSHOT_STANDALONE
                              : (idx == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER);
    char err_msg[256] = {0};
    int err = save_one_wasm_process(worker.stream_procs[idx], role,
                                    role == SNAPSHOT_STANDALONE ? NULL : wasm_snapshot_description_key,
                                    NULL, NULL, NULL, err_msg, sizeof(err_msg));
    if (err) {
        if (err_msg[0]) snapshot_refused("%s", err_msg);
        else snapshot_refused("member %u save failed (%d)", idx, err);
    }
    return err;
}

typedef struct WasmSessionRestoreHost WasmSessionRestoreHost;

typedef struct {
    WasmProcess *process;
    KernelSnapshotRestoredThreads threads;
    WasmSessionRestoreHost *session_host;
} WasmRestoreCtx;

static int wasm_restore_thread_cb(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record,
                                  KernelTask **task_out) {
    WasmRestoreCtx *ctx = restore->host;
    WasmProcess *self = ctx->process;
    WasmThread *t = NULL;
    if (ctx->threads.count == 0) {
        t = &self->main_thread;
    } else {
        t = calloc(1, sizeof(*t));
        if (!t) return -LINUX_ENOMEM;
        t->process = self;
        t->task = (KernelTask){.process = &self->process};
        ir_interp_init(&t->interp);
    }
    t->task.tid = (int32_t)record->tid;
    t->s.fs_base = record->tls;
    t->s.gs_base = record->gs_base;
    t->clear_child_tid = record->clear_child_tid;
    int err = kernel_snapshot_threads_add(&ctx->threads, t, record);
    if (err) {
        if (t != &self->main_thread) free(t);
        return err;
    }
    *task_out = &t->task;
    return 0;
}

// Match only windows the recorder can produce. An address alone cannot
// identify restored executable bytes. Never force lazy pages in at restore.
static int restored_window_matches(const GuestMemory *mem, const GuestRegion *reg, const ShadowShareRegionKey *key) {
    if (mem->lazy || (reg->permissions & GUEST_SHARED) || key->kind != SHADOW_SHARE_CONTENT) return 0;
    uint64_t start;
    size_t size;
    profile_window(reg, key->start, &start, &size);
    if (key->start != start || key->origin != start || key->end != start + size || key->identity[0] != size ||
        guest_memory_ready(mem, start, size) || tls_lazy_pending)
        return 0;
    unsigned char *copy = malloc(size);
    if (!copy) return 0;
    guest_memory_read(mem, start, copy, size);
    ShadowContentIdentity content = {.size = size};
    if (!wasm_image_sha256(copy, size, content.sha256)) sha256(copy, size, content.sha256);
    free(copy);
    ShadowShareRegionKey actual = shadow_share_content_key(&content, start, size, 0);
    actual.identity[5] = key->identity[5];
    return !memcmp(actual.identity, key->identity, sizeof(actual.identity));
}

static int restored_exe_matches(WasmProcess *self, const GuestRegion *reg, const ShadowShareRegionKey *key,
                                int *exe_statted, uint64_t *exe_size) {
    if (key->kind != SHADOW_SHARE_CONTENT) return 0;
    uint64_t start = reg->start.value, end = start + reg->size;
    if (key->start != start || key->end != end || !key->identity[0]) return 0;
    if (*exe_statted == 0) {
        *exe_statted = -1;
        const char *exe = worker.mounts.vfs.proc.exe_path;
        if (exe[0]) {
            GuestFileDescription *desc = NULL;
            if (kernel_files_open(&self->kernel_files, exe, KOPEN_RDONLY, &desc) == 0) {
                const GuestFdResource *res = guest_file_resource(desc);
                KernelStat st = {0};
                if (res && res->ops && res->ops->stat && res->ops->stat(res->metadata, &st) == 0 && st.size > 0) {
                    *exe_size = (uint64_t)st.size;
                    *exe_statted = 1;
                }
                guest_file_release(desc);
            }
        }
    }
    return *exe_statted == 1 && *exe_size == key->identity[0];
}

static void aot_attach_restored(WasmProcess *self) {
    if (aot.off || !aot.image_count) return;
    const GuestMemory *mem = &self->space.memory;
    int exe_statted = 0;
    uint64_t exe_size = 0;
    for (size_t r = 0; r < mem->region_count; ++r) {
        GuestRegion reg = *guest_region_at(mem, r);
        if (!(reg.permissions & GUEST_EXEC) || (reg.permissions & GUEST_WRITE)) continue;
        uint64_t start = reg.start.value, end = start + reg.size;
        for (size_t i = 0; i < aot.image_count; ++i) {
            AotImage *im = &aot.images[i];
            if (im->retired || !im->fingerprint) continue;
            for (uint32_t j = 0; j < im->image.header->region_count; ++j) {
                const ShadowShareRegionKey *k = &im->image.regions[j];
                if (k->start < start || k->start >= end || k->end > end || k->end <= k->start) continue;
                int dup = 0;
                for (size_t m = 0; m < self->aot_map_count; ++m) {
                    const ShadowShareRegionKey *mapped = &self->aot_maps[m].key;
                    if (mapped->start < k->end && mapped->end > k->start && mapped->identity[5] == k->identity[5])
                        dup = 1;
                }
                if (dup) continue;
                if (!restored_window_matches(mem, &reg, k) &&
                    !restored_exe_matches(self, &reg, k, &exe_statted, &exe_size))
                    continue;
                if (self->aot_map_count == self->aot_map_capacity) {
                    size_t cap = self->aot_map_capacity ? self->aot_map_capacity * 2 : 8;
                    AotMapping *grown = realloc(self->aot_maps, cap * sizeof(*grown));
                    if (!grown) return;
                    self->aot_maps = grown;
                    self->aot_map_capacity = cap;
                }
                self->aot_maps[self->aot_map_count++] = (AotMapping){
                    .key = *k,
                    .generation = aot.generation - 1,
                };
            }
        }
    }
}

struct WasmSessionRestoreHost {
    WasmProcess *leader;
    const RunSpec *spec;
    const char *remap;
    WasmProcess *procs[SNAPSHOT_SESSION_LIMIT];
    MmSpace spaces[SNAPSHOT_SESSION_LIMIT];
    WasmRestoreCtx ctxs[SNAPSHOT_SESSION_LIMIT];
    unsigned restored_count;
    KernelSnapshotDeviceInbox dev_inbox;
};

static const KernelSnapshotFileKind wasm_host_kinds[] = {
    {KERNEL_SNAPSHOT_FILE_HOST_STREAM, KERNEL_SNAPSHOT_HOST_STREAM_VERSION,
     wasm_stdio_snapshot_restore_cb, NULL},
};

static int wasm_extra_section_cb(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags, SnapshotReader *in) {
    (void)flags;
    if (type != SNAPSHOT_DEVICE) return 0;
    WasmRestoreCtx *ctx = restore->host;
    WasmSessionRestoreHost *h = ctx ? ctx->session_host : NULL;
    if (!h || !in->size) return 0;
    return kernel_snapshot_device_inbox_push(&h->dev_inbox, in);
}

static int wasm_after_all_cb(void *host, struct KernelSnapshotObject **shared_objects,
                             char *err_msg, size_t err_cap) {
    WasmSessionRestoreHost *h = host;
    // The display's sockets are nodes of the guest's file systems, which are the snapshot's from now
    // on: it starts here and not before the restore. One is wanted when the snapshot has a display's
    // state, or --gui asks for one, the guest having had none until now.
    int shown = kernel_snapshot_device_inbox_has_type(&h->dev_inbox, "display.wayland") ||
                kernel_snapshot_device_inbox_has_type(&h->dev_inbox, "display.x11");
    if (!worker.display && !worker.x11 && (shown || h->spec->gui)) {
        KernelTask *before = kernel_current;
        kernel_current = &h->leader->main_thread.task; // whose credentials the nodes are made with
        const char *why = start_display(h->leader, h->spec->gui);
        kernel_current = before;
        if (why) {
            snprintf(err_msg, err_cap, "%s", why);
            return -LINUX_ENODEV;
        }
    }
    if (!h->dev_inbox.count) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    int err = 0;
    if (!err && worker.gles) {
        KernelSnapshotDevice gpu_dev = wasm_gles_snapshot_device(worker.gles);
        err = kernel_snapshot_devices_add(&devs, &gpu_dev);
    }
    if (!err && display_gui_wayland(worker.display)) {
        KernelSnapshotDevice wl_dev = wayland_kernel_snapshot_device(display_gui_wayland(worker.display), RUN_DISPLAY_WAYLAND);
        err = kernel_snapshot_devices_add(&devs, &wl_dev);
    }
    if (!err && worker.x11) {
        KernelSnapshotDevice x11_dev = x11_kernel_snapshot_device(worker.x11, "x11-0");
        err = kernel_snapshot_devices_add(&devs, &x11_dev);
    }
    if (!err) {
        err = kernel_snapshot_device_inbox_restore_all(&h->dev_inbox, &devs, &h->leader->kernel_files,
                                                       shared_objects, err_msg, err_cap);
    }
    if (!err && worker.x11 && worker.gles) x11_kernel_present_gpu(worker.x11);
    kernel_snapshot_devices_destroy(&devs);
    kernel_snapshot_device_inbox_destroy(&h->dev_inbox);
    return err;
}

static int wasm_prepare_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                  const SnapshotSource *parent_source, uint64_t member_offset,
                                  KernelSnapshotRestore *restore_out, char *err_msg, size_t err_cap) {
    (void)pid;
    (void)member_offset;
    WasmSessionRestoreHost *h = host;
    WasmProcess *proc = is_leader ? h->leader : make_process();
    if (!proc) {
        snprintf(err_msg, err_cap, "no memory for restored peer process");
        return -LINUX_ENOMEM;
    }
    if (!is_leader) {
        guest_fd_table_init(&proc->files);
        if (kernel_files_inherit(&h->leader->kernel_files, &proc->kernel_files, &proc->files, 0)) {
            free_process(proc);
            snprintf(err_msg, err_cap, "no memory for restored peer files");
            return -LINUX_ENOMEM;
        }
    }
    wasm_space_enable_64bit(&proc->space);

    SnapshotLazy *lazy = NULL;
    if (h->spec->restore_lazy) {
        if (is_leader) {
            wasm_snapshot_lazy_host_init(&worker.lazy_host, &proc->space.memory, &worker.lazy_ops);
            snapshot_lazy_init(&worker.lazy, &proc->space.memory, parent_source, &worker.lazy_ops,
                               &worker.lazy_host, 0);
            worker.lazy_active = 1;
            lazy = &worker.lazy;
        } else {
            SnapshotLazy *pl = calloc(1, sizeof(*pl));
            if (!pl) {
                kernel_process_fork_release(&proc->process, &proc->files, &proc->kernel_files);
                free_process(proc);
                snprintf(err_msg, err_cap, "no memory for peer lazy pager");
                return -LINUX_ENOMEM;
            }
            wasm_snapshot_lazy_host_init(&proc->fork_lazy_host, &proc->space.memory, &proc->fork_lazy_ops);
            snapshot_lazy_init(pl, &proc->space.memory, parent_source, &proc->fork_lazy_ops,
                               &proc->fork_lazy_host, 0);
            proc->fork_lazy = pl;
            lazy = pl;
        }
        if (lazy && worker.lazy_primary_url[0])
            (void)snapshot_lazy_set_primary_ref(lazy, worker.lazy_primary_url, worker.lazy_primary_etag);
    }

    wasm_events_registry_init(&proc->epolls, &proc->files);
    h->procs[index] = proc;
    h->spaces[index] = wasm_space_view(&proc->space);
    h->ctxs[index] = (WasmRestoreCtx){.process = proc, .session_host = h};
    *restore_out = (KernelSnapshotRestore){
        .process = &proc->process,
        .memory = &h->spaces[index],
        .files = &proc->kernel_files,
        .proc = is_leader ? &worker.mounts.vfs.proc : NULL,
        .epolls = &proc->epolls,
        .host_cpu = &worker.executes,
        .translator = &x86_isa_translator,
        .host_kinds = wasm_host_kinds,
        .host_kind_count = sizeof(wasm_host_kinds) / sizeof(wasm_host_kinds[0]),
        .remap = h->remap,
        .thread = wasm_restore_thread_cb,
        .host = &h->ctxs[index],
        .open_base_source = wasm_open_base_source,
        .lazy = lazy,
        .head_read_cap = worker.lazy_head_cap,
        .extra_section = wasm_extra_section_cb,
    };
    return 0;
}

static int wasm_finish_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                 KernelSnapshotRestore *restore, char *err_msg, size_t err_cap) {
    (void)pid;
    tls_lazy_pending = 0; // optional Hot Bundle prefetch during restore may yield -EAGAIN; runtime faults re-trigger cleanly
    WasmSessionRestoreHost *h = host;
    WasmProcess *proc = h->procs[index];
    WasmRestoreCtx *ctx = &h->ctxs[index];
    if (!ctx->threads.count) {
        snprintf(err_msg, err_cap, "snapshot member has no thread");
        return -LINUX_EINVAL;
    }
    if (is_leader) {
        worker.cpu = restore->cpu;
        guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.executes, &x86_isa_translator);
        guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
        guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));
    }
    proc->space.brk_start = restore->brk_start;
    proc->space.brk = restore->brk;
    kernel_signal_set_cpu(&proc->process, &worker.cpu);

    for (size_t i = 0; i < ctx->threads.count; ++i) {
        WasmThread *t = ctx->threads.threads[i].thread;
        int dec_err = x86_cpu_state_restore(&t->s, &t->regs, t->xsave, sizeof t->xsave, &worker.env, &guest_abi_x86_64,
                                            ctx->threads.threads[i].regs, ctx->threads.threads[i].regs_size,
                                            t->s.fs_base, ctx->threads.threads[i].gs_base);
        if (dec_err) {
            kernel_snapshot_threads_release(&ctx->threads);
            snprintf(err_msg, err_cap, "cannot decode snapshot thread registers");
            return dec_err;
        }
        proc->live_threads++;
        kernel_task_link(&t->task);
        kernel_sched_add(&worker.sched, &t->sched, &t->task);
    }
    kernel_snapshot_threads_release(&ctx->threads);
    // The restored process table knows no host of any process (snapshot_process_table.c,
    // take_record): each says it runs here, the leader too, or no signal of a process group (the
    // terminal's SIGINT, SIGWINCH; kill(0, ...)) reaches it (process_table.c, signal_group).
    if (!is_leader) kernel_process_set_add(&worker.inprocess.set, &proc->process);
    (void)kernel_ptable_set_host(worker.instance.instance.processes, proc->process.pid, HOST_PROCESS, 0);
    aot_attach_restored(proc);
    h->restored_count = index + 1;
    return 0;
}

// The guest is whole, started or restored: the helper workers may run its threads from now on.
static void release_helpers(void) {
    kernel_mutex_lock(&worker.mt_lock);
    atomic_store_explicit(&worker.mt_ready, 1, memory_order_release);
    kernel_cond_broadcast(&worker.mt_start_cond);
    kernel_mutex_unlock(&worker.mt_lock);
}

static int restore_wasm_snapshot(WasmProcess *self, const RunSpec *spec) {
    uint64_t snap_size = wasm_snapshot_size_import();
    if (!snap_size) return fail("restore requires vmia.snapshotSource(size, readRange)");
    wasm_snapshot_source_import_init(&worker.lazy_source, &worker.lazy_src, snap_size, wasm_snapshot_import_read_cb, NULL);
    const SnapshotSource *snap_source = &worker.lazy_source;
    // In cooperative async mode (lazy_head_cap > 0), the JS embedder maintains its own block cache
    // and primes 4 KiB section-header blocks; skip the 64 KiB SnapshotBlockCache wrapper so
    // metadata scans never over-fetch cold 64 KiB page payloads.
    if (!worker.lazy_head_cap && snapshot_block_cache_init(&worker.lazy_cache, &worker.lazy_source, 0, 0) == 0) {
        worker.lazy_cache_ready = 1;
        snap_source = &worker.lazy_cache.source;
    }
    if (worker.lazy_traced) {
        snapshot_source_trace_init(&worker.lazy_trace, snap_source);
        snap_source = &worker.lazy_trace.source;
    }

    char *remap = NULL;
    if (run_spec_remap(spec, &remap)) return fail("no memory for --remap");

    WasmSessionRestoreHost *h = calloc(1, sizeof(*h));
    if (!h) {
        free(remap);
        return fail("no memory for session restore host");
    }
    h->leader = self;
    h->spec = spec;
    h->remap = remap;

    char err_msg[256] = {0};
    const KernelSnapshotSessionRestoreOps ops = {
        .prepare_member = wasm_prepare_member_cb,
        .finish_member = wasm_finish_member_cb,
        .after_all = wasm_after_all_cb,
    };
    int err = kernel_snapshot_session_restore(snap_source, &ops, h, err_msg, sizeof(err_msg));
    if (!err) {
        for (unsigned i = 0; i < h->restored_count && !worker.stdio.console; ++i) {
            if (!kernel_pty_attach_console(&worker.instance.instance, &h->procs[i]->files, &worker.stdio.console) &&
                worker.stdio.console) {
                // The page's terminal starts empty: its size, and SIGWINCH, so that the shell draws its
                // prompt again (kernel_pty_console_attached).
                (void)wasm_stdio_attached(&worker.stdio, spec->tty ? spec->tty_cols : 0, spec->tty ? spec->tty_rows : 0);
            }
        }
    }
    kernel_snapshot_device_inbox_destroy(&h->dev_inbox);
    free(h);
    free(remap);
    if (err) {
        fprintf(stderr, "vmia: restore failed (%d): %s\n", err, err_msg[0] ? err_msg : "error");
        return INSTANCE_FAILED;
    }
    release_helpers();
    return 0;
}

static int wasm_hold_handle(Instance *instance, int64_t handle, int64_t *id) {
    (void)instance;
    if (!handle || !id) return -LINUX_EBADF;
    wasm_object_hold(wasm_object(handle));
    *id = handle;
    return 0;
}

static int wasm_fetch_handle(Instance *instance, int64_t id, int flags, int64_t *handle) {
    (void)instance, (void)flags;
    if (!id || !handle) return -LINUX_EBADF;
    wasm_object_open(wasm_object(id));
    *handle = id;
    return 0;
}

static int wasm_release_handle(Instance *instance, int64_t id) {
    (void)instance;
    if (id) wasm_object_give(wasm_object(id));
    return 0;
}

int instance_start(const RunSpec *spec) {
    if (worker.started) return fail("one instance per module");
    worker.started = 1;
    worker.spec = spec;
    linux_trace_set_mask(linux_trace_parse(run_spec_trace(spec)));
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) return fail("--user is not UID or UID:GID");
    // The guest's CPU: x86-64-v2 by default, the fastest the interpreter runs fresh programs; any
    // named baseline up to x86-64-v3-crypto, all of which it executes (refactor/34-wasm.md
    // section 5.4, 37-ir.md section 5.2). A restored snapshot brings its own (wasm_finish_member_cb).
    const char *message = guest_cpu_model_init(&worker.executes, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, NULL, NULL);
    if (message) return fail(message);
    GuestCpuBaseline baseline = GUEST_CPU_X86_64_V2;
    if (spec->cpu) {
        int parsed = guest_cpu_baseline_parse(GUEST_X86_64, spec->cpu);
        if (parsed < 0 || parsed == GUEST_CPU_HOST)
            return fail("the interpreter runs a named baseline up to x86-64-v3-crypto: --cpu x86-64-v2, x86-64-v3-crypto, ...");
        baseline = (GuestCpuBaseline)parsed;
    }
    message = guest_cpu_model_init(&worker.cpu, GUEST_X86_64, baseline, NULL, NULL);
    if (message) return fail(message);
    worker.cpu.signature = WASM_CPU_SIGNATURE; // the vendor, GenuineIntel, is the model's without a host
    if (guest_cpu_model_check(&worker.cpu, &worker.executes, NULL, NULL))
        return fail("the interpreter runs x86-64-v3-crypto at most: --cpu x86-64-v3-crypto");
    guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.executes, &x86_isa_translator);
    if (aot_start()) return 2; // a command line not understood
    worker.env = (X86CpuEnv){.cpu = &worker.cpu, .host_cpuid = wasm_host_cpuid, .tsc = read_tsc};
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    wasm_cross_init(read_tsc);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));

    // The instance: its state is this module's alone (zeroed is empty), and every process is here.
    worker.shared = wasm_linear_grow(sizeof(*worker.shared));
    if (!worker.shared) return fail("no memory for the instance");
    if (kernel_local_instance_init(&worker.instance, worker.shared, 1, &wasm_process_table_host, kernel_wake_host(),
                                   &worker.inprocess.set))
        return fail("cannot make the instance");
#ifndef __wasm_atomics__
    worker.instance.processes.transfers = NULL; // M:1 cannot wait in place for remote calls
#endif
    worker.instance.instance.hold_handle = wasm_hold_handle;
    worker.instance.instance.fetch_handle = wasm_fetch_handle;
    worker.instance.instance.release_handle = wasm_release_handle;
    const char *egress_error = configure_egress();
    if (egress_error) {
        fprintf(stderr, "vmia: --egress or --dns: %s\n", egress_error);
        return INSTANCE_FAILED;
    }
    kernel_mutex_init(&worker.gone_lock);
    kernel_mutex_init(&worker.mt_lock);
    kernel_mutex_init(&worker.aot_lock);
    kernel_cond_init(&worker.mt_start_cond);
    kernel_sched_init(&worker.sched, &sched_host, run_slice, NULL);
    kernel_wake_use_sched(&worker.instance.wake, &worker.sched);

    if (ir_cache_init(&worker.cache, CACHE_BITS, WASM_CACHE_MIN)) return fail("no memory for the block cache");
    worker.cache_pressure[0].least = WASM_CACHE_MIN;
    worker.cache_pressure[0].most = WASM_CACHE_MAX;
    if (spec->gpu != RUN_GPU_OFF) {
        int want_force = spec->gpu == RUN_GPU_ON;
        if (want_force || wasm_gl_available() || wasm_vk_available()) {
            const char *gpu_error = start_gpu(spec->gpu_caps);
            if (gpu_error && want_force) {
                fprintf(stderr, "vmia: --gpu: %s\n", gpu_error);
                return INSTANCE_FAILED;
            }
        }
    }
    worker.instance.instance.swap = wasm_swap_host();
    if (spec->audio) {
        worker.instance.instance.audio = kernel_audio_new(wasm_audio_host());
        if (!worker.instance.instance.audio) {
            fprintf(stderr, "vmia: --audio: cannot initialize audio\n");
            return INSTANCE_FAILED;
        }
    }

    WasmProcess *self = make_process();
    if (!self) return fail("no memory for the first process");
    // Full 48-bit guest address space enabled by default so Wine 11.8 preloader high-band
    // reservations (0x7ffffe000000..0x7fffffff0000) work out of the box without any --debug flag.
    wasm_space_enable_64bit(&self->space);
    worker.first = self;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) return fail("the guest's CPU has no signal frame layout");
    if (kernel_process_start(&self->main_thread.task, HOST_PROCESS, 1, NULL))
        return fail("cannot enter the process table");
    kernel_inprocess_init(&worker.inprocess, &self->process, &inprocess_ops, NULL, HOST_PROCESS);
    kernel_wake_set_receiver(&worker.instance.wake, kernel_process_set_relay, &worker.inprocess.set);

    guest_fd_table_init(&self->files);
    wasm_events_registry_init(&self->epolls, &self->files);
    const char *mount_error = mount_file_systems(self);
    if (mount_error) return fail(mount_error);
    if (spec->restore) {
        if (wasm_stdio_open(&worker.stdio, &self->files)) return fail("cannot make the standard streams");
        return restore_wasm_snapshot(self, spec);
    }
    if (spec->tty ? wasm_stdio_open_console(&worker.stdio, &self->main_thread.task, &self->files, spec->tty_cols,
                                            spec->tty_rows)
                  : wasm_stdio_open(&worker.stdio, &self->files))
        return fail(spec->tty ? "cannot make the terminal" : "cannot make the standard streams");

    RunStrings environment;
    char *no_environment[] = {NULL};
    if (run_spec_environment(spec, no_environment, &environment)) return fail("no memory for the environment");
    // Isolate guest GLES/EGL driver in /usr/lib/vmia so package managers never overwrite or conflict with it.
    char *gpu_ld_alloc = NULL;
    if (worker.instance.instance.gpu) {
        int found = 0;
        for (size_t i = 0; i < environment.count; ++i) {
            if (strncmp(environment.items[i], "LD_LIBRARY_PATH=", 16) == 0) {
                if (strncmp(environment.items[i] + 16, "/usr/lib/vmia", 13) != 0) {
                    size_t len = strlen(environment.items[i]) + 32;
                    gpu_ld_alloc = malloc(len);
                    if (gpu_ld_alloc) {
                        snprintf(gpu_ld_alloc, len, "LD_LIBRARY_PATH=/usr/lib/vmia:%s", environment.items[i] + 16);
                        environment.items[i] = gpu_ld_alloc;
                    }
                }
                found = 1;
                break;
            }
        }
        if (!found) {
            const char **grown = realloc(environment.items, (environment.count + 2) * sizeof(*grown));
            if (grown) {
                environment.items = grown;
                environment.items[environment.count++] = "LD_LIBRARY_PATH=/usr/lib/vmia";
                environment.items[environment.count] = NULL;
            }
        }
    }
    if (spec->cwd && kernel_files_chdir(&self->kernel_files, spec->cwd)) {
        free(gpu_ld_alloc);
        free(environment.items);
        return fail("-w is not a directory of the guest");
    }
    const char *path = spec->argv.count ? spec->argv.items[0] : NULL;
    if (!path) {
        free(gpu_ld_alloc);
        free(environment.items);
        return fail("no program to run");
    }
    int error = kernel_exec_search(&self->kernel_files, path, spec->argv.count, (char *const *)spec->argv.items,
                                   environment.count, (char *const *)environment.items, &self->program.exec);
    free(gpu_ld_alloc);
    free(environment.items);
    if (!error) error = wasm_prepare_program(NULL, &self->kernel_files, &self->program);
    if (error) {
        fprintf(stderr, "vmia: cannot run %s: %s\n", path, exec_error_text(error));
        return INSTANCE_FAILED;
    }
    kernel_process_show(&self->process, &self->program.exec);
    kernel_task_name_after(&self->main_thread.task, &self->program.exec);
    kernel_current = &self->main_thread.task; // the credentials and AT_SECURE the program is shown
    const char *display_error = spec->gui ? start_display(self, spec->gui) : NULL;
    error = display_error ? 0 : install_program(self, &self->main_thread);
    kernel_current = NULL;
    if (display_error) return fail(display_error);
    if (error) {
        fprintf(stderr, "vmia: cannot load %s: %s\n", path, exec_error_text(error));
        return INSTANCE_FAILED;
    }
    show_program(self);
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);
#ifdef __wasm_atomics__
    // Only worker 0 can compile and run live translations. Keep the initial
    // thread there before publishing the runnable queue to helpers. Forked
    // processes and additional guest threads remain eligible for any worker.
    if (self->native_wasm || (live_jit() && !aot.image_count))
        kernel_sched_pin(&self->main_thread.sched, 0);
#endif
    release_helpers();
    return 0;
}

// ---- M:N Multi-Worker Exports (active under __wasm_atomics__ / vmia-mt.wasm) --------------------

WASM_EXPORT("vmia_mt_set_workers")
void vmia_mt_set_workers(uint32_t count) {
    if (count < 1) count = 1;
    if (count > MAX_WASM_WORKERS) count = MAX_WASM_WORKERS;
    worker.mt_worker_count = count;
    host_wasm_set_online_cpus((int)count);
}

// Where the pages the memory has now are counted (host/nommu/linear_memory.h), for JavaScript's views of it.
WASM_EXPORT("vmia_memory_pages_word")
uint32_t vmia_memory_pages_word(void) { return (uint32_t)(uintptr_t)wasm_linear_pages(); }

WASM_EXPORT("vmia_mt_alloc")
uint32_t vmia_mt_alloc(uint32_t size) {
    size_t aligned = ((size_t)size + 15u) & ~(size_t)15u;
    void *p = aligned_alloc(16, aligned ? aligned : 16);
    if (p) memset(p, 0, aligned ? aligned : 16);
    return (uint32_t)(uintptr_t)p;
}

// The word an idle worker sleeps on (Atomics.waitAsync, embed/js/turns.mjs): it changes, and who
// waits is told, whenever a thread may run that no worker took. Read before the step that finds
// nothing, so that no change is missed.
WASM_EXPORT("vmia_mt_wake_word")
uint32_t vmia_mt_wake_word(void) {
#ifdef __wasm_atomics__
    return (uint32_t)(uintptr_t)&worker.sched.wakeup.seq;
#else
    return 0;
#endif
}

WASM_EXPORT("vmia_mt_request_sync")
void vmia_mt_request_sync(void) {
#ifdef __wasm_atomics__
    atomic_fetch_add_explicit(&worker.mt_aot_sync_gen, 1, memory_order_release);
#endif
}

// Runs a bounded burst of scheduler steps for helper worker `worker_id` so the JS Worker event loop
// can periodically receive broadcasted WebAssembly.Module AOT instances and instantiate them into
// its own per-worker table. Returns: 0 = ran work (yield 1 turn), 1 = finished, 2 = idle/not ready.
WASM_EXPORT("vmia_mt_worker_step")
int vmia_mt_worker_step(uint32_t worker_id) {
#ifdef __wasm_atomics__
    if (worker_id == 0 || worker_id >= MAX_WASM_WORKERS) return 1;
    tls_worker_id = worker_id;
    if (atomic_load_explicit(&worker.finished, memory_order_acquire)) return 1;
    if (!atomic_load_explicit(&worker.mt_ready, memory_order_acquire)) return 2;
    if (atomic_load_explicit(&worker.mt_pause_req, memory_order_acquire)) return 2;
    atomic_fetch_add_explicit(&worker.mt_active_helpers, 1, memory_order_acq_rel);
    if (atomic_load_explicit(&worker.mt_pause_req, memory_order_acquire)) {
        if (atomic_fetch_sub_explicit(&worker.mt_active_helpers, 1, memory_order_acq_rel) == 1)
            __builtin_wasm_memory_atomic_notify((int *)&worker.mt_active_helpers, 1);
        return 2;
    }
    if (!helper_ready(worker_id)) {
        if (atomic_fetch_sub_explicit(&worker.mt_active_helpers, 1, memory_order_acq_rel) == 1 &&
            atomic_load_explicit(&worker.mt_pause_req, memory_order_acquire))
            __builtin_wasm_memory_atomic_notify((int *)&worker.mt_active_helpers, 1);
        return 2;
    }
    int rc = 0;
    uint32_t sync0 = atomic_load_explicit(&worker.mt_aot_sync_gen, memory_order_acquire);
    for (int i = 0; i < 256; ++i) {
        if (atomic_load_explicit(&worker.finished, memory_order_acquire)) { rc = 1; goto out; }
        if (atomic_load_explicit(&worker.mt_pause_req, memory_order_acquire)) { rc = 2; goto out; }
        if (atomic_load_explicit(&worker.mt_aot_sync_gen, memory_order_acquire) != sync0) { rc = 0; goto out; }
        int64_t deadline = -1;
        int ran = kernel_sched_step_worker(&worker.sched, worker_id, &deadline);
        if (ran < 0) { rc = 1; goto out; }
        // Now that it is among those that wait, the first worker looks at its streams once more.
        if (ran && tls_parked_native && wasm_net_has_relayed()) wasm_home_wanted();
        if (ran == 0) {
            rc = 2;
            goto out;
        }
    }
out:
    if (atomic_fetch_sub_explicit(&worker.mt_active_helpers, 1, memory_order_acq_rel) == 1 &&
        atomic_load_explicit(&worker.mt_pause_req, memory_order_acquire)) {
        __builtin_wasm_memory_atomic_notify((int *)&worker.mt_active_helpers, 1);
    }
    return rc;
#else
    (void)worker_id;
    return 1;
#endif
}

WASM_EXPORT("vmia_mt_worker_run")
void vmia_mt_worker_run(uint32_t worker_id) {
#ifdef __wasm_atomics__
    if (worker_id == 0 || worker_id >= MAX_WASM_WORKERS) return;
    tls_worker_id = worker_id;
    kernel_mutex_lock(&worker.mt_lock);
    while (!atomic_load_explicit(&worker.mt_ready, memory_order_acquire) &&
           !atomic_load_explicit(&worker.finished, memory_order_acquire)) {
        kernel_cond_wait(&worker.mt_start_cond, &worker.mt_lock);
    }
    kernel_mutex_unlock(&worker.mt_lock);
    if (atomic_load_explicit(&worker.finished, memory_order_acquire)) return;
    // This loop cannot ask again: without its cache the worker ends, and the others run the threads.
    if (!helper_ready(worker_id)) return;
    kernel_sched_run_worker(&worker.sched, worker_id);
#else
    (void)worker_id;
#endif
}

// The compositor's turn: what clients sent, and what is due. Whether it moved anything, and when it
// has something to do again folded into *deadline (monotonic ns; -1 none).
static int dispatch_display(int64_t *deadline) {
    int moved = 0;
    if (worker.display) {
        int wl_moved = 0;
        int wait_ms = display_gui_dispatch(worker.display, &wl_moved);
        if (wait_ms >= 0) {
            int64_t due = kernel_clock_monotonic_ns() + (int64_t)wait_ms * 1000000;
            if (*deadline < 0 || due < *deadline) *deadline = due;
        }
        moved |= wl_moved;
    }
    if (worker.x11) {
        int x_moved = 0;
        int xwait = x11_kernel_dispatch(worker.x11, &x_moved);
        if (xwait >= 0) {
            int64_t due = kernel_clock_monotonic_ns() + (int64_t)xwait * 1000000;
            if (*deadline < 0 || due < *deadline) *deadline = due;
        }
        moved |= x_moved;
    }
    return moved;
}

static void aot_drain_wanted_loads(void) {
    if (!atomic_exchange_explicit(&aot.mt_want_loads, 0, memory_order_acq_rel)) return;
    aot_mt_lock();
    for (size_t i = 0; i < aot.image_count; ++i) {
        AotImage *im = &aot.images[i];
        if (im->retired) continue;
        for (uint32_t mod = 0; mod < im->module_count; ++mod) {
            if (im->modules[mod].state != MODULE_WANT) continue;
            im->modules[mod].state = MODULE_LOADING;
            uint32_t mod_id = im->first_module + mod;
            unsigned char sha[32];
            memcpy(sha, im->image.modules[mod].sha256, 32);
            uint32_t entry_count = im->image.modules[mod].entry_count;
            aot_mt_unlock();
            int32_t base = aot_load_import(mod_id, sha, entry_count, (int)i);
            aot_mt_lock();
            if (base) aot_module_set_ready(im, mod, base > 0 ? (uint32_t)base : 0, 0);
            im = &aot.images[i];
        }
    }
    aot_mt_unlock();
}

WASM_EXPORT("vmia_mt_jit_gen") void vmia_mt_jit_gen(uint32_t gen) {
#ifdef __wasm_atomics__
    atomic_store_explicit(&worker.mt_jit_gen, gen, memory_order_release);
    atomic_store_explicit(&worker.live_gcache.live.mt_gen, gen, memory_order_release);
#else
    (void)gen;
#endif
}

static void mt_jit_sync_jumps(void) {
#ifdef __wasm_atomics__
    if (worker.mt_worker_count <= 1) return;
    uint32_t min_ack = UINT32_MAX;
    for (uint32_t wid = 1; wid < worker.mt_worker_count; ++wid) {
        uint32_t a = atomic_load_explicit(&worker.mt_jit_ack[wid], memory_order_acquire);
        if (a < min_ack) min_ack = a;
    }
    if (min_ack > 0 && min_ack != UINT32_MAX)
        wasm_aot_live_sync_mt(&worker.live_gcache, min_ack);
#endif
}

WASM_EXPORT("vmia_mt_jit_ack") void vmia_mt_jit_ack(uint32_t worker_id, uint32_t gen) {
#ifdef __wasm_atomics__
    if (worker_id < MAX_WASM_WORKERS)
        atomic_store_explicit(&worker.mt_jit_ack[worker_id], gen, memory_order_release);
#else
    (void)worker_id; (void)gen;
#endif
}

static void mt_jit_drain_requests(void) {
#ifdef __wasm_atomics__
    if (!live_jit()) return;
    uint32_t head = atomic_load_explicit(&worker.mt_jit_req.head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&worker.mt_jit_req.tail, memory_order_acquire);
    if (head == tail) return;
    // Whoever asked interprets until it is done, and so does what worker 0 itself would run now wait.
    enum { DRAIN_NS = 2 * 1000 * 1000 };
    const int64_t until = kernel_clock_monotonic_ns() + DRAIN_NS;
    while (head != tail && kernel_clock_monotonic_ns() < until) {
        uint32_t slot = head & 63u;
        if (!atomic_load_explicit(&worker.mt_jit_req.ready[slot], memory_order_acquire)) break;
        uint64_t ser = worker.mt_jit_req.serial[slot];
        uint64_t pc = worker.mt_jit_req.pc[slot];
        int compat = worker.mt_jit_req.compat[slot], flush = worker.mt_jit_req.flush[slot];
        atomic_store_explicit(&worker.mt_jit_req.ready[slot], 0u, memory_order_release);
        ++head;
        atomic_store_explicit(&worker.mt_jit_req.head, head, memory_order_release);
        if (!ser || !pc) continue;
        WasmProcess *p = NULL;
        if (worker.first && worker.first->serial == ser && worker.first->process.tasks) p = worker.first;
        else {
            for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
                WasmProcess *cand = process_of(kp);
                if (cand->serial == ser && kp->tasks) { p = cand; break; }
            }
        }
        if (!p || is_cross(p)) continue;
        int awaited = 0;
        // First try attaching static AOT mappings for lazy-restored processes that ran on helper workers.
        if (aot.image_count) {
            void *held = wasm_memory_hold(&p->process);
            uint32_t aot_fn = aot_function(p, pc, compat, NULL, &awaited);
            wasm_memory_release(held);
            if (aot_fn || tls_lazy_pending) continue;
        }
        WasmCode *code = &p->code[compat];
        if (wasm_aot_jumps_lookup(&code->live_jumps, pc) != 0) continue;
        uint64_t hit_serial = cache_owner(p, compat) ^ ((uint64_t)code->live_jumps.alloc_gen << 24);
        wasm_guest_enter(&p->quiesce);
        wasm_aot_live_compile_hot(&code->live_jumps, &code->live_aot, &worker.live_gcache, p, &x86_live_lift_ops[compat],
                                  &worker.live_hits, hit_serial, pc, flush, awaited, &aot.loaded, NULL);
        wasm_guest_leave(&p->quiesce);
    }
#endif
}

int64_t instance_step(int64_t budget_ns, int *status) {
    if (tls_lazy_pending) return INSTANCE_STEP_WAIT;
    int64_t until = kernel_clock_monotonic_ns() + budget_ns;
    for (;;) {
        if (atomic_load_explicit(&aot.mt_want_loads, memory_order_acquire)) aot_drain_wanted_loads();
        mt_jit_sync_jumps();
        mt_jit_drain_requests();
        if (worker.gpu_home) host_gpu_home_settle(worker.gpu_home);
#ifdef __wasm_atomics__
        if (wasm_net_has_relayed()) wasm_net_settle();
#endif
        int64_t deadline = -1;
        int done = atomic_load_explicit(&worker.finished, memory_order_acquire);
        int ran = done ? -1 : kernel_sched_step_worker(&worker.sched, 0, &deadline);
        take_back();
        let_go();
        int moved = wasm_stdio_flush(&worker.stdio);
        if (tls_lazy_pending) return INSTANCE_STEP_WAIT;
        done = atomic_load_explicit(&worker.finished, memory_order_acquire);
        if (!done && ran >= 0) moved |= dispatch_display(&deadline);
        if (done || ran < 0) {
            wasm_stdio_flush(&worker.stdio);
            *status = done ? worker.status : 0;
            return INSTANCE_STEP_DONE;
        }
        if (ran == 0 && !moved && !sockets_moved()) {
            int64_t wait_ns;
#ifdef __wasm_atomics__
            int mt_active = atomic_load_explicit(&worker.mt_ready, memory_order_relaxed) != 0;
#else
            int mt_active = 0;
#endif
            if (deadline < 0) {
                if (!mt_active) return INSTANCE_STEP_WAIT;
                wait_ns = 5 * INT64_C(1000000);
            } else {
                // Convert guest monotonic deadline (which carries restored SNAPSHOT_CLOCK offset) to
                // the host's WASI monotonic clock so the JS embedder computes the right setTimeout.
                wait_ns = deadline - kernel_clock_monotonic_ns();
                if (wait_ns <= 0) return 0;
                if (mt_active && wait_ns > 5 * INT64_C(1000000)) wait_ns = 5 * INT64_C(1000000);
            }
            struct timespec host_now;
            clock_gettime(CLOCK_MONOTONIC, &host_now);
            return (int64_t)host_now.tv_sec * INT64_C(1000000000) + host_now.tv_nsec + wait_ns;
        }
        if (kernel_clock_monotonic_ns() >= until) return 0;
    }
}

// What the WebAssembly host's instances can be started with.
static const char *const sandboxes[] = {"none", NULL};
const RunHost instance_host = {.platform = "linux/amd64", .sandboxes = sandboxes, .images = true, .snapshot = true,
                               .gui = true, .gui_screen = true, .gpu = true, .gpu_caps = true, .audio = true, .relay_egress = true};

static const DebugOptionInfo wasm_debug_options[] = {
    {"aot", "off|stats|check-loops", "off: run every block in the interpreter, none of the code made ahead of time (vmia_aot_index); stats: say on stderr how many blocks ran in each; check-loops: look at each address of the loops made to look at none, and trap where one is wrong"},
    {"aot-profile", NULL, "record which blocks of which files ran that no image made ahead of time has, for vmia-aot-build (vmia_aot_profile)"},
    {"aot-profile-hot", NULL, "as aot-profile, but only the blocks the live JIT chose to make code of"},
    {"jit", "off", "make no code while the guest runs: what no image made ahead of time has, the interpreter runs"},
    {"jit-budget", "MIB", "the live JIT keeps modules of at most this many MiB of WebAssembly (a whole number from 0 to 4096; 0 or not given: 64), letting go of the oldest beyond"},
    {"core-layout", NULL, "use 47-bit core address layout (MM_ARENA..MM_ARENA_END) for 64-bit snapshot compatibility"},
    {"wayland", NULL, "with --gui: trace the display's Wayland requests on stderr"},
    {"x11", NULL, "with --gui: trace the display's X11 requests on stderr"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {wasm_debug_options, NULL};
