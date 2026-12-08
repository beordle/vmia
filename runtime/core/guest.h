#ifndef ELF_RUNTIME_GUEST_H
#define ELF_RUNTIME_GUEST_H

#include <stddef.h>
#include <stdint.h>

#include "arch/window.h"
#include "types.h"
#include "core/fd/fd_table.h"
#include "core/fd/fd_events.h"

// A region's permissions. Recorded in snapshots (core/snapshot/snapshot.h, SNAPSHOT_REGION): never renumber them.
enum { GUEST_EXEC = 1, GUEST_WRITE = 2, GUEST_READ = 4 };
// GUEST_SHARED: a shared mapping (MAP_SHARED), which takes the whole granules it touches (core/mm/mm.h).
// GUEST_LOCKED: a locked mapping (MAP_LOCKED, Linux's VM_LOCKED), which msync(MS_INVALIDATE) and
// madvise(MADV_DONTNEED) refuse.
// GUEST_WIPEONFORK, GUEST_DONTFORK: madvise(MADV_WIPEONFORK) memory, which a fork child has zeroed,
// and madvise(MADV_DONTFORK) memory, which it does not have (core/mm/mm.h, mm_advise).
enum {
    GUEST_ANONYMOUS = 8, GUEST_DONTFORK = 16, GUEST_WIPEONFORK = 32, GUEST_SHARED = 64, GUEST_LOCKED = 128,
    GUEST_SHARED_NO_WRITE = 256, // a shared view that cannot be upgraded to writable
    GUEST_SYSV_SHARED = 512,    // a view of a System V IPC shared-memory segment
};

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
} GuestRegion;

struct KernelObjects;
struct ExecHooks;

typedef struct GuestMemory {
    // The instance's objects (core/instance/object.h), which the shared mappings of this memory hold; NULL
    // where the instance keeps none: its mappings then name no object.
    struct KernelObjects *objects;
    GuestRegion *regions;
    size_t region_count;
    GuestRegion stack;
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
} GuestMemory;

typedef struct {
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
} GuestCpuAux;

// argc, argv, envp and the auxiliary vector of a new program at the top of `stack`. `cpu` may be
// NULL: the vector then says nothing about the CPU.
int guest_initial_stack(const ElfImage *image, GuestRegion stack, unsigned char *storage,
                        size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp);
// The same in `memory`, which holds `stack`, wherever its pieces lie on the host.
int guest_initial_stack_in(const GuestMemory *memory, const ElfImage *image, GuestRegion stack,
                           size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                           const unsigned char random[16],
                           const char *execfn, size_t argc, char *const argv[],
                           size_t envc, char *const envp[], GuestAddress *sp);

typedef struct {
    uint64_t number;
    uint64_t args[6];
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
enum { GUEST_EXIT_PROCESS = 1, GUEST_EXIT_THREAD = 2 };

typedef struct GuestIOVec {
    GuestAddress base;
    uint64_t length;
} GuestIOVec;

static inline int guest_user_range(GuestAddress address, uint64_t length) {
    return address.value <= INT64_MAX && length <= (uint64_t)INT64_MAX - address.value;
}

typedef enum {
    GUEST_OPENAT, GUEST_FSTAT, GUEST_STATAT, GUEST_STATX, GUEST_STATFS, GUEST_FSTATFS,
    GUEST_PREAD, GUEST_PWRITE, GUEST_FCHMOD, GUEST_LSEEK, GUEST_FCNTL, GUEST_IOCTL,
    GUEST_MMAP, GUEST_MPROTECT, GUEST_MUNMAP, GUEST_MREMAP, GUEST_BRK, GUEST_GETRANDOM,
    GUEST_CLOCK_GETTIME, GUEST_CLOCK_GETRES, GUEST_GETTIMEOFDAY, GUEST_TIME,
    GUEST_MADVISE, GUEST_MINCORE,
    GUEST_PIPE, GUEST_FORK, GUEST_EXECVE, GUEST_SIGNALFD,
    GUEST_SET_ROBUST_LIST, GUEST_GET_ROBUST_LIST, GUEST_RLIMIT,
    GUEST_FCHOWN, GUEST_FCHOWNAT, GUEST_MSYNC,
    GUEST_GETCWD, GUEST_CHDIR, GUEST_GETDENTS, GUEST_ACCESSAT,
    GUEST_ARCH_PRCTL, GUEST_THREAD_BASES, GUEST_CLONE_THREAD, GUEST_SET_TID_ADDRESS, GUEST_FUTEX, GUEST_YIELD,
    GUEST_TIMERFD_CREATE, GUEST_TIMERFD_SET, GUEST_TIMERFD_GET,
    GUEST_MEMFD_CREATE, GUEST_FTRUNCATE, GUEST_FALLOCATE, GUEST_FLOCK, GUEST_POLL_NOW, GUEST_UNLINKAT,
    GUEST_MKDIRAT, GUEST_MKNODAT, GUEST_UMASK, GUEST_RENAMEAT, GUEST_LINKAT, GUEST_SYMLINKAT, GUEST_READLINKAT,
    GUEST_FCHMODAT, GUEST_UTIMENSAT, GUEST_FSYNC, GUEST_FCHDIR,
    GUEST_SOCKET, GUEST_BIND, GUEST_LISTEN, GUEST_CONNECT, GUEST_ACCEPT4, GUEST_GETSOCKNAME,
    GUEST_GETPEERNAME, GUEST_SENDTO, GUEST_RECVFROM, GUEST_SHUTDOWN, GUEST_SETSOCKOPT, GUEST_GETSOCKOPT,
    GUEST_SOCKETPAIR, GUEST_SENDMSG, GUEST_RECVMSG, GUEST_RECVMMSG, GUEST_SENDMMSG,
    GUEST_TRUNCATE,
    // mount(2) and umount2(2), with Linux's arguments.
    GUEST_MOUNT, GUEST_UMOUNT,
    // setxattr, getxattr, listxattr and removexattr with Linux's arguments, and in args[5] how
    // the file is named (GUEST_XATTR_*): their l* and f* forms are the same operations.
    GUEST_SETXATTR, GUEST_GETXATTR, GUEST_LISTXATTR, GUEST_REMOVEXATTR,
    // sendfile(2), copy_file_range(2) and fadvise64(2), with Linux's arguments.
    GUEST_SENDFILE, GUEST_COPY_FILE_RANGE, GUEST_FADVISE,
    // Test-only (GUEST_TEST_IOCTL_*): args[0] GUEST_TEST_HOST_HANDLE answers the host handle of
    // descriptor args[1]; GUEST_TEST_IMPORT imports host handle args[3] of guest process args[2]
    // (Instance.import_handle) as a new descriptor. A worker that does not enable it answers
    // -ENOSYS, and the ioctl goes to the file as any other.
    GUEST_TEST_HANDLE,
    // GUEST_THREAD_BASES: the calling thread's thread pointer registers that a GuestContext does not
    // hold, x86-64's FS and GS bases: args[0] 0 reads them into, 1 sets them from, the two words at
    // host address args[1] (core/task/ptrace.c). 0, or -ENOSYS where the worker has none.
} GuestOperation;

enum { GUEST_XATTR_PATH, GUEST_XATTR_LINK, GUEST_XATTR_FD };

// The ioctl requests that reach GUEST_TEST_HANDLE, on any descriptor, where the worker enables it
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
    TRACE_CAT_ALL  = 0x7fu,
};

