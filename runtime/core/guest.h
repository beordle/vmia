#ifndef ELF_RUNTIME_GUEST_H
#define ELF_RUNTIME_GUEST_H

#include <stddef.h>
#include <stdint.h>

#include "arch/window.h"
#include "types.h"
#include "core/fd/fd_table.h"
#include "core/fd/fd_events.h"

// A region's permissions. Recorded in snapshots (core/snapshot/snapshot.h, SNAPSHOT_REGION), but
// GUEST_FILE_PAGES: never renumber them.
enum { GUEST_EXEC = 1, GUEST_WRITE = 2, GUEST_READ = 4 };
// GUEST_SHARED: a shared mapping (MAP_SHARED), which takes the whole granules it touches (core/mm/mm.h).
// GUEST_LOCKED: locked memory (MAP_LOCKED, mlock, mlockall; Linux's VM_LOCKED), which
// msync(MS_INVALIDATE) and madvise(MADV_DONTNEED) refuse. A fork child's memory has none.
// GUEST_WIPEONFORK, GUEST_DONTFORK: madvise(MADV_WIPEONFORK) memory, which a fork child has zeroed,
// and madvise(MADV_DONTFORK) memory, which it does not have (core/mm/mm.h, mm_advise).
enum {
    GUEST_ANONYMOUS = 8, GUEST_DONTFORK = 16, GUEST_WIPEONFORK = 32, GUEST_SHARED = 64, GUEST_LOCKED = 128,
    GUEST_SHARED_NO_WRITE = 256, // a shared view that cannot be upgraded to writable
    GUEST_SYSV_SHARED = 512,    // a view of a System V IPC shared-memory segment
    GUEST_NO_ACCESS = 1024,    // a reservation whose maximum protection is none
    GUEST_NO_EXEC = 2048,      // a mapped view whose maximum protection excludes execute
    GUEST_MAY_NOT_SHIFT = 12,   // shifted GUEST_READ/WRITE/EXEC that mprotect cannot add
    GUEST_IMAGE_COPY = 32768,   // shared, immutable image bytes with no external backing to reopen
    GUEST_PERMANENT = 65536,    // permanent kernel-owned mapping (commpage/vDSO): immutable and non-unmappable
    // A private mapping the host maps from the file itself (MmSource.host_file, no copy of its bytes),
    // on a host whose MmHost.move grows such a mapping in the file (MmHost.move_grows_files): what
    // mremap's growth adds reads the file already (core/mm/mm.c, fill_grown). Core's own: never
    // written to a snapshot, never read from one (a restored mapping is the restore's own).
    GUEST_FILE_PAGES = 131072,
    // Private memory of which the host may have pages in a snapshot's file, mapped copy on
    // write where they were restored (KernelSnapshotRestore.pages_file). What the host does with such a
    // page is not what it does with anonymous memory: dropped, the file's bytes come back; moved or
    // grown, the file goes on into its next bytes. core/mm/mm.c gives the guest anonymous memory's
    // meaning. Core's own, as GUEST_FILE_PAGES.
    GUEST_SNAPSHOT_PAGES = 262144,
    GUEST_HOST_PAGES = GUEST_FILE_PAGES | GUEST_SNAPSHOT_PAGES, // what is the host's alone, in no snapshot
};

// Guest file identity and byte position at the start of a VMA. Independent of the
// host view (possibly a slice, a copy, or a different file) and of the futex key.
typedef struct {
    GuestFileDescription *file;
    uint64_t offset, dev, ino;
    // Where `file` ends now (its size), UINT64_MAX when it cannot say: what the file layer that made
    // the mapping (mm_file_mapping) gives, so that guest memory's checks stop a mapping at the end of
    // its file without knowing files (guest_memory.c, within_file). NULL with no file.
    uint64_t (*end)(const GuestFileDescription *file);
    // Its size when it was mapped: below it, a private mapping's pages were the file's, and a copy
    // from them asks `end` nothing.
    uint64_t mapped_size;
} GuestMapping;

