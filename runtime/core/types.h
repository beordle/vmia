#ifndef ELF_RUNTIME_CORE_TYPES_H
#define ELF_RUNTIME_CORE_TYPES_H

#include <stddef.h>
#include <stdint.h>

typedef struct { uint64_t value; } GuestAddress;
typedef struct { int32_t value; } GuestFd;
typedef struct { intptr_t value; } HostFd;
typedef struct { int32_t value; } GuestPid;
typedef struct { uint32_t value; } GuestUid;
typedef struct { uint32_t value; } GuestGid;

// A guest's ELF machine (e_machine). GUEST_I386 is the ABI of a 32-bit x86 program, which runs on the
// x86-64 guest CPU as Linux's IA-32 emulation runs one (refactor/57-ia32.md): a process of it has
// the x86-64 machine (KernelProcess.machine) and the IA-32 ABI (KernelProcess.abi, guest_abi_ia32).
// GUEST_AARCH32 is the ABI of a 32-bit ARM EABI program, which runs in an AArch64 process as arm64's
// CONFIG_COMPAT runs one (refactor/58-aarch32.md).
typedef enum { GUEST_ANY = 0, GUEST_I386 = 3, GUEST_AARCH32 = 40, GUEST_X86_64 = 62, GUEST_AARCH64 = 183 } GuestMachine;

// Whether `machine` is one of the 32-bit ABIs: ELFCLASS32 files, 32-bit words on the stack and in
// what a system call reads.
static inline int guest_machine_is_32bit(GuestMachine machine) { return machine == GUEST_I386 || machine == GUEST_AARCH32; }

// A kernel object's number in its instance's object table (core/instance/object.h), the same in every
// process: `index` names a record, `generation` the use of it. {0, 0}: no object.
typedef struct { uint32_t index, generation; } KernelObjectId;

static inline int kernel_object_valid(KernelObjectId id) { return id.index != 0; }
static inline int kernel_object_same(KernelObjectId a, KernelObjectId b) {
    return a.index == b.index && a.generation == b.generation;
}

// Linux ioctl requests that core/ answers itself or passes to an open file's KernelFileOps.ioctl,
// which takes them by these numbers. They are the same on x86-64 and AArch64.
enum {
    KERNEL_TCGETS = 0x5401u,
    KERNEL_TCSETS = 0x5402u,
    KERNEL_TCSETSW = 0x5403u,
    KERNEL_TCSETSF = 0x5404u,
    // The same with struct termios2 (its speeds after it): _IOR('T', 0x2A) and _IOW('T', 0x2B..0x2D).
    KERNEL_TCGETS2 = 0x802c542au,
    KERNEL_TCSETS2 = 0x402c542bu,
    KERNEL_TCSETSW2 = 0x402c542cu,
    KERNEL_TCSETSF2 = 0x402c542du,
    KERNEL_TCSBRK = 0x5409u,
    KERNEL_TCXONC = 0x540Au,
    KERNEL_TCFLSH = 0x540Bu,
    KERNEL_TIOCEXCL = 0x540Cu,
    KERNEL_TIOCNXCL = 0x540Du,
    KERNEL_TIOCSCTTY = 0x540Eu,
    KERNEL_TIOCGPGRP = 0x540Fu,
    KERNEL_TIOCSPGRP = 0x5410u,
    KERNEL_TIOCOUTQ = 0x5411u,
    KERNEL_TIOCGWINSZ = 0x5413u,
    KERNEL_TIOCSWINSZ = 0x5414u,
    KERNEL_TIOCMGET = 0x5415u,
    KERNEL_TIOCMBIS = 0x5416u,
    KERNEL_TIOCMBIC = 0x5417u,
    KERNEL_TIOCMSET = 0x5418u,
    KERNEL_FIONREAD = 0x541Bu,
    KERNEL_SIOCATMARK = 0x8905u,
    KERNEL_SIOCGSTAMP = 0x8906u,
    KERNEL_SIOCGSTAMPNS = 0x8907u,
    KERNEL_SIOCGSTAMP_NEW = 0x80108906u,
    KERNEL_SIOCGSTAMPNS_NEW = 0x80108907u,
    KERNEL_FIONBIO = 0x5421u,
    KERNEL_TIOCNOTTY = 0x5422u,
    KERNEL_TIOCSETD = 0x5423u,
    KERNEL_TIOCGETD = 0x5424u,
    KERNEL_TCSBRKP = 0x5425u,
    KERNEL_TIOCPKT = 0x5420u,
    KERNEL_TIOCSBRK = 0x5427u,
    KERNEL_TIOCCBRK = 0x5428u,
    KERNEL_TIOCGSID = 0x5429u,
    KERNEL_TIOCGPTPEER = 0x5441u,
    KERNEL_FIONCLEX = 0x5450u,
    KERNEL_FIOCLEX = 0x5451u,
    KERNEL_FIOASYNC = 0x5452u,
    // A socket's owner, the process or group its SIGIO and SIGURG go to (Linux's sock_ioctl).
    KERNEL_FIOSETOWN = 0x8901u,
    KERNEL_SIOCSPGRP = 0x8902u,
    KERNEL_FIOGETOWN = 0x8903u,
    KERNEL_SIOCGPGRP = 0x8904u,
    KERNEL_TIOCGPTN = 0x80045430u,
    KERNEL_TIOCSPTLCK = 0x40045431u,
    KERNEL_TIOCGPKT = 0x80045438u,
    KERNEL_TIOCGPTLCK = 0x80045439u,
    // /dev/fuse (core/fs/fuse/dev.c). CLONE's argument, a descriptor, is read although _IOR says
    // otherwise, as Linux does.
    KERNEL_FUSE_DEV_IOC_CLONE = 0x8004e500u,         // _IOR(229, 0, uint32_t)
    KERNEL_FUSE_DEV_IOC_BACKING_OPEN = 0x4010e501u,  // _IOW(229, 1, struct fuse_backing_map)
    KERNEL_FUSE_DEV_IOC_BACKING_CLOSE = 0x4004e502u, // _IOW(229, 2, uint32_t)
};

