#include "sandbox.h"
#include "core/errno_map.h"

#include <string.h>

enum {
    HEADER_SIZE = 16, NODE_SIZE = 8, BRANCH = 0, TERMINAL = 1,
    MATCH_END = 0x00, LONG_LITERAL = 0x04, ACCEPT = 0x0a, CONCAT = 0x0f,
    LITERAL_BASE = 0x40, ALTERNATIVE_BASE = 0x80, MAX_NAME_DEPTH = 16,
};

static unsigned read16(const uint8_t *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

int darwin_sandbox_profile_decode(const uint8_t *bytes, size_t size, DarwinSandboxProfile *profile) {
    *profile = (DarwinSandboxProfile){0};
    if (!bytes || size < HEADER_SIZE || size > DARWIN_SANDBOX_PROFILE_MAX) return -LINUX_EINVAL;
    // Bundles and profiles with supplemental tables have a different operation-table offset.
    static const uint8_t no_tables[11] = {0};
    if (read16(bytes) > 1 || memcmp(bytes + 5, no_tables, sizeof(no_tables))) return -LINUX_EOPNOTSUPP;
    unsigned operations = bytes[4], count = read16(bytes + 2);
    size_t nodes = (HEADER_SIZE + operations * 2 + 7) & ~(size_t)7;
    size_t data = nodes + count * NODE_SIZE;
    if (!operations || !count || data > size) return -LINUX_EINVAL;
    for (unsigned i = 0; i < operations; ++i)
        if (read16(bytes + HEADER_SIZE + 2 * i) >= count) return -LINUX_EINVAL;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *node = bytes + nodes + i * NODE_SIZE;
        if (node[0] == TERMINAL) continue;
        if (node[0] != BRANCH) return -LINUX_EOPNOTSUPP;
        if (read16(node + 4) >= count || read16(node + 6) >= count) return -LINUX_EINVAL;
    }
    *profile = (DarwinSandboxProfile){bytes, size, nodes, data, operations, count};
    return 0;
}

typedef struct {
    size_t consumed;
    int matched;
} NameMatch;

// A branch tests its suffix after the pending literal. When it falls through to its sibling,
// the sibling starts from the last prefix committed by CONCAT.
static int match_name(const uint8_t *code, size_t size, const char *name, size_t length,
                      NameMatch prefix, unsigned depth) {
    if (depth >= MAX_NAME_DEPTH) return -LINUX_EOPNOTSUPP;
    NameMatch pending = prefix;
    int has_pending = 0, matched = 0;
    for (size_t i = 0; i < size;) {
        unsigned opcode = code[i++];
        if (opcode == ACCEPT) return i == size ? matched || pending.matched : -LINUX_EOPNOTSUPP;
        if (opcode == CONCAT) {
            prefix = pending;
            has_pending = 0;
            continue;
        }
        if (opcode == MATCH_END) {
            pending.matched = pending.matched && pending.consumed == length;
            has_pending = 1;
            continue;
        }
        if (opcode >= ALTERNATIVE_BASE) {
            size_t span = opcode - ALTERNATIVE_BASE + 1;
            if (span > size - i) return -LINUX_EINVAL;
            int result = match_name(code + i, span, name, length, pending, depth + 1);
            if (result < 0) return result;
            matched |= result;
            i += span;
            pending = prefix;
            has_pending = 0;
            continue;
        }
        if (has_pending || (opcode < LITERAL_BASE && opcode != LONG_LITERAL)) return -LINUX_EOPNOTSUPP;
        size_t span;
        if (opcode == LONG_LITERAL) {
            if (i == size) return -LINUX_EINVAL;
            span = 65 + code[i++];
        } else {
            span = opcode - LITERAL_BASE + 1;
        }
        if (span > size - i) return -LINUX_EINVAL;
        if (pending.matched) {
            if (span > length - pending.consumed || memcmp(code + i, name + pending.consumed, span))
                pending.matched = 0;
            else
                pending.consumed += span;
        }
        i += span;
        has_pending = 1;
    }
    return -LINUX_EINVAL;
}

static int terminal_decision(const uint8_t *node) {
    if (node[0] != TERMINAL || read16(node + 2) || read16(node + 4) || read16(node + 6))
        return -LINUX_EOPNOTSUPP;
    if (!node[1]) return 0;
    return node[1] == 1 || node[1] == 5 ? 1 : -LINUX_EOPNOTSUPP;
}

static int check_name(const DarwinSandboxProfile *profile, const uint8_t *node, const char *name, size_t length) {
    size_t offset = profile->data + read16(node + 2) * 8;
    if (offset >= profile->size || profile->size - offset < 2) return -LINUX_EINVAL;
    unsigned size = read16(profile->bytes + offset);
    if (size > profile->size - offset - 2) return -LINUX_EINVAL;
    return match_name(profile->bytes + offset + 2, size, name, length, (NameMatch){0, 1}, 0);
}

unsigned darwin_sandbox_mach_lookup_operation(unsigned schema) {
    return schema == DARWIN_SANDBOX_MACOS_25A362 ? 95 : 0;
}

int darwin_sandbox_check_mach_profile(const DarwinSandboxProfile *profile, unsigned schema) {
    enum { STORAGE_CLASS_MAP = 193 };
    unsigned lookup = darwin_sandbox_mach_lookup_operation(schema);
    if (!lookup || !profile->bytes || profile->operations != 195 || read16(profile->bytes)) return -LINUX_EOPNOTSUPP;
    for (unsigned i = 0; i < profile->operations; ++i) {
        if (i == lookup) continue;
        unsigned node = read16(profile->bytes + HEADER_SIZE + i * 2);
        int action = terminal_decision(profile->bytes + profile->nodes + node * NODE_SIZE);
        // The compiler denies this platform-only classifier by default. VMIA cannot assign
        // a vnode the storage classes produced by this mapping, so a plain deny is satisfied.
        if (i == STORAGE_CLASS_MAP && action == 1) continue;
        // Every other operation outside the installed hooks must allow unconditionally.
        if (action) return -LINUX_EOPNOTSUPP;
    }
    for (unsigned i = 0; i < profile->node_count; ++i) {
        const uint8_t *node = profile->bytes + profile->nodes + i * NODE_SIZE;
        if (node[0] == TERMINAL) {
            if (terminal_decision(node) < 0) return -LINUX_EOPNOTSUPP;
            continue;
        }
        // The compiler emits these acyclic name graphs in forward order.
        if (!darwin_sandbox_is_name_filter(node[1]) || read16(node + 4) <= i || read16(node + 6) <= i)
            return -LINUX_EOPNOTSUPP;
        int result = check_name(profile, node, "", 0);
        if (result < 0) return result;
    }
    return 0;
}

int darwin_sandbox_name_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                  unsigned filter, const char *name) {
    if (!profile->bytes || operation >= profile->operations || !darwin_sandbox_is_name_filter(filter))
        return -LINUX_EINVAL;
    unsigned index = read16(profile->bytes + HEADER_SIZE + operation * 2);
    size_t length = strlen(name);
    for (unsigned steps = 0; steps < profile->node_count; ++steps) {
        const uint8_t *node = profile->bytes + profile->nodes + index * NODE_SIZE;
        if (node[0] == TERMINAL) return terminal_decision(node);
        if (!darwin_sandbox_is_name_filter(node[1])) return -LINUX_EOPNOTSUPP;
        int match = node[1] == filter ? check_name(profile, node, name, length) : 0;
        if (match < 0) return match;
        index = read16(node + (match ? 4 : 6));
    }
    return -LINUX_EINVAL;
}