struct KernelFiles;
struct KernelTask;
struct KernelRusage;

typedef struct {
    GuestFdTable *files;
    // The process's files on the mount table: core/ answers every file operation itself
    // (core/fd/sys_file.h). Every worker sets it; without it the file calls fail with ENOSYS.
    struct KernelFiles *kernel_files;
    // For the calls core/ does not answer itself, on behalf of `task` (core/task/task.h). For
    // GUEST_MPROTECT `task` may be a stand-in of the process that has nothing but `process` (the
    // relay thread storing into the guest's code for a debugger, core/task/remote.c): the worker
    // reads nothing else of it for that call, and changes the process's mappings, not a thread's.
    int64_t (*operation)(struct KernelTask *task, GuestOperation operation, const uint64_t args[6]);
    const GuestFdEventOps *events; // each member optional: a NULL one makes its calls ENOSYS
    int (*mmap_noreplace_collision)(const uint64_t args[6]); // called with memory read-locked
    // The host's resource usage (KernelHostUsage, core/task/clock.h): what getrusage(2) and times(2)
    // report. NULL: they fail with ENOSYS.
    int (*usage)(struct KernelTask *task, int who, struct KernelRusage *out);
    // The host's clocks (KernelClockSample, core/task/clock.h): what nanosleep and clock_nanosleep
    // measure CLOCK_BOOTTIME by. NULL: they fail with ENOSYS.
    int (*clock)(uint32_t clock, int resolution, int64_t value[2]);
    int clone_fs_vfork; // this worker can run a synchronous child sharing its filesystem context
    // Maps open file `file` as mmap(2) (`args`, whose descriptor is unused) maps a descriptor's:
    // what shmat does with a System V segment's file (core/ipc/sysvipc.h). Called with the address
    // space locked for writing. The address, or a negative Linux errno. NULL: shmat fails with ENOSYS.
    int64_t (*map_file)(struct KernelTask *task, const GuestFdResource *file, const uint64_t args[6]);
} GuestHost;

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
// `size` bytes from or to guest memory, all of them readable or writable. 0 or -EFAULT.
int guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size);
int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size);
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
int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity);
int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count);
int64_t linux_clock_operation(const GuestMemory *memory, GuestOperation op, const uint64_t args[6],
                              int (*sample)(uint32_t clock, int resolution, int64_t value[2]));
unsigned linux_trace_parse_env(const char *env_value);
void linux_trace_set_mask(unsigned mask);
unsigned linux_trace_mask(void);
// The effective uid and gid of the thread whose system call runs now (core/task/sys_cred.h).
uint32_t guest_effective_uid(void);
uint32_t guest_effective_gid(void);
const char *linux_syscall_name(GuestMachine machine, uint64_t number, unsigned *category);
// Traces `call` and its result `res` when --trace asks for its category (core/trace.c), and
// returns `res`.
GuestSyscallResult linux_trace_syscall(GuestMachine machine, const GuestSyscall *call, GuestSyscallResult res);
// A system call of `task`, in its process's memory. It returns holding the locks of the call's
// class (core/event/kernel_lock.h, core/syscall_table.h); the host ends the call (kernel_syscall_exit)
// and lets go of them with kernel_lock_release, also when the call ended the thread or process.
// One exception, only for a thread an M:1 scheduler runs (KernelTask.sched, core/sched/sched.h):
// value KERNEL_PARK (core/event/park.h) means the call has not returned and holds no lock; the
// host ends the thread's slice as parked and makes the same call again when the scheduler runs the
// thread next.
GuestSyscallResult linux_aarch64_syscall(struct KernelTask *task, const GuestHost *host, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(struct KernelTask *task, const GuestHost *host, const GuestSyscall *call);

#endif