typedef struct {
    GuestAddress start;
    uint64_t size;
    unsigned permissions;
    // A shared mapping (GUEST_SHARED) of an object of the instance (core/instance/object.h): shared
    // anonymous memory, a tmpfs file, a host file; and the offset in it of `start`. What a shared
    // futex's key is (core/event/futex.h), and what a snapshot records of a tmpfs file's mapping. For
    // a private mapping, the program image its pages started as (core/task/image.h), which only says
    // who holds the image: its pages are the process's own as any private mapping's. None, and 0,
    // for every other mapping, and where the memory has no objects (GuestMemory.objects).
    KernelObjectId object;
    uint64_t offset;
    // A private mapping of a file (core/mm/mm.h, MmFile): the file, which the region list holds while a
    // region names it, and the offset in it of `start`, so that a fork into another address space
    // maps the pages the process never wrote from the file again rather than copying them
    // (mm_fork_copy). NULL where the host keeps no file (MmHost.file_keep), and for every other
    // mapping. Only core/mm/mm.c's region list sets it; a copy of a region elsewhere holds nothing.
    struct MmFile *file;
    uint64_t file_offset;
    GuestMapping mapping; // one reference per live region, borrowed in temporary copies
} GuestRegion;

struct KernelObjects;
struct ExecHooks;
struct SnapshotLazy;

// What Linux's mm_struct keeps of the program its loader started, for /proc/PID: where its
// argument and environment strings lie on its stack (arg_start .. arg_end, env_start .. env_end,
// what /proc/PID/environ reads), and the auxiliary vector it was given, AT_NULL included (saved_auxv,
// what /proc/PID/auxv reads). A fork child has its parent's; a new program its own; none before.
enum { GUEST_SAVED_AUXV_WORDS = 64 };
typedef struct {
    uint64_t arg_start, arg_end, env_start, env_end;
    uint32_t auxv_words;
    uint64_t auxv[GUEST_SAVED_AUXV_WORDS];
} GuestProgramLayout;

typedef struct GuestMemory {
    // The instance's objects (core/instance/object.h), which the shared mappings of this memory hold; NULL
    // where the instance keeps none: its mappings then name no object.
    struct KernelObjects *objects;
    GuestRegion *regions;
    size_t region_count;
    GuestRegion stack;
    GuestAddress start_stack; // the stack pointer published at exec, for /proc/PID/stat
    uint64_t start_stack_size; // usable size established by the loader
    GuestProgramLayout program; // set with start_stack
    size_t page_size;
    // Fixed-address ELF pages share one reserved host span at a different address.
    // Other mappings use the same address on both sides.
    uint64_t fixed_start, fixed_end;
    unsigned char *fixed_backing;
    // The guest window this memory is in (arch/window.h; core/mm/guest_window.h): guest address a is
    // its host address there. NULL: none.
    const GuestWindow *window;
    // The tables of `window` where it is paged (core/mm/guest_paged.h), which writes change: a chunk
    // that is not the process's alone is copied before anything writes it (guest_memory_own). NULL:
    // the window is not paged, or there is none.
    struct GuestPaged *paged;
    // What runs guest code from this memory, and its own first argument to each hook
    // (core/task/exec_hooks.h, exec_hooks_set): NULL until one does.
    const struct ExecHooks *exec;
    void *exec_backend;
    // A second executor that runs code of another instruction set from the same memory
    // (exec_hooks_also): told of the same changes, after the first. NULL without one.
    const struct ExecHooks *exec_also;
    void *exec_also_backend;
    // Permissions every new mapping gets besides its own, Linux's def_flags: GUEST_LOCKED after
    // mlockall(MCL_FUTURE) (core/mm/mm.h, mm_lock_all). A fork child and a new program start without.
    unsigned default_flags;
    // Small or unverified loader layouts use regions. A promoted layout
    // owns its VMAs in the tree instead. Neither index nor links are on wire.
    struct MmGapNode *region_root;
    struct MmRegionRefs *region_refs;
    uint64_t region_tail;
    uint64_t region_gen; // bumped on every tree edit; validates cached GuestRegion* pointers under MM lock
    unsigned regions_indexed;
    // Set before installing the first mapping if another writer can
    // mutate flat storage outside MM. Survives storage disposal.
    unsigned regions_index_disabled;
    // Active lazy-restore pager (core/snapshot/lazy.h), or NULL when memory is eagerly populated.
    struct SnapshotLazy *lazy;
    // Optional host page-reclaim/swap pager (e.g. ESP32 ZRAM-LZ4 + Flash swap), NULL on desktop.
    const struct GuestSwapOps *swap;
    void *swap_context;
} GuestMemory;

// Region ordinals follow address order after MM has verified the layout.
// Pointers are borrowed under the MM lock and expire on the next edit.
const GuestRegion *guest_tree_region(const GuestMemory *memory, size_t index);
static inline const GuestRegion *guest_region_at(const GuestMemory *memory, size_t index) {
    return memory->region_root ? guest_tree_region(memory, index) : memory->regions + index;
}

