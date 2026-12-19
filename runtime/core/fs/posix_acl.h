#ifndef ELF_RUNTIME_CORE_POSIX_ACL_H
#define ELF_RUNTIME_CORE_POSIX_ACL_H

// POSIX access control lists, as Linux keeps them (fs/posix_acl.c; refactor/15-credentials.md,
// section 26): the value of system.posix_acl_access and system.posix_acl_default, what a file
// system that keeps ACLs (KernelFsOps.posix_acl) checks a value with before it stores it, the
// permission an access ACL grants, and what chmod and a new file do to one.
//
// The xattr value (posix_acl_xattr_header): a uint32 version, 2, then entries of 8 bytes,
// little-endian: uint16 tag, uint16 perm, uint32 id. A file system stores the value
// kernel_acl_encode makes, so what getxattr reads back is Linux's own encoding (ids of the entries
// that name nobody are ACL_UNDEFINED_ID).

#include "core/task/cred.h"

#include <stddef.h>
#include <stdint.h>

#define KERNEL_ACL_ACCESS "system.posix_acl_access"
#define KERNEL_ACL_DEFAULT "system.posix_acl_default"

enum {
    KERNEL_ACL_USER_OBJ = 0x01,
    KERNEL_ACL_USER = 0x02,
    KERNEL_ACL_GROUP_OBJ = 0x04,
    KERNEL_ACL_GROUP = 0x08,
    KERNEL_ACL_MASK = 0x10,
    KERNEL_ACL_OTHER = 0x20,
    KERNEL_ACL_VERSION = 2,
    KERNEL_ACL_HEADER = 4,
    KERNEL_ACL_ENTRY = 8,
    // Entries one ACL may have: what a value of a tmpfs's attribute store holds at most.
    KERNEL_ACL_MAX_ENTRIES = 64,
    KERNEL_ACL_MAX_BYTES = KERNEL_ACL_HEADER + KERNEL_ACL_MAX_ENTRIES * KERNEL_ACL_ENTRY,
};

typedef struct {
    uint16_t tag, perm;
    uint32_t id; // a uid (KERNEL_ACL_USER) or a gid (KERNEL_ACL_GROUP); unused otherwise
} KernelAclEntry;

typedef struct KernelAcl {
    unsigned count; // 0: no ACL
    KernelAclEntry entries[KERNEL_ACL_MAX_ENTRIES];
} KernelAcl;

// Which attribute `name` is: 1 the access ACL, 2 the default ACL, 0 neither.
int kernel_acl_kind(const char *name);

// posix_acl_from_xattr: `value` as an ACL. 0, with out->count 0 for an empty value or one
// without entries (which removes the ACL); -LINUX_EOPNOTSUPP for another version; -LINUX_EINVAL
// for a size that is not a header and whole entries, or a tag Linux does not know; -LINUX_ENOSPC
// beyond KERNEL_ACL_MAX_ENTRIES. Whether the entries make an ACL is kernel_acl_valid's, which
// Linux asks only after it has checked who may set it (set_posix_acl).
int kernel_acl_decode(const void *value, size_t size, KernelAcl *out);

// posix_acl_valid: the entries in their order, each permission three bits, the mask there once a
// user or a group is named. 0 or -LINUX_EINVAL.
int kernel_acl_valid(const KernelAcl *acl);

// posix_acl_to_xattr: the value of `acl`, at most KERNEL_ACL_MAX_BYTES into `out`. Its size.
size_t kernel_acl_encode(const KernelAcl *acl, void *out);

// posix_acl_equiv_mode: puts the permission bits `acl` gives into *mode (the mask's are the group
// bits). 0 when `acl` says no more than the mode does (it is then not kept), 1 when it does.
int kernel_acl_equiv_mode(const KernelAcl *acl, uint32_t *mode);

// __posix_acl_chmod: the owner's, the mask's (or the owning group's) and others' entries of an
// access ACL take the permission bits of `mode`.
void kernel_acl_chmod(KernelAcl *acl, uint32_t mode);

// __posix_acl_create: the access ACL a new file with permission bits *mode gets from its
// directory's default ACL `inherited` (into `out`), and the bits *mode keeps. 0 when the result
// is no more than the mode (no access ACL is kept), 1 when it is.
int kernel_acl_create(const KernelAcl *inherited, uint32_t *mode, KernelAcl *out);

// acl_permission_check with an access ACL, for a caller who is not the file's owner: 0 when
// `acl` grants `access` (KERNEL_MAY_*), -LINUX_EACCES when it does not (posix_acl_permission).
int kernel_acl_permission(const KernelAcl *acl, const KernelCredentials *cred, uint32_t owner, uint32_t group,
                          unsigned access);

#endif
