#include "sandbox.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

enum {
    HEADER_SIZE = 16, NODE_SIZE = 8, BRANCH = 0, TERMINAL = 1,
    MATCH_END = 0x00, THROUGH_BYTE = 0x02, SEARCH_BYTE = 0x03, LONG_LITERAL = 0x04,
    NEXT_GROUP = 0x05, GROUPS = 0x06, END_GROUPS = 0x07, LONG_ALTERNATIVE = 0x08, ACCEPT = 0x0a,
    BYTE_CLASS = 0x0b, CONCAT = 0x0f, VAR_BASE = 0x10, CLASS_REPEAT = 0x80,
    LITERAL_BASE = 0x40, ALTERNATIVE_BASE = 0x80, MAX_PATTERN_DEPTH = 64,
    SYSTEM_ATTRIBUTE = 26, APPLE_INTERNAL = 0, INTERNAL_BUILD = 3, DEVELOPER_MODE = 6, PLATFORM_BINARY = 7,
    VNODE_TYPE = 29, LAST_VNODE_TYPE = 7,
    PROCESS_TARGET = 14, IOKIT_ENTRY_CLASS = 17, IOKIT_CONNECTION = 19,
    PROCESS_PATH = 39, PROCESS_ATTRIBUTE = 43, IS_PLATFORM_BINARY = 4,
    MOUNT_RELATIVE_PATH = 2, XATTR_NAME = 3, SOCKET_LOCAL = 8, SOCKET_REMOTE = 9, SOCKET_CONTROL_NAME = 10,
    SOCKET_DOMAIN = 11, SOCKET_TYPE = 12, SOCKET_PROTOCOL = 13,
    REGEX_FILTER_BIT = 0x80,
    PATH_REGEX = DARWIN_SANDBOX_PATH | REGEX_FILTER_BIT,
    MOUNT_RELATIVE_REGEX = MOUNT_RELATIVE_PATH | REGEX_FILTER_BIT,
    SANDBOX_EXTENSION = 23,
    BITMAP_SYSCALL_UNIX = 193, BITMAP_SYSCALL_MACH = 203, BITMAP_SYSCALL_MIG = 204,
    BITMAP_FCNTL = 206, BITMAP_MAC_SYSCALL = 210,
    DISABLE_CALLOUTS = 1,
};

static unsigned read16(const uint8_t *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static int read_data_string(const uint8_t *bytes, size_t size, size_t data, unsigned index,
                            const char **out, size_t *out_length) {
    size_t offset = data + (size_t)index * 8;
    if (offset > size || size - offset < 2) return -LINUX_EINVAL;
    size_t length = read16(bytes + offset);
    if (!length || length > size - offset - 2 || bytes[offset + 1 + length] ||
        memchr(bytes + offset + 2, 0, length - 1)) return -LINUX_EINVAL;
    *out = (const char *)(bytes + offset + 2);
    *out_length = length - 1;
    return 0;
}

int darwin_sandbox_profile_decode(const uint8_t *bytes, size_t size, DarwinSandboxProfile *profile) {
    *profile = (DarwinSandboxProfile){0};
    if (!bytes || size < HEADER_SIZE || size > DARWIN_SANDBOX_PROFILE_MAX) return -LINUX_EINVAL;
    // VMIA policy decisions have no callouts. The compiler's disable-callouts bit is
    // therefore already satisfied. Other headers can change the operation-table offset.
    // bytes[12..13] holds the optional telemetry/instructions table count (2 bytes per entry)
    // placed between the var table and the operation table.
    static const uint8_t no_tables[6] = {0};
    if ((read16(bytes) & ~DISABLE_CALLOUTS) || memcmp(bytes + 6, no_tables, sizeof(no_tables)) || read16(bytes + 14))
        return -LINUX_EOPNOTSUPP;
    unsigned operations = bytes[4], vars = bytes[5], count = read16(bytes + 2), instructions = read16(bytes + 12);
    size_t regex_offset = HEADER_SIZE + (size_t)vars * 2;
    size_t operations_offset = regex_offset + (size_t)instructions * 2;
    size_t nodes = (operations_offset + (size_t)operations * 2 + 7) & ~(size_t)7;
    size_t data = nodes + (size_t)count * NODE_SIZE;
    if (!operations || !count || data > size) return -LINUX_EINVAL;
    for (unsigned i = 0; i < vars; ++i) {
        const char *name;
        size_t length;
        int error = read_data_string(bytes, size, data, read16(bytes + HEADER_SIZE + 2 * i), &name, &length);
        if (error) return error;
    }
    for (unsigned i = 0; i < operations; ++i)
        if (read16(bytes + operations_offset + 2 * i) >= count) return -LINUX_EINVAL;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *node = bytes + nodes + i * NODE_SIZE;
        if (node[0] == TERMINAL) continue;
        if (node[0] != BRANCH) return -LINUX_EOPNOTSUPP;
        if (read16(node + 4) >= count || read16(node + 6) >= count) return -LINUX_EINVAL;
    }
    *profile = (DarwinSandboxProfile){
        bytes, size, regex_offset, operations_offset, nodes, data, operations, count, vars, instructions};
    return 0;
}

int darwin_sandbox_builtin_profile(const uint8_t *bytes, size_t size, const char *name,
                                   uint8_t *output, size_t *output_size) {
    enum { COLLECTION = 0x8000, RECORD_HEADER = 8, PROFILE_COUNT = 10 };
    if (!bytes || size < HEADER_SIZE || size > DARWIN_SANDBOX_PROFILE_MAX) return -LINUX_EINVAL;
    // The macOS 25A362 collection has a regex index followed by named profile records.
    // Do not treat other supplemental tables as the operation table.
    if (read16(bytes) != COLLECTION || read16(bytes + 6) || read16(bytes + 8) ||
        read16(bytes + 12) || read16(bytes + 14)) return -LINUX_EOPNOTSUPP;
    size_t operations = (size_t)bytes[4] * 2, node_bytes = (size_t)read16(bytes + 2) * NODE_SIZE;
    size_t vars = (size_t)bytes[5] * 2;
    size_t count = read16(bytes + PROFILE_COUNT);
    size_t records = HEADER_SIZE + vars;
    size_t stride = RECORD_HEADER + operations;
    size_t nodes = (records + count * stride + 7) & ~(size_t)7;
    size_t data = nodes + node_bytes;
    if (!operations || !node_bytes || !count || data > size) return -LINUX_EINVAL;
    const uint8_t *selected = NULL;
    size_t name_length = strlen(name) + 1;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *record = bytes + records + i * stride;
        size_t offset = data + (size_t)read16(record) * 8;
        if (offset > size || size - offset < 2) return -LINUX_EINVAL;
        size_t length = read16(bytes + offset);
        if (!length || length > size - offset - 2 || bytes[offset + 1 + length] ||
            memchr(bytes + offset + 2, 0, length - 1)) return -LINUX_EINVAL;
        if (length != name_length || memcmp(bytes + offset + 2, name, length)) continue;
        if (selected) return -LINUX_EINVAL;
        selected = record;
    }
    if (!selected) return -LINUX_ENOENT;
    if (!output) return 0;
    // Named records carry the policy flags in place of a standalone profile header.
    // Additional state or syscall masks need their own handling at installation.
    if ((read16(selected + 2) & ~DISABLE_CALLOUTS) || read16(selected + 4) || read16(selected + 6))
        return -LINUX_EOPNOTSUPP;
    size_t output_nodes = (HEADER_SIZE + vars + operations + 7) & ~(size_t)7;
    size_t needed = output_nodes + size - nodes;
    if (needed > *output_size) return -LINUX_E2BIG;
    memset(output, 0, output_nodes);
    memcpy(output, selected + 2, 2);
    memcpy(output + 2, bytes + 2, 4);
    memcpy(output + HEADER_SIZE, bytes + HEADER_SIZE, vars);
    memcpy(output + HEADER_SIZE + vars, selected + RECORD_HEADER, operations);
    memcpy(output + output_nodes, bytes + nodes, size - nodes);
    *output_size = needed;
    return 0;
}

typedef struct {
    size_t consumed;
    int matched;
} PatternMatch;

typedef struct {
    const uint8_t *bytes;
    size_t length;
    int case_insensitive;
    const DarwinSandboxProfile *profile;
} PatternInput;

static int is_ascii_hex(unsigned byte) {
    return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
}

static int profile_var_is_any_uuid(const DarwinSandboxProfile *profile, unsigned var) {
    if (!profile || var >= profile->vars) return 0;
    const char *name;
    size_t length;
    if (read_data_string(profile->bytes, profile->size, profile->data,
                         read16(profile->bytes + HEADER_SIZE + 2 * var), &name, &length))
        return 0;
    return length == sizeof("any_uuid") - 1 && !memcmp(name, "any_uuid", length);
}

static int match_any_uuid(const PatternInput *input, PatternMatch *match) {
    enum { UUID_LENGTH = 36 };
    if (!input->case_insensitive) return -LINUX_EOPNOTSUPP;
    if (!match->matched) return 0;
    if (input->length - match->consumed < UUID_LENGTH) {
        match->matched = 0;
        return 0;
    }
    const uint8_t *s = input->bytes + match->consumed;
    for (unsigned i = 0; i < UUID_LENGTH; ++i) {
        int dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !is_ascii_hex(s[i])) {
            match->matched = 0;
            return 0;
        }
    }
    match->consumed += UUID_LENGTH;
    return 0;
}

