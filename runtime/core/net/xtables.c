#include "core/net/xtables.h"
#include "core/net/socket.h"
#include "core/net/host_net.h"
#include "core/fd/fd_events.h"
#include "core/task/task.h"
#include "core/net/netlink.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/sys_cred.h"

#include <stdlib.h>
#include <string.h>

enum { XT_INPUT = 1, XT_FORWARD = 2, XT_OUTPUT = 3, XT_FILTER = 0, XT_MANGLE = 1, XT_RAW = 2, XT_NAT = 3,
       XT_HEADER = 32, XT_DROP = -1, XT_ACCEPT = -2, XT_QUEUE = -4, XT_RETURN = -5, XT_STACK = 32,
       XT_STEPS = KXT_RULES * XT_STACK };
typedef struct { uint64_t packets, bytes; } Counters;
// ipt_replace places count and size *before* the two hook arrays, unlike ipt_getinfo.
typedef struct {
    char name[32];
    uint32_t hooks, entries, size, start[5], policy[5], count;
    uint64_t counters;
} Replace;
typedef struct { char name[32]; uint32_t size, padding; } Get;
typedef struct { uint16_t size; char name[29]; uint8_t revision; } Extension;
typedef struct { char name[KXT_NAME]; uint8_t flags; uint64_t value, reserved; } Quota;
typedef struct { unsigned ipv6, flags; } Control;
_Static_assert(sizeof(Replace) == 96 && sizeof(Get) == 40 && sizeof(KernelXtInfo) == 84, "libiptc layout");
_Static_assert(sizeof(Quota) == 32 && sizeof(Extension) == XT_HEADER, "xtables extension layout");

