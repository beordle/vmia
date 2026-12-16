#ifndef VMIA_DARWIN_GUEST_WIRE_H
#define VMIA_DARWIN_GUEST_WIRE_H

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_ATTR_VOL_INFO = 0x80000000u, DARWIN_ATTR_VOL_MOUNTFLAGS = 0x4000,
    DARWIN_ATTR_VOL_CAPABILITIES = 0x20000, DARWIN_ATTR_VOL_UUID = 0x40000,
    DARWIN_ATTR_VOL_ATTRIBUTES = 0x40000000, DARWIN_ATTR_CMNEXT_EXT_FLAGS = 0x200,
    DARWIN_ATTR_CMN_MODTIME = 0x400, DARWIN_ATTR_CMN_ACCTIME = 0x1000,
    DARWIN_FSOPT_NOFOLLOW = 1, DARWIN_FSOPT_ATTR_CMN_EXTENDED = 0x20,
    DARWIN_VOL_CAP_FMT_SEALED = 0x02000000, DARWIN_VOL_CAP_INT_ATTRLIST = 2, DARWIN_EF_IS_SYNTHETIC = 0x20,
    DARWIN_MNT_RDONLY = 1, DARWIN_MNT_LOCAL = 0x1000, DARWIN_MNT_ROOTFS = 0x4000,
    DARWIN_MNT_DOVOLFS = 0x8000, DARWIN_MNT_DONTBROWSE = 0x100000,
};

typedef struct {
    uint16_t count, reserved;
    uint32_t common, volume, directory, file, fork;
} DarwinAttrList;

typedef struct {
    uint32_t size, mount_flags, capabilities[4], valid[4];
} DarwinVolumeAttributes;

_Static_assert(sizeof(DarwinAttrList) == 24, "Darwin attrlist layout");
_Static_assert(sizeof(DarwinVolumeAttributes) == 40, "Darwin volume attribute layout");

enum {
    DARWIN_O_ACCMODE = 3, DARWIN_O_NONBLOCK = 0x4, DARWIN_O_APPEND = 0x8,
    DARWIN_O_NOFOLLOW = 0x100, DARWIN_O_CREAT = 0x200, DARWIN_O_TRUNC = 0x400,
    DARWIN_O_EXCL = 0x800, DARWIN_O_EVTONLY = 0x8000, DARWIN_O_NOCTTY = 0x20000, DARWIN_O_DIRECTORY = 0x100000,
    DARWIN_O_CLOEXEC = 0x1000000, DARWIN_O_NOFOLLOW_ANY = 0x20000000, DARWIN_O_EXEC = 0x40000000,
    DARWIN_AT_FDCWD = -2, DARWIN_AT_SYMLINK_NOFOLLOW = 0x20,
    DARWIN_AT_REMOVEDIR = 0x80, DARWIN_AT_SYMLINK_NOFOLLOW_ANY = 0x800,
    DARWIN_F_GETPATH = 50, DARWIN_F_ADDFILESIGS_RETURN = 97, DARWIN_F_CHECK_LV = 98,
    DARWIN_FSCTL_ROOT_DEVICE_STATUS = 0x40084a6a,
    DARWIN_FSCTL_APFS_GET_GRAFT_INFO = 0xc0104a66u,
    DARWIN_UF_DATAVAULT = 0x00000080,
    DARWIN_SF_NOUNLINK = 0x00100000,
    DARWIN_MAP_SHARED = 1, DARWIN_MAP_PRIVATE = 2, DARWIN_MAP_FIXED = 0x10,
    DARWIN_MAP_NORESERVE = 0x0040, DARWIN_MAP_NOEXTEND = 0x0100, DARWIN_MAP_HASSEMAPHORE = 0x0200,
    DARWIN_MAP_NOCACHE = 0x0400, DARWIN_MAP_JIT = 0x0800, DARWIN_MAP_ANON = 0x1000,
    DARWIN_MAP_RESILIENT_CODESIGN = 0x2000, DARWIN_MAP_RESILIENT_MEDIA = 0x4000,
    DARWIN_MAP_TRANSLATED_ALLOW_EXECUTE = 0x20000, DARWIN_MAP_UNIX03 = 0x40000, DARWIN_MAP_TPRO = 0x80000,
    DARWIN_PROT_DEFAULT = 3, DARWIN_PROT_ALL = 7,
    DARWIN_VM_FLAGS_ANYWHERE = 1, DARWIN_VM_FLAGS_PURGABLE = 2,
    DARWIN_VM_FLAGS_RANDOM_ADDR = 8, DARWIN_VM_FLAGS_MTE = 0x2000, DARWIN_VM_FLAGS_OVERWRITE = 0x4000,
    DARWIN_VM_ALIAS_MASK = 0xff000000u,
    DARWIN_KERN_SUCCESS = 0, DARWIN_KERN_INVALID_ADDRESS = 1,
    DARWIN_KERN_PROTECTION_FAILURE = 2, DARWIN_KERN_NO_SPACE = 3,
    DARWIN_KERN_INVALID_ARGUMENT = 4, DARWIN_KERN_FAILURE = 5, DARWIN_KERN_NOT_SUPPORTED = 46,
    DARWIN_KERN_NO_ACCESS = 8,
    DARWIN_KERN_ALREADY_IN_SET = 11, DARWIN_KERN_NOT_IN_SET = 12,
    DARWIN_KERN_DENIED = 53, DARWIN_KERN_ABORTED = 14, DARWIN_KERN_INVALID_NAME = 15,
    DARWIN_KERN_INVALID_TASK = 16, DARWIN_KERN_INVALID_RIGHT = 17, DARWIN_KERN_INVALID_VALUE = 18,
    DARWIN_KERN_INVALID_CAPABILITY = 20,
    DARWIN_KERN_ALREADY_WAITING = 30, DARWIN_KERN_TERMINATED = 37, DARWIN_KERN_OPERATION_TIMED_OUT = 49,
    DARWIN_MACH_SEND_INVALID_DEST = 0x10000003, DARWIN_MACH_PORT_NULL = 0,
    DARWIN_TASK_SELF = 0x103, DARWIN_HOST_SELF = 0x104, DARWIN_THREAD_SELF = 0x10b, DARWIN_AUDIT_SESSION = 0x10c,
    DARWIN_SYSTEM_CLOCK = 0x106, DARWIN_CALENDAR_CLOCK = 0x107,
    DARWIN_BOOTSTRAP = 0x108,
    DARWIN_HOST_LOCAL_NODE = -1, DARWIN_HOST_PORT = 1,
    DARWIN_HOST_FIRST_USER_PORT = 8, DARWIN_HOST_LAUNCHCTL_PORT = 16, DARWIN_HOST_LAST_USER_PORT = 35,
    DARWIN_HOST_COALITION_PORT = 22,
    DARWIN_HOST_SYSPOLICY_PORT = 29,
    DARWIN_CTL_MAXNAME = 12, DARWIN_PATH_MAX = 1024,
};

