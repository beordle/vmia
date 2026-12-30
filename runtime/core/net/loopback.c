// The instance's loopback network (loopback.h): the table of names, with Linux's rules for which
// binds may share a port.

#include "loopback.h"
#include "../linux_errno.h"
#include "core/task/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void kernel_loopback_init(KernelLoopbackTable *table) {
    table->next_id = 1;
    table->next_ephemeral = KERNEL_LOOPBACK_EPHEMERAL_LOW;
}

static const KernelNetAddress any6;

static int is_any4(const KernelNetAddress *address) {
    static const uint8_t zero[4];
    return kernel_net_is_ipv4(address) && !memcmp(address->bytes + 12, zero, 4);
}

// Whether a socket bound to `bound` (with `flags`) is reached at `address`.
static int covers(const KernelNetAddress *bound, unsigned flags, const KernelNetAddress *address) {
    if (kernel_net_address_equal(bound, address)) return 1;
    if (kernel_net_address_equal(bound, &any6)) return !kernel_net_is_ipv4(address) || !(flags & KERNEL_LOOPBACK_V6ONLY);
    return is_any4(bound) && kernel_net_is_ipv4(address);
}

static int overlap(const KernelLoopbackName *a, const KernelLoopbackName *b) {
    return covers(&a->guest.address, a->flags, &b->guest.address) ||
           covers(&b->guest.address, b->flags, &a->guest.address);
}

// Whether two names on one port may both be bound (Linux's inet_csk_bind_conflict, without the
// owner checks: every socket of an instance belongs to its one user).
static int may_share(const KernelLoopbackName *a, const KernelLoopbackName *b) {
    if (a->flags & b->flags & KERNEL_LOOPBACK_REUSEPORT) return 1;
    if (!(a->flags & b->flags & KERNEL_LOOPBACK_REUSEADDR)) return 0;
    return a->protocol == KERNEL_LOOPBACK_UDP || !((a->flags | b->flags) & KERNEL_LOOPBACK_LISTENING);
}

static KernelLoopbackName *find(KernelLoopbackTable *table, uint32_t id) {
    for (size_t i = 0; id && i < KERNEL_LOOPBACK_NAMES; ++i)
        if (table->names[i].id == id) return &table->names[i];
    return NULL;
}

static int port_taken(const KernelLoopbackTable *table, uint8_t protocol, uint16_t port) {
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i)
        if (table->names[i].id && table->names[i].protocol == protocol && table->names[i].guest.port == port) return 1;
    return 0;
}

static int64_t ephemeral_port(KernelLoopbackTable *table, uint8_t protocol, uint16_t *port) {
    unsigned span = KERNEL_LOOPBACK_EPHEMERAL_HIGH - KERNEL_LOOPBACK_EPHEMERAL_LOW + 1;
    for (unsigned tried = 0; tried < span; ++tried) {
        uint16_t candidate = table->next_ephemeral;
        table->next_ephemeral = candidate == KERNEL_LOOPBACK_EPHEMERAL_HIGH ? KERNEL_LOOPBACK_EPHEMERAL_LOW
                                                                            : (uint16_t)(candidate + 1);
        if (!port_taken(table, protocol, candidate)) {
            *port = candidate;
            return 0;
        }
    }
    return -LINUX_EADDRINUSE;
}

// The published host address a new name takes: one for its port, on the rule's target guest
// address (or the guest's own uplink address when unspecified), that no other name holds.
static const KernelLoopbackName *publication(const KernelLoopbackTable *table, const KernelLoopbackName *name) {
    KernelNetAddress guest = kernel_net_guest_address();
    for (size_t i = 0; i < KERNEL_LOOPBACK_PUBLISHED_PORTS; ++i) {
        const KernelLoopbackName *rule = &table->published[i];
        if (rule->protocol != name->protocol || rule->guest.port != name->guest.port) continue;
        const KernelNetAddress *target =
            kernel_net_address_equal(&rule->guest.address, &any6) ? &guest : &rule->guest.address;
        if (!covers(&name->guest.address, name->flags, target)) continue;
        for (size_t j = 0; j < KERNEL_LOOPBACK_NAMES; ++j) {
            const KernelLoopbackName *held = &table->names[j];
            if (held->id && (held->flags & KERNEL_LOOPBACK_PUBLISHED) && held->protocol == name->protocol &&
                held->guest.port == name->guest.port)
                return NULL;
        }
        return rule;
    }
    return NULL;
}

// Names in TIME_WAIT that expired go.
static void expire(KernelLoopbackTable *table) {
    int64_t now = kernel_clock_monotonic_ns();
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        KernelLoopbackName *held = &table->names[i];
        if (held->id && (held->flags & KERNEL_LOOPBACK_CLOSED) && held->expires <= now) *held = (KernelLoopbackName){0};
    }
}

