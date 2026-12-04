#ifndef ELF_RUNTIME_CORE_FS_FUSE_WIRE_H
#define ELF_RUNTIME_CORE_FS_FUSE_WIRE_H

// The FUSE protocol as Linux defines it in <linux/fuse.h> (protocol 7.40): what a daemon reads
// from and writes to /dev/fuse. Only the ABI: opcodes, flags and the fixed-layout structs, with
// Linux's names. No state and no logic (refactor/12-fuse.md).

#include <stdint.h>

enum {
    FUSE_KERNEL_VERSION = 7,
    FUSE_KERNEL_MINOR_VERSION = 40,
    FUSE_ROOT_ID = 1,
    // Old INIT reply sizes a daemon of an older minor sends.
    FUSE_COMPAT_INIT_OUT_SIZE = 8,
    FUSE_COMPAT_22_INIT_OUT_SIZE = 24,
    FUSE_COMPAT_ENTRY_OUT_SIZE = 120,
    FUSE_COMPAT_ATTR_OUT_SIZE = 96,
    FUSE_COMPAT_SETXATTR_IN_SIZE = 8,
    // The smallest buffer a daemon may read with (Linux's FUSE_MIN_READ_BUFFER).
    FUSE_MIN_READ_BUFFER = 8192,
};

typedef enum {
    FUSE_LOOKUP = 1, FUSE_FORGET = 2, FUSE_GETATTR = 3, FUSE_SETATTR = 4, FUSE_READLINK = 5,
    FUSE_SYMLINK = 6, FUSE_MKNOD = 8, FUSE_MKDIR = 9, FUSE_UNLINK = 10, FUSE_RMDIR = 11,
    FUSE_RENAME = 12, FUSE_LINK = 13, FUSE_OPEN = 14, FUSE_READ = 15, FUSE_WRITE = 16,
    FUSE_STATFS = 17, FUSE_RELEASE = 18, FUSE_FSYNC = 20, FUSE_SETXATTR = 21, FUSE_GETXATTR = 22,
    FUSE_LISTXATTR = 23, FUSE_REMOVEXATTR = 24, FUSE_FLUSH = 25, FUSE_INIT = 26, FUSE_OPENDIR = 27,
    FUSE_READDIR = 28, FUSE_RELEASEDIR = 29, FUSE_FSYNCDIR = 30, FUSE_GETLK = 31, FUSE_SETLK = 32,
    FUSE_SETLKW = 33, FUSE_ACCESS = 34, FUSE_CREATE = 35, FUSE_INTERRUPT = 36, FUSE_BMAP = 37,
    FUSE_DESTROY = 38, FUSE_IOCTL = 39, FUSE_POLL = 40, FUSE_NOTIFY_REPLY = 41, FUSE_BATCH_FORGET = 42,
    FUSE_FALLOCATE = 43, FUSE_READDIRPLUS = 44, FUSE_RENAME2 = 45, FUSE_LSEEK = 46,
    FUSE_COPY_FILE_RANGE = 47, FUSE_SETUPMAPPING = 48, FUSE_REMOVEMAPPING = 49, FUSE_SYNCFS = 50,
    FUSE_TMPFILE = 51, FUSE_STATX = 52,
    FUSE_OPCODE_LIMIT = 64,
} FuseOpcode;

// What a daemon sends with unique 0: a notification, its code in `error`.
typedef enum {
    FUSE_NOTIFY_POLL = 1, FUSE_NOTIFY_INVAL_INODE = 2, FUSE_NOTIFY_INVAL_ENTRY = 3, FUSE_NOTIFY_STORE = 4,
    FUSE_NOTIFY_RETRIEVE = 5, FUSE_NOTIFY_DELETE = 6, FUSE_NOTIFY_RESEND = 7,
} FuseNotifyCode;

