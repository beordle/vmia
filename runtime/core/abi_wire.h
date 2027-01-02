#ifndef ELF_RUNTIME_CORE_ABI_WIRE_H
#define ELF_RUNTIME_CORE_ABI_WIRE_H

#include "types.h"
#include <string.h>

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} LinuxTimespec;

// IA-32's struct user_desc (set_thread_area, get_thread_area, CLONE_SETTLS of an IA-32 process),
// its bit fields packed in `flags` as Linux lays them out: seg_32bit, contents (2 bits),
// read_exec_only, limit_in_pages, seg_not_present, useable.
typedef struct {
    int32_t entry;
    uint32_t base, limit, flags;
} LinuxUserDesc;
_Static_assert(sizeof(LinuxUserDesc) == 16, "Linux struct user_desc layout");
_Static_assert(sizeof(LinuxTimespec) == 16, "Linux timespec layout");

// Linux AArch64 (asm-generic/stat.h): 128 bytes
// Android Bionic <sys/stat.h> defines st_*time_nsec as macros when included by host files.
#ifdef st_atime_nsec
#undef st_atime_nsec
#endif
#ifdef st_mtime_nsec
#undef st_mtime_nsec
#endif
#ifdef st_ctime_nsec
#undef st_ctime_nsec
#endif
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    uint32_t unused[2];
} LinuxStatAArch64;
_Static_assert(sizeof(LinuxStatAArch64) == 128, "Linux AArch64 struct stat size");

// Linux x86-64 (arch/x86/include/uapi/asm/stat.h): 144 bytes
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    int64_t  reserved[3];
} LinuxStatX86_64;
_Static_assert(sizeof(LinuxStatX86_64) == 144, "Linux x86-64 struct stat size");

// Linux statx (uapi/linux/stat.h): 256 bytes, identical on x86-64 and AArch64
typedef struct {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  reserved;
} LinuxStatxTimestamp;
_Static_assert(sizeof(LinuxStatxTimestamp) == 16, "Linux statx_timestamp size");

typedef struct {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    LinuxStatxTimestamp stx_atime;
    LinuxStatxTimestamp stx_btime;
    LinuxStatxTimestamp stx_ctime;
    LinuxStatxTimestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint64_t spare2[13];
} LinuxStatx;
_Static_assert(sizeof(LinuxStatx) == 256, "Linux struct statx size");

// Linux statfs (64-bit x86-64 & AArch64): 120 bytes
typedef struct {
    int64_t  f_type;
    int64_t  f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
} LinuxStatfs;
_Static_assert(sizeof(LinuxStatfs) == 120, "Linux struct statfs size");

// Linux utsname: 390 bytes
typedef struct {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
} LinuxUtsname;
_Static_assert(sizeof(LinuxUtsname) == 390, "Linux struct utsname size");

// Linux signalfd_siginfo: 128 bytes
typedef struct {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t pad2;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  child_event; // internal: child payload for an exit signal other than SIGCHLD
    uint8_t  pad1[3];
    uint32_t timer_arming; // internal: the setting of the POSIX timer that posted it (si_sys_private)
    uint8_t  pad[20];
} LinuxSignalfdSiginfo;
_Static_assert(sizeof(LinuxSignalfdSiginfo) == 128, "Linux signalfd_siginfo size");

enum {
    LINUX_STATX_BASIC_STATS = 0x7ffu,
    LINUX_STATX_BTIME       = 0x800u,
    LINUX_STATX_MNT_ID      = 0x1000u,
    LINUX_STATX_ATTR_MOUNT_ROOT = 0x2000u, // stx_attributes
    LINUX_TMPFS_MAGIC       = 0x01021994,
    LINUX_DEVPTS_MAGIC      = 0x00001cd1,
    LINUX_EXT4_SUPER_MAGIC  = 0xef53,
    LINUX_PROC_SUPER_MAGIC  = 0x9fa0,
    LINUX_NSFS_MAGIC        = 0x6e736673,
    LINUX_SYSFS_MAGIC       = 0x62656572,
    LINUX_SQUASHFS_MAGIC    = 0x73717368,
};

// pidfd's PIDFD_GET_INFO, whose argument is extensible: this is its first version (64 bytes),
// and a request of any larger size asks the same (core/fd/sys_file.c).
typedef struct {
    uint64_t mask; // in: what the caller asks; out: what it got (LINUX_PIDFD_INFO_*)
    uint64_t cgroupid;
    uint32_t pid, tgid, ppid, ruid, rgid, euid, egid, suid, sgid, fsuid, fsgid;
    int32_t exit_code; // Linux 6.15 and later; a spare word before
} LinuxPidfdInfo;
_Static_assert(sizeof(LinuxPidfdInfo) == 64, "Linux struct pidfd_info, version 0");