static unsigned ascii_lower(unsigned byte) {
    return byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte;
}

static int match_literal(const uint8_t *code, size_t size, const PatternInput *input, PatternMatch *match) {
    if (input->case_insensitive) {
        // Check the entire pattern even after a mismatch. A later branch must not turn
        // an unsupported comparison into a successful policy decision.
        for (size_t i = 0; i < size; ++i)
            if (code[i] & 0x80) return -LINUX_EOPNOTSUPP;
    }
    if (!match->matched) return 0;
    if (size > input->length - match->consumed) {
        match->matched = 0;
        return 0;
    }
    const uint8_t *start = input->bytes + match->consumed;
    if (input->case_insensitive) {
        for (size_t i = 0; i < size; ++i)
            match->matched &= ascii_lower(code[i]) == ascii_lower(start[i]);
    } else {
        match->matched = memcmp(code, start, size) == 0;
    }
    if (match->matched) match->consumed += size;
    return 0;
}

// The compiler emits case-folded bounds and can encode a negated class as several ranges.
static int byte_in_class(const uint8_t *code, unsigned byte) {
    unsigned count = (code[0] & ~CLASS_REPEAT) + 1;
    int matched = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned low = code[1 + 2 * i], high = code[2 + 2 * i];
        if (low > high) return -LINUX_EINVAL;
        matched |= byte >= low && byte <= high;
    }
    return matched;
}

typedef struct {
    unsigned opcode;
    const uint8_t *operand, *next;
} PatternInstruction;

static int pattern_instruction(const uint8_t *code, const uint8_t *end, PatternInstruction *out) {
    unsigned opcode = *code++;
    size_t size = 0;
    if (opcode >= ALTERNATIVE_BASE || opcode == LONG_ALTERNATIVE) {
        if (opcode == LONG_ALTERNATIVE) {
            if (end - code < 2) return -LINUX_EINVAL;
            size = 129 + read16(code);
            code += 2;
        } else {
            size = opcode - ALTERNATIVE_BASE + 1;
        }
        opcode = ALTERNATIVE_BASE;
    } else if (opcode >= LITERAL_BASE || opcode == LONG_LITERAL) {
        if (opcode == LONG_LITERAL) {
            if (code == end) return -LINUX_EINVAL;
            size = 65 + *code++;
        } else {
            size = opcode - LITERAL_BASE + 1;
        }
        opcode = LITERAL_BASE;
    } else if (opcode >= VAR_BASE) {
        size = 0;
    } else if (opcode == BYTE_CLASS) {
        if (code == end) return -LINUX_EINVAL;
        size = 1 + 2 * ((*code & ~CLASS_REPEAT) + 1);
    } else if (opcode == THROUGH_BYTE || opcode == SEARCH_BYTE) {
        size = 1;
    } else if (opcode != MATCH_END && opcode != CONCAT && opcode != ACCEPT &&
               opcode != NEXT_GROUP && opcode != GROUPS && opcode != END_GROUPS) {
        return -LINUX_EOPNOTSUPP;
    }
    if (size > (size_t)(end - code)) return -LINUX_EINVAL;
    *out = (PatternInstruction){opcode, code, code + size};
    return 0;
}

// A branch tests its suffix after the pending literal. When it falls through to its sibling,
// the sibling starts from the last prefix committed by CONCAT.
static int match_pattern(const uint8_t *code, const uint8_t *end, const uint8_t *group_end,
                         const PatternInput *input, PatternMatch prefix, unsigned depth) {
    if (depth >= MAX_PATTERN_DEPTH) return -LINUX_EOPNOTSUPP;
    PatternMatch pending = prefix;
    int has_pending = 0, matched = 0, ended_on_alternative = 0;
    while (code < end) {
        PatternInstruction step;
        int error = pattern_instruction(code, group_end ? group_end : end, &step);
        if (error) return error;
        unsigned opcode = step.opcode;
        code = step.next;
        // A branch in a group may skip to the next group on failure. Its local body
        // still ends where the enclosing branch's sibling starts.
        if (code > end) {
            if (opcode != ALTERNATIVE_BASE || code != group_end || step.operand >= end) return -LINUX_EINVAL;
            code = end;
        }
        ended_on_alternative = opcode == ALTERNATIVE_BASE;
        if (opcode == ACCEPT) return code == end ? matched || pending.matched : -LINUX_EOPNOTSUPP;
        if (opcode == CONCAT) {
            prefix = pending;
            has_pending = 0;
            continue;
        }
        if (opcode == MATCH_END) {
            pending.matched = pending.matched && pending.consumed == input->length;
            has_pending = 1;
            continue;
        }
        if (opcode == ALTERNATIVE_BASE) {
            int result = match_pattern(step.operand, code, group_end, input, pending, depth + 1);
            if (result < 0) return result;
            matched |= result;
            pending = prefix;
            has_pending = 0;
            continue;
        }
        if (has_pending) return -LINUX_EOPNOTSUPP;
        if (opcode == BYTE_CLASS) {
            if (step.operand[0] & CLASS_REPEAT) {
                // A literal beginning outside this class, or end-of-string (MATCH_END), makes
                // the repeat's stopping point unambiguous without backtracking.
                PatternInstruction delimiter;
                if (code == end || pattern_instruction(code, end, &delimiter)) return -LINUX_EOPNOTSUPP;
                int at_end = delimiter.opcode == MATCH_END;
                if (!at_end && (delimiter.opcode != LITERAL_BASE ||
                    byte_in_class(step.operand,
                                  input->case_insensitive ? ascii_lower(*delimiter.operand) : *delimiter.operand) != 0))
                    return -LINUX_EOPNOTSUPP;
                while (pending.matched && pending.consumed < input->length &&
                       byte_in_class(step.operand,
                                     input->case_insensitive ? ascii_lower(input->bytes[pending.consumed])
                                                             : input->bytes[pending.consumed]) == 1)
                    ++pending.consumed;
                prefix = pending;
                continue;
            }
            int available = pending.matched && pending.consumed < input->length;
            unsigned byte = available ? (input->case_insensitive ? ascii_lower(input->bytes[pending.consumed])
                                                                 : input->bytes[pending.consumed]) : 0;
            int match = byte_in_class(step.operand, byte);
            if (match < 0) return match;
            pending.matched = available && match;
            if (pending.matched) ++pending.consumed;
            error = 0;
        } else if (opcode == THROUGH_BYTE) {
            // The compiler folds a run of non-delimiter bytes followed by the delimiter
            // into one instruction. Stop at the first delimiter and consume it.
            if (!input->case_insensitive || !*step.operand || (*step.operand & 0x80))
                return -LINUX_EOPNOTSUPP;
            unsigned delimiter = ascii_lower(*step.operand);
            if (pending.matched) {
                while (pending.consumed < input->length &&
                       ascii_lower(input->bytes[pending.consumed]) != delimiter)
                    ++pending.consumed;
                pending.matched = pending.consumed < input->length;
                if (pending.matched) ++pending.consumed;
            }
        } else if (opcode == GROUPS) {
            if (!input->case_insensitive) return -LINUX_EOPNOTSUPP;
            PatternMatch base = has_pending ? pending : prefix;
            for (const uint8_t *group = code;;) {
                if (group < end && *group == END_GROUPS) return matched;
                const uint8_t *next = group;
                while (next < end && *next != NEXT_GROUP) {
                    PatternInstruction scan;
                    int scan_err = pattern_instruction(next, end, &scan);
                    if (scan_err) return scan_err;
                    next = scan.next;
                }
                int sub = match_pattern(group, next, next, input, base, depth + 1);
                if (sub < 0) return sub;
                matched |= sub;
                if (next == end) return matched;
                group = next + 1;
            }
        } else if (opcode == LITERAL_BASE) {
            error = match_literal(step.operand, (size_t)(code - step.operand), input, &pending);
        } else if (opcode >= VAR_BASE && opcode < LITERAL_BASE) {
            if (!profile_var_is_any_uuid(input->profile, opcode - VAR_BASE)) return -LINUX_EOPNOTSUPP;
            error = match_any_uuid(input, &pending);
        } else {
            return -LINUX_EOPNOTSUPP;
        }
        if (error) return error;
        has_pending = 1;
    }
    return group_end && ended_on_alternative ? matched : -LINUX_EINVAL;
}

static int match_group(const uint8_t *code, const uint8_t *end, int grouped, const PatternInput *input) {
    const uint8_t *group_end = grouped ? end : NULL;
    if (code == end) return -LINUX_EINVAL;
    if (*code != SEARCH_BYTE) return match_pattern(code, end, group_end, input, (PatternMatch){0, 1}, 0);
    if (end - code < 2) return -LINUX_EINVAL;
    if (code[1] & 0x80) return -LINUX_EOPNOTSUPP;
    // An unanchored group scans for its first byte. Each suffix evaluation has fixed
    // starting position; nested searches are not accepted by match_pattern.
    unsigned wanted = input->case_insensitive ? ascii_lower(code[1]) : code[1];
    for (size_t i = 0; i < input->length; ++i) {
        if ((input->case_insensitive ? ascii_lower(input->bytes[i]) : input->bytes[i]) != wanted) continue;
        int result = match_pattern(code + 2, end, group_end, input, (PatternMatch){i + 1, 1}, 0);
        if (result) return result;
    }
    // Validate the suffix even on paths that have no possible starting byte.
    return match_pattern(code + 2, end, group_end, input, (PatternMatch){0, 0}, 0);
}