// A free record, or the oldest one in TIME_WAIT (as Linux's tw buckets give way to new names).
static KernelLoopbackName *free_slot(KernelLoopbackTable *table) {
    KernelLoopbackName *oldest = NULL;
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        KernelLoopbackName *held = &table->names[i];
        if (!held->id) return held;
        if ((held->flags & KERNEL_LOOPBACK_CLOSED) && (!oldest || held->expires < oldest->expires)) oldest = held;
    }
    if (oldest) *oldest = (KernelLoopbackName){0};
    return oldest;
}

static int64_t time_wait(KernelLoopbackTable *table, const KernelLoopbackName *name) {
    KernelLoopbackName *slot = name->id ? find(table, name->id) : NULL;
    if (!slot) {
        if (!(slot = free_slot(table))) return -LINUX_ENOBUFS;
        *slot = (KernelLoopbackName){.id = table->next_id++, .protocol = KERNEL_LOOPBACK_TCP, .guest = name->guest};
        if (!table->next_id) table->next_id = 1;
    }
    slot->flags = (uint8_t)((name->flags & KERNEL_LOOPBACK_REUSEADDR) | KERNEL_LOOPBACK_CLOSED);
    slot->guest = name->guest;
    slot->host = (KernelNetSockaddr){0};
    slot->description = (KernelObjectId){0, 0};
    slot->endpoint = 0;
    slot->expires = name->expires;
    return 0;
}

// `again`: a name of a snapshot's, whose bind Linux's rules let through when it was made.
static int64_t bind_name(KernelLoopbackTable *table, KernelLoopbackName *name, KernelLoopbackName *other, int again) {
    if (again && !name->guest.port) return -LINUX_EINVAL;
    if (name->protocol != KERNEL_LOOPBACK_TCP && name->protocol != KERNEL_LOOPBACK_UDP) return -LINUX_EINVAL;
    expire(table);
    name->flags &= KERNEL_LOOPBACK_REUSEADDR | KERNEL_LOOPBACK_REUSEPORT | KERNEL_LOOPBACK_V6ONLY;
    if (!name->guest.port) {
        int64_t error = ephemeral_port(table, name->protocol, &name->guest.port);
        if (error) {
            *other = (KernelLoopbackName){0};
            return error;
        }
    }
    KernelLoopbackName *slot = NULL;
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        KernelLoopbackName *held = &table->names[i];
        if (!held->id) {
            if (!slot) slot = held;
            continue;
        }
        if (!again && held->protocol == name->protocol && held->guest.port == name->guest.port && overlap(held, name) &&
            !may_share(held, name)) {
            *other = *held;
            return -LINUX_EADDRINUSE;
        }
    }
    if (!slot && !(slot = free_slot(table))) return -LINUX_ENOBUFS;
    name->host = (KernelNetSockaddr){0};
    name->expires = 0;
    const KernelLoopbackName *rule = publication(table, name);
    if (rule) {
        name->host = rule->host;
        name->flags |= KERNEL_LOOPBACK_PUBLISHED;
    }
    name->id = table->next_id++;
    if (!table->next_id) table->next_id = 1;
    *slot = *name;
    return 0;
}

static int64_t listen_name(KernelLoopbackTable *table, KernelLoopbackName *name, KernelLoopbackName *other) {
    KernelLoopbackName *slot = find(table, name->id);
    if (!slot) return -LINUX_ENOENT;
    if (slot->flags & KERNEL_LOOPBACK_LISTENING) {
        *name = *slot;
        return 0;
    }
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        KernelLoopbackName *held = &table->names[i];
        if (held != slot && held->id && (held->flags & KERNEL_LOOPBACK_LISTENING) && held->protocol == slot->protocol &&
            held->guest.port == slot->guest.port && overlap(held, slot) &&
            !(held->flags & slot->flags & KERNEL_LOOPBACK_REUSEPORT)) {
            *other = *held;
            return -LINUX_EADDRINUSE;
        }
    }
    slot->flags |= KERNEL_LOOPBACK_LISTENING;
    slot->endpoint = name->endpoint;
    *name = *slot;
    return 0;
}

