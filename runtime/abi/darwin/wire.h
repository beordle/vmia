#ifndef VMIA_DARWIN_GUEST_WIRE_H
#define VMIA_DARWIN_GUEST_WIRE_H

#include <stdint.h>

enum {
    DARWIN_O_ACCMODE = 3, DARWIN_O_NONBLOCK = 0x4, DARWIN_O_APPEND = 0x8,
    DARWIN_O_NOFOLLOW = 0x100, DARWIN_O_CREAT = 0x200, DARWIN_O_TRUNC = 0x400,
    DARWIN_O_EXCL = 0x800, DARWIN_O_NOCTTY = 0x20000, DARWIN_O_DIRECTORY = 0x100000,
    DARWIN_O_CLOEXEC = 0x1000000, DARWIN_O_NOFOLLOW_ANY = 0x20000000,
    DARWIN_AT_FDCWD = -2, DARWIN_AT_SYMLINK_NOFOLLOW = 0x20,
    DARWIN_F_GETPATH = 50, DARWIN_F_ADDFILESIGS_RETURN = 97,
    DARWIN_MAP_SHARED = 1, DARWIN_MAP_PRIVATE = 2, DARWIN_MAP_FIXED = 0x10,
    DARWIN_MAP_ANON = 0x1000, DARWIN_MAP_UNIX03 = 0x40000,
    DARWIN_PROT_DEFAULT = 3, DARWIN_PROT_ALL = 7,
    DARWIN_VM_FLAGS_ANYWHERE = 1, DARWIN_VM_FLAGS_RANDOM_ADDR = 8,
    DARWIN_VM_ALIAS_MASK = 0xff000000u,
    DARWIN_KERN_SUCCESS = 0, DARWIN_KERN_INVALID_ADDRESS = 1,
    DARWIN_KERN_PROTECTION_FAILURE = 2, DARWIN_KERN_NO_SPACE = 3,
    DARWIN_KERN_INVALID_ARGUMENT = 4, DARWIN_KERN_NOT_SUPPORTED = 46,
    DARWIN_KERN_ABORTED = 14, DARWIN_KERN_INVALID_NAME = 15,
    DARWIN_KERN_TERMINATED = 37, DARWIN_KERN_OPERATION_TIMED_OUT = 49,
    DARWIN_MACH_SEND_INVALID_DEST = 0x10000003, DARWIN_MACH_PORT_NULL = 0,
    DARWIN_TASK_SELF = 0x103, DARWIN_HOST_SELF = 0x104, DARWIN_THREAD_SELF = 0x105,
    DARWIN_SYSTEM_CLOCK = 0x106, DARWIN_CALENDAR_CLOCK = 0x107,
    DARWIN_BOOTSTRAP = 0x108,
    DARWIN_CTL_MAXNAME = 12, DARWIN_PATH_MAX = 1024,
};

typedef struct {
    int64_t sec, nsec;
} DarwinTimespec;

// 64-bit-inode stat returned by fstat64/stat64/fstatat64.
typedef struct {
    int32_t dev;
    uint16_t mode, nlink;
    uint64_t ino;
    uint32_t uid, gid;
    int32_t rdev, pad;
    DarwinTimespec atime, mtime, ctime, birthtime;
    int64_t size, blocks;
    int32_t blksize;
    uint32_t flags, generation;
    int32_t spare;
    int64_t reserved[2];
} DarwinStat64;

_Static_assert(sizeof(DarwinStat64) == 144, "Darwin stat64 wire size");

typedef struct {
    uint8_t executable_uuid[16];
    uint64_t identity, parent_identity;
    int32_t version, parent_version;
    uint64_t reserved[2];
} DarwinProcUniqueInfo;

_Static_assert(sizeof(DarwinProcUniqueInfo) == 56, "Darwin proc unique identifier info");

typedef struct {
    uint32_t bits, size, remote_port, local_port, voucher;
    int32_t id;
} DarwinMachHeader;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t flavor;
    uint32_t count;
} DarwinHostInfoRequest;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint32_t count;
    int32_t priorities[8];
    uint32_t trailer_type, trailer_size;
} DarwinHostPriorityReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint32_t count, token[8];
    uint32_t trailer_type, trailer_size;
} DarwinTaskAuditReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t value;
} DarwinMachIntRequest;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t policy, value;
} DarwinSemaphoreRequest;

typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors, port, pad;
    uint16_t reserved;
    uint8_t disposition, type;
    uint32_t trailer_type, trailer_size;
} DarwinMachPortReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint32_t seconds;
    int32_t nanoseconds;
    uint32_t trailer_type, trailer_size;
} DarwinClockTimeReply;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    uint32_t count;
} DarwinRestartableRequest;

typedef struct {
    uint64_t location;
    uint16_t length, recovery_offset;
    uint32_t flags;
} DarwinRestartableRange;

typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result;
    uint32_t trailer_type, trailer_size;
} DarwinMachStatusReply;

_Static_assert(sizeof(DarwinHostInfoRequest) == 40, "Darwin Mach host_info request");
_Static_assert(sizeof(DarwinHostPriorityReply) == 80, "Darwin Mach host_info reply and trailer");
_Static_assert(sizeof(DarwinTaskAuditReply) == 80, "Darwin Mach task audit reply and trailer");
_Static_assert(sizeof(DarwinMachIntRequest) == 36, "Darwin Mach one-int request");
_Static_assert(sizeof(DarwinMachPortReply) == 48, "Darwin Mach one-port reply and trailer");
_Static_assert(sizeof(DarwinSemaphoreRequest) == 40, "Darwin Mach semaphore_create request");
_Static_assert(sizeof(DarwinClockTimeReply) == 52, "Darwin Mach clock_get_time reply and trailer");
_Static_assert(sizeof(DarwinRestartableRequest) == 36, "Darwin Mach restartable request prefix");
_Static_assert(sizeof(DarwinRestartableRange) == 16, "Darwin Mach restartable range");
_Static_assert(sizeof(DarwinMachStatusReply) == 44, "Darwin Mach status reply and trailer");

#endif