static unsigned header(int v6) { return v6 ? 168 : 112; }
static unsigned offsets(int v6) { return v6 ? 140 : 88; }
static uint16_t half(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t word(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static unsigned next(const uint8_t *entry, int v6) { return half(entry + offsets(v6) + 2); }
static unsigned target(const uint8_t *entry, int v6) { return half(entry + offsets(v6)); }
static int32_t verdict(const uint8_t *t) { return (int32_t)word(t + XT_HEADER); }
static const char *name_of(const uint8_t *ext) { return (const char *)ext + 2; }

static KernelXtState *lock(Instance *i) {
    KernelXtState *xt = &i->inet_sockets->xt;
    kernel_ptable_lock_word(i->processes, &xt->lock);
    return xt;
}
static void unlock(KernelXtState *xt) { kernel_ptable_unlock_word(&xt->lock); }

// Valid hooks in traversal order. A sparse hook mask (raw) has no placeholder entries.
static const struct { const char *name; unsigned hooks, entries; } tables[] = {
    [XT_FILTER] = {"filter", 14, 4}, // INPUT, FORWARD, OUTPUT
    [XT_MANGLE] = {"mangle", 31, 6},
    [XT_RAW] = {"raw", 9, 3}, // PREROUTING, OUTPUT
    [XT_NAT] = {"nat", 27, 5}, // PREROUTING, INPUT, OUTPUT, POSTROUTING
};

// One unconditional policy per valid hook, followed by the terminal ERROR entry.
static KernelXtFilter *initial(KernelXtState *xt, unsigned v6, unsigned table) {
    KernelXtFilter *f = &xt->tables[table][v6];
    if (f->info.count) return f;
    KernelXtInfo info = {.hooks = tables[table].hooks, .count = tables[table].entries};
    strcpy(info.name, tables[table].name);
    const unsigned end = 5;
    for (unsigned hook = 0; hook <= end; hook++) {
        if (hook != end && !(info.hooks & (1u << hook))) continue;
        uint8_t *e = f->bytes + info.size;
        uint16_t off = (uint16_t)header(v6), length = off + (hook == end ? 64 : 40);
        memcpy(e + offsets(v6), &off, 2);
        memcpy(e + offsets(v6) + 2, &length, 2);
        Extension t = {.size = (uint16_t)(length - off)};
        if (hook == end) {
            strcpy(t.name, "ERROR");
            memcpy(e + off + XT_HEADER, "ERROR", 6);
        } else {
            info.start[hook] = info.policy[hook] = info.size;
            int32_t accept = XT_ACCEPT;
            memcpy(e + off + XT_HEADER, &accept, 4);
        }
        memcpy(e + off, &t, sizeof(t));
        info.size += length;
    }
    f->info = info;
    atomic_fetch_or(&xt->active, 1u << v6);
    return f;
}

// The matches and targets the tables take, as Linux's x_tables registers them (struct xt_match,
// struct xt_target): name, revision, size with its header (XT_ALIGN of the data), the families
// (1 IPv4, 2 IPv6), the IP protocol the rule must name, the only table and the only hooks it may
// be reached from (0: any). What each does to a transfer is `matches` and `traverse`'s.
typedef struct {
    const char *name;
    uint8_t revision, target, families, proto;
    uint16_t size;
    const char *table;
    uint8_t hooks;
} ExtensionKind;
static const ExtensionKind kinds[] = {
    {"", 0, 1, 3, 0, 40, NULL, 0}, // the standard target: a verdict or a jump
    {"ERROR", 0, 1, 3, 0, 64, NULL, 0},
    {"MARK", 2, 1, 3, 0, 40, NULL, 0},
    {"CONNMARK", 1, 1, 3, 0, 48, NULL, 0},
    {"CONNMARK", 2, 1, 3, 0, 48, NULL, 0},
    {"NFLOG", 0, 1, 3, 0, 112, NULL, 0},
    {"TCPMSS", 0, 1, 3, 6, 40, NULL, 0},
    {"REJECT", 0, 1, 1, 0, 40, "filter", 1u << 1 | 1u << 2 | 1u << 3}, // ipt_REJECT
    {"REJECT", 0, 1, 2, 0, 40, "filter", 1u << 1 | 1u << 2 | 1u << 3}, // ip6t_REJECT
    {"quota2", 3, 0, 3, 0, 64, NULL, 0},
    {"owner", 1, 0, 3, 0, 56, NULL, 0},
    {"mark", 1, 0, 3, 0, 48, NULL, 0},
    {"policy", 0, 0, 3, 0, 344, NULL, 0},
    {"tcp", 0, 0, 3, 6, 48, NULL, 0},
    {"udp", 0, 0, 3, 17, 48, NULL, 0},
    {"icmp", 0, 0, 1, 1, 40, NULL, 0},
    {"icmp6", 0, 0, 2, 58, 40, NULL, 0},
    {"connmark", 1, 0, 3, 0, 48, NULL, 0},
    {"state", 0, 0, 3, 0, 40, NULL, 0},
    {"u32", 0, 0, 3, 0, 2016, NULL, 0},
};
enum { KINDS = sizeof(kinds) / sizeof(kinds[0]) };

static const ExtensionKind *find_kind(const char *name, unsigned revision, int is_target, unsigned v6) {
    for (unsigned n = 0; n < KINDS; n++)
        if (kinds[n].target == is_target && kinds[n].revision == revision && (kinds[n].families & (1u << v6)) &&
            !strcmp(kinds[n].name, name)) return &kinds[n];
    return NULL;
}

// xt_find_revision: the best revision of `name` there is (Linux's getsockopt returns it), and
// EPROTONOSUPPORT when it is not the one asked for; ENOENT for a name there is none of.
static int best_revision(const char *name, unsigned revision, int is_target, unsigned v6) {
    int best = -1, have = 0;
    for (unsigned n = 0; n < KINDS; n++) {
        if (kinds[n].target != is_target || !(kinds[n].families & (1u << v6)) || strcmp(kinds[n].name, name)) continue;
        if (kinds[n].revision > best) best = kinds[n].revision;
        if (kinds[n].revision == revision) have = 1;
    }
    if (best < 0) return -LINUX_ENOENT;
    return have ? best : -LINUX_EPROTONOSUPPORT;
}

static int check_extension(const uint8_t *p, unsigned left, int is_target, unsigned v6) {
    if (left < XT_HEADER || !memchr(p + 2, 0, 29)) return -LINUX_EINVAL;
    const ExtensionKind *kind = find_kind(name_of(p), p[31], is_target, v6);
    if (!kind) return -LINUX_EOPNOTSUPP;
    if (half(p) != kind->size || left < kind->size) return -LINUX_EINVAL;
    return 0;
}

static int empty(const uint8_t *p, unsigned size) {
    for (unsigned n = 0; n < size; ++n) if (p[n]) return 0;
    return 1;
}

// Resolve both successors of each rule. A jump can return to the next rule. Bound the
// worst-case work and call depth before installing the table, even for shared chains.
typedef struct { uint16_t offset, call, resume, cost, depth; uint8_t hooks, allowed; } Rule;
static int check_paths(const KernelXtFilter *f, unsigned v6, Rule *rules) {
    unsigned count = f->info.count;
    for (unsigned n = 1; n <= count; n++) {
        Rule *r = rules + n;
        const uint8_t *e = f->bytes + r->offset, *t = e + target(e, v6);
        if (r->cost) continue; // ERROR marker
        int jump = !*name_of(t) && verdict(t) > 0;
        if (jump || *name_of(t) || target(e, v6) != header(v6) || !empty(e, offsets(v6))) {
            if (n == count || rules[n+1].cost) return -LINUX_EINVAL;
            r->resume = n + 1;
        }
        if (jump && (unsigned)verdict(t) != r->offset + next(e, v6)) {
            unsigned j = 1;
            while (j <= count && rules[j].offset != verdict(t)) ++j;
            if (j > count || rules[j].cost) return -LINUX_EINVAL;
            r->call = j;
        }
    }
    for (;;) {
        unsigned unresolved = 0, resolved = 0;
        for (unsigned n = count; n; n--) {
            Rule *r = rules + n;
            if (r->cost) continue;
            Rule *call = rules + r->call, *resume = rules + r->resume;
            if ((r->call && !call->cost) || (r->resume && !resume->cost)) {
                unresolved++;
                continue;
            }
            r->cost = 1 + call->cost + resume->cost;
            r->depth = call->depth + !!r->call;
            if (r->depth < resume->depth) r->depth = resume->depth;
            if (r->cost >= XT_STEPS || r->depth > XT_STACK) return -LINUX_E2BIG;
            resolved++;
        }
        if (!unresolved) return 0;
        if (!resolved) return -LINUX_ELOOP;
    }
}

// mark_source_chains' comefrom: the hooks each rule is reached from, through its successors
// (the next rule, a chain it jumps to). A target that only some hooks may reach (REJECT's, TCPMSS's
// path-MTU clamping) is EINVAL from another, as xt_check_target says.
static int check_hooks(const KernelXtFilter *f, Rule *rules) {
    uint16_t stack[KXT_RULES + 1];
    for (unsigned hook = 0; hook < 5; hook++) {
        if (!(f->info.hooks & (1u << hook))) continue;
        unsigned start = 1;
        while (start <= f->info.count && rules[start].offset != f->info.start[hook]) start++;
        unsigned depth = 0;
        stack[depth++] = (uint16_t)start;
        while (depth) {
            Rule *r = rules + stack[--depth];
            if (r->hooks & (1u << hook)) continue;
            r->hooks |= (uint8_t)(1u << hook);
            if (r->allowed && !(r->allowed & (1u << hook))) return -LINUX_EINVAL;
            if (r->call) stack[depth++] = r->call;
            if (r->resume) stack[depth++] = r->resume;
        }
    }
    return 0;
}

// The checks of each match's and target's checkentry that do not need a packet.
static int check_match(const uint8_t *p, const uint8_t *e, unsigned v6) {
    const uint8_t *data = p + XT_HEADER;
    const ExtensionKind *kind = find_kind(name_of(p), p[31], 0, v6);
    if (kind->proto && half(e + (v6 ? 128 : 80)) != kind->proto) return -LINUX_EINVAL; // only valid for its protocol
    if (!strcmp(kind->name, "tcp") && (data[11] & ~0x0fu)) return -LINUX_EINVAL;      // XT_TCP_INV_MASK
    if (!strcmp(kind->name, "udp") && (data[8] & ~0x03u)) return -LINUX_EINVAL;       // XT_UDP_INV_MASK
    if ((!strcmp(kind->name, "icmp") || !strcmp(kind->name, "icmp6")) && (data[3] & ~1u)) return -LINUX_EINVAL;
    if (!strcmp(kind->name, "u32")) {
        enum { TESTS = 11, TEST = 180, NTESTS = TESTS * TEST };
        if (data[NTESTS] > TESTS) return -LINUX_EINVAL;
        for (unsigned n = 0; n < data[NTESTS]; n++)
            if (data[n * TEST + 176] > TESTS || data[n * TEST + 177] > TESTS) return -LINUX_EINVAL;
    }
    return 0;
}

static int check_target(const uint8_t *t, const uint8_t *e, unsigned v6, unsigned table, Rule *rule) {
    const uint8_t *data = t + XT_HEADER;
    const ExtensionKind *kind = find_kind(name_of(t), t[31], 1, v6);
    unsigned proto = half(e + (v6 ? 128 : 80));
    if (kind->table && strcmp(kind->table, tables[table].name)) return -LINUX_EINVAL;
    if (kind->proto && proto != kind->proto) return -LINUX_EINVAL;
    rule->allowed = kind->hooks;
    if (!*kind->name) {
        // verdict_ok: a jump, ACCEPT, DROP, QUEUE or RETURN. The instance has no queue.
        int32_t v = verdict(t);
        if (v == XT_QUEUE) return -LINUX_EOPNOTSUPP;
        if (v <= 0 && v != XT_ACCEPT && v != XT_DROP && v != XT_RETURN) return -LINUX_EINVAL;
    } else if (!strcmp(kind->name, "REJECT")) {
        // ipt_REJECT, ip6t_REJECT: never an echo reply; a TCP reset only for TCP.
        uint32_t with = word(data);
        if (with == (v6 ? 5u : 4u)) return -LINUX_EINVAL;
        if (with == (v6 ? 6u : 7u) && (proto != 6 || (v6 && !(e[131] & 1)))) return -LINUX_EINVAL;
    } else if (!strcmp(kind->name, "NFLOG")) {
        if ((half(data + 8) & ~1u) || data[12 + 63]) return -LINUX_EINVAL; // XT_NFLOG_MASK, a whole prefix
    } else if (!strcmp(kind->name, "TCPMSS")) {
        // Path-MTU clamping only from FORWARD, OUTPUT and POSTROUTING; only after a SYN match.
        if (half(data) == 0xffff) rule->allowed = 1u << 2 | 1u << 3 | 1u << 4;
        int syn = 0;
        for (unsigned k = header(v6); k < target(e, v6); k += half(e + k)) {
            const uint8_t *m = e + k;
            if (!strcmp(name_of(m), "tcp") && (m[XT_HEADER + 9] & 2) && (m[XT_HEADER + 10] & 2) &&
                !(m[XT_HEADER + 11] & 4)) syn = 1;
        }
        if (!syn) return -LINUX_EINVAL;
    }
    return 0;
}

static int validate(KernelXtFilter *f, unsigned v6, unsigned table) {
    const KernelXtInfo *info = &f->info;
    if (info->hooks != tables[table].hooks || info->count < tables[table].entries ||
        info->count > KXT_RULES) return -LINUX_EINVAL;
    Rule rules[KXT_RULES + 1] = {0};
    unsigned pos = 0, h = header(v6);
    for (unsigned n = 0; n < info->count; n++) {
        if (info->size - pos < h) return -LINUX_EINVAL;
        uint8_t *e = f->bytes + pos;
        unsigned len = next(e, v6), off = target(e, v6);
        if (len > info->size - pos || off < h || off > len || (len | off) % 8) return -LINUX_EINVAL;
        // No IP address selector or fragment metadata at the socket boundary.
        unsigned addr = v6 ? 64 : 16;
        if (!empty(e, addr) || (v6 ? (e[131] & ~1u) || e[132] : e[82] || e[83])) return -LINUX_EOPNOTSUPP;
        for (unsigned k = h; k < off; k += half(e + k)) {
            uint8_t *p = e + k;
            int err = check_extension(p, off - k, 0, v6);
            if (!err) err = check_match(p, e, v6);
            if (err) return err;
            if (!strcmp(name_of(p), "quota2")) {
                Quota quota;
                memcpy(&quota, p + XT_HEADER, sizeof(quota));
                if (!*quota.name || !memchr(quota.name, 0, KXT_NAME) || *quota.name == '.' ||
                    strchr(quota.name, '/') || (quota.flags & ~15)) return -LINUX_EINVAL;
                memset(p + XT_HEADER + 24, 0, 8);
            } else if (!strcmp(name_of(p), "owner") && ((p[48] | p[49]) & ~5u)) return -LINUX_EOPNOTSUPP;
        }
        uint8_t *t = e + off;
        int error = check_extension(t, len - off, 1, v6);
        if (error) return error;
        if (off + half(t) != len) return -LINUX_EINVAL;
        int marker = !strcmp(name_of(t), "ERROR");
        if (marker && !memchr(t + XT_HEADER, 0, 30)) return -LINUX_EINVAL;
        if (n == info->count - 1 && (!marker || strcmp((char *)t + XT_HEADER, "ERROR"))) return -LINUX_EINVAL;
        error = check_target(t, e, v6, table, &rules[n + 1]);
        if (error) return error;
        rules[n+1].offset = (uint16_t)pos;
        rules[n+1].cost = marker ? 1 : 0;
        memset(e + h - sizeof(Counters), 0, sizeof(Counters));
        pos += len;
    }
    if (pos != info->size) return -LINUX_EINVAL;
    for (unsigned hook = 0; hook < 5; hook++) {
        if (!(info->hooks & (1u << hook))) continue;
        unsigned first = info->start[hook], last = info->policy[hook];
        unsigned seen = 0;
        for (unsigned j = 1; j <= info->count; j++) {
            if (rules[j].cost) continue;
            if (rules[j].offset == first) seen |= 1;
            if (rules[j].offset == last) seen |= 2;
        }
        if (first > last || seen != 3) return -LINUX_EINVAL;
        const uint8_t *e = f->bytes + last;
        // A built-in chain's policy: ACCEPT. The transport cannot drop what the tables decide
        // (refactor/10-network.md, "Socket accounting"), so no policy says it does.
        if (target(e, v6) != h || !empty(e, offsets(v6)) || *name_of(e + h) || verdict(e + h) != XT_ACCEPT)
            return -LINUX_EINVAL;
    }
    int error = check_paths(f, v6, rules);
    return error ? error : check_hooks(f, rules);
}

static KernelXtQuota *find_quota(KernelXtQuota *rows, const char *name) {
    for (unsigned n = 0; n < KXT_QUOTAS; n++)
        if (rows[n].families && !strcmp(rows[n].name, name)) return rows + n;
    return NULL;
}

int kernel_xt_quota(Instance *i, const char *name, uint32_t *generation, uint64_t *value, int write) {
    if (!i || !i->inet_sockets || !i->processes) return -LINUX_ENOENT;
    KernelXtState *xt = lock(i);
    KernelXtQuota *row = find_quota(xt->quotas, name);
    int error = -LINUX_ENOENT;
    if (row && (!*generation || row->generation == *generation)) {
        *generation = row->generation;
        if (write) row->value = *value;
        else *value = row->value;
        error = 0;
    }
    unlock(xt);
    return error;
}

unsigned kernel_xt_names(Instance *i, KernelXtQuota *out) {
    if (!i || !i->inet_sockets || !i->processes) return 0;
    KernelXtState *xt = lock(i);
    unsigned count = 0;
    for (unsigned n = 0; n < KXT_QUOTAS; n++)
        if (xt->quotas[n].families) out[count++] = xt->quotas[n];
    unlock(xt);
    return count;
}

// Keep references from every other family and table during replacement. A rule reinstalled by
// libiptc keeps its live quota, including changes made through procfs since GET_ENTRIES.
static int update_quotas(KernelXtState *xt, const KernelXtFilter *f, unsigned v6, unsigned table) {
    KernelXtQuota rows[KXT_QUOTAS];
    uint32_t generation = xt->generation;
    unsigned count = 0, bit = 1u << (v6 + 2 * table);
    for (unsigned n = 0; n < KXT_QUOTAS; n++) {
        KernelXtQuota row = xt->quotas[n];
        row.families &= ~bit;
        if (row.families) rows[count++] = row;
    }
    for (unsigned pos = 0; pos < f->info.size; pos += next(f->bytes + pos, v6)) {
        const uint8_t *e = f->bytes + pos;
        for (unsigned k = header(v6); k < target(e, v6); k += half(e + k)) {
            if (strcmp(name_of(e + k), "quota2")) continue;
            Quota q;
            memcpy(&q, e + k + XT_HEADER, sizeof(q));
            unsigned n = 0;
            while (n < count && strcmp(rows[n].name, q.name)) n++;
            if (n == count) {
                if (count == KXT_QUOTAS) return -LINUX_ENOSPC;
                KernelXtQuota *old = find_quota(xt->quotas, q.name);
                if (old) rows[n] = *old;
                else {
                    if (!++generation) ++generation;
                    rows[n] = (KernelXtQuota){.value = q.value, .generation = generation};
                    strcpy(rows[n].name, q.name);
                }
                count++;
            }
            rows[n].families |= bit;
        }
    }
    memcpy(xt->quotas, rows, count * sizeof(*rows));
    memset(xt->quotas + count, 0, (KXT_QUOTAS - count) * sizeof(*rows));
    xt->generation = generation;
    return 0;
}

static void counters(KernelXtFilter *f, unsigned v6, Counters *values, int add) {
    for (unsigned pos = 0; pos < f->info.size; pos += next(f->bytes + pos, v6), values++) {
        uint8_t *p = f->bytes + pos + header(v6) - sizeof(Counters);
        Counters c;
        memcpy(&c, p, sizeof(c));
        if (add) {
            c.packets += values->packets;
            c.bytes += values->bytes;
            memcpy(p, &c, sizeof(c));
        } else *values = c;
    }
}

static int replace(Instance *i, GuestMemory *mem, unsigned v6, unsigned table, const Replace *r, KernelXtFilter *f) {
    if (!r->count || r->count > KXT_RULES) return -LINUX_EINVAL;
    int error = validate(f, v6, table);
    if (error) return error;
    size_t bytes = r->count * sizeof(Counters);
    if (guest_memory_prefix(mem, (GuestAddress){r->counters}, bytes, GUEST_WRITE) != bytes) return -LINUX_EFAULT;
    Counters *old = malloc(bytes);
    if (!old) return -LINUX_ENOMEM;
    KernelXtState *xt = lock(i);
    KernelXtFilter *current = initial(xt, v6, table);
    error = r->count == current->info.count ? update_quotas(xt, f, v6, table) : -LINUX_EAGAIN;
    if (!error) {
        counters(current, v6, old, 0);
        current->info = f->info;
        memcpy(current->bytes, f->bytes, f->info.size);
    }
    unlock(xt);
    if (!error && guest_copy_out(mem, r->counters, old, bytes)) error = -LINUX_EFAULT;
    free(old);
    return error;
}

static int option(Instance *i, GuestMemory *mem, unsigned v6, int get, unsigned opt,
                  uint64_t address, uint32_t size) {
    unsigned revision = v6 ? 68 : 66;
    if (get && (opt == revision || opt == revision + 1)) {
        char query[30];
        if (size != sizeof(query)) return -LINUX_EINVAL;
        if (guest_copy_in(mem, address, query, size)) return -LINUX_EFAULT;
        if (!memchr(query, 0, 29)) return -LINUX_EINVAL;
        return best_revision(query, (uint8_t)query[29], opt == revision + 1, v6);
    }
    if (opt != 64 && opt != 65) return -LINUX_ENOPROTOOPT;
    Get request;
    if (size < sizeof(request)) return -LINUX_EINVAL;
    if (guest_copy_in(mem, address, &request, sizeof(request))) return -LINUX_EFAULT;
    unsigned table = 0;
    const unsigned count = sizeof(tables) / sizeof(tables[0]);
    while (table < count && strncmp(request.name, tables[table].name, sizeof(request.name))) ++table;
    if (table == count) return -LINUX_ENOENT;
    if (get && opt == 64) {
        if (size != sizeof(KernelXtInfo)) return -LINUX_EINVAL;
        KernelXtState *xt = lock(i);
        KernelXtInfo info = initial(xt, v6, table)->info;
        unlock(xt);
        return guest_copy_out(mem, address, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    if (opt == 64) {
        Replace r;
        if (size < sizeof(r) || size > sizeof(r) + KXT_BYTES) return -LINUX_EINVAL;
        if (guest_copy_in(mem, address, &r, sizeof(r))) return -LINUX_EFAULT;
        if (strncmp(r.name, request.name, sizeof(r.name)) || r.size != size - sizeof(r))
            return -LINUX_EINVAL;
        KernelXtFilter *f = malloc(sizeof(*f));
        if (!f) return -LINUX_ENOMEM;
        f->info = (KernelXtInfo){.hooks = r.hooks, .count = r.entries, .size = r.size};
        strcpy(f->info.name, request.name);
        memcpy(f->info.start, r.start, sizeof(r.start));
        memcpy(f->info.policy, r.policy, sizeof(r.policy));
        int error = guest_copy_in(mem, address + sizeof(r), f->bytes, r.size) ?
                    -LINUX_EFAULT : replace(i, mem, v6, table, &r, f);
        free(f);
        return error;
    }
    unsigned bytes = size - sizeof(request);
    if (!request.size || bytes > KXT_BYTES || (get ? request.size != bytes :
        request.size > KXT_RULES || request.size * sizeof(Counters) != bytes)) return -LINUX_EINVAL;
    void *buffer = malloc(bytes);
    if (!buffer) return -LINUX_ENOMEM;
    address += sizeof(request);
    int error = 0;
    if (!get && guest_copy_in(mem, address, buffer, bytes)) error = -LINUX_EFAULT;
    else {
        KernelXtState *xt = lock(i);
        KernelXtFilter *f = initial(xt, v6, table);
        if (get) {
            if (request.size != f->info.size) error = -LINUX_EAGAIN;
            else memcpy(buffer, f->bytes, bytes);
        } else if (request.size != f->info.count) error = -LINUX_EINVAL;
        else counters(f, v6, buffer, 1);
        unlock(xt);
        if (get && !error && guest_copy_out(mem, address, buffer, bytes)) error = -LINUX_EFAULT;
    }
    free(buffer);
    return error;
}

static int64_t xt_call(void *obj, const GuestSockets *sockets, unsigned op, const uint64_t args[6]) {
    Control *c = obj;
    if (op != KSOCK_SETSOCKOPT && op != KSOCK_GETSOCKOPT) return -LINUX_EOPNOTSUPP;
    if (args[1] != (c->ipv6 ? 41u : 0u)) return -LINUX_ENOPROTOOPT;
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_ADMIN)) return -LINUX_EPERM;
    uint32_t size = (uint32_t)args[4];
    int get = op == KSOCK_GETSOCKOPT;
    if (get && guest_copy_in(sockets->memory, args[4], &size, sizeof(size))) return -LINUX_EFAULT;
    return option(kernel_current->process->instance, sockets->memory, c->ipv6, get, (unsigned)args[2], args[3], size);
}

static int xt_flags(void *obj) { return (int)((Control *)obj)->flags; }
static int xt_stat(void *obj, KernelStat *out) {
    (void)obj;
    *out = (KernelStat){.mode = 0140777, .nlink = 1, .blksize = 4096};
    return 0;
}

int kernel_xt_socket(const GuestSockets *sockets, unsigned family, unsigned type) {
    static const KernelFileOps xt_socket_ops = {
        .scope = KSCOPE_PROCESS, .socket_call = xt_call, .stat = xt_stat, .get_flags = xt_flags, .close = free,
    };
    if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_RAW)) return -LINUX_EPERM;
    Instance *i = kernel_current->process->instance;
    if (!i || !i->inet_sockets || !i->processes) return -LINUX_ENODEV;
    Control *c = malloc(sizeof(*c));
    if (!c) return -LINUX_ENOMEM;
    *c = (Control){family == LINUX_AF_INET6, KOPEN_RDWR | (type & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0)};
    GuestFdResource file = {.metadata = c, .kind = GUEST_FILE_KERNEL, .ops = &xt_socket_ops};
    return guest_fd_add(sockets->files, file, type & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

// Local socket traffic enters INPUT or OUTPUT once at transport commit. There are no
// forwarded packets or IPsec transforms. OUTPUT starts with sk_mark. A MARK target
// modifies only the current transfer, never the underlying socket or a receiving socket.
typedef struct {
    unsigned hook, protocol, mark, uid;
    uint64_t bytes;
    char in[16], out[16];
    struct { unsigned hook; char name[KXT_NAME]; } alerts[KXT_QUOTAS];
    unsigned count;
} Transfer;

static int matches(KernelXtState *xt, const uint8_t *p, Transfer *x) {
    const uint8_t *data = p + XT_HEADER;
    if (!strcmp(name_of(p), "owner")) {
        unsigned mask = data[16], invert = data[17];
        int uid = x->uid >= word(data) && x->uid <= word(data + 4);
        return !(mask & invert & 4) && (!(mask & 1) || (uid != (int)(invert & 1)));
    }
    if (!strcmp(name_of(p), "mark")) return ((x->mark & word(data + 4)) == word(data)) != !!data[8];
    if (!strcmp(name_of(p), "policy")) return !!(half(data + 304) & 4); // XT_POLICY_MATCH_NONE
    // A transfer is a connection's or a datagram's data, not a packet: its segments carry ACK (and
    // PSH), never SYN, FIN or RST, and belong to an established flow. It has no ports, no
    // connection-tracking mark (0) and no headers to read: a port range other than all ports, and
    // u32, never match.
    if (!strcmp(name_of(p), "tcp")) {
        unsigned invert = data[11];
        int all = half(data) == 0 && half(data + 2) == 0xffff && half(data + 4) == 0 && half(data + 6) == 0xffff;
        int flags = ((0x18u & data[9]) == data[10]) != !!(invert & 4); // XT_TCP_INV_FLAGS
        return all && !(invert & 3) && flags && !(data[8] && !(invert & 8)); // no TCP option asked for
    }
    if (!strcmp(name_of(p), "udp"))
        return half(data) == 0 && half(data + 2) == 0xffff && half(data + 4) == 0 && half(data + 6) == 0xffff &&
               !(data[8] & 3);
    if (!strcmp(name_of(p), "connmark")) return ((0 & word(data + 4)) == word(data)) != !!data[8];
    if (!strcmp(name_of(p), "state")) return (word(data) & 2) != 0; // XT_STATE_BIT(IP_CT_ESTABLISHED)
    if (!strcmp(name_of(p), "u32") || !strcmp(name_of(p), "icmp") || !strcmp(name_of(p), "icmp6")) return 0;
    Quota q;
    memcpy(&q, data, sizeof(q));
    KernelXtQuota *row = find_quota(xt->quotas, q.name);
    if (!row) return 0;
    uint64_t charge = (q.flags & 4) ? 1 : x->bytes;
    int invert = q.flags & 1;
    if (q.flags & 2) {
        if (!(q.flags & 8)) row->value += charge;
        return 1;
    }
    if (row->value > charge) {
        if (!(q.flags & 8)) row->value -= charge;
        return !invert;
    }
    if (row->value) {
        row->value = 0;
        x->alerts[x->count].hook = x->hook;
        strcpy(x->alerts[x->count++].name, q.name);
    }
    return invert;
}

static int applies(KernelXtState *xt, const uint8_t *e, unsigned v6, Transfer *x) {
    unsigned proto = half(e + (v6 ? 128 : 80));
    if ((!v6 || (e[131] & 1)) && proto && proto != x->protocol) return 0;
    const uint8_t *names = e + (v6 ? 64 : 16);
    for (unsigned n = 0; n < 16; n++) {
        if (((names[n] ^ x->in[n]) & names[n+32]) || ((names[n+16] ^ x->out[n]) & names[n+48])) return 0;
    }
    for (unsigned k = header(v6); k < target(e, v6); k += half(e + k))
        if (!matches(xt, e + k, x)) return 0;
    return 1;
}

// One table's hook: 1 when a rule dropped the transfer (DROP, REJECT), which no later table sees.
static int traverse(KernelXtState *xt, KernelXtFilter *f, unsigned v6, Transfer *x) {
    unsigned pos = f->info.start[x->hook], stack[XT_STACK], depth = 0;
    for (unsigned steps = 0; pos < f->info.size && steps < XT_STEPS; steps++) {
        uint8_t *e = f->bytes + pos;
        pos += next(e, v6);
        if (!applies(xt, e, v6, x)) continue;
        uint8_t *p = e + header(v6) - sizeof(Counters);
        Counters c;
        memcpy(&c, p, sizeof(c));
        c.packets++;
        c.bytes += x->bytes;
        memcpy(p, &c, sizeof(c));
        const uint8_t *t = e + target(e, v6);
        if (*name_of(t)) {
            // CONNMARK (no connection-tracking entry to mark), NFLOG (no log is sent) and TCPMSS
            // (no SYN passes) go on to the next rule, as XT_CONTINUE does.
            if (!strcmp(name_of(t), "MARK")) x->mark = (x->mark & ~word(t + 36)) ^ word(t + 32);
            else if (!strcmp(name_of(t), "REJECT")) return 1;
            else if (strcmp(name_of(t), "CONNMARK") && strcmp(name_of(t), "NFLOG") && strcmp(name_of(t), "TCPMSS")) break;
        } else if (verdict(t) == XT_ACCEPT) break;
        else if (verdict(t) == XT_DROP) return 1;
        else if (verdict(t) == XT_RETURN) pos = depth ? stack[--depth] : f->info.policy[x->hook];
        else if ((unsigned)verdict(t) != pos) {
            if (depth == XT_STACK) break;
            stack[depth++] = pos;
            pos = (unsigned)verdict(t);
        }
    }
    return 0;
}

void kernel_xt_charge(Instance *i, unsigned v6, unsigned link, unsigned protocol,
                      unsigned writing, uint32_t uid, uint32_t mark, uint64_t bytes) {
    if (link >= KNET_INTERFACES || v6 > 1 || !(atomic_load(&i->inet_sockets->xt.active) & (1u << v6))) return;
    Transfer x = {.hook = writing ? XT_OUTPUT : 0, .protocol = protocol == KNET_TCP ? 6 : 17,
                  .uid = uid, .mark = writing ? mark : 0, .bytes = bytes};
    const char *name = kernel_net_identity.interfaces[link].name;
    strcpy(writing ? x.out : x.in, name);
    KernelXtState *xt = lock(i);
    // The mark is packet-local and survives a table boundary. ACCEPT ends just that table; DROP
    // and REJECT end every table (the transfer has happened: it is counted, not undone).
    int dropped = traverse(xt, &xt->tables[XT_RAW][v6], v6, &x);
    if (!writing && !dropped) {
        dropped = traverse(xt, &xt->tables[XT_MANGLE][v6], v6, &x);
        x.hook = XT_INPUT;
    } else if (!writing) x.hook = XT_INPUT;
    if (!dropped) dropped = traverse(xt, &xt->tables[XT_MANGLE][v6], v6, &x);
    if (!dropped) dropped = traverse(xt, &xt->tables[XT_FILTER][v6], v6, &x);
    if (writing && !dropped) {
        x.hook = 4; // POSTROUTING
        traverse(xt, &xt->tables[XT_MANGLE][v6], v6, &x);
    }
    unlock(xt);
    for (unsigned n = 0; n < x.count; n++)
        kernel_netlink_quota(i, x.alerts[n].hook, x.in, x.out, x.alerts[n].name);
}