// The name a connection or datagram to `destination` reaches: one bound to that very address before
// one bound to a wildcard.
static int64_t connect_name(KernelLoopbackTable *table, const KernelLoopbackName *name, KernelLoopbackName *other) {
    const KernelLoopbackName *best = NULL;
    int best_exact = 0;
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        const KernelLoopbackName *held = &table->names[i];
        if (!held->id || held->protocol != name->protocol || held->guest.port != name->guest.port) continue;
        // A TCP name takes connections once it listens on its endpoint; a UDP one, datagrams for its
        // open file description.
        if (held->protocol == KERNEL_LOOPBACK_TCP && (!(held->flags & KERNEL_LOOPBACK_LISTENING) || !held->endpoint))
            continue;
        if (held->protocol == KERNEL_LOOPBACK_UDP && !kernel_object_valid(held->description)) continue;
        if (!covers(&held->guest.address, held->flags, &name->guest.address)) continue;
        int exact = kernel_net_address_equal(&held->guest.address, &name->guest.address);
        if (!best || (exact && !best_exact)) best = held, best_exact = exact;
    }
    if (!best) return -LINUX_ECONNREFUSED;
    *other = *best;
    return 0;
}

static int64_t publish(KernelLoopbackTable *table, const KernelLoopbackName *name) {
    if ((name->protocol != KERNEL_LOOPBACK_TCP && name->protocol != KERNEL_LOOPBACK_UDP) || !name->guest.port ||
        !name->host.port)
        return -LINUX_EINVAL;
    KernelLoopbackName *slot = NULL;
    for (size_t i = 0; i < KERNEL_LOOPBACK_PUBLISHED_PORTS; ++i) {
        KernelLoopbackName *rule = &table->published[i];
        if (!rule->protocol) {
            if (!slot) slot = rule;
        } else if (rule->protocol == name->protocol && rule->guest.port == name->guest.port) {
            return -LINUX_EEXIST;
        }
    }
    if (!slot) return -LINUX_ENOSPC;
    *slot = (KernelLoopbackName){.protocol = name->protocol, .guest = name->guest, .host = name->host};
    return 0;
}

static int64_t next_name(KernelLoopbackTable *table, uint32_t cursor, KernelLoopbackName *other) {
    const KernelLoopbackName *next = NULL;
    for (size_t i = 0; i < KERNEL_LOOPBACK_NAMES; ++i) {
        const KernelLoopbackName *held = &table->names[i];
        if (held->id > cursor && (!next || held->id < next->id)) next = held;
    }
    if (!next) return -LINUX_ENOENT;
    *other = *next;
    return 0;
}

int64_t kernel_loopback_apply(KernelLoopbackTable *table, KernelLoopbackOperation operation, KernelLoopbackName *name,
                              KernelLoopbackName *other) {
    KernelLoopbackName *slot;
    switch (operation) {
    case KERNEL_LOOPBACK_BIND: return bind_name(table, name, other, 0);
    case KERNEL_LOOPBACK_REBIND: return bind_name(table, name, other, 1);
    case KERNEL_LOOPBACK_LISTEN: return listen_name(table, name, other);
    case KERNEL_LOOPBACK_CONNECT: return connect_name(table, name, other);
    case KERNEL_LOOPBACK_UNBIND:
        if ((slot = find(table, name->id))) *slot = (KernelLoopbackName){0};
        return 0;
    case KERNEL_LOOPBACK_PUBLISH: return publish(table, name);
    case KERNEL_LOOPBACK_NEXT: return next_name(table, name->id, other);
    case KERNEL_LOOPBACK_TIME_WAIT: return time_wait(table, name);
    case KERNEL_LOOPBACK_MCAST_JOIN:
        if ((slot = find(table, name->id))) {
            uint32_t group = name->mcast_groups[0];
            for (unsigned i = 0; i < slot->mcast_count; ++i)
                if (slot->mcast_groups[i] == group) return 0;
            if (slot->mcast_count >= KERNEL_LOOPBACK_MCAST_MAX) return -LINUX_ENOBUFS;
            slot->mcast_groups[slot->mcast_count++] = group;
        }
        return 0;
    case KERNEL_LOOPBACK_MCAST_LEAVE:
        if ((slot = find(table, name->id))) {
            uint32_t group = name->mcast_groups[0];
            for (unsigned i = 0; i < slot->mcast_count; ++i) {
                if (slot->mcast_groups[i] == group) {
                    slot->mcast_groups[i] = slot->mcast_groups[--slot->mcast_count];
                    slot->mcast_groups[slot->mcast_count] = 0;
                    break;
                }
            }
        }
        return 0;
    default: return -LINUX_EINVAL;
    }
}

// ---- Configuration ------------------------------------------------------------------------------

// A decimal number up to `limit` at *text, which moves past it.
static int parse_number(const char **text, unsigned limit, unsigned *out) {
    const char *p = *text;
    unsigned value = 0;
    if (*p < '0' || *p > '9') return -1;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (unsigned)(*p++ - '0');
        if (value > limit) return -1;
    }
    *text = p;
    *out = value;
    return 0;
}

static int expect(const char **text, char separator) { return **text == separator ? (++*text, 0) : -1; }