typedef struct {
    uint32_t uid, success_mask, failure_mask;
    uint32_t terminal_port, terminal_type, terminal_address[4];
    int32_t session;
    uint64_t flags;
} DarwinAuditInfo;

_Static_assert(sizeof(DarwinAuditInfo) == 48 && offsetof(DarwinAuditInfo, session) == 36,
               "Darwin auditinfo_addr layout");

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
    uint32_t block_size;
    int32_t io_size;
    uint64_t blocks, blocks_free, blocks_available, files, files_free;
    int32_t fsid[2];
    uint32_t owner, type, flags, subtype;
    char type_name[16], mounted_on[DARWIN_PATH_MAX], mounted_from[DARWIN_PATH_MAX];
    uint32_t extended_flags, reserved[7];
} DarwinStatfs64;

_Static_assert(sizeof(DarwinStatfs64) == 2168, "Darwin statfs64 wire size");

typedef struct {
    uint8_t executable_uuid[16];
    uint64_t identity, parent_identity;
    int32_t version, parent_version;
    uint64_t reserved[2];
} DarwinProcUniqueInfo;

_Static_assert(sizeof(DarwinProcUniqueInfo) == 56, "Darwin proc unique identifier info");

typedef struct {
    uint64_t id[2], reserved[3];
} DarwinProcCoalitionInfo;

_Static_assert(sizeof(DarwinProcCoalitionInfo) == 40, "Darwin proc coalition info");

typedef struct {
    uint32_t flags, status, exit_status, pid, parent_pid;
    uint32_t uid, gid, real_uid, real_gid, saved_uid, saved_gid, reserved;
    char comm[16], name[32];
    uint32_t open_files, pgid, job_count, terminal, foreground_pgid;
    int32_t nice;
    uint64_t start_seconds, start_microseconds;
} DarwinProcBsdInfo;

typedef struct {
    uint32_t pid, parent_pid, pgid, status;
    char comm[16];
    uint32_t flags, uid, gid, real_uid, real_gid, saved_uid, saved_gid, reserved;
} DarwinProcBsdShortInfo;

_Static_assert(sizeof(DarwinProcBsdShortInfo) == 64, "Darwin short BSD process info layout");

typedef struct {
    DarwinProcBsdInfo bsd;
    DarwinProcUniqueInfo unique;
} DarwinProcBsdUniqueInfo;

_Static_assert(sizeof(DarwinProcBsdInfo) == 136 && sizeof(DarwinProcBsdUniqueInfo) == 192,
               "Darwin proc BSD info layout");

