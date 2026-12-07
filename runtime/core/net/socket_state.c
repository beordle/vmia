#include "core/net/socket_state.h"

#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/net/dialer.h"

#include <string.h>

typedef struct {
    KernelUdpDatagram *packets;
    uint8_t *payload;
    unsigned count, stride;
} DatagramPool;

enum { UDP_POOL_SMALL, UDP_POOL_LARGE, UDP_POOL_DNS, UDP_POOLS };

static uint64_t udp_destination(KernelObjectId id) {
    return (uint64_t)id.generation << 32 | id.index;
}

static void datagram_pools(KernelSharedSockets *table, DatagramPool pools[UDP_POOLS]) {
    pools[UDP_POOL_SMALL] = (DatagramPool){table->small, (uint8_t *)&table->small_data,
                                          KERNEL_UDP_SMALL_SLOTS, KERNEL_UDP_SMALL_PAYLOAD};
    pools[UDP_POOL_LARGE] = (DatagramPool){table->large, (uint8_t *)&table->large_data,
                                          KERNEL_UDP_LARGE_SLOTS, KERNEL_DNS_MESSAGE_MAX};
    pools[UDP_POOL_DNS] = (DatagramPool){table->dns, (uint8_t *)&table->dns_data,
                                        KERNEL_UDP_DNS_SLOTS, KERNEL_DNS_MESSAGE_MAX};
}

void kernel_socket_state_init(Instance *instance, KernelObjectId id, const KernelSocketState *initial) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    table->records[id.index] = *initial;
    table->ingress[id.index] = (KernelUdpIngress){.description = id};
    kernel_ptable_unlock_word(&table->udp_lock);
}

KernelNetSockaddr kernel_tcp_reservation_update(Instance *instance, KernelObjectId id, KernelNetSockaddr local) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->tcp_reservation_lock);
    KernelTcpReservation *entry = &table->tcp_reservations[id.index];
    KernelNetSockaddr previous = kernel_object_same(entry->description, id) ? entry->local : (KernelNetSockaddr){0};
    *entry = (KernelTcpReservation){.description = id, .local = local};
    if (local.port && id.index > table->tcp_reservations_used) table->tcp_reservations_used = (uint16_t)id.index;
    kernel_ptable_unlock_word(&table->tcp_reservation_lock);
    return previous;
}

int kernel_tcp_reservation_contains(Instance *instance, const KernelNetSockaddr *local, KernelObjectId source) {
    KernelSharedSockets *table = instance->inet_sockets;
    int found = 0;
    kernel_ptable_lock_word(instance->processes, &table->tcp_reservation_lock);
    for (unsigned i = 1; i <= table->tcp_reservations_used; ++i) {
        const KernelTcpReservation *entry = &table->tcp_reservations[i];
        if (!kernel_net_sockaddr_equal(&entry->local, local) || kernel_object_same(entry->description, source) ||
            !kernel_object_live(instance->objects, entry->description)) continue;
        found = 1;
        break;
    }
    kernel_ptable_unlock_word(&table->tcp_reservation_lock);
    return found;
}

void kernel_udp_ingress_set(Instance *instance, KernelObjectId id, KernelNetSockaddr native_local,
                            KernelNetSockaddr peer, int connected, size_t receive_limit) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    KernelUdpIngress *ingress = &table->ingress[id.index];
    ingress->native_local = native_local;
    ingress->peer = peer;
    ingress->connected = connected;
    ingress->receive_limit = (uint32_t)receive_limit;
    if (native_local.port && id.index > table->native_used) table->native_used = (uint16_t)id.index;
    kernel_ptable_unlock_word(&table->udp_lock);
}

KernelObjectId kernel_udp_native_receiver(Instance *instance, const KernelNetSockaddr *local) {
    KernelSharedSockets *table = instance->inet_sockets;
    KernelObjectId found = {0};
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    for (unsigned index = 1; index <= table->native_used; ++index) {
        const KernelUdpIngress *candidate = &table->ingress[index];
        if (!kernel_net_sockaddr_equal(&candidate->native_local, local) ||
            !kernel_object_live(instance->objects, candidate->description)) continue;
        if (kernel_object_valid(found)) {
            found = (KernelObjectId){0};
            break;
        }
        found = candidate->description;
    }
    kernel_ptable_unlock_word(&table->udp_lock);
    return found;
}

