#ifndef ELF_RUNTIME_CORE_OWNER_H
#define ELF_RUNTIME_CORE_OWNER_H

// The owner of a host file (refactor/15-credentials.md, section 4): a guest file's owner, group
// and the mode bits its host cannot hold, kept in an extended attribute of the host file. This is
// the one codec every host uses; a host only reads, writes and removes the attribute's bytes:
// user.vmia.owner on Linux and macOS (host/posix/host_file.h, host_owner_*), the NTFS extended
// attribute VMIA.OWNER on Windows (host/win32/nt.h).
//
//   0  uint8   version (1)
//   1  uint8   flags: KERNEL_OWNER_FULL_MODE when `mode` holds every permission bit (07777);
//              otherwise only 07000, the host file holds 0777
//   2  uint16  0
//   4  uint32  uid
//   8  uint32  gid
//   12 uint32  mode bits
//
// and from version 2 (refactor/29-host-files.md, 2.4), 24 bytes:
//
//   16 uint32  type: S_IFIFO or S_IFSOCK for a marker file (a plain host file that is the guest's
//              FIFO or socket), S_IFLNK for a link marker (Windows), 0 for the host's own type
//   20 uint8   directory flags: KERNEL_OWNER_DIR_NONLITERAL, KERNEL_OWNER_DIR_MIGRATED,
//              KERNEL_OWNER_DIR_MARKERS
//   21 uint8[3] 0
//
// and from version 3, 52 bytes, the file's capabilities (security.capability, core/task/cred.h),
// which a host file's own attribute of that name does not hold, so that the guest's never act on
// the host:
//
//   24 uint32  the value's length: 20 (revision 2) or 24 (revision 3)
//   28 uint8[24] the value, as core/task/cred.h keeps it (canonical root id)
//
// little-endian. A record is written in the lowest version that holds it. A record with no type and no directory flags is written as version 1, which
// workers before version 2 read. A file without the attribute, or with one this code does not read, belongs to
// the instance's standard user (core/task/cred.h, kernel_identity).

#include "core/types.h"

#include <stddef.h>
#include <stdint.h>

#define KERNEL_OWNER_XATTR "user.vmia.owner" // Linux and macOS
#define KERNEL_OWNER_EA "VMIA.OWNER"         // Windows (EA names are upper case)

enum {
    KERNEL_OWNER_SIZE = 16,    // version 1
    KERNEL_OWNER_SIZE_V2 = 24, // version 2
    KERNEL_OWNER_SIZE_V3 = 52, // version 3
    KERNEL_OWNER_MAX = 52,     // what a reader's buffer holds
    KERNEL_OWNER_VERSION = 1,
    KERNEL_OWNER_VERSION_V2 = 2,
    KERNEL_OWNER_VERSION_V3 = 3,
    KERNEL_OWNER_FULL_MODE = 1,
    KERNEL_OWNER_SPECIAL_BITS = 07000, // set-user-ID, set-group-ID, sticky
    // A directory's flags. NONLITERAL: the directory may hold entries whose host name or type is not
    // the guest's (encoded names, marker files, staging names); set before such an entry is made,
    // never cleared. MIGRATED: a mount's root whose names were moved off the old wide encoding.
    // MARKERS: a mount's root below which a marker file may be (core/fs/hostfs.h); set before the
    // first is made, never cleared. An open in a mount without it looks for none.
    KERNEL_OWNER_DIR_NONLITERAL = 1,
    KERNEL_OWNER_DIR_MIGRATED = 2,
    KERNEL_OWNER_DIR_MARKERS = 4,
};

typedef struct {
    uint32_t uid, gid;
    uint32_t mode;      // 07000, or 07777 with KERNEL_OWNER_FULL_MODE
    uint32_t flags;     // KERNEL_OWNER_FULL_MODE
    uint32_t type;      // a marker file's guest type (S_IFIFO, S_IFSOCK, S_IFLNK), or 0
    uint32_t dir_flags; // KERNEL_OWNER_DIR_*
    uint32_t fcaps_size; // 0, or the length of `fcaps`: the file's security.capability
    unsigned char fcaps[24];
} KernelOwner;

// The record's bytes in `out` (KERNEL_OWNER_MAX of room): returns their length, KERNEL_OWNER_SIZE
// (version 1), KERNEL_OWNER_SIZE_V2 or KERNEL_OWNER_SIZE_V3.
size_t kernel_owner_encode(const KernelOwner *owner, unsigned char out[KERNEL_OWNER_MAX]);
// 0, or -LINUX_EINVAL for bytes that are not an owner this code reads.
int kernel_owner_decode(const void *bytes, size_t size, KernelOwner *out);

