#ifndef ELF_RUNTIME_GUEST_H
#define ELF_RUNTIME_GUEST_H

#include <stddef.h>
#include <stdint.h>
#include "types.h"
#include "fd_table.h"
#include "fd_events.h"

// A region's permissions. Recorded in snapshots (core/snapshot.h, SNAPSHOT_REGION): never renumber them.
enum { GUEST_EXEC = 1, GUEST_WRITE = 2, GUEST_READ = 4 };
// GUEST_SHARED: a shared mapping (MAP_SHARED), which takes the whole granules it touches (core/mm.h).
// GUEST_LOCKED: a locked mapping (MAP_LOCKED, Linux's VM_LOCKED), which msync(MS_INVALIDATE) and
// madvise(MADV_DONTNEED) refuse.
enum { GUEST_ANONYMOUS = 8, GUEST_WIPEONFORK = 32, GUEST_SHARED = 64, GUEST_LOCKED = 128 };

typedef struct {
    GuestAddress start;
    uint64_t size;
    unsigned permissions;
    // A shared mapping of a file whose bytes are a memory object (KernelFileOps.memory_object, a
    // tmpfs file): the file's identity, and the offset in it of `start`, which a snapshot records.
    // 0 for every other mapping.
    uint64_t object;
    uint64_t offset;
} GuestRegion;

typedef struct {
    GuestRegion *regions;
    size_t region_count;
    GuestRegion stack;
    size_t page_size;
    // Fixed-address ELF pages share one reserved host span at a different address.
    // Other mappings use the same address on both sides.
    uint64_t fixed_start, fixed_end;
    unsigned char *fixed_backing;
} GuestMemory;