static unsigned udp_queued(KernelSharedSockets *table, KernelObjectId id, KernelUdpDatagram **oldest,
                           uint8_t **bytes, size_t *charge) {
    DatagramPool pools[UDP_POOLS];
    datagram_pools(table, pools);
    uint64_t destination = udp_destination(id);
    unsigned queued = 0;
    for (unsigned p = 0; p < UDP_POOLS; ++p) {
        const DatagramPool *pool = &pools[p];
        for (unsigned slot = 0; slot < table->udp_used[p]; ++slot) {
            KernelUdpDatagram *packet = &pool->packets[slot];
            if (atomic_load_explicit(&packet->destination, memory_order_acquire) != destination) continue;
            if (!oldest && !charge) return 1;
            ++queued;
            if (charge) *charge += packet->size + sizeof(*packet);
            if (oldest && (!*oldest || packet->sequence < (*oldest)->sequence)) {
                *oldest = packet;
                *bytes = pool->payload + (size_t)slot * pool->stride;
            }
        }
    }
    return queued;
}

static void udp_trim_pools(KernelSharedSockets *table) {
    DatagramPool pools[UDP_POOLS];
    datagram_pools(table, pools);
    for (unsigned p = 0; p < UDP_POOLS; ++p)
        while (table->udp_used[p] && !atomic_load(&pools[p].packets[table->udp_used[p] - 1].destination))
            --table->udp_used[p];
}

static void udp_publish_input(Instance *instance, KernelObjectId id, int ready) {
    KernelUdpIngress *ingress = &instance->inet_sockets->ingress[id.index];
    if (ready) ingress->input_published = 1;
    kernel_host_ready_input(instance, id, ready);
    if (!ready) ingress->input_published = 0;
}

static int udp_enqueue(Instance *instance, KernelObjectId id, const KernelNetSockaddr *native_local,
                       KernelSocketPeer sender, const void *bytes, size_t size, KernelTimespec arrival, int dns) {
    if (size > KERNEL_DNS_MESSAGE_MAX) return -LINUX_EMSGSIZE;
    KernelSharedSockets *table = instance->inet_sockets;
    DatagramPool pools[UDP_POOLS];
    datagram_pools(table, pools);
    unsigned index = dns ? UDP_POOL_DNS : size <= KERNEL_UDP_SMALL_PAYLOAD ? UDP_POOL_SMALL : UDP_POOL_LARGE;
    const DatagramPool *pool = &pools[index];
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    const KernelUdpIngress *ingress = &table->ingress[id.index];
    int result = 0;
    if (!kernel_object_same(ingress->description, id) || !kernel_object_live(instance->objects, id)) {
        result = -LINUX_ECONNREFUSED;
    } else if (native_local && !kernel_net_sockaddr_equal(&ingress->native_local, native_local)) {
        result = -LINUX_ECONNREFUSED;
    } else if (!dns && (!ingress->receive_limit ||
                        (ingress->connected && !kernel_net_sockaddr_equal(&sender.address, &ingress->peer)))) {
        result = -LINUX_ECONNREFUSED;
    } else {
        size_t charge = 0;
        unsigned queued = dns ? 0 : udp_queued(table, id, NULL, NULL, &charge);
        unsigned slot = 0;
        while (slot < table->udp_used[index] && atomic_load(&pool->packets[slot].destination)) ++slot;
        if (slot == pool->count || (!dns && queued && charge + size + sizeof(KernelUdpDatagram) > ingress->receive_limit)) {
            result = -LINUX_ENOBUFS;
        } else {
            KernelUdpDatagram *packet = &pool->packets[slot];
            if (native_local) sender.family = (uint8_t)table->records[id.index].family;
            packet->sender = sender;
            packet->sequence = ++table->udp_sequence;
            packet->arrival = arrival;
            packet->size = (uint32_t)size;
            if (size) memcpy(pool->payload + (size_t)slot * pool->stride, bytes, size);
            if (slot == table->udp_used[index]) ++table->udp_used[index];
            atomic_store_explicit(&packet->destination, udp_destination(id), memory_order_release);
            // Publish while reuse of the description's slot is excluded by the queue lock.
            udp_publish_input(instance, id, 1);
            kernel_wake_notify(instance->wake, &table->records[id.index].changed, GUEST_EVENT_IN);
        }
    }
    kernel_ptable_unlock_word(&table->udp_lock);
    return result;
}

int kernel_udp_loopback_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                                const void *bytes, size_t size, KernelTimespec arrival) {
    return udp_enqueue(instance, id, NULL, sender, bytes, size, arrival, 0);
}

