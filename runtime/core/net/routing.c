#include "core/net/routing.h"
#include "core/net/identity.h"
#include "core/linux_errno.h"

#include <string.h>

static int matches(const uint8_t *address, const uint8_t *network, unsigned bits) {
    unsigned bytes = bits / 8, tail = bits % 8;
    return !memcmp(address, network, bytes) &&
           (!tail || !((address[bytes] ^ network[bytes]) >> (8 - tail)));
}

int kernel_route_prefix_valid(const uint8_t *address, unsigned bits, unsigned bytes) {
    if (bits > bytes * 8) return 0;
    for (unsigned i = bits; i < bytes * 8; ++i)
        if (address[i / 8] & (128 >> (i % 8))) return 0;
    return 1;
}

static void erase(KernelRouting *rt, unsigned i) {
    --rt->routes;
    memmove(rt->route + i, rt->route + i + 1, sizeof(KernelRoute) * (rt->routes - i));
}

// Reserve space for the lease even if all user slots have filled while it was absent.
void kernel_routing_address(KernelRouting *rt, int assigned) {
    if (!rt->initialized) return;
    const KernelNetInterface *dev = kernel_net_identity.uplink;
    if (!assigned) {
        for (unsigned i = rt->routes; i--;) {
            const KernelRoute *r = &rt->route[i];
            if (r->family == KRT_V4 && r->oif == (unsigned)dev->index &&
                (r->table == KRT_LOCAL || (r->table == KRT_MAIN && r->protocol == 2))) erase(rt, i);
        }
        return;
    }
    if (rt->routes > KRT_MAX_ROUTES - 2) return;
    KernelRoute local = {.family = KRT_V4, .type = KRT_HOST, .table = KRT_LOCAL, .protocol = 2,
                         .scope = 254, .prefix = 32, .oif = dev->index};
    memcpy(local.dst, dev->ipv4, 4);
    memcpy(local.source, dev->ipv4, 4);
    rt->route[rt->routes++] = local;
    local.type = KRT_LOOKUP;
    local.table = KRT_MAIN;
    local.scope = 253;
    local.prefix = dev->ipv4_prefix;
    for (unsigned i = local.prefix; i < 32; ++i) local.dst[i / 8] &= ~(128 >> (i % 8));
    rt->route[rt->routes++] = local;
}

void kernel_routing_init(KernelRouting *rt, int assigned) {
    if (rt->initialized) return;
    rt->initialized = 1;
    const KernelNetInterface *dev = kernel_net_identity.uplink;
    for (unsigned f = KRT_V4; f <= KRT_V6; f += KRT_V6 - KRT_V4) {
        KernelRule rule = {.family = f, .action = KRT_LOOKUP, .table = KRT_LOCAL, .last = UINT32_MAX, .protocol = 2};
        rt->rule[rt->rules++] = rule;
        rule.table = KRT_MAIN;
        rule.priority = 32766;
        rt->rule[rt->rules++] = rule;
        if (f == KRT_V4) {
            rule.table = 253;
            rule.priority++;
            rt->rule[rt->rules++] = rule;
        }
        KernelRoute r = {.family = f, .type = KRT_HOST, .table = KRT_LOCAL, .protocol = 2,
                         .oif = 1, .scope = 254, .prefix = f == KRT_V4 ? 8 : 128};
        if (f == KRT_V4) r.dst[0] = 127;
        else r.dst[15] = 1;
        rt->route[rt->routes++] = r;
        r = (KernelRoute){.family = f, .type = KRT_LOOKUP, .table = KRT_MAIN, .protocol = 3, .oif = dev->index};
        if (f == KRT_V4) memcpy(r.gateway, kernel_net_identity.gateway, 4);
        rt->route[rt->routes++] = r;
    }
    if (assigned) kernel_routing_address(rt, 1);
}

#define HAS(n) (attrs & (1u << (n)))

static int rule_equal(const KernelRule *a, const KernelRule *b, uint32_t attrs) {
    return a->family == b->family && (!b->table || a->table == b->table) &&
           (!b->action || a->action == b->action) && a->invert == b->invert &&
           (!HAS(6) || a->priority == b->priority) && (!HAS(10) || a->mark == b->mark) &&
           (!HAS(16) || a->mask == b->mask) && (!HAS(21) || a->protocol == b->protocol) &&
           (!HAS(20) || (a->first == b->first && a->last == b->last)) &&
           (!HAS(3) || !strcmp(a->input, b->input)) && (!HAS(17) || !strcmp(a->output, b->output)) &&
           a->src_len == b->src_len && a->dst_len == b->dst_len &&
           matches(a->src, b->src, b->src_len) && matches(a->dst, b->dst, b->dst_len);
}