typedef struct {
    GuestAddress entry;
    GuestAddress phdr;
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
// The code of one loaded image (a program or library): its executable memory lies in
// [start, end), and `entries` are known entry points into it, such as the ELF entry and the
// addresses elf_function_addresses finds. Engines that translate ahead of time start there.
typedef struct {
    uint64_t start, end;
    const uint64_t *entries;
    size_t entry_count;
} GuestCodeImage;

// The addresses of the functions the image's symbol tables (.symtab, .dynsym) define, plus `bias`:
// entry points of its code for engines that translate ahead of time. Returns a malloc'ed array
// with *count entries, or NULL when there are none (stripped images have only .dynsym, or none).
uint64_t *elf_function_addresses(const unsigned char *bytes, size_t size, uint64_t bias, size_t *count);
// The code image of ELF file `bytes`, planned as `plan` and loaded with `bias`: its pages, from the
// first region's to the end of the last (`page_size` aligned), with its functions
// (elf_function_addresses) and its entry (plan->entry, which loaders leave biased) as entries.
// 0, or -1 without memory. guest_code_image_release frees the entries.
int guest_code_image(const unsigned char *bytes, size_t size, const ElfImage *plan, uint64_t bias, size_t page_size,
                     GuestCodeImage *out);
void guest_code_image_release(GuestCodeImage *image);

// An ELF file read in pieces, for a file that is not in memory: `read` puts up to `size` bytes
// from `offset` at `buffer` and returns how many (fewer only at the end of the file), or a
// negative errno.
typedef struct {
    int64_t (*read)(void *context, void *buffer, size_t size, uint64_t offset);
    void *context;
} ElfReader;

// Whether a private mapping of `file` at `offset`, [start, start + size), is the code of an ELF
// image for `machine`, as a dynamic linker maps it: the file pages of an executable PT_LOAD
// segment, from that segment's first page, at the address the segment's virtual address puts them
// for some load bias. Returns 1 with `image` describing that code (start..end, the part of the
// mapping the segment's file bytes cover) and its entry points (malloc'ed; the caller frees them),
// or 0.
int elf_mapped_code(const ElfReader *file, GuestMachine machine, uint64_t start, uint64_t size, uint64_t offset,
                    uint64_t page_size, GuestCodeImage *image);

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

typedef struct {
    uint64_t number;
    uint64_t args[6];
    // The guest's registers, where the engine hands them over for the call (abi/guest_abi.h):
    // what the call returns, restarts and signal delivery change there. NULL otherwise.
    struct GuestContext *regs;
} GuestSyscall;

typedef struct {
    int64_t value;
    int exited;
} GuestSyscallResult;
enum { GUEST_EXIT_PROCESS = 1, GUEST_EXIT_THREAD = 2 };

typedef struct {
    GuestAddress base;
    uint64_t length;
} GuestIOVec;

typedef enum {
    GUEST_OPENAT, GUEST_FSTAT, GUEST_STATAT, GUEST_STATX, GUEST_STATFS, GUEST_FSTATFS,
    GUEST_PREAD, GUEST_PWRITE, GUEST_FCHMOD, GUEST_LSEEK, GUEST_FCNTL, GUEST_IOCTL,
    GUEST_MMAP, GUEST_MPROTECT, GUEST_MUNMAP, GUEST_MREMAP, GUEST_BRK, GUEST_GETPID, GUEST_GETRANDOM,
    GUEST_CLOCK_GETTIME, GUEST_CLOCK_GETRES, GUEST_GETTIMEOFDAY, GUEST_TIME,
    GUEST_NANOSLEEP, GUEST_CLOCK_NANOSLEEP, GUEST_MADVISE, GUEST_MINCORE,
    GUEST_PIPE, GUEST_FORK, GUEST_EXECVE, GUEST_WAIT,
    GUEST_GETPPID, GUEST_SIGNALFD,
    GUEST_SET_ROBUST_LIST, GUEST_GET_ROBUST_LIST, GUEST_RLIMIT, GUEST_ITIMER, GUEST_SYSV_IPC,
    GUEST_FCHOWN, GUEST_FCHOWNAT, GUEST_GETRUSAGE, GUEST_MSYNC,
    GUEST_GETCWD, GUEST_CHDIR, GUEST_GETDENTS, GUEST_ACCESSAT,
    GUEST_SETPGID, GUEST_GETPGID, GUEST_GETSID, GUEST_SETSID,
    GUEST_ARCH_PRCTL, GUEST_CLONE_THREAD, GUEST_GETTID, GUEST_SET_TID_ADDRESS, GUEST_FUTEX, GUEST_YIELD,
    GUEST_TIMERFD_CREATE, GUEST_TIMERFD_SET, GUEST_TIMERFD_GET,
    GUEST_MEMFD_CREATE, GUEST_FTRUNCATE, GUEST_FALLOCATE, GUEST_FLOCK, GUEST_POLL_NOW, GUEST_UNLINKAT,
    GUEST_MKDIRAT, GUEST_MKNODAT, GUEST_UMASK, GUEST_RENAMEAT, GUEST_LINKAT, GUEST_SYMLINKAT, GUEST_READLINKAT,
    GUEST_FCHMODAT, GUEST_UTIMENSAT, GUEST_FSYNC, GUEST_FCHDIR,
    GUEST_SOCKET, GUEST_BIND, GUEST_LISTEN, GUEST_CONNECT, GUEST_ACCEPT4, GUEST_GETSOCKNAME,
    GUEST_GETPEERNAME, GUEST_SENDTO, GUEST_RECVFROM, GUEST_SHUTDOWN, GUEST_SETSOCKOPT, GUEST_GETSOCKOPT,
    GUEST_SOCKETPAIR, GUEST_SENDMSG, GUEST_RECVMSG,
    GUEST_TRUNCATE,
    // mount(2) and umount2(2), with Linux's arguments.
    GUEST_MOUNT, GUEST_UMOUNT,
    // setxattr, getxattr, listxattr and removexattr with Linux's arguments, and in args[5] how
    // the file is named (GUEST_XATTR_*): their l* and f* forms are the same operations.
    GUEST_SETXATTR, GUEST_GETXATTR, GUEST_LISTXATTR, GUEST_REMOVEXATTR,
    // Test-only (GUEST_TEST_IOCTL_*): args[0] GUEST_TEST_HOST_HANDLE answers the host handle of
    // descriptor args[1]; GUEST_TEST_IMPORT imports host handle args[3] of guest process args[2]
    // (Instance.import_handle) as a new descriptor. A worker that does not enable it answers
    // -ENOSYS, and the ioctl goes to the file as any other.
    GUEST_TEST_HANDLE,
} GuestOperation;

enum { GUEST_XATTR_PATH, GUEST_XATTR_LINK, GUEST_XATTR_FD };

// The ioctl requests that reach GUEST_TEST_HANDLE, on any descriptor, where the worker enables it
// (the Linux worker with ELFRUN_TEST_HOOKS=1, the Windows engine-test build): what lets the guest
// tests reach the instance broker (core/broker.h) before a system call uses it.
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

typedef struct {
    GuestFdTable *files;
    // When set, the process's files are on the mount table: core/ answers every file operation
    // itself (core/sys_file.h), and rw, readv and writev are not used.
    struct KernelFiles *kernel_files;
    int64_t (*rw)(GuestFdResource resource, GuestAddress start, size_t size, int writing);
    int64_t (*writev)(GuestFdResource resource, const GuestIOVec *vectors, size_t count);
    int64_t (*readv)(GuestFdResource resource, const GuestIOVec *vectors, size_t count);
    // For the calls core/ does not answer itself, on behalf of `task` (core/task.h).
    int64_t (*operation)(struct KernelTask *task, GuestOperation operation, const uint64_t args[6]);
    const GuestFdEventOps *events; // each member optional: a NULL one makes its calls ENOSYS
} GuestHost;

// Callers validate the guest span and permissions before accessing the backing.
static inline void *guest_memory_data(const GuestMemory *memory, uint64_t address) {
    if (memory->fixed_backing && address >= memory->fixed_start && address < memory->fixed_end)
        return memory->fixed_backing + (address - memory->fixed_start);
    return (void *)(uintptr_t)address;
}

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required);
// `size` bytes from or to guest memory, all of them readable or writable. 0 or -EFAULT.
int guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size);
int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size);
int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity);
int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count);
int64_t linux_clock_operation(const GuestMemory *memory, GuestOperation op, const uint64_t args[6],
                              int (*sample)(uint32_t clock, int resolution, int64_t value[2]));
unsigned linux_trace_parse_env(const char *env_value);
void linux_trace_set_mask(unsigned mask);
unsigned linux_trace_mask(void);
// The process's name (prctl PR_SET_NAME, /proc/self/comm), NUL-terminated in 16 bytes.
void kernel_comm_get(char out[16]);
void kernel_comm_set(const char *name);
// The effective uid and gid of the thread whose system call runs now (core/sys_cred.h).
uint32_t guest_effective_uid(void);
uint32_t guest_effective_gid(void);
const char *linux_syscall_name(GuestMachine machine, uint64_t number, unsigned *category);
// A system call of `task`, in its process's memory. It returns holding the locks of the call's
// class (core/kernel_lock.h, core/syscall_table.h); the host ends the call (kernel_syscall_exit)
// and lets go of them with kernel_lock_release, also when the call ended the thread or process.
GuestSyscallResult linux_aarch64_syscall(struct KernelTask *task, const GuestHost *host, const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(struct KernelTask *task, const GuestHost *host, const GuestSyscall *call);

#endif
