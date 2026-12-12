#ifndef VMIA_CORE_NET_ROUTING_H
#define VMIA_CORE_NET_ROUTING_H

#include <stdint.h>

// Linux locally generated traffic. Addresses are in network order, all scalars in host order.
// The instance's netlink table lock covers policy, routes and lease changes together.
enum {
    KRT_V4 = 2, KRT_V6 = 10, KRT_MAIN = 254, KRT_LOCAL = 255,
    KRT_LOOKUP = 1, KRT_HOST = 2, KRT_BLACKHOLE = 6, KRT_UNREACHABLE = 7, KRT_PROHIBIT = 8, KRT_THROW = 9,
    KRT_REPLACE = 0x100, KRT_EXCL = 0x200, KRT_CREATE = 0x400,
    KRT_MAX_RULES = 128, KRT_MAX_ROUTES = 128,
};

typedef struct {
    uint32_t table, priority, mark, mask, first, last;
    uint8_t family, action, invert, protocol, src_len, dst_len;
    uint8_t src[16], dst[16];
    char input[16], output[16];
} KernelRule;

typedef struct {
    uint32_t table, metric, oif;
    uint8_t family, type, protocol, scope, prefix;
    uint8_t dst[16], gateway[16], source[16];
} KernelRoute;

typedef struct {
    uint32_t mark, uid, oif, iif;
    uint8_t family, dst[16], src[16];
} KernelFlow;

typedef struct {
    unsigned initialized, rules, routes;
    KernelRule rule[KRT_MAX_RULES];
    KernelRoute route[KRT_MAX_ROUTES];
} KernelRouting;

int kernel_route_prefix_valid(const uint8_t *address, unsigned bits, unsigned bytes);
void kernel_routing_init(KernelRouting *rt, int assigned);
void kernel_routing_address(KernelRouting *rt, int assigned);
int kernel_rule_change(KernelRouting *rt, KernelRule *rule, int add, unsigned flags, uint32_t attrs);
int kernel_route_change(KernelRouting *rt, KernelRoute *route, int add, unsigned flags, uint32_t attrs);
int kernel_routing_lookup(const KernelRouting *rt, const KernelFlow *flow, KernelRoute *result);

struct Instance;
int kernel_route_output(struct Instance *instance, const KernelFlow *flow);
unsigned kernel_route_main(const struct Instance *instance, KernelRoute *out);

#endif