// Start with NULL. Do not keep a cursor across an edit.
const GuestRegion *guest_region_next(const GuestMemory *memory, const GuestRegion *current);

// The regions that meet [start, end), one after another: start with NULL, pass the last one back,
// NULL when there are no more. Where MM keeps the regions ordered (every Linux and Windows worker)
// they come in address order, the first found by a descent of the tree (or a binary search of the
// flat list) and each next one in a step, so a range costs its own regions and a logarithm, not the
// whole list; an unordered list (some Darwin and wasm32 spaces) is walked whole. Under the MM
// lock, as guest_region_next; do not keep a cursor across an edit.
const GuestRegion *guest_region_overlapping(const GuestMemory *memory, uint64_t start, uint64_t end,
                                            const GuestRegion *current);
// The region that holds `address`, or NULL (guest_region_overlapping of its byte).
const GuestRegion *guest_region_find(const GuestMemory *memory, uint64_t address);

// VMA counts, not process holds. An inherited writable view must
// satisfy both conditions on the same mapping.
typedef struct {
    KernelObjectId id;
    size_t count, writable, inherited, inherited_writable;
} GuestObjectRefs;

GuestObjectRefs guest_object_refs(const GuestMemory *memory, KernelObjectId id);
int guest_next_object(const GuestMemory *memory, size_t *cursor, GuestObjectRefs *refs);

// Storage only. Mapping references stay with their owner on transfer.
// Legacy bulk loaders can request a writable flat table with room to append.
void guest_regions_dispose(GuestMemory *memory);
void guest_regions_copy(const GuestMemory *memory, GuestRegion *out);
// Linux's total_vm and locked_vm: the bytes mapped, the main thread's stack included, and of them
// those GUEST_LOCKED. A tree keeps both as sums of its subtrees (MmGapNode), so either costs no
// walk there; a flat list (short, or a loader's) is summed.
uint64_t guest_total_vm(const GuestMemory *memory);
uint64_t guest_locked_vm(const GuestMemory *memory);
GuestRegion *guest_regions_reserve(GuestMemory *memory, size_t capacity);

typedef struct GuestSwapOps {
    int (*ready)(void *context, uint64_t start, size_t size);
    void (*drop)(void *context, uint64_t start, uint64_t size);
    void (*drop_all)(void *context);
} GuestSwapOps;

typedef struct {
    GuestMachine machine; // the file's e_machine: GUEST_I386 for an ELFCLASS32 IA-32 file
    GuestAddress entry;
    GuestAddress phdr;
    uint64_t load_alignment;
    char *interpreter;
    uint16_t phnum;
    int fixed;
    uint16_t phentsize;
    GuestRegion *regions;
    struct ElfFileSegment {
        uint64_t offset;
        uint64_t size;
    } *file_segments;
    size_t region_count;
} ElfImage;

// The guest machine an ELF64 little-endian file is for (its e_machine), when it is one a guest
// can be: 0, or -1 for anything else. What picks a worker's engine for its first program.
int elf_machine(const unsigned char *bytes, size_t size, GuestMachine *machine);
const char *elf_plan(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image);
const char *elf_plan_executable(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image);
const char *elf_plan_library(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image);
void elf_plan_destroy(ElfImage *image);
// What the auxiliary vector says about the guest's CPU: AT_HWCAP, AT_HWCAP2, AT_PLATFORM, and
// AT_MINSIGSTKSZ (0: none), the stack its signal frames take (abi/signal_layout.h). abi/cpu_model.h
// derives it from the guest's CPU model (guest_cpu_auxv).
typedef struct {
    uint64_t hwcap, hwcap2;
    const char *platform;
    uint64_t minsigstksz;
    // What a program of the machine's 32-bit ABI is told instead (IA-32's, AArch32's).
    struct {
        uint64_t hwcap, hwcap2;
        const char *platform;
    } compat32;
} GuestCpuAux;

// argc, argv, envp and the auxiliary vector of a new program at the top of `stack`. `cpu` may be
// NULL: the vector then says nothing about the CPU.
int guest_initial_stack(const ElfImage *image, GuestMemory *memory, unsigned char *storage,
                        GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp);
// The same in `memory`, which holds `stack`, wherever its pieces lie on the host.
int guest_initial_stack_in(GuestMemory *memory, const ElfImage *image,
                           GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                           const unsigned char random[16],
                           const char *execfn, size_t argc, char *const argv[],
                           size_t envc, char *const envp[], GuestAddress *sp);

