// The owner attribute of host files (owner.h).

#include "owner.h"
#include "cred.h"
#include "errno_map.h"

#include <string.h>

static void put32(unsigned char *out, uint32_t value) {
    for (int index = 0; index < 4; ++index) out[index] = (unsigned char)(value >> (8 * index));
}

static uint32_t get32(const unsigned char *in) {
    return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

void kernel_owner_encode(const KernelOwner *owner, unsigned char out[KERNEL_OWNER_SIZE]) {
    memset(out, 0, KERNEL_OWNER_SIZE);
    out[0] = KERNEL_OWNER_VERSION;
    out[1] = (unsigned char)(owner->flags & KERNEL_OWNER_FULL_MODE);
    put32(out + 4, owner->uid);
    put32(out + 8, owner->gid);
    put32(out + 12, owner->mode & (owner->flags & KERNEL_OWNER_FULL_MODE ? 07777u : KERNEL_OWNER_SPECIAL_BITS));
}

int kernel_owner_decode(const void *bytes, size_t size, KernelOwner *out) {
    const unsigned char *in = bytes;
    if (size < KERNEL_OWNER_SIZE || in[0] != KERNEL_OWNER_VERSION) return -LINUX_EINVAL;
    uint32_t flags = in[1] & KERNEL_OWNER_FULL_MODE;
    *out = (KernelOwner){.uid = get32(in + 4), .gid = get32(in + 8), .flags = flags,
                         .mode = get32(in + 12) & (flags ? 07777u : KERNEL_OWNER_SPECIAL_BITS)};
    return 0;
}

void kernel_owner_apply(KernelStat *status, const KernelOwner *owner) {
    const KernelIdentity *standard = kernel_identity();
    if (!owner) {
        status->uid = standard->uid;
        status->gid = standard->gid;
        return;
    }
    status->uid = owner->uid;
    status->gid = owner->gid;
    uint32_t kept = owner->flags & KERNEL_OWNER_FULL_MODE ? 0 : status->mode & 0777;
    status->mode = (status->mode & ~07777u) | kept | owner->mode;
}

int kernel_owner_record(uint32_t uid, uint32_t gid, uint32_t mode, int full_mode, KernelOwner *out) {
    const KernelIdentity *standard = kernel_identity();
    *out = (KernelOwner){.uid = uid, .gid = gid, .flags = full_mode ? KERNEL_OWNER_FULL_MODE : 0,
                         .mode = mode & (full_mode ? 07777u : KERNEL_OWNER_SPECIAL_BITS)};
    return full_mode || uid != standard->uid || gid != standard->gid || (mode & KERNEL_OWNER_SPECIAL_BITS);
}
