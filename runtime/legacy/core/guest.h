#ifndef ELF_RUNTIME_GUEST_H
#define ELF_RUNTIME_GUEST_H

#include <stddef.h>
#include <stdint.h>
#include "types.h"
#include "fd_table.h"
#include "fd_events.h"

enum { GUEST_EXEC = 1, GUEST_WRITE = 2, GUEST_READ = 4 };
enum { GUEST_MAP_ANONYMOUS = 1, GUEST_MAP_SHARED = 2, GUEST_MAP_FILE = 4 };

// Identity of a file backing within the running guest's filesystem providers.
typedef struct {
    uint64_t device, inode;
} GuestBacking;

#define GUEST_BACKING_ARCHIVE_DEVICE UINT64_MAX

typedef struct {
    GuestAddress start;
    uint64_t size;
    unsigned permissions;
    unsigned flags;
    GuestBacking backing;
    uint64_t offset; // Byte offset in the backing, preserved across splits.
} GuestRegion;

// Optional host view installed and owned by an execution backend.
typedef struct {
    uint64_t start, end;
    unsigned char *base;
} GuestMemoryView;

typedef struct GuestMemory {
    GuestRegion *regions;
    size_t region_count, region_capacity;
    GuestRegion stack;
    size_t page_size;
    const GuestMemoryView *host_view;
    int (*prepare_access)(const struct GuestMemory *, uint64_t, size_t);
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
enum { GUEST_SCRIPT_HEADER = 256 };
int guest_exec_script(char line[GUEST_SCRIPT_HEADER], size_t size, char **interpreter, char **option);
int guest_initial_stack(const ElfImage *image, GuestRegion stack, unsigned char *storage,
                        size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, uint64_t hwcap,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp);

typedef struct {
    uint64_t number;
    uint64_t args[6];
} GuestSyscall;

typedef struct {
    int64_t value;
    int exited;
} GuestSyscallResult;
enum { GUEST_EXIT_PROCESS = 1, GUEST_EXIT_THREAD = 2 };
enum { GUEST_DEFAULT_UID = 1000, GUEST_DEFAULT_GID = 1000 };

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
    GUEST_GETPPID, GUEST_SIGACTION, GUEST_SIGMASK, GUEST_SIGNALFD, GUEST_KILL,
    GUEST_SIGALTSTACK, GUEST_SIGPENDING, GUEST_SIGSUSPEND, GUEST_SIGTIMEDWAIT,
    GUEST_SET_ROBUST_LIST, GUEST_GET_ROBUST_LIST, GUEST_RLIMIT, GUEST_ITIMER, GUEST_SYSV_IPC,
    GUEST_CAPGET, GUEST_CAPSET, GUEST_GETRUSAGE, GUEST_MSYNC, GUEST_RT_SIGQUEUEINFO,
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
} GuestOperation;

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

typedef struct {
    GuestFdTable *files;
    int64_t (*rw)(GuestFdResource resource, GuestAddress start, size_t size, int writing);
    int64_t (*writev)(GuestFdResource resource, const GuestIOVec *vectors, size_t count);
    int64_t (*readv)(GuestFdResource resource, const GuestIOVec *vectors, size_t count);
    int64_t (*operation)(GuestOperation operation, const uint64_t args[6]);
    const GuestFdEventOps *events;
    uint64_t (*exchange_signal_mask)(uint64_t new_mask);
} GuestHost;

// Callers validate the guest span and permissions before accessing the backing.
static inline void *guest_memory_data(const GuestMemory *memory, uint64_t address) {
    const GuestMemoryView *view = memory->host_view;
    if (view && address >= view->start && address < view->end)
        return view->base + (address - view->start);
    return (void *)(uintptr_t)address;
}

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required);
static inline size_t guest_memory_access_prefix(const GuestMemory *memory, GuestAddress start, size_t size,
                                                unsigned required) {
    size_t prefix = guest_memory_prefix(memory, start, size, required);
    return prefix && memory->prepare_access && memory->prepare_access(memory, start.value, prefix) ? 0 : prefix;
}
int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity);
int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count);
int64_t linux_clock_operation(const GuestMemory *memory, GuestOperation op, const uint64_t args[6],
                              int (*sample)(uint32_t clock, int resolution, int64_t value[2]));
unsigned linux_trace_parse_env(const char *env_value);
void linux_trace_set_mask(unsigned mask);
unsigned linux_trace_mask(void);
uint32_t guest_effective_uid(void);
uint32_t guest_effective_gid(void);
const char *linux_syscall_name(GuestMachine machine, uint64_t number, unsigned *category);
// Finish a suspended ppoll using its remaining budget in nanoseconds.
int64_t linux_guest_resume_ppoll(const GuestMemory *memory, const GuestHost *host,
                                const uint64_t args[6], int64_t remaining);
GuestSyscallResult linux_aarch64_syscall(const GuestMemory *memory, const GuestHost *host,
                                       const GuestSyscall *call);
GuestSyscallResult linux_x86_64_syscall(const GuestMemory *memory, const GuestHost *host,
                                      const GuestSyscall *call);

#endif