typedef struct {
    uint64_t number;
    uint64_t args[6];
    // GUEST_I386 for an IA-32 system call (int $0x80), whose number and arguments are IA-32's
    // (refactor/57-ia32.md); GUEST_AARCH32 for an AArch32 one (svc #0, r7 and r0..r5;
    // refactor/58-aarch32.md); 0 for one of the process's own ABI.
    GuestMachine abi;
    // The guest's registers, where the engine hands them over for the call (abi/guest_abi.h):
    // what the call returns, restarts and signal delivery change there. NULL otherwise.
    struct GuestContext *regs;
    // A worker with local syscall handlers can check seccomp before choosing a handler.
    unsigned seccomp_checked;
} GuestSyscall;

typedef struct {
    int64_t value;
    int exited;
    int seccomp_blocked;
} GuestSyscallResult;

// A synchronous signal of a guest instruction (a fault or a trap), in Linux's numbers.
typedef struct {
    int signal;
    int32_t code;     // si_code
    uint64_t address; // si_addr
    // Whether the engine has the guest's registers at the instruction. When not, the guest
    // cannot handle it, and its process ends with it (a vfork child alone).
    int precise;
    uint64_t esr;     // AArch64 signal frame syndrome, when known
} KernelGuestFault;

enum { GUEST_EXIT_PROCESS = 1, GUEST_EXIT_THREAD = 2 };

typedef struct GuestIOVec {
    GuestAddress base;
    uint64_t length;
} GuestIOVec;

static inline int guest_user_range(GuestAddress address, uint64_t length) {
    return address.value <= INT64_MAX && length <= (uint64_t)INT64_MAX - address.value;
}


// The ioctl requests that reach HostTask.test_handle (core/host.h), on any descriptor, where the worker enables it
// (the Linux worker with --debug test-hooks, the Windows engine-test build): what lets the guest
// tests reach the instance broker (core/instance/broker.h) before a system call uses it.
//   ioctl(fd, GUEST_TEST_IOCTL_HOST_HANDLE): fd's host handle (a file descriptor, a HANDLE value)
//   ioctl(any, GUEST_TEST_IOCTL_IMPORT, &request): a new descriptor, close-on-exec
enum {
    GUEST_TEST_IOCTL_HOST_HANDLE = 0x564d4901,
    GUEST_TEST_IOCTL_IMPORT = 0x564d4902,
    GUEST_TEST_HOST_HANDLE = 0,
    GUEST_TEST_IMPORT = 1,
};
typedef struct {
    int32_t pid;     // the guest process that holds the handle
    int32_t reserved;
    int64_t handle;  // its host handle there
} GuestTestImport;

enum {
    TRACE_CAT_SYS  = 1u << 0,
    TRACE_CAT_FS   = 1u << 1,
    TRACE_CAT_NET  = 1u << 2,
    TRACE_CAT_MEM  = 1u << 3,
    TRACE_CAT_PROC = 1u << 4,
    TRACE_CAT_SIG  = 1u << 5,
    TRACE_CAT_SYNC = 1u << 6,
    TRACE_CAT_BINDER = 1u << 7,
    TRACE_CAT_ALL  = 0xffu,
};

struct KernelTask;

// The host address of guest address `address`. Guest memory need not lie on the host in one piece
// (a chunked or paged window, arch/window.h): an access of more than one byte through it is right
// only within guest_memory_piece; guest_memory_read and the rest below go piece by piece. Callers
// validate the guest span and permissions before accessing the backing.
static inline void *guest_memory_data(const GuestMemory *memory, uint64_t address) {
    if (memory->window) return (void *)guest_window_host(memory->window, address);
    if (memory->fixed_backing && address >= memory->fixed_start && address < memory->fixed_end)
        return memory->fixed_backing + (address - memory->fixed_start);
    return (void *)(uintptr_t)address;
}