static int parse_ipv4_prefix(const char **p, uint8_t address[4]) {
    unsigned byte;
    for (int i = 0; i < 4; ++i) {
        if ((i && expect(p, '.')) || parse_number(p, 255, &byte)) return -LINUX_EINVAL;
        address[i] = (uint8_t)byte;
    }
    return expect(p, ':');
}

// Whether a dotted IPv4 address precedes the next ':' in `p`.
static int has_ipv4_prefix(const char *p) {
    const char *colon = strchr(p, ':');
    const char *dot = strchr(p, '.');
    return dot && (!colon || dot < colon);
}

int kernel_loopback_parse_publish(const char *text, KernelLoopbackName *name) {
    uint8_t host_addr[4] = {0}, guest_addr[4] = {0};
    int has_guest_addr = 0;
    unsigned host, guest;
    const char *p = text;
    if (strchr(p, ':') && has_ipv4_prefix(p) && parse_ipv4_prefix(&p, host_addr)) return -LINUX_EINVAL;
    if (parse_number(&p, 65535, &host) || expect(&p, ':')) return -LINUX_EINVAL;
    if (has_ipv4_prefix(p)) {
        if (!strchr(p, ':') || parse_ipv4_prefix(&p, guest_addr)) return -LINUX_EINVAL;
        has_guest_addr = 1;
    }
    if (parse_number(&p, 65535, &guest)) return -LINUX_EINVAL;
    uint8_t protocol = KERNEL_LOOPBACK_TCP;
    if (!strcmp(p, "/udp")) protocol = KERNEL_LOOPBACK_UDP;
    else if (*p && strcmp(p, "/tcp")) return -LINUX_EINVAL;
    if (!host || !guest) return -LINUX_EINVAL;
    *name = (KernelLoopbackName){
        .protocol = protocol,
        .guest = {.address = has_guest_addr ? kernel_net_ipv4(guest_addr) : any6, .port = (uint16_t)guest},
        .host = {.address = kernel_net_ipv4(host_addr), .port = (uint16_t)host},
    };
    return 0;
}

// ---- /proc/net ----------------------------------------------------------------------------------

typedef struct {
    char *data;
    size_t length, cap;
} Text;

static int append(Text *text, const char *line) {
    size_t length = strlen(line);
    if (text->length + length + 1 > text->cap) {
        size_t cap = (text->cap + length + 1) * 2;
        char *grown = realloc(text->data, cap);
        if (!grown) return -1;
        text->data = grown;
        text->cap = cap;
    }
    memcpy(text->data + text->length, line, length + 1);
    text->length += length;
    return 0;
}

// An address as Linux prints it there: each 32-bit word in host order (little-endian guests).
static void hex_address(const KernelNetAddress *address, int ipv6, char *out) {
    const uint8_t *bytes = ipv6 ? address->bytes : address->bytes + 12;
    for (int word = 0; word < (ipv6 ? 4 : 1); ++word)
        sprintf(out + 8 * word, "%02X%02X%02X%02X", bytes[4 * word + 3], bytes[4 * word + 2], bytes[4 * word + 1],
                bytes[4 * word]);
}

char *kernel_loopback_render_proc(int protocol, int ipv6,
                                  int64_t (*next)(void *context, KernelLoopbackName *cursor, KernelLoopbackName *out),
                                  void *context, size_t *length) {
    Text text = {0};
    int failed = append(&text, ipv6 ? "  sl  local_address                         remote_address                        "
                                      "st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
                                    : "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   "
                                      "uid  timeout inode\n");
    KernelLoopbackName cursor = {0}, name;
    unsigned line = 0;
    while (!failed && next && !next(context, &cursor, &name)) {
        cursor.id = name.id;
        if (name.protocol != protocol || kernel_net_is_ipv4(&name.guest.address) == ipv6) continue;
        // TCP lists its listeners (TCP_LISTEN); UDP every bound socket (TCP_CLOSE, as Linux shows it).
        if (protocol == KERNEL_LOOPBACK_TCP && !(name.flags & KERNEL_LOOPBACK_LISTENING)) continue;
        char local[33], remote[33];
        KernelNetAddress none = {{0}};
        if (!ipv6) none = kernel_net_ipv4((const uint8_t[4]){0});
        hex_address(&name.guest.address, ipv6, local);
        hex_address(&none, ipv6, remote);
        char row[256];
        snprintf(row, sizeof(row), "%4u: %s:%04X %s:0000 %02X 00000000:00000000 00:00000000 00000000     0        0 0\n",
                 line++, local, name.guest.port, remote, protocol == KERNEL_LOOPBACK_TCP ? 0x0A : 0x07);
        failed = append(&text, row);
    }
    if (failed) {
        free(text.data);
        return NULL;
    }
    *length = text.length;
    return text.data;
}
