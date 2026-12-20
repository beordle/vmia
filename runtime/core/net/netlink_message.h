#ifndef VMIA_CORE_NET_NETLINK_MESSAGE_H
#define VMIA_CORE_NET_NETLINK_MESSAGE_H

// The replies of the netlink protocols whose requests are answered outside the socket table's lock
// (NETLINK_GENERIC: core/net/genetlink.c, NETLINK_SOCK_DIAG: core/net/sock_diag.c): each request
// writes its messages one after the other into a growing buffer, which core/net/netlink.c then
// queues on the socket, as many whole messages to a datagram as fit (Linux packs a dump's messages
// so). Linux's wire formats, as include/uapi/linux/netlink.h has them.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    KNL_NOOP = 1, KNL_ERROR = 2, KNL_DONE = 3, KNL_MIN_TYPE = 0x10,
    KNL_F_REQUEST = 1, KNL_F_MULTI = 2, KNL_F_ACK = 4, KNL_F_DUMP = 0x300, KNL_F_CAPPED = 0x100,
    KNL_HEADER = 16, KNL_ATTR = 4,
};

typedef struct {
    uint32_t len;
    uint16_t type, flags;
    uint32_t seq, pid;
} KernelNlHeader;
_Static_assert(sizeof(KernelNlHeader) == KNL_HEADER, "Linux nlmsghdr");

typedef struct {
    uint8_t *bytes;
    size_t length, capacity;
    int failed;    // no memory: the request fails with ENOBUFS
    uint32_t port; // the requesting socket's: nlmsg_pid of the replies
} KernelNlOutput;

static inline size_t knl_align(size_t n) { return (n + 3u) & ~(size_t)3u; }

// Room for `n` more bytes, zeroed; NULL (and failed) without memory.
static inline uint8_t *knl_reserve(KernelNlOutput *out, size_t n) {
    if (out->failed) return NULL;
    if (out->length + n > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 4096;
        while (capacity < out->length + n) capacity *= 2;
        uint8_t *grown = realloc(out->bytes, capacity);
        if (!grown) {
            out->failed = 1;
            return NULL;
        }
        out->bytes = grown;
        out->capacity = capacity;
    }
    uint8_t *at = out->bytes + out->length;
    memset(at, 0, n);
    out->length += n;
    return at;
}

// A message's header and fixed part; its offset, which knl_end takes once its attributes are in.
static inline size_t knl_begin(KernelNlOutput *out, uint16_t type, uint16_t flags, uint32_t seq, const void *body,
                               size_t size) {
    size_t start = out->length;
    uint8_t *at = knl_reserve(out, KNL_HEADER + knl_align(size));
    if (!at) return start;
    KernelNlHeader header = {.type = type, .flags = flags, .seq = seq, .pid = out->port};
    memcpy(at, &header, sizeof(header));
    if (size) memcpy(at + KNL_HEADER, body, size);
    return start;
}

static inline void knl_end(KernelNlOutput *out, size_t start) {
    if (out->failed) return;
    uint32_t length = (uint32_t)(out->length - start);
    memcpy(out->bytes + start, &length, sizeof(length));
}

static inline void knl_attr(KernelNlOutput *out, uint16_t type, const void *value, size_t size) {
    uint8_t *at = knl_reserve(out, KNL_ATTR + knl_align(size));
    if (!at) return;
    uint16_t header[2] = {(uint16_t)(KNL_ATTR + size), type};
    memcpy(at, header, sizeof(header));
    if (size) memcpy(at + KNL_ATTR, value, size);
}

static inline void knl_u8(KernelNlOutput *out, uint16_t type, uint8_t value) { knl_attr(out, type, &value, 1); }
static inline void knl_u16(KernelNlOutput *out, uint16_t type, uint16_t value) { knl_attr(out, type, &value, 2); }
static inline void knl_u32(KernelNlOutput *out, uint16_t type, uint32_t value) { knl_attr(out, type, &value, 4); }
static inline void knl_string(KernelNlOutput *out, uint16_t type, const char *value) {
    knl_attr(out, type, value, strlen(value) + 1);
}

// A nested attribute (NLA_F_NESTED clear, as Linux's nla_nest_start_noflag): its offset for knl_nest_end.
static inline size_t knl_nest(KernelNlOutput *out, uint16_t type) {
    size_t start = out->length;
    knl_attr(out, type, NULL, 0);
    return start;
}

static inline void knl_nest_end(KernelNlOutput *out, size_t start) {
    if (out->failed) return;
    uint16_t length = (uint16_t)(out->length - start);
    memcpy(out->bytes + start, &length, sizeof(length));
}

// NLMSG_ERROR for `request`: an acknowledgement (error 0) or its error, with the request's header
// (NLM_F_CAPPED: Linux's for an acknowledgement, and for an error on a socket with NETLINK_CAP_ACK).
static inline void knl_ack(KernelNlOutput *out, const KernelNlHeader *request, int error) {
    struct {
        int32_t error;
        KernelNlHeader request;
    } body = {.error = error, .request = *request};
    knl_end(out, knl_begin(out, KNL_ERROR, KNL_F_CAPPED, request->seq, &body, sizeof(body)));
}

// The end of a dump: NLMSG_DONE, with the dump's error (0, or what stopped it).
static inline void knl_done(KernelNlOutput *out, uint32_t seq, int error) {
    int32_t value = error;
    knl_end(out, knl_begin(out, KNL_DONE, KNL_F_MULTI, seq, &value, sizeof(value)));
}

// One request message of a protocol: `payload` is what follows its header (header->len - 16 bytes).
// 0 or a negative errno, which netlink.c acknowledges as Linux's netlink_rcv_skb does; KNL_DUMPED
// for a dump, which ends in its own NLMSG_DONE and is not acknowledged.
enum { KNL_DUMPED = 1 };
struct Instance;
int kernel_genl_request(struct Instance *instance, KernelNlOutput *out, const KernelNlHeader *header,
                        const uint8_t *payload, size_t size);
int kernel_sock_diag_request(struct Instance *instance, KernelNlOutput *out, const KernelNlHeader *header,
                             const uint8_t *payload, size_t size);

#endif
