#ifndef VMIA_CORE_NET_ACCOUNTING_H
#define VMIA_CORE_NET_ACCOUNTING_H

#include <stdint.h>
#include <stdatomic.h>

// Guest payload, at transport commit. One unit is one datagram or one successful
// stream transfer, not a TCP segment. A zero-filled table belongs to one instance.
enum { KNET_LO, KNET_UPLINK, KNET_INTERFACES };
enum { KNET_TCP, KNET_UDP, KNET_PROTOCOLS };
enum { KNET_RX, KNET_TX, KNET_DIRECTIONS };
enum { KNET_SETS = 2, KNET_ACCOUNTS = 2048 };

typedef struct { uint64_t bytes, units; } KernelNetCount;
typedef struct { KernelNetCount flow[KNET_DIRECTIONS][KNET_PROTOCOLS]; } KernelNetTraffic;

static inline KernelNetCount kernel_net_total(const KernelNetTraffic *traffic, unsigned direction) {
    const KernelNetCount *flow = traffic->flow[direction];
    return (KernelNetCount){flow[KNET_TCP].bytes + flow[KNET_UDP].bytes,
                            flow[KNET_TCP].units + flow[KNET_UDP].units};
}

// Kept on the open description. A deleted tag cannot reattach to a reused slot.
typedef struct {
    _Atomic uint32_t owner; // sk_uid follows fchown on the shared socket inode
    uint32_t slot, generation, ipv6;
    _Atomic uint32_t mark; // SO_MARK, sampled at transfer time without the socket lock
} KernelSocketAccount;
typedef struct {
    uint32_t uid, tag, generation;
    uint8_t live, active_set;
    KernelNetTraffic traffic[KNET_INTERFACES][KNET_SETS];
} KernelNetRow;

typedef struct {
    _Atomic uint32_t lock;
    uint32_t generation;
    uint64_t unattributed;
    KernelNetTraffic totals[KNET_INTERFACES];
    KernelNetRow rows[KNET_ACCOUNTS];
} KernelNetAccounting;

struct Instance;
void kernel_net_charge(struct Instance *instance, const KernelSocketAccount *account,
                       unsigned interface_id, unsigned protocol, unsigned writing, uint64_t bytes);
int kernel_net_tag(struct Instance *instance, KernelSocketAccount *account, uint32_t uid, uint32_t tag);
int kernel_net_untag(struct Instance *instance, KernelSocketAccount *account);
int kernel_net_set_counter(struct Instance *instance, uint32_t uid, unsigned set);
int kernel_net_delete(struct Instance *instance, uint32_t uid, uint32_t tag);
// Caller provides room for KNET_INTERFACES totals and (if requested) KNET_ACCOUNTS rows.
// The totals include all sockets. Filter detail before exposing it to a guest.
unsigned kernel_net_snapshot(struct Instance *instance, KernelNetTraffic *totals, KernelNetRow *rows,
                             uint64_t *unattributed);
#endif
