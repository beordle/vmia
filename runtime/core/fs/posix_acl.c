// POSIX access control lists (core/fs/posix_acl.h): Linux's fs/posix_acl.c, entry for entry.

#include "core/fs/posix_acl.h"

#include "core/linux_errno.h"

#include <string.h>

enum { ACL_UNDEFINED_ID = 0xffffffffu, PERM_BITS = 7 };

int kernel_acl_kind(const char *name) {
    return !strcmp(name, KERNEL_ACL_ACCESS) ? 1 : !strcmp(name, KERNEL_ACL_DEFAULT) ? 2 : 0;
}

static uint32_t get32(const unsigned char *at) {
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

static void put32(unsigned char *at, uint32_t value) {
    for (int i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

// posix_acl_valid: the entries in their order, the owner's, users', the owning group's, groups',
// the mask (needed once a user or a group is named), others'.
int kernel_acl_valid(const KernelAcl *acl) {
    enum { USER_OBJ, USER, GROUP, OTHER, DONE } state = USER_OBJ;
    int needs_mask = 0;
    for (unsigned i = 0; i < acl->count; ++i) {
        const KernelAclEntry *entry = &acl->entries[i];
        if (entry->perm & ~PERM_BITS) return -LINUX_EINVAL;
        switch (entry->tag) {
        case KERNEL_ACL_USER_OBJ:
            if (state != USER_OBJ) return -LINUX_EINVAL;
            state = USER;
            break;
        case KERNEL_ACL_USER:
            if (state != USER || entry->id == ACL_UNDEFINED_ID) return -LINUX_EINVAL;
            needs_mask = 1;
            break;
        case KERNEL_ACL_GROUP_OBJ:
            if (state != USER) return -LINUX_EINVAL;
            state = GROUP;
            break;
        case KERNEL_ACL_GROUP:
            if (state != GROUP || entry->id == ACL_UNDEFINED_ID) return -LINUX_EINVAL;
            needs_mask = 1;
            break;
        case KERNEL_ACL_MASK:
            if (state != GROUP) return -LINUX_EINVAL;
            state = OTHER;
            break;
        case KERNEL_ACL_OTHER:
            if (state != OTHER && (state != GROUP || needs_mask)) return -LINUX_EINVAL;
            state = DONE;
            break;
        default: return -LINUX_EINVAL;
        }
    }
    return state == DONE ? 0 : -LINUX_EINVAL;
}

int kernel_acl_decode(const void *value, size_t size, KernelAcl *out) {
    const unsigned char *bytes = value;
    out->count = 0;
    if (!size) return 0;
    if (size < KERNEL_ACL_HEADER) return -LINUX_EINVAL;
    if (get32(bytes) != KERNEL_ACL_VERSION) return -LINUX_EOPNOTSUPP;
    size -= KERNEL_ACL_HEADER;
    if (size % KERNEL_ACL_ENTRY) return -LINUX_EINVAL;
    size_t count = size / KERNEL_ACL_ENTRY;
    if (!count) return 0;
    if (count > KERNEL_ACL_MAX_ENTRIES) return -LINUX_ENOSPC;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char *at = bytes + KERNEL_ACL_HEADER + i * KERNEL_ACL_ENTRY;
        KernelAclEntry *entry = &out->entries[i];
        entry->tag = (uint16_t)(at[0] | at[1] << 8);
        entry->perm = (uint16_t)(at[2] | at[3] << 8);
        switch (entry->tag) {
        case KERNEL_ACL_USER_OBJ:
        case KERNEL_ACL_GROUP_OBJ:
        case KERNEL_ACL_MASK:
        case KERNEL_ACL_OTHER: entry->id = ACL_UNDEFINED_ID; break;
        case KERNEL_ACL_USER:
        case KERNEL_ACL_GROUP: entry->id = get32(at + 4); break;
        default: return -LINUX_EINVAL;
        }
    }
    out->count = (unsigned)count;
    return 0;
}

size_t kernel_acl_encode(const KernelAcl *acl, void *out) {
    unsigned char *bytes = out;
    put32(bytes, KERNEL_ACL_VERSION);
    for (unsigned i = 0; i < acl->count; ++i) {
        unsigned char *at = bytes + KERNEL_ACL_HEADER + i * KERNEL_ACL_ENTRY;
        const KernelAclEntry *entry = &acl->entries[i];
        at[0] = (unsigned char)entry->tag;
        at[1] = (unsigned char)(entry->tag >> 8);
        at[2] = (unsigned char)entry->perm;
        at[3] = (unsigned char)(entry->perm >> 8);
        put32(at + 4, entry->tag == KERNEL_ACL_USER || entry->tag == KERNEL_ACL_GROUP ? entry->id : ACL_UNDEFINED_ID);
    }
    return KERNEL_ACL_HEADER + (size_t)acl->count * KERNEL_ACL_ENTRY;
}

int kernel_acl_equiv_mode(const KernelAcl *acl, uint32_t *mode) {
    uint32_t bits = 0;
    int not_equivalent = 0, mask = -1;
    for (unsigned i = 0; i < acl->count; ++i) {
        const KernelAclEntry *entry = &acl->entries[i];
        switch (entry->tag) {
        case KERNEL_ACL_USER_OBJ: bits |= (uint32_t)(entry->perm & PERM_BITS) << 6; break;
        case KERNEL_ACL_GROUP_OBJ: bits |= (uint32_t)(entry->perm & PERM_BITS) << 3; break;
        case KERNEL_ACL_OTHER: bits |= entry->perm & PERM_BITS; break;
        case KERNEL_ACL_MASK:
            mask = entry->perm & PERM_BITS;
            not_equivalent = 1;
            break;
        default: not_equivalent = 1; break;
        }
    }
    if (mask >= 0) bits = (bits & ~070u) | (uint32_t)mask << 3;
    *mode = (*mode & ~0777u) | bits;
    return not_equivalent;
}

void kernel_acl_chmod(KernelAcl *acl, uint32_t mode) {
    KernelAclEntry *group = NULL, *mask = NULL;
    for (unsigned i = 0; i < acl->count; ++i) {
        KernelAclEntry *entry = &acl->entries[i];
        if (entry->tag == KERNEL_ACL_USER_OBJ) entry->perm = (uint16_t)((mode >> 6) & PERM_BITS);
        else if (entry->tag == KERNEL_ACL_GROUP_OBJ) group = entry;
        else if (entry->tag == KERNEL_ACL_MASK) mask = entry;
        else if (entry->tag == KERNEL_ACL_OTHER) entry->perm = (uint16_t)(mode & PERM_BITS);
    }
    if (mask) mask->perm = (uint16_t)((mode >> 3) & PERM_BITS);
    else if (group) group->perm = (uint16_t)((mode >> 3) & PERM_BITS);
}

int kernel_acl_create(const KernelAcl *inherited, uint32_t *mode, KernelAcl *out) {
    *out = *inherited;
    uint32_t bits = *mode & 0777;
    KernelAclEntry *group = NULL, *mask = NULL;
    int not_equivalent = 0;
    for (unsigned i = 0; i < out->count; ++i) {
        KernelAclEntry *entry = &out->entries[i];
        switch (entry->tag) {
        case KERNEL_ACL_USER_OBJ:
            entry->perm &= (uint16_t)((bits >> 6) | ~PERM_BITS);
            bits &= ((uint32_t)entry->perm << 6) | ~0700u;
            break;
        case KERNEL_ACL_USER:
        case KERNEL_ACL_GROUP: not_equivalent = 1; break;
        case KERNEL_ACL_GROUP_OBJ: group = entry; break;
        case KERNEL_ACL_OTHER:
            entry->perm &= (uint16_t)(bits | ~PERM_BITS);
            bits &= entry->perm | ~07u;
            break;
        case KERNEL_ACL_MASK:
            mask = entry;
            not_equivalent = 1;
            break;
        default: break;
        }
    }
    KernelAclEntry *group_class = mask ? mask : group;
    if (group_class) {
        group_class->perm &= (uint16_t)((bits >> 3) | ~PERM_BITS);
        bits &= ((uint32_t)group_class->perm << 3) | ~070u;
    }
    *mode = (*mode & ~0777u) | (bits & 0777);
    if (!not_equivalent) out->count = 0;
    return not_equivalent;
}

int kernel_acl_permission(const KernelAcl *acl, const KernelCredentials *cred, uint32_t owner, uint32_t group,
                          unsigned access) {
    access &= PERM_BITS;
    int found = 0;
    const KernelAclEntry *granted = NULL;
    unsigned at = 0;
    for (; at < acl->count && !granted; ++at) {
        const KernelAclEntry *entry = &acl->entries[at];
        switch (entry->tag) {
        case KERNEL_ACL_USER_OBJ:
            if (cred->fsuid == owner) return (entry->perm & access) == access ? 0 : -LINUX_EACCES;
            break;
        case KERNEL_ACL_USER:
            if (cred->fsuid == entry->id) granted = entry;
            break;
        case KERNEL_ACL_GROUP_OBJ:
        case KERNEL_ACL_GROUP:
            if (kernel_cred_in_group(cred, entry->tag == KERNEL_ACL_GROUP ? entry->id : group)) {
                found = 1;
                if ((entry->perm & access) == access) granted = entry;
            }
            break;
        case KERNEL_ACL_OTHER:
            if (found) return -LINUX_EACCES;
            return (entry->perm & access) == access ? 0 : -LINUX_EACCES;
        default: break;
        }
    }
    if (!granted) return -LINUX_EACCES;
    // An entry of the group class grants no more than the mask that follows it does.
    for (; at < acl->count; ++at)
        if (acl->entries[at].tag == KERNEL_ACL_MASK)
            return (granted->perm & acl->entries[at].perm & access) == access ? 0 : -LINUX_EACCES;
    return (granted->perm & access) == access ? 0 : -LINUX_EACCES;
}