// The guest's view of a host file: `status` is what the host reports (its mode, type included,
// and any owner); `owner` the file's attribute, or NULL when it has none. Sets the owner, group
// and permission bits, and the type of a marker file (a regular host file whose record has one).
void kernel_owner_apply(KernelStat *status, const KernelOwner *owner);

// The attribute a host file needs for the guest owner `uid`, group `gid` and permission bits `mode`
// (07777): returns 1 with *out, or 0 when the file needs none (the standard user and group,
// without special bits, on a host that keeps the permission bits). `full_mode` for a host that
// keeps no mode (Windows).
int kernel_owner_record(uint32_t uid, uint32_t gid, uint32_t mode, int full_mode, KernelOwner *out);
// The same for a chown or chmod of a file whose record is `current` (NULL: none): what it is (a
// marker's type, a directory's flags) stays, and such a file always needs its record. Its
// capabilities do not: a chown takes them (Linux's ATTR_KILL_PRIV); kernel_owner_chmod keeps them.
// Whether a record is needed, whatever made it: kernel_owner_needed.
int kernel_owner_update(const KernelOwner *current, uint32_t uid, uint32_t gid, uint32_t mode, int full_mode,
                        KernelOwner *out);
// The same for a chmod to `mode` (07777) of a file whose record is `current` (NULL: none, a file of
// the standard user's): its owner stays.
int kernel_owner_chmod(const KernelOwner *current, uint32_t mode, int full_mode, KernelOwner *out);
// Whether a file whose record would be `owner` needs it at all.
int kernel_owner_needed(const KernelOwner *owner, int full_mode);

// ---- The owner cache ----------------------------------------------------------------------------
//
// Reading a file's owner record costs a host call after every stat (getxattr on Linux and macOS,
// NtQueryEaFile on Windows), and almost no file has one. The cache remembers, by the host's file
// identity (KernelStat dev and ino: st_dev and st_ino, or the volume serial number and FileId),
// whether the file has a record and what it holds, valid while the file's change time (ctime,
// ChangeTime: to the nanosecond, or the 100 ns tick) is the one it had when the record was read.
// Every host moves the change time when the record is written (setxattr, NtSetEaFile) and when
// the mode or owner changes, whoever writes it: another process of the instance, our own chown,
// or a writer outside the instance. So a stat that gives the same change time as the cached one
// needs no read, and any other change time reads the record again.
//
// The racy-clean rule (as git's index treats a file modified in the second it was indexed): a
// change time is a tick of a clock coarser than a host call (Linux's coarse clock, one jiffy;
// Windows' system time tick), so a write right after the read may leave the same change time. A
// record is trusted only when the change time was at least KERNEL_OWNER_RACY_NS older than the
// host's realtime clock when the read began; a younger one is read again each time, until a read
// happens late enough. This assumes the file system's change times come from the host's clock (a
// network file system whose server clock lags by more than that could defeat it).
//
// The cache is host state of the process (a host fork copies it, a snapshot saves none of it).
// The instance's dcache journal (core/fs/dcache.h) also drops a file's entry when another process
// reports a change of it (an INODE event), and everything at a FLUSH; that is a second line, not
// what correctness rests on.

enum { KERNEL_OWNER_RACY_NS = 50 * 1000 * 1000 };

// Reads the owner record of the file the host stat came from: 1 with *out, 0 when it has none,
// or a negative Linux errno (nothing is cached then).
typedef int (*KernelOwnerReader)(void *context, KernelOwner *out);
// Reads Darwin directory flags (user.vmia.dirflags) on a cache miss: 0 with *out, or negative Linux errno.
typedef int (*KernelDirFlagsReader)(void *context, uint32_t *out);

// Applies the owner of the file `status` describes (what the host's stat said: its identity,
// change time and mode) to `status`: from the cache when it can, else through `read`, whose
// answer the cache keeps. A file without a record is left as the host made it. With
// `change_time_reliable` 0 (a host file system that keeps no change time) the cache is not used.
void kernel_owner_resolve(KernelStat *status, int change_time_reliable, KernelOwnerReader read, void *context);
// Resolves directory flags using the same (dev, ino, ctime) racy-clean cache.
int kernel_dir_flags_resolve(const KernelStat *status, KernelDirFlagsReader read, void *context, uint32_t *out);
// Forgets what the cache knows of one file, or of every file.
void kernel_owner_forget(uint64_t dev, uint64_t ino);
void kernel_owner_forget_all(void);
// In the child of a host fork: the cache's lock may have been held by a thread it does not have.
void kernel_owner_forked(void);
// Hits, misses (reads), and reads of records too young to trust (tests, statistics).
typedef struct {
    uint64_t hits, reads, racy;
} KernelOwnerCacheStats;
void kernel_owner_cache_stats(KernelOwnerCacheStats *out);

#endif