int kernel_udp_native_enqueue(Instance *instance, KernelObjectId id, const KernelNetSockaddr *local,
                             KernelSocketPeer sender, const void *bytes, size_t size, KernelTimespec arrival) {
    return udp_enqueue(instance, id, local, sender, bytes, size, arrival, 0);
}

int kernel_udp_dns_enqueue(Instance *instance, KernelObjectId id, KernelSocketPeer sender,
                           const void *bytes, size_t size, KernelTimespec arrival) {
    return udp_enqueue(instance, id, NULL, sender, bytes, size, arrival, 1);
}

int64_t kernel_udp_read(Instance *instance, KernelObjectId id, KernelSocketPeer *sender,
                        void *bytes, size_t capacity, int peek, KernelTimespec *arrival) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    KernelUdpDatagram *first = NULL;
    uint8_t *payload = NULL;
    unsigned queued = udp_queued(table, id, &first, &payload, NULL);
    int64_t result = -LINUX_EAGAIN;
    if (first) {
        if (capacity && first->size) memcpy(bytes, payload, first->size < capacity ? first->size : capacity);
        *sender = first->sender;
        if (arrival) *arrival = first->arrival;
        result = first->size;
        if (!peek) {
            atomic_store(&first->destination, 0);
            --queued;
            udp_trim_pools(table);
        }
    }
    if (!queued && table->ingress[id.index].input_published) udp_publish_input(instance, id, 0);
    kernel_ptable_unlock_word(&table->udp_lock);
    return result;
}

int kernel_udp_pending(Instance *instance, KernelObjectId id) {
    KernelSharedSockets *table = instance->inet_sockets;
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    int pending = udp_queued(table, id, NULL, NULL, NULL) > 0;
    kernel_ptable_unlock_word(&table->udp_lock);
    return pending;
}

void kernel_udp_reap(Instance *instance) {
    KernelSharedSockets *table = instance->inet_sockets;
    if (!table) return;
    uint8_t notified[KERNEL_OBJECTS] = {0};
    DatagramPool pools[UDP_POOLS];
    datagram_pools(table, pools);
    kernel_ptable_lock_word(instance->processes, &table->udp_lock);
    for (unsigned p = 0; p < UDP_POOLS; ++p) {
        const DatagramPool *pool = &pools[p];
        for (unsigned slot = 0; slot < table->udp_used[p]; ++slot) {
            KernelUdpDatagram *packet = &pool->packets[slot];
            uint64_t destination = atomic_load_explicit(&packet->destination, memory_order_acquire);
            if (!destination) continue;
            KernelObjectId id = {.index = (uint32_t)destination, .generation = (uint32_t)(destination >> 32)};
            if (!kernel_object_same(table->ingress[id.index].description, id)) {
                atomic_store(&packet->destination, 0);
            } else if (notified[id.index]) {
                continue;
            } else if (!kernel_object_live(instance->objects, id)) {
                atomic_store(&packet->destination, 0);
            } else {
                // The process may have exited after committing a packet but before publishing readiness.
                notified[id.index] = 1;
                udp_publish_input(instance, id, 1);
                kernel_wake_notify(instance->wake, &table->records[id.index].changed, GUEST_EVENT_IN);
            }
        }
    }
    // A receiver may have exited after removing its last packet but before clearing readiness.
    for (unsigned index = 1; index < KERNEL_OBJECTS; ++index) {
        KernelUdpIngress *ingress = &table->ingress[index];
        if (ingress->input_published && !notified[index]) udp_publish_input(instance, ingress->description, 0);
        if (ingress->native_local.port && !kernel_object_live(instance->objects, ingress->description))
            ingress->native_local = (KernelNetSockaddr){0};
    }
    while (table->native_used && !table->ingress[table->native_used].native_local.port) --table->native_used;
    udp_trim_pools(table);
    kernel_ptable_unlock_word(&table->udp_lock);
}

static int dial_publish(Instance *instance, const KernelDialEnd *end) {
    KernelObjectId id = end->description;
    uint32_t serial = end->serial;
    int error = end->error;
    KernelSharedSockets *table = instance->inet_sockets;
    if (!table || !id.index || id.index >= KERNEL_OBJECTS) return 0;
    // Shared memory only says whom to tell: nothing here is decided from it.
    if (!kernel_object_same(table->ingress[id.index].description, id)) return 0;
    KernelSocketState *state = &table->records[id.index];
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