// How much of [start, start + size) is mapped with the `required` permissions, from start on. With
// GUEST_WRITE, that much is made the process's own to write (guest_memory_own): a caller may write
// there through guest_memory_data too. (Where there is no memory left for that, less.)
size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required);
// Ensures lazily-restored snapshot pages in [start, start + size) are present before accessing
// guest memory from the host. Fast-path inline when no lazy restore is attached.
int guest_memory_ready_slow(const GuestMemory *memory, uint64_t start, size_t size);
void guest_memory_lazy_drop_slow(const GuestMemory *memory, uint64_t start, uint64_t size);
void guest_memory_lazy_drop_all_slow(GuestMemory *memory);
void guest_memory_lazy_rearm_slow(const GuestMemory *memory, uint64_t start, uint64_t size);
static inline int guest_memory_ready(const GuestMemory *memory, uint64_t start, size_t size) {
    if (!memory || !size) return 0;
    int err = memory->lazy ? guest_memory_ready_slow(memory, start, size) : 0;
    if (!err && memory->swap && memory->swap->ready)
        err = memory->swap->ready(memory->swap_context, start, size);
    return err;
}
static inline void guest_memory_lazy_drop(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!memory || !size) return;
    if (memory->lazy) guest_memory_lazy_drop_slow(memory, start, size);
    if (memory->swap && memory->swap->drop) memory->swap->drop(memory->swap_context, start, size);
}
static inline void guest_memory_lazy_drop_all(GuestMemory *memory) {
    if (!memory) return;
    if (memory->lazy) guest_memory_lazy_drop_all_slow(memory);
    if (memory->swap && memory->swap->drop_all) memory->swap->drop_all(memory->swap_context);
}
static inline void guest_memory_lazy_rearm(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!memory || !memory->lazy || !size) return;
    guest_memory_lazy_rearm_slow(memory, start, size);
}
// The same, but no further than [start, start + size) lies on the host in one piece: for a caller
// that then accesses it through guest_memory_data.
size_t guest_memory_piece_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required);
// How much of [address, address + size) lies on the host in one piece from `address` on.
size_t guest_memory_piece(const GuestMemory *memory, uint64_t address, size_t size);
// The host address of [address, address + size) where it lies on the host in one piece, else NULL.
void *guest_memory_span(const GuestMemory *memory, uint64_t address, size_t size);
// Makes [address, address + size) of a paged window's memory the process's own to write: each chunk
// a fork shares, or the chunk of zeroes of memory never written, is copied first (core/mm/guest_paged.h).
// Nothing to do in other memory. 0, or -ENOMEM. For a writer through guest_memory_data that made no
// guest_memory_prefix check for GUEST_WRITE.
int guest_memory_own(const GuestMemory *memory, uint64_t address, size_t size);
// Copies between guest memory and the host's, piece by piece: the caller checked the access
// (guest_memory_prefix), or knows it. A write makes the memory the process's own first
// (guest_memory_own), which a caller that checked has done; there being no memory for it is fatal.
void guest_memory_read(const GuestMemory *memory, uint64_t address, void *out, size_t size);
void guest_memory_write(const GuestMemory *memory, uint64_t address, const void *data, size_t size);
void guest_memory_fill(const GuestMemory *memory, uint64_t address, int byte, size_t size);
// The region of `memory` that covers `address`, trying the one at *index first, whatever *index
// holds (out of range, or from a list that changed since): for a caller that asks about addresses
// near the last one again and again (an engine translating code, block after block of one library)
// and keeps *index between calls. 1 with *index the region's, or 0 when no region covers it.
int guest_memory_region_near(const GuestMemory *memory, uint64_t address, size_t *index);
// What a page fault at `address` finds there, as Linux tells the guest: -1 when no mapping covers
// it (SEGV_MAPERR), else the mapping's GUEST_READ, GUEST_WRITE and GUEST_EXEC bits (SEGV_ACCERR;
// 0 for PROT_NONE). An engine's instruction fetch that runs into memory the guest cannot execute
// asks it for the signal (arch/x86_64/cpu_state.h, x86_cpu_fetch_fault).
int guest_memory_access_at(const GuestMemory *memory, uint64_t address);
// `size` bytes from or to guest memory, all of them readable or writable. 0 or -EFAULT.
int guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size);
int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size);
// An extensible structure (clone3's, openat2's, sched_setattr's) of `size` bytes the guest gave,
// into `out` of `known` bytes, as Linux's copy_struct_from_user: a shorter one is zero past its
// end; of a longer one, what the kernel does not know must be zero (else -E2BIG). The bounds of
// `size` are the system call's. 0, -EFAULT or -E2BIG.
int guest_copy_struct_in(const GuestMemory *memory, uint64_t address, uint64_t size, void *out, size_t known);
// Copy the writable prefix under the process lock, informing the execution backend of each write.
size_t guest_copy_out_prefix(const GuestMemory *memory, GuestAddress start, const void *data, size_t size);
// Whether the host may store into writable guest memory as it is, without the execution backend's
// copy (core/task/exec_hooks.h, exec_plain_stores) of `memory`: what a read straight into guest memory asks
// (core/fd/file_io.c, guest_read_held).
int guest_memory_plain_stores(const GuestMemory *memory);
// The program image (core/task/image.h) region `region` of `memory` maps privately: its object's
// key (KERNEL_OBJECT_IMAGE: the table's slot and generation) in key[2], and 1; 0 for any other
// region. For an engine that shares the code of images (refactor/27-shared-translations.md).
int guest_region_image(const GuestMemory *memory, const GuestRegion *region, uint64_t key[2]);
// Whether the region shows memory that is an object of the instance (a Mach memory entry's, an
// IOSurface's) and no file's: no other mapping can be a private one of it.
int guest_region_backing(const GuestMemory *memory, const GuestRegion *region);
int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity);
// A NULL-terminated vector of `pointer_bytes`-wide pointers (8, or IA-32's 4) to strings.
int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, size_t pointer_bytes, char **vector,
                             size_t slots, char **cursor, size_t *remaining, size_t *count);
