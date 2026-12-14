#include "core/task/darwin_necp.h"

#include "core/fd/fd_table.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t magic;
    uint32_t next_seq;
    int update_pending;
    uint8_t last_client_id[16];
} DarwinNecpFd;

enum {
    DARWIN_NECP_MAGIC = 0x4e454350u, // "NECP"
    NECP_IF_DETAILS_SIZE = 116,
    // Match macOS 26 necp_client_result flags: SATISFIED | ALLOW_IPV4 | HAS_DNS.
    NECP_FLAGS_SATISFIED = 0x0012002cu,
    NECP_FLAGS_UNSATISFIED = 0x00000000u,
    NECP_DEFAULT_IFINDEX = 2, // en0 in darwin_devices.c / NET_RT_IFLIST
    NECP_DEFAULT_MTU = 1500,
};

static int64_t necp_read(void *obj, void *buf, size_t count, unsigned flags) {
    (void)obj;
    (void)buf;
    (void)count;
    return flags ? -LINUX_EAGAIN : 0;
}

static int64_t necp_write(void *obj, const void *buf, size_t count, unsigned flags) {
    (void)obj;
    (void)buf;
    (void)count;
    (void)flags;
    return -LINUX_EOPNOTSUPP;
}

static void necp_close(void *obj) {
    free(obj);
}

static const KernelFileOps darwin_necp_ops = {
    .read = necp_read,
    .write = necp_write,
    .close = necp_close,
};

int darwin_necp_open(KernelFiles *files, int cloexec) {
    if (!files || !files->table) return -LINUX_EBADF;
    DarwinNecpFd *necp = calloc(1, sizeof(*necp));
    if (!necp) return -LINUX_ENOMEM;
    necp->magic = DARWIN_NECP_MAGIC;
    GuestFdResource res = {.ops = &darwin_necp_ops, .metadata = necp};
    // guest_fd_add takes ownership of `res` (and invokes necp_close on error).
    return guest_fd_add(files->table, res, cloexec ? GUEST_FD_CLOEXEC : 0);
}

int darwin_necp_check_fd(KernelFiles *files, int fd) {
    if (!files || !files->table || fd < 0) return -LINUX_EBADF;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops) return -LINUX_EBADF;
    return 0;
}

void darwin_necp_add_client(KernelFiles *files, int fd, uint8_t out_id[16]) {
    if (!files || !files->table || fd < 0 || !out_id) return;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops || !res->metadata) return;
    DarwinNecpFd *necp = res->metadata;
    uint32_t seq = ++necp->next_seq;
    uint8_t id[16] = {
        0x56, 0x4d, 0x49, 0x41, 0x4e, 0x45, 0x43, 0x50,
        0x80, 0x01, 0x00, 0x00,
        (uint8_t)(seq >> 24), (uint8_t)(seq >> 16), (uint8_t)(seq >> 8), (uint8_t)seq,
    };
    memcpy(necp->last_client_id, id, sizeof(id));
    memcpy(out_id, id, sizeof(id));
    necp->update_pending = 1;
}

int darwin_necp_pop_update(KernelFiles *files, int fd, uint8_t out_id[16]) {
    if (!files || !files->table || fd < 0 || !out_id) return 0;
    const GuestFdResource *res = guest_fd_get(files->table, fd);
    if (!res || res->ops != &darwin_necp_ops || !res->metadata) return 0;
    DarwinNecpFd *necp = res->metadata;
    if (!necp->update_pending) return 0;
    necp->update_pending = 0;
    memcpy(out_id, necp->last_client_id, sizeof(necp->last_client_id));
    return 1;
}

static unsigned char *put_tlv(unsigned char *p, uint8_t type, const void *val, uint32_t len) {
    *p++ = type;
    memcpy(p, &len, sizeof(len));
    p += sizeof(len);
    if (len) memcpy(p, val, len);
    return p + len;
}

size_t darwin_necp_build_result(const uint8_t client_id[16], int satisfied, void *out, size_t cap) {
    // 6 TLVs:
    //   0x07 flags (4)        = 9 bytes
    //   0x01 client_id (16)   = 21 bytes
    //   0x02 policy_res (4)   = 9 bytes
    //   0x03 routing_res (4)  = 9 bytes
    //   0x05 if_index (4)     = 9 bytes
    //   0x0a mtu (4)          = 9 bytes
    // Total = 66 bytes.
    enum { TOTAL = 66 };
    if (!out || cap < TOTAL) return 0;
    unsigned char *p = out;
    uint32_t flags = satisfied ? NECP_FLAGS_SATISFIED : NECP_FLAGS_UNSATISFIED;
    uint32_t pass = satisfied ? 1u : 0u;
    uint32_t if_index = satisfied ? NECP_DEFAULT_IFINDEX : 0u;
    uint32_t mtu = satisfied ? NECP_DEFAULT_MTU : 0u;
    uint8_t zero_id[16] = {0};

    p = put_tlv(p, 0x07, &flags, sizeof(flags));
    p = put_tlv(p, 0x01, client_id ? client_id : zero_id, 16);
    p = put_tlv(p, 0x02, &pass, sizeof(pass));
    p = put_tlv(p, 0x03, &pass, sizeof(pass));
    p = put_tlv(p, 0x05, &if_index, sizeof(if_index));
    p = put_tlv(p, 0x0a, &mtu, sizeof(mtu));
    return (size_t)(p - (unsigned char *)out);
}

size_t darwin_necp_build_interface(uint32_t if_index, void *out, size_t cap) {
    if (!out || cap < NECP_IF_DETAILS_SIZE) return 0;
    unsigned char *buf = out;
    memset(buf, 0, NECP_IF_DETAILS_SIZE);
    const char *name = (if_index == 1) ? "lo0" : "en0";
    memcpy(buf, name, strlen(name));
    uint32_t idx = if_index ? if_index : NECP_DEFAULT_IFINDEX;
    uint32_t gen = 1;
    uint32_t flags = 0x0eu; // SUPPORTS_IPV4 | ...
    uint32_t func_type = (if_index == 1) ? 0u : 2u; // WIRED / WIFI
    uint32_t mtu = (if_index == 1) ? 16384u : NECP_DEFAULT_MTU;
    memcpy(buf + 0x18, &idx, sizeof(idx));
    memcpy(buf + 0x1c, &gen, sizeof(gen));
    memcpy(buf + 0x24, &flags, sizeof(flags));
    memcpy(buf + 0x28, &func_type, sizeof(func_type));
    memcpy(buf + 0x2c, &mtu, sizeof(mtu));
    return NECP_IF_DETAILS_SIZE;
}
