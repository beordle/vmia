#include "core/net/socket_state.h"

#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/net/dialer.h"
#include "core/net/inet_local.h"

#include <stdlib.h>
#include <string.h>

static uint64_t udp_destination(KernelObjectId id) {
    return (uint64_t)id.generation << 32 | id.index;
}

static uint32_t socket_slot_of(Instance *instance, KernelObjectId id) {
    if (!instance || !instance->inet_sockets || !instance->objects) return 0;
    uint32_t slot = kernel_object_slot(instance->objects, id);
    if (!slot || slot > KERNEL_INET_SOCKETS) return 0;
    return kernel_object_same(instance->inet_sockets->ingress[slot - 1u].description, id) ? slot : 0;
}

KernelSocketState *kernel_socket_state_of(Instance *instance, KernelObjectId id) {
    uint32_t slot = socket_slot_of(instance, id);
    return slot ? &instance->inet_sockets->records[slot - 1u] : NULL;
}

static void retire_dead_sockets_locked(Instance *instance, KernelSharedSockets *table) {
    KERNEL_SLOT_POOL_FOR_EACH(table, pool, slot) {
        KernelUdpIngress *ingress = &table->ingress[slot - 1u];
        if (!kernel_object_live(instance->objects, ingress->description)) {
            if (ingress->input_published) kernel_host_ready_input(instance, ingress->description, 0);
            *ingress = (KernelUdpIngress){0};
            KERNEL_SLOT_POOL_FREE(table, pool, slot);
        }
    }
}

KernelSocketState *kernel_socket_state_init(Instance *instance, KernelObjectId id, const KernelSocketState *initial) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(table, pool, KERNEL_INET_SOCKETS);
    if (!slot) {
        retire_dead_sockets_locked(instance, table);
        slot = KERNEL_SLOT_POOL_ALLOC(table, pool, KERNEL_INET_SOCKETS);
    }
    KernelSocketState *state = NULL;
    if (slot) {
        table->records[slot - 1u] = *initial;
        table->ingress[slot - 1u] = (KernelUdpIngress){.description = id};
        kernel_object_set_slot(instance->objects, id, slot);
        state = &table->records[slot - 1u];
    }
    kernel_ptable_unlock_word(&table->udp_lock);
    return state;
}

void kernel_udp_ingress_set(Instance *instance, KernelObjectId id, KernelNetSockaddr peer, int connected,
                            size_t receive_limit) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t slot = socket_slot_of(instance, id);
    if (slot) {
        KernelUdpIngress *ingress = &table->ingress[slot - 1u];
        ingress->peer = peer;
        ingress->connected = connected;
        ingress->receive_limit = (uint32_t)receive_limit;
    }
    kernel_ptable_unlock_word(&table->udp_lock);
}

// The datagrams of the instance's own sockets queue on the description's endpoint of the transport
// (core/net/inet_local_udp.c); the DNS stand-in's replies (core/net/dns_*), which the broker's
// resolver makes, in slots of their own here. The queue lock is taken before the transport's.
static KernelTransport *udp_transport(Instance *instance) { return instance->unix_sockets; }

static unsigned dns_queued(KernelSharedSockets *table, KernelObjectId id, KernelUdpDatagram **oldest, uint8_t **bytes) {
    uint64_t destination = udp_destination(id);
    unsigned queued = 0;
    for (unsigned slot = 0; slot < table->dns_used; ++slot) {
        KernelUdpDatagram *packet = &table->dns[slot];
        if (atomic_load_explicit(&packet->destination, memory_order_acquire) != destination) continue;
        ++queued;
        if (oldest && (!*oldest || packet->sequence < (*oldest)->sequence)) {
            *oldest = packet;
            *bytes = table->dns_data[slot];
        }
    }
    return queued;
}

static void dns_trim(KernelSharedSockets *table) {
    while (table->dns_used && !atomic_load(&table->dns[table->dns_used - 1].destination)) --table->dns_used;
}

static int endpoint_pending(Instance *instance, uint32_t slot) {
    if (!slot) return 0;
    uint32_t ref = atomic_load(&instance->inet_sockets->records[slot - 1u].lo);
    return ref && udp_transport(instance) && kernel_inet_udp_first(udp_transport(instance), ref) >= 0;
}

static void udp_publish_input(Instance *instance, uint32_t slot, KernelObjectId id, int ready) {
    KernelUdpIngress *ingress = &instance->inet_sockets->ingress[slot - 1u];
    if (ready) ingress->input_published = 1;
    kernel_host_ready_input(instance, id, ready);
    if (!ready) ingress->input_published = 0;
}

