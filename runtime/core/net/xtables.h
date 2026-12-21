#ifndef VMIA_CORE_NET_XTABLES_H
#define VMIA_CORE_NET_XTABLES_H

#include <stdint.h>
#include <stdatomic.h>

// The 64-bit Linux ip_tables/ip6_tables accounting control ABI. No host raw sockets.
enum { KXT_BYTES = 65536, KXT_QUOTAS = 64, KXT_NAME = 15, KXT_RULES = KXT_BYTES / 152 };
typedef struct {
    char name[32];
    uint32_t hooks, start[5], policy[5], count, size;
} KernelXtInfo;
typedef struct {
    KernelXtInfo info;
    _Alignas(8) uint8_t bytes[KXT_BYTES];
} KernelXtFilter;
typedef struct {
    char name[KXT_NAME];
    uint8_t families;
    uint32_t generation;
    uint64_t value;
} KernelXtQuota;
typedef struct {
    _Atomic uint32_t lock;
    _Atomic unsigned active;
    uint32_t generation;
    KernelXtQuota quotas[KXT_QUOTAS];
    KernelXtFilter tables[4][2]; // filter, mangle, raw and nat, by address family
} KernelXtState;

struct Instance;
struct GuestSockets;
int kernel_xt_socket(const struct GuestSockets *sockets, unsigned family, unsigned type);
void kernel_xt_charge(struct Instance *instance, unsigned ipv6, unsigned link, unsigned protocol,
                      unsigned writing, uint32_t uid, uint32_t mark, uint64_t bytes);
int kernel_xt_quota(struct Instance *instance, const char *name, uint32_t *generation, uint64_t *value, int write);
unsigned kernel_xt_names(struct Instance *instance, KernelXtQuota *out);

#endif