enum {
    KERNEL_PIDFD_GET_INFO = 0xc040ff0bu, // _IOWR(0xFF, 11, struct pidfd_info)
    LINUX_PIDFD_INFO_PID = 1, LINUX_PIDFD_INFO_CREDS = 2, LINUX_PIDFD_INFO_CGROUPID = 4, LINUX_PIDFD_INFO_EXIT = 8,
};

enum {
    KERNEL_NS_GET_USERNS = 0xb701, KERNEL_NS_GET_PARENT = 0xb702,
    KERNEL_NS_GET_NSTYPE = 0xb703, KERNEL_NS_GET_OWNER_UID = 0xb704,
};

static inline void abi_encode_stat_aarch64(const KernelStat *st, LinuxStatAArch64 *out) {
    memset(out, 0, sizeof(*out));
    out->st_dev        = st->dev;
    out->st_ino        = st->ino;
    out->st_mode       = st->mode;
    out->st_nlink      = (uint32_t)st->nlink;
    out->st_uid        = st->uid;
    out->st_gid        = st->gid;
    out->st_rdev       = st->rdev;
    out->st_size       = st->size;
    out->st_blksize    = (int32_t)st->blksize;
    out->st_blocks     = st->blocks;
    out->st_atime_sec  = st->atime.sec;
    out->st_atime_nsec = st->atime.nsec;
    out->st_mtime_sec  = st->mtime.sec;
    out->st_mtime_nsec = st->mtime.nsec;
    out->st_ctime_sec  = st->ctime.sec;
    out->st_ctime_nsec = st->ctime.nsec;
}

static inline void abi_encode_stat_x86_64(const KernelStat *st, LinuxStatX86_64 *out) {
    memset(out, 0, sizeof(*out));
    out->st_dev        = st->dev;
    out->st_ino        = st->ino;
    out->st_nlink      = st->nlink;
    out->st_mode       = st->mode;
    out->st_uid        = st->uid;
    out->st_gid        = st->gid;
    out->st_rdev       = st->rdev;
    out->st_size       = st->size;
    out->st_blksize    = st->blksize;
    out->st_blocks     = st->blocks;
    out->st_atime_sec  = st->atime.sec;
    out->st_atime_nsec = st->atime.nsec;
    out->st_mtime_sec  = st->mtime.sec;
    out->st_mtime_nsec = st->mtime.nsec;
    out->st_ctime_sec  = st->ctime.sec;
    out->st_ctime_nsec = st->ctime.nsec;
}

static inline void abi_encode_statx(const KernelStat *st, LinuxStatx *out) {
    memset(out, 0, sizeof(*out));
    out->stx_mask       = LINUX_STATX_BASIC_STATS;
    out->stx_blksize    = (uint32_t)st->blksize;
    out->stx_nlink      = (uint32_t)st->nlink;
    out->stx_uid        = st->uid;
    out->stx_gid        = st->gid;
    out->stx_mode       = (uint16_t)st->mode;
    out->stx_ino        = st->ino;
    out->stx_size       = (uint64_t)st->size;
    out->stx_blocks     = (uint64_t)st->blocks;
    out->stx_atime      = (LinuxStatxTimestamp){st->atime.sec, (uint32_t)st->atime.nsec, 0};
    out->stx_ctime      = (LinuxStatxTimestamp){st->ctime.sec, (uint32_t)st->ctime.nsec, 0};
    out->stx_mtime      = (LinuxStatxTimestamp){st->mtime.sec, (uint32_t)st->mtime.nsec, 0};
    if (st->has_btime) {
        out->stx_mask  |= LINUX_STATX_BTIME;
        out->stx_btime  = (LinuxStatxTimestamp){st->btime.sec, (uint32_t)st->btime.nsec, 0};
    }
    out->stx_rdev_major = st->rdev_major;
    out->stx_rdev_minor = st->rdev_minor;
    out->stx_dev_major  = st->dev_major;
    out->stx_dev_minor  = st->dev_minor;
}

static inline void abi_encode_statfs(const KernelStatfs *fs, LinuxStatfs *out) {
    memset(out, 0, sizeof(*out));
    out->f_type    = fs->f_type;
    out->f_bsize   = fs->f_bsize;
    out->f_blocks  = fs->f_blocks;
    out->f_bfree   = fs->f_bfree;
    out->f_bavail  = fs->f_bavail;
    out->f_files   = fs->f_files;
    out->f_ffree   = fs->f_ffree;
    out->f_fsid[0] = fs->f_fsid[0];
    out->f_fsid[1] = fs->f_fsid[1];
    out->f_namelen = fs->f_namelen;
    out->f_frsize  = fs->f_frsize;
    out->f_flags   = fs->f_flags;
}

#endif