typedef struct {
    uint64_t version, dispatch_queue_offset, main_qos;
    uint32_t tsd_offset, return_to_kernel_offset, mach_thread_self_offset;
    uint8_t stack_hint[8];
    uint32_t mutex_policy, joinable_offset_bits, quantum_offset;
} DarwinPthreadRegistration;

typedef struct {
    uint32_t version, flags;
    uint64_t serial_number_offset, label_offset;
} DarwinWorkqueueConfig;

_Static_assert(sizeof(DarwinPthreadRegistration) == 56, "Darwin pthread registration");
_Static_assert(offsetof(DarwinPthreadRegistration, stack_hint) == 36, "Darwin pthread stack hint");
_Static_assert(sizeof(DarwinWorkqueueConfig) == 24, "Darwin workqueue dispatch configuration");

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
} DarwinKevent;

_Static_assert(sizeof(DarwinKevent) == 72, "Darwin kevent_qos record");

enum {
    DARWIN_TASK_BOOTSTRAP_PORT = 4,
    DARWIN_TASK_ACCESS_PORT = 9, DARWIN_TASK_DEBUG_CONTROL_PORT = 10,
    DARWIN_SPAWN_SPECIAL_PORT = 0, DARWIN_SPAWN_AU_SESSION = 2, DARWIN_SPAWN_WATCHPORT = 3,
    DARWIN_SPAWN_REGISTERED_PORTS = 4, DARWIN_SPAWN_PORT_ACTION_MAX = 128,
};

typedef struct {
    uint32_t allocated, count;
} DarwinSpawnPortActions;

typedef struct {
    uint32_t type, mask, name, behavior, flavor, which;
} DarwinSpawnPortAction;

_Static_assert(sizeof(DarwinSpawnPortAction) == 24, "Darwin spawn port action wire size");

typedef struct {
    char policy[128];
    uint64_t data, size;
} DarwinSpawnMacExtension;

typedef struct {
    uint32_t version, size, disclaim;
    uint32_t reserved[3];
} DarwinSpawnResponsibility;

_Static_assert(sizeof(DarwinSpawnMacExtension) == 144, "Darwin spawn MAC extension wire size");
_Static_assert(sizeof(DarwinSpawnResponsibility) == 24, "Darwin spawn responsibility wire size");

typedef struct {
    uint32_t bits, size, remote_port, local_port, voucher;
    int32_t id;
} DarwinMachHeader;

#pragma pack(push, 4)
typedef struct {
    DarwinMachHeader header;
    uint8_t ndr[8];
    int32_t result, shm_size, slot;
    uint64_t name_id;
    uint32_t status;
} DarwinNotifyCheckReply;

typedef struct {
    uint32_t name, pad;
    uint16_t reserved;
    uint8_t disposition, type;
} DarwinMachPortDescriptor;

typedef struct {
    uint64_t address;
    uint8_t deallocate, copy, pad, type;
    uint32_t size;
} DarwinMachOolDescriptor;

typedef struct {
    uint64_t context;
    uint16_t flags;
    uint8_t disposition, type;
    uint32_t name;
} DarwinMachGuardedPortDescriptor;
#pragma pack(pop)

_Static_assert(sizeof(DarwinNotifyCheckReply) == 56, "Darwin notify register_check reply");
_Static_assert(sizeof(DarwinMachPortDescriptor) == 12, "Darwin Mach port descriptor");
_Static_assert(sizeof(DarwinMachOolDescriptor) == 16, "Darwin Mach OOL descriptor");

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
    // Up to twelve integer_t values, immediately followed by the two trailer words.
    int32_t words[12 + 2];
} DarwinHostInfoReply;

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
_Static_assert(sizeof(DarwinHostInfoReply) == 96, "Darwin Mach host_info reply and trailer");
_Static_assert(sizeof(DarwinTaskAuditReply) == 80, "Darwin Mach task audit reply and trailer");
_Static_assert(sizeof(DarwinMachIntRequest) == 36, "Darwin Mach one-int request");
_Static_assert(sizeof(DarwinMachPortReply) == 48, "Darwin Mach one-port reply and trailer");
_Static_assert(sizeof(DarwinSemaphoreRequest) == 40, "Darwin Mach semaphore_create request");
_Static_assert(sizeof(DarwinClockTimeReply) == 52, "Darwin Mach clock_get_time reply and trailer");
_Static_assert(sizeof(DarwinRestartableRequest) == 36, "Darwin Mach restartable request prefix");
_Static_assert(sizeof(DarwinRestartableRange) == 16, "Darwin Mach restartable range");
_Static_assert(sizeof(DarwinMachStatusReply) == 44, "Darwin Mach status reply and trailer");

#endif