static int match_pattern_program(const uint8_t *code, size_t size, const PatternInput *input) {
    const uint8_t *end = code + size;
    if (!size || *code != GROUPS) return match_group(code, end, 0, input);
    // Group delimiters also occur in case-sensitive XPC service lists.
    // Each literal uses the comparison mode of the enclosing filter.
    int matched = 0;
    for (const uint8_t *group = code + 1;;) {
        // Find group boundaries along the top-level skip targets, past nested alternatives.
        const uint8_t *next = group;
        while (next < end && *next != NEXT_GROUP) {
            PatternInstruction step;
            int error = pattern_instruction(next, end, &step);
            if (error) return error;
            next = step.next;
        }
        int result = match_group(group, next, 1, input);
        if (result < 0) return result;
        matched |= result;
        if (next == end) return matched;
        group = next + 1;
    }
}

static int terminal_decision(const uint8_t *node, unsigned operation) {
    enum { DENY = 1, REPORT = 4, NO_SANDBOX = 8, TELEMETRY = 0x80 };
    if (node[0] != TERMINAL || read16(node + 2) || read16(node + 4) || read16(node + 6))
        return -LINUX_EOPNOTSUPP;
    uint8_t action = node[1] & ~(uint8_t)(REPORT | TELEMETRY);
    if (!action) return 0;
    if (action == NO_SANDBOX &&
        (operation == DARWIN_SANDBOX_PROCESS_EXEC || operation == DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER))
        return DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE;
    return action == DENY ? 1 : -LINUX_EOPNOTSUPP;
}

static int check_pattern(const DarwinSandboxProfile *profile, const uint8_t *node, const PatternInput *input) {
    size_t offset = profile->data + read16(node + 2) * 8;
    if (offset >= profile->size || profile->size - offset < 2) return -LINUX_EINVAL;
    unsigned size = read16(profile->bytes + offset);
    if (size > profile->size - offset - 2) return -LINUX_EINVAL;
    PatternInput with_profile = *input;
    with_profile.profile = profile;
    return match_pattern_program(profile->bytes + offset + 2, size, &with_profile);
}

static uint8_t regex_fold(uint8_t c, int ci) {
    return (ci && c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}

static int regex_validate(const uint8_t *code, size_t len) {
    for (size_t pc = 0; pc < len;) {
        uint8_t op = code[pc];
        if (op == 0x02) {
            if (pc + 2 > len) return -LINUX_EINVAL;
            pc += 2;
        } else if (op == 0x09 || op == 0x19 || op == 0x29) {
            pc += 1;
        } else if (op == 0x15) {
            if (pc + 2 > len) return -LINUX_EINVAL;
            pc += 2;
        } else if (op == 0x0a || op == 0x2f) {
            if (pc + 3 > len || read16(code + pc + 1) >= len) return -LINUX_EINVAL;
            pc += 3;
        } else if ((op & 0x0f) == 0x0b && (op >> 4) > 0) {
            size_t step = 1 + (size_t)(op >> 4) * 2;
            if (pc + step > len) return -LINUX_EINVAL;
            pc += step;
        } else {
            return -LINUX_EOPNOTSUPP;
        }
    }
    return 0;
}

static int check_regex(const DarwinSandboxProfile *profile, const uint8_t *node, const PatternInput *input) {
    unsigned index = read16(node + 2);
    if (index >= profile->regex_count) return -LINUX_EINVAL;
    unsigned data_index = read16(profile->bytes + profile->regex_offset + (size_t)index * 2);
    size_t offset = profile->data + (size_t)data_index * 8;
    if (offset >= profile->size || profile->size - offset < 8) return -LINUX_EINVAL;
    unsigned total = read16(profile->bytes + offset);
    if (total < 6 || total > profile->size - offset - 2) return -LINUX_EINVAL;
    const uint8_t *hdr = profile->bytes + offset + 2;
    if (hdr[0] != 0 || hdr[1] != 0 || hdr[2] != 0 || hdr[3] != 3) return -LINUX_EOPNOTSUPP;
    size_t len = read16(hdr + 4);
    if (len == 0 || len + 6 > total || len > 4096) return -LINUX_EINVAL;
    const uint8_t *code = hdr + 6;
    int valid = regex_validate(code, len);
    if (valid < 0) return valid;

    uint8_t cur_buf[512], next_buf[512];
    uint8_t *cur = len <= sizeof(cur_buf) ? cur_buf : malloc(len);
    uint8_t *next = len <= sizeof(next_buf) ? next_buf : malloc(len);
    if (!cur || !next) {
        if (cur != cur_buf) free(cur);
        if (next != next_buf) free(next);
        return -LINUX_ENOMEM;
    }
    memset(cur, 0, len);
    int matched = 0;
    for (size_t pos = 0; pos <= input->length && !matched; ++pos) {
        cur[0] = 1;
        // Epsilon closure at current input position.
        int changed = 1;
        while (changed) {
            changed = 0;
            for (size_t pc = 0; pc < len; ++pc) {
                if (!cur[pc]) continue;
                uint8_t op = code[pc];
                if (op == 0x15) {
                    matched = 1;
                    break;
                } else if (op == 0x19) {
                    if (pos == 0 && pc + 1 < len && !cur[pc + 1]) { cur[pc + 1] = 1; changed = 1; }
                } else if (op == 0x29) {
                    if (pos == input->length && pc + 1 < len && !cur[pc + 1]) { cur[pc + 1] = 1; changed = 1; }
                } else if (op == 0x0a) {
                    size_t target = read16(code + pc + 1);
                    if (!cur[target]) { cur[target] = 1; changed = 1; }
                } else if (op == 0x2f) {
                    size_t target = read16(code + pc + 1);
                    if (pc + 3 < len && !cur[pc + 3]) { cur[pc + 3] = 1; changed = 1; }
                    if (!cur[target]) { cur[target] = 1; changed = 1; }
                }
            }
            if (matched) break;
        }
        if (matched || pos == input->length) break;
        memset(next, 0, len);
        uint8_t ch = regex_fold(input->bytes[pos], input->case_insensitive);
        for (size_t pc = 0; pc < len; ++pc) {
            if (!cur[pc]) continue;
            uint8_t op = code[pc];
            if (op == 0x02) {
                if (ch == regex_fold(code[pc + 1], input->case_insensitive) && pc + 2 < len)
                    next[pc + 2] = 1;
            } else if (op == 0x09) {
                if (pc + 1 < len) next[pc + 1] = 1;
            } else if ((op & 0x0f) == 0x0b && (op >> 4) > 0) {
                unsigned pairs = op >> 4;
                int hit = 0;
                for (unsigned p = 0; p < pairs; ++p) {
                    uint8_t lo = regex_fold(code[pc + 1 + p * 2], input->case_insensitive);
                    uint8_t hi = regex_fold(code[pc + 2 + p * 2], input->case_insensitive);
                    if (lo <= hi ? (ch >= lo && ch <= hi) : (ch >= lo || ch <= hi)) { hit = 1; break; }
                }
                if (hit && pc + 1 + pairs * 2 < len) next[pc + 1 + pairs * 2] = 1;
            }
        }
        memcpy(cur, next, len);
    }
    if (cur != cur_buf) free(cur);
    if (next != next_buf) free(next);
    return matched;
}

static int socket_transport_match(const DarwinSandboxProfile *profile, const uint8_t *node,
                              enum DarwinSandboxSocket socket) {
    size_t offset = profile->data + (size_t)read16(node + 2) * 8;
    if (offset > profile->size || profile->size - offset < 4) return -LINUX_EINVAL;
    // The low bits describe both IP families with an optional transport. A nonzero
    // port or host constraint needs the socket address as well as its type.
    if (read16(profile->bytes + offset + 2)) return -LINUX_EOPNOTSUPP;
    switch (read16(profile->bytes + offset)) {
    case 3: return socket == DARWIN_SANDBOX_SOCKET_TCP || socket == DARWIN_SANDBOX_SOCKET_UDP;
    case 7: return socket == DARWIN_SANDBOX_SOCKET_TCP;
    case 11: return socket == DARWIN_SANDBOX_SOCKET_UDP;
    default: return -LINUX_EOPNOTSUPP;
    }
}

unsigned darwin_sandbox_mach_operation(const char *name) {
    if (!strcmp(name, "mach-lookup")) return DARWIN_SANDBOX_MACH_LOOKUP;
    if (!strcmp(name, "mach-register")) return DARWIN_SANDBOX_MACH_REGISTER;
    return 0;
}

unsigned darwin_sandbox_shm_operation(const char *name) {
    if (!strcmp(name, "ipc-posix-shm-read-data")) return DARWIN_SANDBOX_SHM_READ;
    if (!strcmp(name, "ipc-posix-shm-write-create")) return DARWIN_SANDBOX_SHM_CREATE;
    if (!strcmp(name, "ipc-posix-shm-write-data")) return DARWIN_SANDBOX_SHM_WRITE_DATA;
    if (!strcmp(name, "ipc-posix-shm-write-unlink")) return DARWIN_SANDBOX_SHM_UNLINK;
    return 0;
}

static int container_component(const char *name, size_t length) {
    if (!length || name[0] == '.' || name[length - 1] == '.') return 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned c = ascii_lower((unsigned char)name[i]);
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '.' && c != '-' && c != '_') return 0;
    }
    return 1;
}

