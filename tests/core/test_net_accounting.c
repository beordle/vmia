#include "check.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/net/accounting.h"

#include <stdlib.h>

int main(void) {
    KernelProcessTable processes = {0};
    Instance a = {.processes = &processes, .inet_sockets = calloc(1, sizeof(KernelSharedSockets))};
    Instance b = {.processes = &processes, .inet_sockets = calloc(1, sizeof(KernelSharedSockets))};
    KernelNetRow *rows = calloc(KNET_ACCOUNTS, sizeof(*rows));
    if (!rows || !a.inet_sockets || !b.inet_sockets) {
        free(rows);
        free(a.inet_sockets);
        free(b.inet_sockets);
        return 1;
    }
    KernelSocketAccount account = {.owner = 8};
    KernelNetTraffic totals[KNET_INTERFACES];
    uint64_t lost;
    CHECK_EQ(kernel_net_tag(&a, &account, 17, 123), 0);
    CHECK_EQ(kernel_net_set_counter(&a, 17, 1), 0);
    CHECK_EQ(kernel_net_set_counter(&a, 17, 2), -LINUX_EINVAL);
    kernel_net_charge(&a, &account, KNET_UPLINK, KNET_TCP, KNET_TX, 1ULL << 34);
    kernel_net_charge(&a, &account, KNET_UPLINK, KNET_TCP, KNET_RX, 0);
    kernel_net_charge(&a, &account, KNET_LO, KNET_UDP, KNET_RX, 0);
    CHECK_EQ(kernel_net_snapshot(&b, totals, rows, &lost), 0);
    CHECK_EQ(kernel_net_total(totals + KNET_UPLINK, KNET_TX).bytes, 0);
    CHECK_EQ(kernel_net_snapshot(&a, totals, rows, &lost), 2);
    CHECK_EQ(kernel_net_total(totals + KNET_UPLINK, KNET_TX).bytes, 1ULL << 34);
    CHECK_EQ(kernel_net_total(totals + KNET_UPLINK, KNET_RX).units, 0);
    CHECK_EQ(kernel_net_total(totals + KNET_LO, KNET_RX).units, 1);
    CHECK_EQ(lost, 0);
    for (int i = 0; i < 2; i++) {
        CHECK_EQ(rows[i].uid, 17);
        CHECK_EQ(rows[i].traffic[KNET_UPLINK][1].flow[KNET_TX][KNET_TCP].bytes, 1ULL << 34);
        CHECK_EQ(rows[i].traffic[KNET_LO][1].flow[KNET_RX][KNET_UDP].units, 1);
    }
    CHECK_EQ(kernel_net_delete(&a, 17, 123), 0);
    KernelSocketAccount other = {.owner = 11};
    CHECK_EQ(kernel_net_tag(&a, &other, 17, 123), 0);
    // The stale binding must not come back when the same tag is re-created.
    kernel_net_charge(&a, &account, KNET_LO, KNET_TCP, KNET_RX, 9);
    CHECK_EQ(kernel_net_untag(&a, &account), -LINUX_EINVAL);
    CHECK_EQ(kernel_net_delete(&a, 17, 0), 0);
    CHECK_EQ(kernel_net_snapshot(&a, totals, rows, &lost), 1);
    CHECK_EQ(rows[0].uid, 8);
    CHECK_EQ(rows[0].traffic[KNET_LO][0].flow[KNET_RX][KNET_TCP].bytes, 9);
    for (unsigned i = 1; i < KNET_ACCOUNTS; i++) CHECK_EQ(kernel_net_set_counter(&a, 1000 + i, 0), 0);
    CHECK_EQ(kernel_net_tag(&a, &account, 8, 2), -LINUX_ENOSPC);
    kernel_net_charge(&a, &other, KNET_UPLINK, KNET_UDP, KNET_TX, 37);
    CHECK_EQ(kernel_net_snapshot(&a, totals, rows, &lost), KNET_ACCOUNTS);
    CHECK_EQ(lost, 1);
    CHECK_EQ(totals[KNET_UPLINK].flow[KNET_TX][KNET_UDP].bytes, 37);
    CHECK_EQ(kernel_net_delete(&a, 1001, 0), 0);
    CHECK_EQ(kernel_net_tag(&a, &account, 30000, 1), -LINUX_ENOSPC);
    CHECK_EQ(kernel_net_snapshot(&a, totals, rows, &lost), KNET_ACCOUNTS - 1);
    CHECK_EQ(kernel_net_tag(&a, &account, 8, 2), 0);
    free(a.inet_sockets);
    free(b.inet_sockets);
    free(rows);
    return check_result();
}