static int udp_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender, const void *bytes, size_t size, KernelTimespec arrival, int dns) {
    if (size > KERNEL_DNS_MESSAGE_MAX) return -LINUX_EMSGSIZE;
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t slot = socket_slot_of(instance, id);
    const KernelUdpIngress *ingress = slot ? &table->ingress[slot - 1u] : NULL;
    uint32_t ref = slot ? atomic_load(&table->records[slot - 1u].lo) : 0;
    int result = 0;
    if (!ingress || !kernel_object_live(instance->objects, id)) {
        result = -LINUX_ECONNREFUSED;
    } else if (!dns && (!ingress->receive_limit || !ref || !udp_transport(instance) ||
                        (ingress->connected && !kernel_net_sockaddr_equal(&sender.address, &ingress->peer)))) {
        result = -LINUX_ECONNREFUSED;
    } else if (!dns) {
        result = kernel_inet_udp_deliver(udp_transport(instance), ref, ingress->receive_limit, &sender, bytes, size,
                                         arrival);
    } else {
        unsigned dns_slot = 0;
        while (dns_slot < table->dns_used && atomic_load(&table->dns[dns_slot].destination)) ++dns_slot;
        if (dns_slot == KERNEL_UDP_DNS_SLOTS) {
            result = -LINUX_ENOBUFS;
        } else {
            KernelUdpDatagram *packet = &table->dns[dns_slot];
            packet->sender = sender;
            packet->sequence = ++table->udp_sequence;
            packet->arrival = arrival;
            packet->size = (uint32_t)size;
            if (size) memcpy(table->dns_data[dns_slot], bytes, size);
            if (dns_slot == table->dns_used) ++table->dns_used;
            atomic_store_explicit(&packet->destination, udp_destination(id), memory_order_release);
        }
    }
    if (!result) {
        // Publish while reuse of the description's slot is excluded by the queue lock.
        udp_publish_input(instance, slot, id, 1);
        kernel_wake_notify(instance->wake, &table->records[slot - 1u].changed, GUEST_EVENT_IN);
    }
    kernel_ptable_unlock_word(&table->udp_lock);
    return result;
}

int kernel_udp_loopback_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                                const void *bytes, size_t size, KernelTimespec arrival) {
    return udp_enqueue(instance, id, sender, bytes, size, arrival, 0);
}

int kernel_udp_dns_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                           const void *bytes, size_t size, KernelTimespec arrival) {
    return udp_enqueue(instance, id, sender, bytes, size, arrival, 1);
}

int64_t kernel_udp_read(Instance *instance, KernelObjectId id, KernelSocketPeer *sender,
                        void *bytes, size_t capacity, int peek, KernelTimespec *arrival) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    KernelUdpDatagram *first = NULL;
    uint8_t *payload = NULL;
    unsigned queued = dns_queued(table, id, &first, &payload);
    int64_t result = -LINUX_EAGAIN;
    if (first) {
        if (capacity && first->size) memcpy(bytes, payload, first->size < capacity ? first->size : capacity);
        *sender = first->sender;
        if (arrival) *arrival = first->arrival;
        result = first->size;
        if (!peek) {
            atomic_store(&first->destination, 0);
            --queued;
            dns_trim(table);
        }
    } else {
        uint32_t slot = socket_slot_of(instance, id);
        uint32_t ref = slot ? atomic_load(&table->records[slot - 1u].lo) : 0;
        if (ref && udp_transport(instance))
            result = kernel_inet_udp_take(udp_transport(instance), ref, sender, bytes, capacity, peek, arrival);
    }
    uint32_t slot = socket_slot_of(instance, id);
    if (!queued && slot && table->ingress[slot - 1u].input_published && !endpoint_pending(instance, slot))
        udp_publish_input(instance, slot, id, 0);
    kernel_ptable_unlock_word(&table->udp_lock);
    return result;
}

int kernel_udp_pending(Instance *instance, KernelObjectId id) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    int pending = dns_queued(table, id, NULL, NULL) > 0 || endpoint_pending(instance, socket_slot_of(instance, id));
    kernel_ptable_unlock_word(&table->udp_lock);
    return pending;
}

void kernel_udp_reap(Instance *instance) {
    KernelSharedSockets *table = instance->inet_sockets;
    if (!table) return;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t limit = table->pool.used + 1u;
    uint8_t inline_notified[256];
    uint8_t *notified = limit <= sizeof(inline_notified) ? inline_notified : calloc(limit, sizeof(*notified));
    if (notified == inline_notified) memset(inline_notified, 0, limit);
    for (unsigned dns_slot = 0; dns_slot < table->dns_used; ++dns_slot) {
        KernelUdpDatagram *packet = &table->dns[dns_slot];
        uint64_t destination = atomic_load_explicit(&packet->destination, memory_order_acquire);
        if (!destination) continue;
        KernelObjectId id = {.index = (uint32_t)destination, .generation = (uint32_t)(destination >> 32)};
        uint32_t slot = socket_slot_of(instance, id);
        if (!slot || !kernel_object_live(instance->objects, id))
            atomic_store(&packet->destination, 0);
        else if (notified && slot < limit) notified[slot] = 1;
    }
    KERNEL_SLOT_POOL_FOR_EACH(table, pool, slot) {
        KernelUdpIngress *ingress = &table->ingress[slot - 1u];
        int alive = kernel_object_live(instance->objects, ingress->description);
        if (!alive) {
            if (ingress->input_published) udp_publish_input(instance, slot, ingress->description, 0);
            *ingress = (KernelUdpIngress){0};
            KERNEL_SLOT_POOL_FREE(table, pool, slot);
            continue;
        }
        uint8_t has_input = notified && slot < limit ? notified[slot] : 0;
        if (!has_input && atomic_load(&table->records[slot - 1u].lo))
            has_input = (uint8_t)endpoint_pending(instance, slot);
        if (has_input) {
            // The process may have exited after queuing a datagram but before publishing readiness.
            udp_publish_input(instance, slot, ingress->description, 1);
            kernel_wake_notify(instance->wake, &table->records[slot - 1u].changed, GUEST_EVENT_IN);
        } else if (ingress->input_published) {
            // A receiver may have exited after taking its last datagram but before clearing readiness.
            udp_publish_input(instance, slot, ingress->description, 0);
        }
    }
    dns_trim(table);
    kernel_ptable_unlock_word(&table->udp_lock);
    if (notified && notified != inline_notified) free(notified);
}