int darwin_sandbox_container_id(const char *path, char *identity, size_t capacity) {
    static const char users[] = "/Users/", root[] = "/private/var/root", containers[] = "/Library/Containers/";
    const char *home;
    if (!strncmp(path, users, sizeof(users) - 1)) {
        const char *user = path + sizeof(users) - 1;
        home = strchr(user, '/');
        if (!home || !container_component(user, (size_t)(home - user))) return 0;
    } else if (!strncmp(path, root, sizeof(root) - 1)) {
        home = path + sizeof(root) - 1;
    } else return 0;
    if (strncmp(home, containers, sizeof(containers) - 1)) return 0;
    const char *name = home + sizeof(containers) - 1, *end = strchr(name, '/');
    if (!end || strcmp(end, "/Data")) return 0;
    size_t length = (size_t)(end - name);
    if (length >= capacity || !container_component(name, length)) return 0;
    memcpy(identity, name, length);
    identity[length] = 0;
    return 1;
}

// Match whole path components, including alternate ASCII case on Darwin volumes.
int darwin_sandbox_path_contains(const char *directory, const char *path) {
    if (!*directory) return 0;
    if (directory[0] == '/' && !directory[1]) return path[0] == '/';
    while (*directory)
        if (ascii_lower((unsigned char)*directory++) != ascii_lower((unsigned char)*path++)) return 0;
    return !*path || *path == '/';
}