// Canonical OS- and architecture-independent open/status flags.
// All syscall entries normalize arch-specific O_* bits into KernelOpenFlags,
// and F_GETFL re-encodes them back to the target architecture ABI.
enum {
    KOPEN_RDONLY    = 00000000u,
    KOPEN_WRONLY    = 00000001u,
    KOPEN_RDWR      = 00000002u,
    KOPEN_ACCMODE   = 00000003u,
    KOPEN_CREAT     = 00000100u,
    KOPEN_EXCL      = 00000200u,
    KOPEN_NOCTTY    = 00000400u,
    KOPEN_TRUNC     = 00001000u,
    KOPEN_APPEND    = 00002000u,
    KOPEN_NONBLOCK  = 00004000u,
    KOPEN_DSYNC     = 00010000u,
    KOPEN_FASYNC    = 00020000u,
    // Canonical positions match Linux generic/AArch64; x86-64 swaps these 4 bits at the ABI edge.
    KOPEN_DIRECTORY = 00040000u,
    KOPEN_NOFOLLOW  = 00100000u,
    KOPEN_DIRECT    = 00200000u,
    KOPEN_LARGEFILE = 00400000u,
    KOPEN_NOATIME   = 01000000u,
    KOPEN_CLOEXEC   = 02000000u,
    KOPEN_SYNC_BIT  = 04000000u,
    KOPEN_SYNC      = 04010000u,
    KOPEN_PATH      = 010000000u,
    KOPEN_TMPFILE_BIT = 020000000u,
    KOPEN_TMPFILE   = 020040000u,
};

// Linux x86-64 raw O_* bits that differ from Linux AArch64 / canonical KOPEN_*.
enum {
    X86_O_DIRECT    = 00040000u,
    X86_O_LARGEFILE = 00100000u,
    X86_O_DIRECTORY = 00200000u,
    X86_O_NOFOLLOW  = 00400000u,
};

// Linux AT_* flags (identical on x86-64 and AArch64).
enum {
    KERNEL_AT_FDCWD            = -100,
    KERNEL_AT_SYMLINK_NOFOLLOW = 0x100,
    KERNEL_AT_REMOVEDIR        = 0x200,
    KERNEL_AT_EACCESS          = 0x200,
    KERNEL_AT_SYMLINK_FOLLOW   = 0x400,
    KERNEL_AT_NO_AUTOMOUNT     = 0x800,
    KERNEL_AT_EMPTY_PATH       = 0x1000,
    KERNEL_AT_STATX_SYNC_TYPE  = 0x6000,
};

static inline uint64_t kernel_open_flags_from_aarch64(uint64_t raw) {
    return raw;
}

static inline uint64_t kernel_open_flags_to_aarch64(uint64_t kflags) {
    return kflags;
}

