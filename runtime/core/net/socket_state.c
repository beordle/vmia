#include "core/net/socket_state.h"

#include "core/errno_map.h"
#include "core/instance/instance.h"

#include <string.h>

int kernel_udp_dns_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                           const void *bytes, size_t size, KernelTimespec arrival) {
    if (size > KERNEL_DNS_MESSAGE_MAX) return -LINUX_EMSGSIZE;
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->dns_lock);
    unsigned slot = 0;
    while (slot < KERNEL_UDP_DNS_SLOTS && kernel_object_valid(table->dns[slot].description)) ++slot;
    if (slot < KERNEL_UDP_DNS_SLOTS) {
        table->dns[slot].sender = sender;
        table->dns[slot].sequence = ++table->dns_sequence;
        table->dns[slot].arrival = arrival;
        table->dns[slot].size = (uint32_t)size;
        memcpy(table->dns[slot].bytes, bytes, size);
        table->dns[slot].description = id;
        kernel_host_ready_input(instance, id, 1);
    }
    kernel_ptable_unlock_word(&table->dns_lock);
    if (slot == KERNEL_UDP_DNS_SLOTS) return -LINUX_ENOBUFS;
    kernel_wake_notify(instance->wake, &table->records[id.index].dns_changed, GUEST_EVENT_IN);
    return 0;
}

int64_t kernel_udp_dns_read(Instance *instance, KernelObjectId id, KernelSocketPeer *sender,
                            void *bytes, size_t capacity, int peek, KernelTimespec *arrival) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->dns_lock);
    unsigned oldest = KERNEL_UDP_DNS_SLOTS, queued = 0;
    for (unsigned slot = 0; slot < KERNEL_UDP_DNS_SLOTS; ++slot) {
        if (!kernel_object_same(table->dns[slot].description, id)) continue;
        ++queued;
        if (oldest == KERNEL_UDP_DNS_SLOTS || table->dns[slot].sequence < table->dns[oldest].sequence) oldest = slot;
    }
    int64_t result = -LINUX_EAGAIN;
    if (queued) {
        size_t size = table->dns[oldest].size;
        if (capacity) memcpy(bytes, table->dns[oldest].bytes, size < capacity ? size : capacity);
        *sender = table->dns[oldest].sender;
        *arrival = table->dns[oldest].arrival;
        result = (int64_t)size;
        if (!peek) {
            if (queued == 1) kernel_host_ready_input(instance, id, 0);
            table->dns[oldest].description = (KernelObjectId){0};
        }
    }
    if (!queued) kernel_host_ready_input(instance, id, 0);
    kernel_ptable_unlock_word(&table->dns_lock);
    return result;
}

int kernel_udp_dns_pending(Instance *instance, KernelObjectId id) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->dns_lock);
    unsigned slot = 0;
    while (slot < KERNEL_UDP_DNS_SLOTS && !kernel_object_same(table->dns[slot].description, id)) ++slot;
    kernel_ptable_unlock_word(&table->dns_lock);
    return slot < KERNEL_UDP_DNS_SLOTS;
}

void kernel_udp_dns_reap(Instance *instance) {
    KernelSharedSockets *table = instance->inet_sockets;
    if (!table) return;
    uint8_t notified[KERNEL_OBJECTS] = {0};
    kernel_ptable_lock_word(instance->processes, &table->dns_lock);
    for (unsigned slot = 0; slot < KERNEL_UDP_DNS_SLOTS; ++slot) {
        KernelObjectId id = table->dns[slot].description;
        if (!kernel_object_valid(id)) continue;
        if (!kernel_object_live(instance->objects, id)) {
            table->dns[slot].description = (KernelObjectId){0};
        } else if (!notified[id.index]) {
            // The process may have exited after committing an answer and before publishing it.
            notified[id.index] = 1;
            kernel_host_ready_input(instance, id, 1);
            kernel_wake_notify(instance->wake, &table->records[id.index].dns_changed, GUEST_EVENT_IN);
        }
    }
    kernel_ptable_unlock_word(&table->dns_lock);
}