int darwin_sandbox_vault_key(const char *path, const char *label, char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE]) {
    static const char base[] = "/private/var/folders/";
    static const char prefix[] = "com.apple.rootless.storage.";
    if (strncmp(path, base, sizeof(base) - 1)) return 0;
    const char *bucket = path + sizeof(base) - 1;
    const char *end = strchr(bucket, '/');
    if (!end || end - bucket != 2) return 0;
    const char *user = strchr(end + 1, '/');
    if (!user || user == end + 1 || strncmp(user, "/0/", 3)) return 0;
    const char *leaf = user + 3;
    if (!*leaf || strchr(leaf, '/') || !strcmp(leaf, "folders") || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return 0;
    if (!label) label = leaf;
    size_t length = strlen(label);
    if (length >= DARWIN_SANDBOX_STORAGE_LABEL_SIZE || !container_component(label, length) ||
        !strcmp(label, "folders")) return 0;
    memcpy(key, prefix, sizeof(prefix) - 1);
    memcpy(key + sizeof(prefix) - 1, label, length + 1);
    return 1;
}

unsigned darwin_sandbox_path_operation(const char *name) {
    if (!strcmp(name, "file-chroot")) return DARWIN_SANDBOX_FILE_CHROOT;
    if (!strcmp(name, "file-map-executable")) return DARWIN_SANDBOX_FILE_MAP_EXECUTABLE;
    if (!strcmp(name, "file-mknod")) return DARWIN_SANDBOX_FILE_MKNOD;
    if (!strcmp(name, "file-mount")) return DARWIN_SANDBOX_FILE_MOUNT;
    if (!strcmp(name, "file-mount-update")) return DARWIN_SANDBOX_FILE_MOUNT_UPDATE;
    if (!strcmp(name, "file-unmount")) return DARWIN_SANDBOX_FILE_UNMOUNT;
    if (!strcmp(name, "file-ioctl")) return DARWIN_SANDBOX_FILE_IOCTL;
    if (!strcmp(name, "file-read-data")) return DARWIN_SANDBOX_FILE_READ_DATA;
    if (!strcmp(name, "file-read-xattr")) return DARWIN_SANDBOX_FILE_READ_XATTR;
    if (!strcmp(name, "file-write-data")) return DARWIN_SANDBOX_FILE_WRITE_DATA;
    if (!strcmp(name, "file-write-xattr")) return DARWIN_SANDBOX_FILE_WRITE_XATTR;
    if (!strcmp(name, "file-write-acl")) return DARWIN_SANDBOX_FILE_WRITE_ACL;
    if (!strcmp(name, "file-write-finderinfo")) return DARWIN_SANDBOX_FILE_WRITE_FINDERINFO;
    if (!strcmp(name, "network-bind")) return DARWIN_SANDBOX_NETWORK_BIND;
    if (!strcmp(name, "network-outbound")) return DARWIN_SANDBOX_NETWORK_OUTBOUND;
    if (!strcmp(name, "process-exec")) return DARWIN_SANDBOX_PROCESS_EXEC;
    if (!strcmp(name, "process-exec-interpreter")) return DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER;
    return 0;
}

static const uint8_t *operation_entry(const DarwinSandboxProfile *profile, unsigned operation) {
    unsigned index = read16(profile->bytes + profile->operations_offset + 2 * operation);
    return profile->bytes + profile->nodes + index * NODE_SIZE;
}

unsigned darwin_sandbox_service_operation(const char *name) {
    if (!strcmp(name, "appleevent-send")) return DARWIN_SANDBOX_APPLEEVENT_SEND;
    if (!strcmp(name, "authorization-right-obtain")) return DARWIN_SANDBOX_AUTHORIZATION_RIGHT;
    if (!strcmp(name, "darwin-notification-post")) return DARWIN_SANDBOX_NOTIFICATION_POST;
    if (!strcmp(name, "distributed-notification-post")) return DARWIN_SANDBOX_DISTRIBUTED_NOTIFICATION_POST;
    if (!strcmp(name, "job-creation")) return DARWIN_SANDBOX_JOB_CREATION;
    if (!strcmp(name, "lsopen")) return DARWIN_SANDBOX_LSOPEN;
    if (!strcmp(name, "mach-task-name")) return 103;
    if (!strcmp(name, "opendirectory-user-modify")) return DARWIN_SANDBOX_DIRECTORY_USER_MODIFY;
    if (!strcmp(name, "system-info")) return DARWIN_SANDBOX_SYSTEM_INFO;
    if (!strcmp(name, "user-preference-read")) return DARWIN_SANDBOX_PREFERENCE_READ;
    if (!strcmp(name, "managed-preference-read")) return DARWIN_SANDBOX_MANAGED_PREFERENCE_READ;
    if (!strcmp(name, "user-preference-write")) return DARWIN_SANDBOX_PREFERENCE_WRITE;
    return 0;
}

static int preference_operation(unsigned operation) {
    return operation == DARWIN_SANDBOX_PREFERENCE_READ || operation == DARWIN_SANDBOX_MANAGED_PREFERENCE_READ ||
           operation == DARWIN_SANDBOX_PREFERENCE_WRITE;
}

static int notification_operation(unsigned operation) {
    return operation == DARWIN_SANDBOX_NOTIFICATION_POST || operation == DARWIN_SANDBOX_DISTRIBUTED_NOTIFICATION_POST;
}

int darwin_sandbox_service_filter(unsigned operation, uint64_t filter) {
    if (operation == DARWIN_SANDBOX_APPLEEVENT_SEND)
        return filter == DARWIN_SANDBOX_APPLEEVENT_DESTINATION || filter == DARWIN_SANDBOX_NO_FILTER;
    if (operation == DARWIN_SANDBOX_AUTHORIZATION_RIGHT)
        return filter == DARWIN_SANDBOX_RIGHT_NAME || filter == DARWIN_SANDBOX_NO_FILTER;
    if (operation == DARWIN_SANDBOX_JOB_CREATION)
        return filter == DARWIN_SANDBOX_PATH || filter == DARWIN_SANDBOX_NO_FILTER;
    if (operation == DARWIN_SANDBOX_LSOPEN || operation == DARWIN_SANDBOX_DIRECTORY_USER_MODIFY || operation == 103)
        return filter == DARWIN_SANDBOX_NO_FILTER;
    if (preference_operation(operation))
        return filter == DARWIN_SANDBOX_PREFERENCE_DOMAIN || filter == DARWIN_SANDBOX_NO_FILTER;
    if (notification_operation(operation))
        return filter == DARWIN_SANDBOX_NOTIFICATION_NAME || filter == DARWIN_SANDBOX_NO_FILTER;
    if (operation == DARWIN_SANDBOX_SYSTEM_INFO)
        return filter == DARWIN_SANDBOX_INFO_TYPE || filter == DARWIN_SANDBOX_NO_FILTER;
    return 0;
}

// VMIA exposes a public Darwin guest without Apple-internal or developer-mode facilities.
static int static_system_attribute(const uint8_t *node) {
    if (node[1] != SYSTEM_ATTRIBUTE) return 0;
    unsigned attr = read16(node + 2);
    return attr == APPLE_INTERNAL || attr == INTERNAL_BUILD || attr == DEVELOPER_MODE;
}

static int platform_binary_attribute(const uint8_t *node) {
    return (node[1] == SYSTEM_ATTRIBUTE && read16(node + 2) == PLATFORM_BINARY) ||
           (node[1] == PROCESS_ATTRIBUTE && read16(node + 2) == IS_PLATFORM_BINARY);
}

// The 25A362 compiler emits these grouping rules into the independently
// validated operation entries. No VMIA hook dispatches on these group roots.
static int sandbox_operation_group(unsigned operation) {
    switch (operation) {
    case 0:   // default
    case 5:   // device*
    case 11:  // file*
    case 52:  // fs-snapshot*
    case 60:  // iokit*
    case 67:  // ipc*
    case 68:  // ipc-posix*
    case 69:  // ipc-posix-sem*
    case 81:  // ipc-sysv*
    case 87:  // mach*
    case 91:  // mach-host*
    case 96:  // mach-priv*
    case 100: // mach-task*
    case 109: // network*
    case 113: // nvram*
    case 118: // process*
    case 123: // process-info*
    case 134: // process-iopolicy*
    case 137: // process-legacy-codesigning*
    case 143: // process-legacy-codesigning-status*
    case 152: // socket-option*
    case 155: // syscall*
    case 162: // system*
    case 171: // system-kext*
    case 175: // system-mac*
    case 189: // user-preference*
        return 1;
    default:
        return 0;
    }
}

// A policy on a facility with no guest entry point has no action to enforce.
// Audit this list when exposing a facility through either guest ABI.
static int sandbox_unavailable_operation(unsigned operation) {
    switch (operation) {
    case 3:   // boot-arg-set
    case 7:   // device-microphone (the Darwin guest has no capture device or transport)
    case DARWIN_SANDBOX_DYNAMIC_CODE_GENERATION: // guest MAP_JIT
    case 13:  // file-clone
    case 15:  // file-issue-extension
    case 26:  // file-revoke
    case 27:  // file-search (searchfs)
    case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50: // fs-quota*
    case 51:  // fs-rename (volume labels)
    case 53:  // fs-snapshot-create
    case 54:  // fs-snapshot-delete
    case 55:  // fs-snapshot-mount
    case 56:  // fs-snapshot-revert
    case 57:  // generic-issue-extension
    case 58:  // qtn-user (process quarantine)
    case 59:  // hid-control (software event injection, distinct from reading a virtual HID report)
    case 62:  // iokit-issue-extension
    case 66:  // iokit-set-properties
    // Darwin named semaphore syscalls have no backend. Mach and SysV semaphores are separate objects.
    case 70:  // ipc-posix-sem-create
    case 71:  // ipc-posix-sem-open
    case 72:  // ipc-posix-sem-post
    case 73:  // ipc-posix-sem-unlink
    case 74:  // ipc-posix-sem-wait
    case 89:  // mach-cross-domain-lookup
    case 92:  // mach-host-exception-port-set
    case 94:  // mach-issue-extension
    case 97:  // mach-priv-host-port
    case 98:  // mach-priv-task-port
    case 102: // mach-task-inspect
    case 103: // mach-task-name
    case 104: // mach-task-read
    case 108: // necp-client-open
    case 114: // nvram-delete
    case 115: // nvram-get
    case 116: // nvram-set
    case 126: // process-info-ledger (per-process Mach ledgers)
    case 130: // process-info-pidfileportinfo (Mach fileports)
    case 138: // process-legacy-codesigning-blob-get
    case 139: // process-legacy-codesigning-cdhash-get
    case 140: // process-legacy-codesigning-entitlements-blob-get
    case 142: // process-legacy-codesigning-identity-get
    case 145: // process-legacy-codesigning-status-set
    case 146: // process-legacy-codesigning-teamid-get
    case 147: // process-legacy-codesigning-text-offset-get
    case 148: // pseudo-tty (grant of a sandbox extension for a new PTY slave)
    case 151: // socket-ioctl
    case 163: // system-acct
    case 165: // system-automount
    case 170: // system-kas-info
    case 172: // system-kext-load
    case 173: // system-kext-unload
    case 174: // system-kext-query
    case 176: // system-mac-label
    case 178: // system-memorystatus-control
    case 179: // system-necp-client-action
    case 180: // system-nfssvc
    case 181: // system-package-check (Darwin F_PATHPKG_CHECK)
    case 183: // system-reboot
    case 185: // system-set-time
    case 187: // system-suspend-resume
    case 188: // system-swap
    case 193: // storage-class-map
        return 1;
    default:
        return 0;
    }
}

int darwin_sandbox_check_guest_profile(const DarwinSandboxProfile *profile, unsigned schema) {
    enum { OPERATIONS = 195, MACH_RULE = 1, PATH_RULE = 2, CREATE_RULE = 4,
           SHM_RULE = 8, FSCTL_RULE = 16, IO_OPEN_RULE = 32, TARGET_RULE = 64, SYSCTL_RULE = 128,
           EXEC_RULE = 256, SOCKET_RULE = 512, PREFERENCE_RULE = 1024, NOTIFICATION_RULE = 2048,
           SYSTEM_INFO_RULE = 4096, IO_PROPERTY_RULE = 8192, XATTR_RULE = 16384,
           SOCKET_BIND_RULE = 32768, SOCKET_INBOUND_RULE = 65536, BITMAP_RULE = 131072,
           RIGHT_NAME_RULE = 262144, SYSTEM_SOCKET_RULE = 524288 };
    if (schema != DARWIN_SANDBOX_MACOS_25A362 || !profile->bytes || profile->operations != OPERATIONS)
        return -LINUX_EOPNOTSUPP;
    const uint32_t required[OPERATIONS] = {
        [DARWIN_SANDBOX_AUTHORIZATION_RIGHT] = RIGHT_NAME_RULE,
        [11] = PATH_RULE, // file* group
        [DARWIN_SANDBOX_FILE_CHROOT] = PATH_RULE,
        [DARWIN_SANDBOX_NOTIFICATION_POST] = NOTIFICATION_RULE,
        [DARWIN_SANDBOX_DISTRIBUTED_NOTIFICATION_POST] = NOTIFICATION_RULE,
        [DARWIN_SANDBOX_FILE_IOCTL] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_LINK] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_MAP_EXECUTABLE] = PATH_RULE,
        // Device nodes and mount updates are unavailable. Path queries for those
        // operations still evaluate the profile, including rules inherited from file-mount.
        [DARWIN_SANDBOX_FILE_MKNOD] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_MOUNT_UPDATE] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_MOUNT] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_UNMOUNT] = PATH_RULE,
        // The compiler also applies the family rule to data, metadata and xattr reads.
        // Metadata rules still require unconditional allowance.
        [DARWIN_SANDBOX_FILE_READ] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_READ_DATA] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_READ_METADATA] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_READ_XATTR] = XATTR_RULE,
        [DARWIN_SANDBOX_FILE_WRITE] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_ACL] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_FLAGS] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_UNLINK] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_CREATE] = CREATE_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_DATA] = PATH_RULE,
        // The xattr API has its own policy. The dedicated FinderInfo attribute
        // operation is queryable while setattrlist still lacks that bitmap.
        [DARWIN_SANDBOX_FILE_WRITE_FINDERINFO] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_MODE] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_OWNER] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_TIMES] = PATH_RULE,
        [DARWIN_SANDBOX_FILE_WRITE_XATTR] = XATTR_RULE,
        [DARWIN_SANDBOX_IO_GET_PROPERTIES] = IO_PROPERTY_RULE,
        // The compiler folds the IOKit open family into the user-client operation.
        [DARWIN_SANDBOX_IO_OPEN] = IO_OPEN_RULE,
        [DARWIN_SANDBOX_IO_OPEN_USER_CLIENT] = IO_OPEN_RULE,
        [DARWIN_SANDBOX_IO_OPEN_SERVICE] = IO_OPEN_RULE,
        // The compiler incorporates both family rules into each descendant operation.
        [DARWIN_SANDBOX_SHM] = SHM_RULE,
        [DARWIN_SANDBOX_SHM_READ] = SHM_RULE,
        [DARWIN_SANDBOX_SHM_WRITE] = SHM_RULE,
        [DARWIN_SANDBOX_SHM_CREATE] = SHM_RULE,
        [DARWIN_SANDBOX_SHM_WRITE_DATA] = SHM_RULE,
        [DARWIN_SANDBOX_SHM_UNLINK] = SHM_RULE,
        [DARWIN_SANDBOX_MACH_LOOKUP] = MACH_RULE,
        [DARWIN_SANDBOX_MACH_REGISTER] = MACH_RULE,
        [DARWIN_SANDBOX_SYSTEM_SOCKET] = SYSTEM_SOCKET_RULE,
        [DARWIN_SANDBOX_NETWORK_INBOUND] = SOCKET_INBOUND_RULE,
        [DARWIN_SANDBOX_NETWORK_BIND] = SOCKET_BIND_RULE,
        [DARWIN_SANDBOX_NETWORK_OUTBOUND] = SOCKET_RULE,
        [DARWIN_SANDBOX_PROCESS_EXEC] = EXEC_RULE,
        [DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER] = EXEC_RULE,
        [DARWIN_SANDBOX_SYSTEM_FSCTL] = FSCTL_RULE,
        [DARWIN_SANDBOX_SYSTEM_INFO] = SYSTEM_INFO_RULE,
        [DARWIN_SANDBOX_SIGNAL] = TARGET_RULE,
        [123] = TARGET_RULE, // process-info* group
        [DARWIN_SANDBOX_PROCESS_CODESIGNATURE] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_DIRTYCONTROL] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_LISTPIDS] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_PIDINFO] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_PIDFDINFO] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_RUSAGE] = TARGET_RULE,
        [DARWIN_SANDBOX_PROCESS_SETCONTROL] = TARGET_RULE,
        [DARWIN_SANDBOX_SYSTEM_SCHED] = TARGET_RULE,
        [DARWIN_SANDBOX_SYSCALL_UNIX] = BITMAP_RULE,
        [DARWIN_SANDBOX_SYSCALL_MACH] = BITMAP_RULE,
        [DARWIN_SANDBOX_SYSCALL_MIG] = BITMAP_RULE,
        [DARWIN_SANDBOX_SYSTEM_FCNTL] = BITMAP_RULE,
        [DARWIN_SANDBOX_SYSTEM_MAC_SYSCALL] = BITMAP_RULE,
        [DARWIN_SANDBOX_SYSCTL] = SYSCTL_RULE,
        [DARWIN_SANDBOX_SYSCTL_READ] = SYSCTL_RULE,
        [DARWIN_SANDBOX_SYSCTL_WRITE] = SYSCTL_RULE,
        // The guest preference service checks the client policy using its Mach audit token.
        [DARWIN_SANDBOX_PREFERENCE_READ] = PREFERENCE_RULE,
        [DARWIN_SANDBOX_MANAGED_PREFERENCE_READ] = PREFERENCE_RULE,
        [DARWIN_SANDBOX_PREFERENCE_WRITE] = PREFERENCE_RULE,
    };
    for (unsigned i = 0; i < profile->operations; ++i) {
        if (required[i]) continue;
        const uint8_t *entry = operation_entry(profile, i);
        for (unsigned hops = 0; hops < profile->node_count && entry[0] == BRANCH && static_system_attribute(entry); ++hops)
            entry = profile->bytes + profile->nodes + (size_t)read16(entry + 6) * NODE_SIZE;
        int action = terminal_decision(entry, i);
        if (sandbox_operation_group(i) && action >= 0) continue;
        if (sandbox_unavailable_operation(i)) continue;
        if (action >= 0 && i >= DARWIN_SANDBOX_SYSV_MSG && i <= DARWIN_SANDBOX_SYSV_SHM) continue;
        if (action >= 0 && (i == DARWIN_SANDBOX_HOST_SPECIAL_PORT_SET ||
                            i == DARWIN_SANDBOX_MACH_BOOTSTRAP ||
                            i == DARWIN_SANDBOX_DEVICE_CAMERA ||
                            i == DARWIN_SANDBOX_SETUGID || i == DARWIN_SANDBOX_PROCESS_FORK ||
                            i == DARWIN_SANDBOX_IOPOLICY_GET || i == DARWIN_SANDBOX_IOPOLICY_SET ||
                            i == DARWIN_SANDBOX_PROCESS_LISTPIDS ||
                            i == DARWIN_SANDBOX_SYSTEM_AUDIT ||
                            i == DARWIN_SANDBOX_SYSTEM_DEBUG ||
                            i == DARWIN_SANDBOX_SOCKET_OPTION_GET || i == DARWIN_SANDBOX_SOCKET_OPTION_SET ||
                            i == DARWIN_SANDBOX_CS_DER_GET || i == DARWIN_SANDBOX_CS_STATUS_GET)) continue;
        // Admit unconditional decisions for the remaining queries made by guest system services.
        if (action >= 0 && darwin_sandbox_service_filter(i, DARWIN_SANDBOX_NO_FILTER)) continue;
        // Every other operation outside the installed hooks must allow unconditionally.
        if (action) return -LINUX_EOPNOTSUPP;
    }
    // Classify each node by the hooks that can enforce its entire forward graph.
    // A path predicate inside a Mach rule cannot be treated as a name mismatch.
    uint32_t *coverage = calloc(profile->node_count, sizeof(*coverage));
    if (!coverage) return -LINUX_ENOMEM;
    for (unsigned i = profile->node_count; i-- > 0;) {
        const uint8_t *node = profile->bytes + profile->nodes + i * NODE_SIZE;
        if (node[0] == TERMINAL) {
            int action = terminal_decision(node, DARWIN_SANDBOX_PROCESS_EXEC);
            if (action == DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE) coverage[i] = EXEC_RULE;
            else if (action >= 0)
                coverage[i] = MACH_RULE | PATH_RULE | CREATE_RULE | SHM_RULE | FSCTL_RULE | IO_OPEN_RULE |
                              TARGET_RULE | SYSCTL_RULE | EXEC_RULE | SOCKET_RULE | PREFERENCE_RULE |
                              NOTIFICATION_RULE | SYSTEM_INFO_RULE | IO_PROPERTY_RULE | XATTR_RULE |
                              SOCKET_BIND_RULE | SOCKET_INBOUND_RULE | BITMAP_RULE | RIGHT_NAME_RULE | SYSTEM_SOCKET_RULE;
            continue;
        }
        unsigned yes = read16(node + 4), no = read16(node + 6);
        if (yes <= i || no <= i) continue;
        if (static_system_attribute(node)) {
            coverage[i] = coverage[no];
            continue;
        }
        if (node[1] == SYSTEM_ATTRIBUTE && read16(node + 2) == PLATFORM_BINARY) {
            coverage[i] = coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == SANDBOX_EXTENSION) {
            // Container grants guard registered directories separately. Generic profile extensions remain unsupported.
            coverage[i] = (PATH_RULE | CREATE_RULE | XATTR_RULE) & coverage[no];
            continue;
        }
        if (node[1] == BITMAP_SYSCALL_UNIX || node[1] == BITMAP_SYSCALL_MACH ||
            node[1] == BITMAP_SYSCALL_MIG || node[1] == BITMAP_FCNTL || node[1] == BITMAP_MAC_SYSCALL) {
            size_t offset = profile->data + (size_t)read16(node + 2) * 8;
            if (offset <= profile->size && profile->size - offset >= 4 &&
                read16(profile->bytes + offset) == 1 &&
                (size_t)read16(profile->bytes + offset + 2) <= profile->size - offset - 4)
                coverage[i] = BITMAP_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == VNODE_TYPE) {
            unsigned type = read16(node + 2);
            if (type && type <= LAST_VNODE_TYPE)
                coverage[i] = (PATH_RULE | CREATE_RULE | XATTR_RULE) & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == PROCESS_TARGET) {
            unsigned target = read16(node + 2);
            if (target == DARWIN_SANDBOX_TARGET_SELF || target == DARWIN_SANDBOX_TARGET_CHILD)
                coverage[i] = TARGET_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == PROCESS_ATTRIBUTE) {
            if (read16(node + 2) == IS_PLATFORM_BINARY) coverage[i] = MACH_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == DARWIN_SANDBOX_FSCTL_COMMAND) {
            coverage[i] = FSCTL_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == XATTR_NAME) {
            // Family rules can contain an xattr predicate even when no name applies.
            coverage[i] = (PATH_RULE | CREATE_RULE) & coverage[no];
            const PatternInput empty = {.bytes = (const uint8_t *)""};
            if (check_pattern(profile, node, &empty) >= 0)
                coverage[i] |= XATTR_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == SOCKET_DOMAIN || node[1] == SOCKET_TYPE || node[1] == SOCKET_PROTOCOL) {
            coverage[i] = SYSTEM_SOCKET_RULE & coverage[yes] & coverage[no];
            continue;
        }
        if (node[1] == SOCKET_LOCAL || node[1] == SOCKET_REMOTE) {
            unsigned rule = node[1] == SOCKET_REMOTE ? SOCKET_RULE : SOCKET_BIND_RULE | SOCKET_INBOUND_RULE;
            if (socket_transport_match(profile, node, DARWIN_SANDBOX_SOCKET_OTHER) >= 0)
                coverage[i] = rule & coverage[yes] & coverage[no];
            continue;
        }
        int path = node[1] == DARWIN_SANDBOX_PATH || node[1] == PATH_REGEX;
        int process_path = node[1] == PROCESS_PATH;
        int mount_path = node[1] == MOUNT_RELATIVE_PATH || node[1] == MOUNT_RELATIVE_REGEX;
        int domain = node[1] == DARWIN_SANDBOX_PREFERENCE_DOMAIN;
        unsigned rule = 0;
        if (path) rule = PATH_RULE | CREATE_RULE | EXEC_RULE | SOCKET_RULE | SOCKET_BIND_RULE | XATTR_RULE;
        else if (mount_path) rule = PATH_RULE | CREATE_RULE | EXEC_RULE | XATTR_RULE;
        else if (process_path) rule = EXEC_RULE;
        else if (domain) rule = PREFERENCE_RULE;
        else if (node[1] == DARWIN_SANDBOX_RIGHT_NAME) rule = RIGHT_NAME_RULE;
        else if (node[1] == DARWIN_SANDBOX_NOTIFICATION_NAME) rule = NOTIFICATION_RULE;
        else if (node[1] == DARWIN_SANDBOX_INFO_TYPE) rule = SYSTEM_INFO_RULE;
        else if (node[1] == SOCKET_CONTROL_NAME) rule = SOCKET_RULE | SOCKET_BIND_RULE;
        else if (node[1] == DARWIN_SANDBOX_POSIX_NAME) rule = SHM_RULE;
        else if (node[1] == DARWIN_SANDBOX_IOKIT_PROPERTY) rule = IO_PROPERTY_RULE;
        else if (node[1] == IOKIT_ENTRY_CLASS || node[1] == IOKIT_CONNECTION) rule = IO_OPEN_RULE;
        else if (node[1] == DARWIN_SANDBOX_SYSCTL_NAME) rule = SYSCTL_RULE;
        else if (darwin_sandbox_is_name_filter(node[1])) rule = MACH_RULE;
        const PatternInput empty = {.bytes = (const uint8_t *)"", .case_insensitive = path || mount_path || domain || process_path};
        int ok = (node[1] & REGEX_FILTER_BIT) ? check_regex(profile, node, &empty) : check_pattern(profile, node, &empty);
        if (rule && ok >= 0) coverage[i] = rule & coverage[yes] & coverage[no];
    }
    int result = 0;
    for (unsigned i = 0; i < profile->operations; ++i) {
        unsigned node = read16(profile->bytes + profile->operations_offset + i * 2);
        if ((coverage[node] & required[i]) != required[i]) {
            result = -LINUX_EOPNOTSUPP;
            break;
        }
    }
    free(coverage);
    return result;
}

