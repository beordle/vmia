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
// little-endian. A file without the attribute, or with one this code does not read, belongs to
// the instance's standard user (core/cred.h, kernel_identity).

#include "types.h"

#include <stddef.h>
#include <stdint.h>

#define KERNEL_OWNER_XATTR "user.vmia.owner" // Linux and macOS
#define KERNEL_OWNER_EA "VMIA.OWNER"         // Windows (EA names are upper case)

enum {
    KERNEL_OWNER_SIZE = 16,
    KERNEL_OWNER_VERSION = 1,
    KERNEL_OWNER_FULL_MODE = 1,
    KERNEL_OWNER_SPECIAL_BITS = 07000, // set-user-ID, set-group-ID, sticky
};

typedef struct {
    uint32_t uid, gid;
    uint32_t mode;  // 07000, or 07777 with KERNEL_OWNER_FULL_MODE
    uint32_t flags; // KERNEL_OWNER_FULL_MODE
} KernelOwner;

void kernel_owner_encode(const KernelOwner *owner, unsigned char out[KERNEL_OWNER_SIZE]);
// 0, or -LINUX_EINVAL for bytes that are not an owner this code reads.
int kernel_owner_decode(const void *bytes, size_t size, KernelOwner *out);

// The guest's view of a host file: `status` is what the host reports (its mode, type included,
// and any owner); `owner` the file's attribute, or NULL when it has none. Sets the owner, group
// and permission bits.
void kernel_owner_apply(KernelStat *status, const KernelOwner *owner);

// The attribute a host file needs for the guest owner `uid`, group `gid` and permission bits `mode`
// (07777): returns 1 with *out, or 0 when the file needs none (the standard user and group,
// without special bits, on a host that keeps the permission bits). `full_mode` for a host that
// keeps no mode (Windows).
int kernel_owner_record(uint32_t uid, uint32_t gid, uint32_t mode, int full_mode, KernelOwner *out);

#endif