static inline uint64_t kernel_open_flags_from_x86_64(uint64_t raw) {
    uint64_t out = raw & ~(uint64_t)(X86_O_DIRECT | X86_O_LARGEFILE | X86_O_DIRECTORY | X86_O_NOFOLLOW);
    if (raw & X86_O_DIRECT)    out |= KOPEN_DIRECT;
    if (raw & X86_O_LARGEFILE) out |= KOPEN_LARGEFILE;
    if (raw & X86_O_DIRECTORY) out |= KOPEN_DIRECTORY;
    if (raw & X86_O_NOFOLLOW)  out |= KOPEN_NOFOLLOW;
    return out;
}

static inline uint64_t kernel_open_flags_to_x86_64(uint64_t kflags) {
    uint64_t out = kflags & ~(uint64_t)(KOPEN_DIRECTORY | KOPEN_NOFOLLOW | KOPEN_DIRECT | KOPEN_LARGEFILE);
    if (kflags & KOPEN_DIRECT)    out |= X86_O_DIRECT;
    if (kflags & KOPEN_LARGEFILE) out |= X86_O_LARGEFILE;
    if (kflags & KOPEN_DIRECTORY) out |= X86_O_DIRECTORY;
    if (kflags & KOPEN_NOFOLLOW)  out |= X86_O_NOFOLLOW;
    return out;
}

static inline uint64_t kernel_open_flags_from_arch(GuestMachine machine, uint64_t raw) {
    return machine == GUEST_X86_64 ? kernel_open_flags_from_x86_64(raw)
                                   : kernel_open_flags_from_aarch64(raw);
}

static inline uint64_t kernel_open_flags_to_arch(GuestMachine machine, uint64_t kflags) {
    return machine == GUEST_X86_64 ? kernel_open_flags_to_x86_64(kflags)
                                   : kernel_open_flags_to_aarch64(kflags);
}

typedef struct {
    int64_t sec;
    int64_t nsec;
} KernelTimespec;

// KernelStat.mode's file types, as Linux's S_IF*.
enum {
    KERNEL_S_IFMT = 0170000,
    KERNEL_S_IFSOCK = 0140000,
    KERNEL_S_IFLNK = 0120000,
    KERNEL_S_IFREG = 0100000,
    KERNEL_S_IFBLK = 0060000,
    KERNEL_S_IFDIR = 0040000,
    KERNEL_S_IFCHR = 0020000,
    KERNEL_S_IFIFO = 0010000,
};

typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint64_t nlink;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t file_flags;
    uint64_t rdev;
    int64_t  size;
    int64_t  blksize;
    int64_t  blocks;
    KernelTimespec atime;
    KernelTimespec mtime;
    KernelTimespec ctime;
    KernelTimespec btime;
    int has_btime;
    uint32_t dev_major, dev_minor;
    uint32_t rdev_major, rdev_minor;
    // An overlay directory also has an identity on the volume backing it.
    // Only valid with KERNEL_FILE_BACKING_ID. Linux still uses dev and ino.
    uint64_t backing_dev, backing_ino;
} KernelStat;

// KERNEL_FILE_ACL: the file has an access ACL, which its file system gives as the attribute
// system.posix_acl_access (core/fs/posix_acl.h; kernel_fs_permission asks for it).
enum { KERNEL_FILE_NOUNLINK = 1, KERNEL_FILE_DATAVAULT = 2, KERNEL_FILE_BACKING_ID = 4, KERNEL_FILE_ACL = 8 };

// A device number as mknod(2) takes it, Linux's 32-bit encoding (new_decode_dev): 12 bits of
// major, 20 of minor.
static inline uint32_t kernel_dev_major(uint64_t dev) { return (uint32_t)((dev >> 8) & 0xfffu); }
static inline uint32_t kernel_dev_minor(uint64_t dev) { return (uint32_t)((dev & 0xffu) | ((dev >> 12) & 0xfff00u)); }

// The device a special file is: st_rdev (huge_encode_dev) and statx's pair.
static inline void kernel_stat_set_rdev(KernelStat *out, uint32_t major, uint32_t minor) {
    out->rdev_major = major;
    out->rdev_minor = minor;
    out->rdev = (uint64_t)(minor & 0xffu) | ((uint64_t)major << 8) | ((uint64_t)(minor & ~0xffu) << 12);
}

typedef struct {
    int64_t f_type;
    int64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t f_fsid[2];
    int64_t f_namelen;
    int64_t f_frsize;
    int64_t f_flags;
} KernelStatfs;

#endif