static int matches_iokit_classes(const DarwinSandboxProfile *profile, const uint8_t *node,
                                const char *const *classes) {
    for (; *classes; ++classes) {
        const PatternInput input = {(const uint8_t *)*classes, strlen(*classes), 0, NULL};
        int result = check_pattern(profile, node, &input);
        if (result) return result;
    }
    return 0;
}

typedef struct {
    const DarwinSandboxFile *file;
    const char *subject_path;
} PathMatchContext;

static int path_input(const char *path, PatternInput *input) {
    if (*path != '/') return -LINUX_EINVAL;
    *input = (PatternInput){(const uint8_t *)path, strlen(path), 1, NULL};
    for (size_t i = 0; i < input->length; ++i)
        if (input->bytes[i] & 0x80) return -LINUX_EOPNOTSUPP;
    return 0;
}

static int sandbox_pattern_decision(const DarwinSandboxProfile *profile, unsigned operation, unsigned filter,
                                    const PatternInput *input, unsigned selector, const DarwinSandboxIOClient *client,
                                    const PathMatchContext *context, enum DarwinSandboxPlatform platform) {
    if (!profile->bytes || operation >= profile->operations) return -LINUX_EINVAL;
    const int socket_address = operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_OUTBOUND;
    unsigned index = read16(profile->bytes + profile->operations_offset + operation * 2);
    for (unsigned steps = 0; steps < profile->node_count; ++steps) {
        const uint8_t *node = profile->bytes + profile->nodes + index * NODE_SIZE;
        if (node[0] == TERMINAL) return terminal_decision(node, operation);
        int match;
        if (static_system_attribute(node) || node[1] == SANDBOX_EXTENSION) {
            match = 0;
        } else if (platform_binary_attribute(node)) {
            if (node[1] == PROCESS_ATTRIBUTE &&
                operation != DARWIN_SANDBOX_MACH_LOOKUP && operation != DARWIN_SANDBOX_MACH_REGISTER)
                return -LINUX_EOPNOTSUPP;
            if (platform == DARWIN_SANDBOX_PLATFORM_UNKNOWN) return -LINUX_EOPNOTSUPP;
            match = platform == DARWIN_SANDBOX_PLATFORM;
        } else if (node[1] == XATTR_NAME && filter == DARWIN_SANDBOX_PATH) {
            const char *xattr = context && context->file ? context->file->xattr : NULL;
            const PatternInput name = {.bytes = (const uint8_t *)xattr, .length = xattr ? strlen(xattr) : 0};
            match = xattr ? check_pattern(profile, node, &name) : 0;
        } else if (client) {
            if (node[1] != IOKIT_ENTRY_CLASS && node[1] != IOKIT_CONNECTION) return -LINUX_EOPNOTSUPP;
            match = matches_iokit_classes(profile, node, client->client_classes);
            if (!match && node[1] == IOKIT_CONNECTION)
                match = matches_iokit_classes(profile, node, client->service_classes);
        } else if (filter == DARWIN_SANDBOX_FSCTL_COMMAND || filter == PROCESS_TARGET) {
            if (node[1] != filter) return -LINUX_EOPNOTSUPP;
            unsigned operand = read16(node + 2);
            if (filter == PROCESS_TARGET && operand != DARWIN_SANDBOX_TARGET_SELF &&
                operand != DARWIN_SANDBOX_TARGET_CHILD) return -LINUX_EOPNOTSUPP;
            match = operand == selector;
        } else if (operation == DARWIN_SANDBOX_SYSTEM_SOCKET) {
            // The netlink adapter does not carry an original Darwin socket tuple.
            // An unconditional decision is usable, a conditional request is denied.
            return 1;
        } else if (socket_address && node[1] == SOCKET_CONTROL_NAME) {
            // No guest socket family exposes Darwin kernel-control endpoints.
            match = 0;
        } else if (((operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_INBOUND) &&
                    node[1] == SOCKET_LOCAL) || (operation == DARWIN_SANDBOX_NETWORK_OUTBOUND && node[1] == SOCKET_REMOTE)) {
            match = socket_transport_match(profile, node, selector);
        } else if (!input && socket_address && (node[1] == DARWIN_SANDBOX_PATH || node[1] == PATH_REGEX)) {
            match = 0; // This endpoint has no filesystem name.
        } else if (!input && preference_operation(operation) && node[1] == DARWIN_SANDBOX_PREFERENCE_DOMAIN) {
            match = 0;
        } else if (!input && notification_operation(operation) && node[1] == DARWIN_SANDBOX_NOTIFICATION_NAME) {
            match = 0;
        } else if (!input && operation == DARWIN_SANDBOX_SYSTEM_INFO && node[1] == DARWIN_SANDBOX_INFO_TYPE) {
            match = 0;
        } else if (!input) {
            return 1; // A path or vnode is still needed for this operation.
        } else if ((node[1] == MOUNT_RELATIVE_PATH || node[1] == MOUNT_RELATIVE_REGEX) &&
                   filter == DARWIN_SANDBOX_PATH && !socket_address) {
            if (!context || !context->file || !context->file->mount_path) return -LINUX_EOPNOTSUPP;
            PatternInput relative;
            match = path_input(context->file->mount_path, &relative);
            if (!match)
                match = node[1] == MOUNT_RELATIVE_REGEX ? check_regex(profile, node, &relative)
                                                        : check_pattern(profile, node, &relative);
        } else if (node[1] == PATH_REGEX && filter == DARWIN_SANDBOX_PATH) {
            match = check_regex(profile, node, input);
        } else if (node[1] == PROCESS_PATH &&
                   (operation == DARWIN_SANDBOX_PROCESS_EXEC || operation == DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER)) {
            if (!context || !context->subject_path) return -LINUX_EOPNOTSUPP;
            PatternInput subject;
            match = path_input(context->subject_path, &subject);
            if (!match) match = check_pattern(profile, node, &subject);
        } else if (node[1] == VNODE_TYPE && filter == DARWIN_SANDBOX_PATH && !socket_address && selector) {
            unsigned type = read16(node + 2);
            if (!type || type > LAST_VNODE_TYPE) return -LINUX_EOPNOTSUPP;
            match = type == selector;
        } else {
            if (filter == DARWIN_SANDBOX_PATH || filter == DARWIN_SANDBOX_POSIX_NAME ||
                filter == DARWIN_SANDBOX_SYSCTL_NAME || filter == DARWIN_SANDBOX_PREFERENCE_DOMAIN ||
                filter == DARWIN_SANDBOX_NOTIFICATION_NAME || filter == DARWIN_SANDBOX_INFO_TYPE ||
                filter == DARWIN_SANDBOX_IOKIT_PROPERTY) {
                if (node[1] != filter) return -LINUX_EOPNOTSUPP;
            } else if (!darwin_sandbox_is_name_filter(node[1])) {
                return -LINUX_EOPNOTSUPP;
            }
            match = node[1] == filter ? check_pattern(profile, node, input) : 0;
        }
        if (match < 0) return match;
        index = read16(node + (match ? 4 : 6));
    }
    return -LINUX_EINVAL;
}