int kernel_rule_change(KernelRouting *rt, KernelRule *rule, int add, unsigned flags, uint32_t attrs) {
    if (add && !HAS(6)) {
        for (unsigned i = 0; i < rt->rules; i++) {
            if (rt->rule[i].family != rule->family || !rt->rule[i].priority) continue;
            rule->priority = rt->rule[i].priority - 1;
            break;
        }
    }
    unsigned pos = 0;
    for (unsigned i = 0; i < rt->rules; i++) {
        const KernelRule *a = &rt->rule[i];
        if (a->family < rule->family || (a->family == rule->family && a->priority <= rule->priority)) pos = i + 1;
        if (!rule_equal(a, rule, add ? UINT32_MAX : attrs)) continue;
        if (add) {
            if (flags & KRT_EXCL) return -LINUX_EEXIST;
            continue;
        }
        *rule = *a;
        --rt->rules;
        memmove(rt->rule + i, rt->rule + i + 1, (rt->rules - i) * sizeof(*rule));
        return 0;
    }
    if (!add) return -LINUX_ENOENT;
    if (rt->rules == KRT_MAX_RULES) return -LINUX_ENOBUFS;
    memmove(rt->rule + pos + 1, rt->rule + pos, (rt->rules - pos) * sizeof(*rule));
    rt->rule[pos] = *rule;
    ++rt->rules;
    return 0;
}

int kernel_route_change(KernelRouting *rt, KernelRoute *r, int add, unsigned flags, uint32_t attrs) {
    for (unsigned i = 0; i < rt->routes; ++i) {
        KernelRoute *a = &rt->route[i];
        if (a->family != r->family || a->table != r->table || a->prefix != r->prefix ||
            memcmp(a->dst, r->dst, 16) || ((add || HAS(6)) && a->metric != r->metric)) continue;
        if (!add) {
            if ((r->type && a->type != r->type) || (r->protocol && a->protocol != r->protocol) ||
                (r->scope != 255 && a->scope != r->scope) || (HAS(4) && a->oif != r->oif) ||
                (HAS(5) && memcmp(a->gateway, r->gateway, 16))) continue;
            *r = *a;
            erase(rt, i);
            return 0;
        }
        if ((flags & KRT_EXCL) || !(flags & KRT_REPLACE)) return -LINUX_EEXIST;
        *a = *r;
        return 0;
    }
    if (!add || !(flags & KRT_CREATE)) return -LINUX_ESRCH;
    if (rt->routes >= KRT_MAX_ROUTES - 2) return -LINUX_ENOBUFS;
    rt->route[rt->routes++] = *r;
    return 0;
}

static int interface_matches(const char *name, uint32_t index) {
    if (!name[0]) return 1;
    const KernelNetInterface *dev = kernel_net_interface(name, 0);
    return dev && index == (uint32_t)dev->index;
}

int kernel_routing_lookup(const KernelRouting *rt, const KernelFlow *flow, KernelRoute *result) {
    for (unsigned i = 0; i < rt->rules; ++i) {
        const KernelRule *rule = rt->rule + i;
        if (flow->family != rule->family) continue;
        int match = !((flow->mark ^ rule->mark) & rule->mask) &&
                    flow->uid >= rule->first && flow->uid <= rule->last &&
                    interface_matches(rule->input, flow->iif) && interface_matches(rule->output, flow->oif) &&
                    matches(flow->dst, rule->dst, rule->dst_len) && matches(flow->src, rule->src, rule->src_len);
        if (match == rule->invert) continue;
        if (rule->action == KRT_PROHIBIT) return -LINUX_EACCES;
        if (rule->action == KRT_UNREACHABLE) return -LINUX_ENETUNREACH;
        if (rule->action == KRT_BLACKHOLE) return -LINUX_EINVAL;
        const KernelRoute *best = NULL;
        for (unsigned j = 0; j < rt->routes; ++j) {
            const KernelRoute *r = rt->route + j;
            if (r->family != flow->family || r->table != rule->table ||
                (flow->oif && r->oif && r->oif != flow->oif) || !matches(flow->dst, r->dst, r->prefix)) continue;
            if (!best || r->prefix > best->prefix || (r->prefix == best->prefix && r->metric < best->metric))
                best = r;
        }
        if (!best || best->type == KRT_THROW) continue;
        if (best->type == KRT_PROHIBIT) return -LINUX_EACCES;
        if (best->type == KRT_UNREACHABLE) return -LINUX_EHOSTUNREACH;
        if (best->type == KRT_BLACKHOLE) return -LINUX_EINVAL;
        *result = *best;
        return 0;
    }
    return -LINUX_ENETUNREACH;
}