// INIT flags (fuse_init_in.flags, and flags2 for the bits from 32 up).
#define FUSE_ASYNC_READ (1ull << 0)
#define FUSE_POSIX_LOCKS (1ull << 1)
#define FUSE_ATOMIC_O_TRUNC (1ull << 3)
#define FUSE_EXPORT_SUPPORT (1ull << 4)
#define FUSE_BIG_WRITES (1ull << 5)
#define FUSE_DONT_MASK (1ull << 6)
#define FUSE_FLOCK_LOCKS (1ull << 10)
#define FUSE_AUTO_INVAL_DATA (1ull << 12)
#define FUSE_DO_READDIRPLUS (1ull << 13)
#define FUSE_READDIRPLUS_AUTO (1ull << 14)
#define FUSE_WRITEBACK_CACHE (1ull << 16)
#define FUSE_NO_OPEN_SUPPORT (1ull << 17)
#define FUSE_PARALLEL_DIROPS (1ull << 18)
#define FUSE_HANDLE_KILLPRIV (1ull << 19)
#define FUSE_ABORT_ERROR (1ull << 21)
#define FUSE_MAX_PAGES (1ull << 22)
#define FUSE_CACHE_SYMLINKS (1ull << 23)
#define FUSE_NO_OPENDIR_SUPPORT (1ull << 24)
#define FUSE_EXPLICIT_INVAL_DATA (1ull << 25)
#define FUSE_SETXATTR_EXT (1ull << 29)
#define FUSE_INIT_EXT (1ull << 30)
#define FUSE_PASSTHROUGH (1ull << 37)

// fuse_open_out.open_flags
enum {
    FOPEN_DIRECT_IO = 1u << 0, FOPEN_KEEP_CACHE = 1u << 1, FOPEN_NONSEEKABLE = 1u << 2, FOPEN_CACHE_DIR = 1u << 3,
    FOPEN_STREAM = 1u << 4, FOPEN_NOFLUSH = 1u << 5, FOPEN_PARALLEL_DIRECT_WRITES = 1u << 6,
    FOPEN_PASSTHROUGH = 1u << 7,
};

// fuse_setattr_in.valid
enum {
    FATTR_MODE = 1u << 0, FATTR_UID = 1u << 1, FATTR_GID = 1u << 2, FATTR_SIZE = 1u << 3, FATTR_ATIME = 1u << 4,
    FATTR_MTIME = 1u << 5, FATTR_FH = 1u << 6, FATTR_ATIME_NOW = 1u << 7, FATTR_MTIME_NOW = 1u << 8,
    FATTR_LOCKOWNER = 1u << 9, FATTR_CTIME = 1u << 10,
};

enum { FUSE_GETATTR_FH = 1u << 0 };
enum { FUSE_RELEASE_FLUSH = 1u << 0 };

// The /dev/fuse ioctls are KERNEL_FUSE_DEV_IOC_* (core/types.h), beside core's other ioctl numbers.

typedef struct {
    uint32_t len;
    uint32_t opcode;
    uint64_t unique;
    uint64_t nodeid;
    uint32_t uid, gid, pid;
    uint16_t total_extlen;
    uint16_t padding;
} FuseInHeader;

typedef struct {
    uint32_t len;
    int32_t error;
    uint64_t unique;
} FuseOutHeader;

typedef struct {
    uint64_t ino, size, blocks, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec;
    uint32_t mode, nlink, uid, gid, rdev, blksize, flags;
} FuseAttr;

typedef struct {
    uint64_t nodeid, generation, entry_valid, attr_valid;
    uint32_t entry_valid_nsec, attr_valid_nsec;
    FuseAttr attr;
} FuseEntryOut;

typedef struct { uint64_t nlookup; } FuseForgetIn;
typedef struct { uint64_t nodeid, nlookup; } FuseForgetOne;
typedef struct { uint32_t count, dummy; } FuseBatchForgetIn;
typedef struct { uint32_t getattr_flags, dummy; uint64_t fh; } FuseGetattrIn;

typedef struct {
    uint64_t attr_valid;
    uint32_t attr_valid_nsec, dummy;
    FuseAttr attr;
} FuseAttrOut;

typedef struct { uint32_t mode, rdev, umask, padding; } FuseMknodIn;
typedef struct { uint32_t mode, umask; } FuseMkdirIn;
typedef struct { uint64_t newdir; } FuseRenameIn;
typedef struct { uint64_t newdir; uint32_t flags, padding; } FuseRename2In;
typedef struct { uint64_t oldnodeid; } FuseLinkIn;