void kernel_socket_state_reap_one(Instance *instance, KernelObjectId id) {
    KernelSharedSockets *table = instance ? instance->inet_sockets : NULL;
    if (!table || !kernel_object_valid(id)) return;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t slot = socket_slot_of(instance, id);
    if (slot && !kernel_object_live(instance->objects, id)) {
        if (table->dns_used) {
            uint64_t dest = udp_destination(id);
            int cleared = 0;
            for (unsigned dns_slot = 0; dns_slot < table->dns_used; ++dns_slot) {
                KernelUdpDatagram *packet = &table->dns[dns_slot];
                if (atomic_load_explicit(&packet->destination, memory_order_acquire) == dest) {
                    atomic_store(&packet->destination, 0);
                    cleared = 1;
                }
            }
            if (cleared) dns_trim(table);
        }
        KernelUdpIngress *ingress = &table->ingress[slot - 1u];
        if (ingress->input_published) udp_publish_input(instance, slot, id, 0);
        *ingress = (KernelUdpIngress){0};
        KERNEL_SLOT_POOL_FREE(table, pool, slot);
        kernel_object_set_slot(instance->objects, id, 0);
    }
    kernel_ptable_unlock_word(&table->udp_lock);
}

void kernel_listener_queued(Instance *instance, KernelObjectId listener) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t slot = socket_slot_of(instance, listener);
    if (slot) {
        kernel_host_ready_input(instance, listener, 1);
        kernel_wake_notify(instance->wake, &table->records[slot - 1u].changed, GUEST_EVENT_IN);
    }
    kernel_ptable_unlock_word(&table->udp_lock);
}

void kernel_listener_drained(Instance *instance, KernelObjectId listener, uint32_t endpoint) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    uint32_t ready = 0;
    if (udp_transport(instance)) kernel_transport_poll_state(udp_transport(instance), endpoint, &ready, NULL, NULL);
    if (!(ready & GUEST_EVENT_IN)) kernel_host_ready_input(instance, listener, 0);
    kernel_ptable_unlock_word(&table->udp_lock);
}

static int dial_publish(Instance *instance, const KernelDialEnd *end) {
    KernelObjectId id = end->description;
    uint32_t serial = end->serial;
    int error = end->error;
    KernelSharedSockets *table = instance->inet_sockets;
    if (!table || !id.index || id.index >= KERNEL_OBJECTS) return 0;
    // Shared memory only says whom to tell: nothing here is decided from it.
    uint32_t slot = socket_slot_of(instance, id);
    if (!slot) return 0;
    KernelSocketState *state = &table->records[slot - 1u];
    if (atomic_load(&state->dial.serial) != serial) return 0;
    if (!error && end->command == KERNEL_SOCKS5_UDP_ASSOCIATE) {
        // A relay named by a domain name has no address to send to.
        if (end->relay.family == KERNEL_NET_NAME) error = -LINUX_EHOSTUNREACH;
        else state->dial.relay = (KernelNetSockaddr){kernel_net_endpoint_address(&end->relay), end->relay.port};
    }
    atomic_store(&state->dial.hold, error ? 0 : end->hold);
    atomic_store(&state->dial.error, error < 0 ? -error : 0);
    uint8_t pending = KERNEL_SOCKET_DIAL_PENDING;
    if (!atomic_compare_exchange_strong(&state->dial.state, &pending,
                                        error ? KERNEL_SOCKET_DIAL_FAILED : KERNEL_SOCKET_DIAL_READY))
        return 0;
    kernel_wake_notify(instance->wake, &state->changed, GUEST_EVENT_IN | GUEST_EVENT_OUT);
    return 1;
}

int kernel_socket_dial_publish(Instance *instance, const KernelDialEnd *end) {
    int published = dial_publish(instance, end);
    kernel_egress_trace_dial(end, published);
    return published;
}