int darwin_sandbox_fsctl_decision(const DarwinSandboxProfile *profile, uint32_t command) {
    // The compiler retains the command group and number, independent of size or direction.
    return sandbox_pattern_decision(profile, DARWIN_SANDBOX_SYSTEM_FSCTL, DARWIN_SANDBOX_FSCTL_COMMAND,
                                    NULL, command & 0xffffu, NULL, NULL, DARWIN_SANDBOX_NONPLATFORM);
}

int darwin_sandbox_target_decision(const DarwinSandboxProfile *profile, unsigned operation, unsigned target) {
    return sandbox_pattern_decision(profile, operation, PROCESS_TARGET, NULL, target, NULL, NULL,
                                    DARWIN_SANDBOX_NONPLATFORM);
}

int darwin_sandbox_iokit_open_decision(const DarwinSandboxProfile *profile, const DarwinSandboxIOClient *client,
                                       enum DarwinSandboxPlatform platform) {
    return sandbox_pattern_decision(profile, DARWIN_SANDBOX_IO_OPEN_USER_CLIENT, 0, NULL, 0, client, NULL, platform);
}

static int name_decision_for(const DarwinSandboxProfile *profile, unsigned operation,
                             unsigned filter, const char *name, enum DarwinSandboxPlatform platform) {
    const int property = operation == DARWIN_SANDBOX_IO_GET_PROPERTIES && filter == DARWIN_SANDBOX_IOKIT_PROPERTY;
    if (filter != DARWIN_SANDBOX_NO_FILTER && filter != DARWIN_SANDBOX_POSIX_NAME && !property &&
        filter != DARWIN_SANDBOX_SYSCTL_NAME && !darwin_sandbox_is_name_filter(filter) &&
        !darwin_sandbox_service_filter(operation, filter)) return -LINUX_EINVAL;
    if (filter == DARWIN_SANDBOX_NO_FILTER &&
        (preference_operation(operation) || notification_operation(operation) || operation == DARWIN_SANDBOX_SYSTEM_INFO))
        return sandbox_pattern_decision(profile, operation, filter, NULL, 0, NULL, NULL, platform);
    const int domain = filter == DARWIN_SANDBOX_PREFERENCE_DOMAIN;
    const PatternInput input = {(const uint8_t *)name, strlen(name), domain, NULL};
    if (domain) {
        for (size_t i = 0; i < input.length; ++i)
            if (input.bytes[i] & 0x80) return -LINUX_EOPNOTSUPP;
    }
    return sandbox_pattern_decision(profile, operation, filter, &input, 0, NULL, NULL, platform);
}

