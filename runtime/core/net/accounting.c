#include "core/net/accounting.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <string.h>

static KernelNetAccounting *locked(Instance *instance) {
    if (!instance || !instance->processes || !instance->inet_sockets) return NULL;
    KernelNetAccounting *table = &instance->inet_sockets->accounting;
    kernel_ptable_lock_word(instance->processes, &table->lock);
    return table;
}

// Generation zero terminates a probe. Deleted rows retain their generation.
static KernelNetRow *lookup(KernelNetAccounting *table, uint32_t uid, uint32_t tag) {
    unsigned hash = uid * 2654435761u ^ tag * 2246822519u;
    KernelNetRow *vacant = NULL;
    for (unsigned n = 0; n < KNET_ACCOUNTS; n++) {
        KernelNetRow *row = &table->rows[((hash ^ (hash >> 16)) + n) % KNET_ACCOUNTS];
        if (row->live) {
            if (row->uid == uid && row->tag == tag) return row;
        } else {
            if (!vacant) vacant = row;
            if (!row->generation) break;
        }
    }
    if (!vacant) {
        record_limit(kernel_current, POOL_NET_ACCOUNTS, KNET_ACCOUNTS, KNET_ACCOUNTS, 1, -LINUX_ENOSPC);
        return NULL;
    }
    if (!++table->generation) ++table->generation;
    *vacant = (KernelNetRow){.uid = uid, .tag = tag, .live = 1, .generation = table->generation};
    return vacant;
}

static KernelNetRow *bound_row(KernelNetAccounting *table, const KernelSocketAccount *account) {
    if (!account->generation || account->slot >= KNET_ACCOUNTS) return NULL;
    KernelNetRow *row = &table->rows[account->slot];
    return row->live && row->generation == account->generation ? row : NULL;
}

static void add(KernelNetTraffic *traffic, unsigned protocol, unsigned writing, uint64_t bytes) {
    KernelNetCount *flow = &traffic->flow[writing][protocol];
    flow->bytes += bytes;
    flow->units++;
}

void kernel_net_charge(Instance *instance, const KernelSocketAccount *account,
                       unsigned interface_id, unsigned protocol, unsigned writing, uint64_t bytes) {
    if (interface_id >= KNET_INTERFACES || protocol >= KNET_PROTOCOLS || writing >= KNET_DIRECTIONS ||
        (protocol == KNET_TCP && !bytes)) return;
    KernelNetAccounting *table = locked(instance);
    if (!table) return;
    add(&table->totals[interface_id], protocol, writing, bytes);
    KernelNetRow *tag = bound_row(table, account);
    uint32_t owner = atomic_load(&account->owner);
    KernelNetRow *base = lookup(table, tag ? tag->uid : owner, 0);
    if (base) {
        unsigned set = base->active_set;
        add(&base->traffic[interface_id][set], protocol, writing, bytes);
        if (tag && tag != base) add(&tag->traffic[interface_id][set], protocol, writing, bytes);
    } else {
        // Never fail a completed transfer, or attribute it to an unrelated UID.
        table->unattributed++;
    }
    kernel_ptable_unlock_word(&table->lock);
    kernel_xt_charge(instance, account->ipv6, interface_id, protocol, writing, owner, atomic_load(&account->mark), bytes);
}

int kernel_net_tag(Instance *instance, KernelSocketAccount *account, uint32_t uid, uint32_t tag) {
    KernelNetAccounting *table = locked(instance);
    if (!table) return -LINUX_ENODEV;
    uint32_t before = table->generation;
    KernelNetRow *base = lookup(table, uid, 0);
    KernelNetRow *row = base && tag ? lookup(table, uid, tag) : base;
    if (row) {
        account->slot = (uint32_t)(row - table->rows);
        account->generation = row->generation;
    } else if (base && before != table->generation) {
        // A new UID and its first tag need two slots. Undo the reservation
        // without breaking a probe chain or changing the old socket binding.
        base->live = 0;
    }
    kernel_ptable_unlock_word(&table->lock);
    return row ? 0 : -LINUX_ENOSPC;
}

int kernel_net_untag(Instance *instance, KernelSocketAccount *account) {
    KernelNetAccounting *table = locked(instance);
    if (!table) return -LINUX_ENODEV;
    int result = bound_row(table, account) ? 0 : -LINUX_EINVAL;
    account->generation = 0;
    kernel_ptable_unlock_word(&table->lock);
    return result;
}

int kernel_net_set_counter(Instance *instance, uint32_t uid, unsigned set) {
    if (set >= KNET_SETS) return -LINUX_EINVAL;
    KernelNetAccounting *table = locked(instance);
    if (!table) return -LINUX_ENODEV;
    KernelNetRow *row = lookup(table, uid, 0);
    if (row) row->active_set = (uint8_t)set;
    kernel_ptable_unlock_word(&table->lock);
    return row ? 0 : -LINUX_ENOSPC;
}

int kernel_net_delete(Instance *instance, uint32_t uid, uint32_t tag) {
    KernelNetAccounting *table = locked(instance);
    if (!table) return -LINUX_ENODEV;
    for (unsigned i = 0; i < KNET_ACCOUNTS; i++) {
        KernelNetRow *row = &table->rows[i];
        if (row->live && row->uid == uid && (!tag || row->tag == tag)) row->live = 0;
    }
    kernel_ptable_unlock_word(&table->lock);
    return 0;
}

unsigned kernel_net_snapshot(Instance *instance, KernelNetTraffic *totals, KernelNetRow *rows,
                             uint64_t *unattributed) {
    KernelNetAccounting *table = locked(instance);
    if (!table) {
        memset(totals, 0, sizeof(*totals) * KNET_INTERFACES);
        if (unattributed) *unattributed = 0;
        return 0;
    }
    memcpy(totals, table->totals, sizeof(table->totals));
    if (unattributed) *unattributed = table->unattributed;
    unsigned count = 0;
    if (rows) for (unsigned i = 0; i < KNET_ACCOUNTS; i++)
        if (table->rows[i].live) rows[count++] = table->rows[i];
    kernel_ptable_unlock_word(&table->lock);
    return count;
}