typedef struct {
    uint32_t valid, padding;
    uint64_t fh, size, lock_owner, atime, mtime, ctime;
    uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
} FuseSetattrIn;

typedef struct { uint32_t flags, open_flags; } FuseOpenIn;
typedef struct { uint32_t flags, mode, umask, open_flags; } FuseCreateIn;
typedef struct { uint64_t fh; uint32_t open_flags; int32_t backing_id; } FuseOpenOut;
typedef struct { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; } FuseReleaseIn;
typedef struct { uint64_t fh; uint32_t unused, padding; uint64_t lock_owner; } FuseFlushIn;

typedef struct {
    uint64_t fh, offset;
    uint32_t size, read_flags;
    uint64_t lock_owner;
    uint32_t flags, padding;
} FuseReadIn;

typedef struct {
    uint64_t fh, offset;
    uint32_t size, write_flags;
    uint64_t lock_owner;
    uint32_t flags, padding;
} FuseWriteIn;

typedef struct { uint32_t size, padding; } FuseWriteOut;

typedef struct {
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t bsize, namelen, frsize, padding;
    uint32_t spare[6];
} FuseKstatfs;

typedef struct { uint64_t fh; uint32_t fsync_flags, padding; } FuseFsyncIn;
typedef struct { uint32_t size, flags, setxattr_flags, padding; } FuseSetxattrIn;
typedef struct { uint32_t size, padding; } FuseGetxattrIn;
typedef struct { uint32_t size, padding; } FuseGetxattrOut;
typedef struct { uint32_t mask, padding; } FuseAccessIn;

typedef struct {
    uint32_t major, minor, max_readahead, flags, flags2;
    uint32_t unused[11];
} FuseInitIn;

typedef struct {
    uint32_t major, minor, max_readahead, flags;
    uint16_t max_background, congestion_threshold;
    uint32_t max_write, time_gran;
    uint16_t max_pages, map_alignment;
    uint32_t flags2, max_stack_depth;
    uint32_t unused[6];
} FuseInitOut;

typedef struct { uint64_t unique; } FuseInterruptIn;

typedef struct {
    uint64_t ino, off;
    uint32_t namelen, type;
    char name[];
} FuseDirent;

enum { FUSE_NAME_OFFSET = 24 };
#define FUSE_DIRENT_ALIGN(x) (((x) + 7u) & ~(uint64_t)7u)

typedef struct { uint64_t ino; int64_t off, len; } FuseNotifyInvalInodeOut;
typedef struct { uint64_t parent; uint32_t namelen, flags; } FuseNotifyInvalEntryOut;
typedef struct { uint64_t parent, child; uint32_t namelen, padding; } FuseNotifyDeleteOut;

typedef struct { int32_t fd; uint32_t flags; uint64_t padding; } FuseBackingMap;

_Static_assert(sizeof(FuseInHeader) == 40, "fuse_in_header");
_Static_assert(sizeof(FuseOutHeader) == 16, "fuse_out_header");
_Static_assert(sizeof(FuseAttr) == 88, "fuse_attr");
_Static_assert(sizeof(FuseEntryOut) == 128, "fuse_entry_out");
_Static_assert(sizeof(FuseAttrOut) == 104, "fuse_attr_out");
_Static_assert(sizeof(FuseSetattrIn) == 88, "fuse_setattr_in");
_Static_assert(sizeof(FuseReadIn) == 40 && sizeof(FuseWriteIn) == 40, "fuse_read_in");
_Static_assert(sizeof(FuseKstatfs) == 80, "fuse_kstatfs");
_Static_assert(sizeof(FuseInitIn) == 64 && sizeof(FuseInitOut) == 64, "fuse_init");
_Static_assert(sizeof(FuseOpenOut) == 16 && sizeof(FuseReleaseIn) == 24, "fuse_open_out");
_Static_assert(sizeof(FuseBackingMap) == 16, "fuse_backing_map");

#endif