int darwin_sandbox_name_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                 unsigned filter, const char *name) {
    return name_decision_for(profile, operation, filter, name, DARWIN_SANDBOX_NONPLATFORM);
}

int darwin_sandbox_mach_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                unsigned filter, const char *name, enum DarwinSandboxPlatform platform) {
    if (operation != DARWIN_SANDBOX_MACH_LOOKUP && operation != DARWIN_SANDBOX_MACH_REGISTER)
        return -LINUX_EINVAL;
    if (filter != DARWIN_SANDBOX_NO_FILTER && !darwin_sandbox_is_name_filter(filter)) return -LINUX_EINVAL;
    const PatternInput input = {(const uint8_t *)name, strlen(name), 0, NULL};
    int direct = sandbox_pattern_decision(profile, operation, filter, &input, 0, NULL, NULL, platform);
    if (platform != DARWIN_SANDBOX_PLATFORM_UNKNOWN || direct != -LINUX_EOPNOTSUPP) return direct;

    // With no platform evidence, use a decision only if it holds for either identity.
    // In particular, an inverse platform test cannot become an allowance by default.
    int ordinary = sandbox_pattern_decision(profile, operation, filter, &input, 0, NULL, NULL,
                                            DARWIN_SANDBOX_NONPLATFORM);
    if (ordinary < 0) return ordinary;
    int apple = sandbox_pattern_decision(profile, operation, filter, &input, 0, NULL, NULL,
                                         DARWIN_SANDBOX_PLATFORM);
    if (apple < 0) return apple;
    return apple == ordinary ? apple : -LINUX_EOPNOTSUPP;
}

int darwin_sandbox_query_decision(const uint8_t *bytes, size_t size, enum DarwinSandboxPlatform platform,
                                  unsigned operation, unsigned filter, const char *argument, const char *mount_path) {
    if (!argument) return size != 0;
    int mach = operation == DARWIN_SANDBOX_MACH_LOOKUP || operation == DARWIN_SANDBOX_MACH_REGISTER;
    if (!size) {
        // Only recognized path operations arrive with a VFS-resolved guest and mount path.
        // A sandbox query reports policy restrictions. Opening the file still checks access.
        if (filter == DARWIN_SANDBOX_PATH && mount_path && *argument == '/') return 0;
        return mach || darwin_sandbox_service_filter(operation, filter) ? 0 : -LINUX_ENOSYS;
    }
    DarwinSandboxProfile profile;
    int result = darwin_sandbox_profile_decode(bytes, size, &profile);
    if (!result) {
        if (mach) result = darwin_sandbox_mach_decision(&profile, operation, filter, argument, platform);
        else if (filter == DARWIN_SANDBOX_PATH) {
            const DarwinSandboxFile file = {.path = argument, .mount_path = mount_path};
            result = darwin_sandbox_file_decision(&profile, operation, &file);
        } else {
            enum DarwinSandboxPlatform query_plat =
                platform != DARWIN_SANDBOX_PLATFORM_UNKNOWN ? platform : DARWIN_SANDBOX_NONPLATFORM;
            result = name_decision_for(&profile, operation, filter, argument, query_plat);
        }
    }
    if (result == DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE) return 0;
    return result < 0 ? 1 : result;
}

static int path_decision(const DarwinSandboxProfile *profile, unsigned operation,
                         const char *path, unsigned selector, const PathMatchContext *context) {
    if (!profile->bytes || operation >= profile->operations) return -LINUX_EINVAL;
    const uint8_t *entry = operation_entry(profile, operation);
    if (entry[0] == TERMINAL) return terminal_decision(entry, operation);
    PatternInput input;
    int error = path ? path_input(path, &input) : 0;
    if (error) return error;
    return sandbox_pattern_decision(profile, operation, DARWIN_SANDBOX_PATH, path ? &input : NULL,
                                    selector, NULL, context, DARWIN_SANDBOX_NONPLATFORM);
}

int darwin_sandbox_path_decision(const DarwinSandboxProfile *profile, unsigned operation, const char *path) {
    return path_decision(profile, operation, path, 0, NULL);
}

int darwin_sandbox_socket_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                   const char *path, enum DarwinSandboxSocket socket) {
    return path_decision(profile, operation, path, socket, NULL);
}

int darwin_sandbox_exec_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                 const DarwinSandboxFile *file, const char *subject_path) {
    const PathMatchContext context = {.file = file, .subject_path = subject_path};
    return path_decision(profile, operation, file ? file->path : NULL, 0, &context);
}

int darwin_sandbox_file_decision(const DarwinSandboxProfile *profile, unsigned operation, const DarwinSandboxFile *file) {
    const PathMatchContext context = {.file = file};
    const char *path = file ? file->path : NULL;
    uint32_t mode = file ? file->mode : 0;
    static const uint8_t vnode_types[16] = {
        [010] = 1, [004] = 2, [006] = 3, [002] = 4, [012] = 5, [014] = 6, [001] = 7,
    };
    unsigned type = vnode_types[(mode >> 12) & 017];
    if (mode && !type) return -LINUX_EINVAL;
    if (type || !path) return path_decision(profile, operation, path, type, &context);

    for (type = 1; type <= LAST_VNODE_TYPE; ++type) {
        int result = path_decision(profile, operation, path, type, &context);
        if (result) return result;
    }
    return 0;
}

int darwin_sandbox_bitmap_decision(const DarwinSandboxProfile *profile, unsigned operation, uint64_t value) {
    if (!profile->bytes || operation >= profile->operations) return -LINUX_EINVAL;
    unsigned index = read16(profile->bytes + profile->operations_offset + operation * 2);
    for (unsigned steps = 0; steps < profile->node_count; ++steps) {
        const uint8_t *node = profile->bytes + profile->nodes + index * NODE_SIZE;
        if (node[0] == TERMINAL) return terminal_decision(node, operation);
        int match;
        if (static_system_attribute(node)) {
            match = 0;
        } else if (node[1] == BITMAP_SYSCALL_UNIX || node[1] == BITMAP_SYSCALL_MACH ||
                   node[1] == BITMAP_SYSCALL_MIG || node[1] == BITMAP_FCNTL ||
                   node[1] == BITMAP_MAC_SYSCALL) {
            size_t offset = profile->data + (size_t)read16(node + 2) * 8;
            if (offset > profile->size || profile->size - offset < 4) return -LINUX_EINVAL;
            if (read16(profile->bytes + offset) != 1) return -LINUX_EOPNOTSUPP;
            size_t length = read16(profile->bytes + offset + 2);
            if (length > profile->size - offset - 4) return -LINUX_EINVAL;
            match = value < (uint64_t)length * 8 &&
                    ((profile->bytes[offset + 4 + (size_t)(value >> 3)] >> (value & 7)) & 1u) != 0;
        } else {
            return -LINUX_EOPNOTSUPP;
        }
        index = read16(node + (match ? 4 : 6));
    }
    return -LINUX_EOPNOTSUPP;
}