// The categories of a --trace setting ("all", or a list of fs, net, mem, proc, sig, sync, sys, binder),
// which the worker gives linux_trace_set_mask before any guest thread runs; no trace until then.
unsigned linux_trace_parse(const char *setting);
void linux_trace_set_mask(unsigned mask);
unsigned linux_trace_mask(void);
// --debug syscall-stats=SECONDS (the worker's switch): each thread counts its system calls and the
// time they took, by number, and every `period_ns` says so on stderr, one line for the period
// (linux_syscall_stats_note), and once more as it goes (INT64_MAX: only then). 0, the default:
// none. Set before any guest thread runs.
void linux_syscall_stats_set(int64_t period_ns);
int64_t linux_syscall_stats_period(void);
struct KernelTask;
// A call of `task` that took `ns` ended (not one that parked: its run again ends it).
void linux_syscall_stats_note(struct KernelTask *task, GuestMachine machine, uint64_t number, int64_t ns);
void linux_syscall_stats_release(struct KernelTask *task); // as the thread goes
// A call of `task` waiting for its process's address-space lock (counted from 1 us).
int64_t linux_syscall_stats_mm_wait_begin(const struct KernelTask *task);
void linux_syscall_stats_mm_wait_end(struct KernelTask *task, int64_t began);
// The effective uid and gid of the thread whose system call runs now (core/task/sys_cred.h).
uint32_t guest_effective_uid(void);
uint32_t guest_effective_gid(void);
const char *linux_syscall_name(GuestMachine machine, uint64_t number, unsigned *category);
// Traces `call` and its result `res` when --trace asks for its category (core/trace.c), and
// returns `res`.
GuestSyscallResult linux_trace_syscall(GuestMachine machine, const GuestSyscall *call, GuestSyscallResult res);
// A system call of `task`, in its process's memory, with its process's files and host
// (KernelProcess.files, .host). It returns holding the locks of the call's
// class (core/event/kernel_lock.h, core/syscall_table.h); the host ends the call (kernel_syscall_exit)
// and lets go of them with kernel_lock_release, also when the call ended the thread or process.
// One exception, only for a thread an M:1 scheduler runs (KernelTask.sched, core/sched/sched.h):
// value KERNEL_PARK (core/event/park.h) means the call has not returned and holds no lock; the
// host ends the thread's slice as parked and makes the same call again when the scheduler runs the
// thread next.
GuestSyscallResult linux_aarch64_syscall(struct KernelTask *task, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(struct KernelTask *task, const GuestSyscall *call);
// Direct aligned anonymous mmap through HostMem.map_aligned (returns -LINUX_ENOSYS when unsupported).
int64_t kernel_mem_map_aligned(struct KernelTask *task, const uint64_t args[6], uint64_t alignment);
// IA-32's int $0x80 in an x86-64 process that runs IA-32 code (GuestSyscall.abi GUEST_I386).
GuestSyscallResult linux_ia32_syscall(struct KernelTask *task, const GuestSyscall *call);
// AArch32's svc #0 in an AArch64 process that runs AArch32 code (GuestSyscall.abi GUEST_AARCH32): its number
// r7 as the guest left it (ARM's EABI table, or a private call from 0x0f0000), its arguments r0..r5
// zero-extended (core/syscall_aarch32.c).
GuestSyscallResult linux_aarch32_syscall(struct KernelTask *task, const GuestSyscall *call);

#endif
