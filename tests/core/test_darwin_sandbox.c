#include "abi/darwin/sandbox.h"
#include "core/errno_map.h"
#include "check.h"

#include <string.h>

// A single operation with a global-name predicate, an allow node and a deny node.
// The name program has a shared prefix and two alternatives. The first is exact, the second a prefix.
static const uint8_t bytecode[] = {
    0, 0, 3, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 6, 0, 0, 1, 0, 2, 0,
    1, 0, 0, 0, 0, 0, 0, 0,
    1, 5, 0, 0, 0, 0, 0, 0,
    16, 0, 0x43, 's', 'v', 'c', '.', 0x0f, 0x40, 'a', 0x82, 0x00, 0x0f, 0x0a,
    0x40, 'b', 0x0f, 0x0a,
};

static int decision(const DarwinSandboxProfile *profile, const char *name) {
    return darwin_sandbox_name_decision(profile, 0, DARWIN_SANDBOX_NAME_GLOBAL, name);
}

static void check_admission(void) {
    enum { NODE_OFFSET = 408, FILE_CREATE = 32, FILE_DATA = 33, FILE_FLAGS = 35, FILE_UNLINK = 40, MACH_LOOKUP = 95,
           MACH_REGISTER = 99,
           STORAGE_CLASS_MAP = 193 };
    uint8_t bytes[NODE_OFFSET + sizeof(bytecode) - 24] = {0};
    memcpy(bytes, bytecode, 16);
    bytes[4] = 195;
    for (unsigned i = 0; i < 195; ++i) bytes[16 + 2 * i] = 1;
    bytes[16 + 2 * MACH_LOOKUP] = 0;
    bytes[16 + 2 * STORAGE_CLASS_MAP] = 2;
    memcpy(bytes + NODE_OFFSET, bytecode + 24, sizeof(bytecode) - 24);
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, 0), -LINUX_EOPNOTSUPP);
    bytes[0] = 1; // disable-callouts
    bytes[16 + 2 * MACH_REGISTER] = 0;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, MACH_REGISTER, DARWIN_SANDBOX_NO_FILTER, ""), 1);
    bytes[16 + 2 * MACH_REGISTER] = 1;
    bytes[16] = 2; // another operation is restricted
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16] = 1;
    bytes[16 + 2 * STORAGE_CLASS_MAP] = 0; // a conditional classifier is unsupported
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * STORAGE_CLASS_MAP] = 2;
    bytes[NODE_OFFSET + 4] = 0; // loop on the matched edge
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[NODE_OFFSET + 4] = 1;
    bytes[NODE_OFFSET + 1] = DARWIN_SANDBOX_PATH;
    bytes[16 + 2 * FILE_FLAGS] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * MACH_LOOKUP] = 1;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * FILE_FLAGS] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_MAP_EXECUTABLE] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_MAP_EXECUTABLE] = 1;
    bytes[16 + 2 * FILE_DATA] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * FILE_DATA] = 1;
    bytes[16 + 2 * FILE_UNLINK] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[NODE_OFFSET + 1] = DARWIN_SANDBOX_NAME_GLOBAL;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);

    // The real compiler uses filter 29 with argument 1 for a regular vnode.
    bytes[NODE_OFFSET + 1] = 29;
    bytes[NODE_OFFSET + 2] = 1;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * FILE_UNLINK] = 1;
    bytes[16 + 2 * FILE_CREATE] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_create_decision(&profile, "/test", 0100600), 0);
    CHECK_EQ(darwin_sandbox_create_decision(&profile, "/test", 0040700), 1);
    CHECK_EQ(darwin_sandbox_create_decision(&profile, "/test", 0), 1);
    bytes[NODE_OFFSET + 2] = 8;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
}

static void check_path(void) {
    // The native compiler emits this program for (subpath "/test").
    uint8_t bytes[] = {
        0, 0, 3, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        0, DARWIN_SANDBOX_PATH, 0, 0, 1, 0, 2, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
        14, 0, 0x44, '/', 't', 'e', 's', 't', 0x0f, 0x40, '/', 0x80, 0x0a, 0, 0x0f, 0x0a,
    };
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/TEST/child"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test-other"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, NULL), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "test"), -LINUX_EINVAL);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test/\xc3\xa9"), -LINUX_EOPNOTSUPP);
    CHECK_EQ(decision(&profile, "test"), -LINUX_EOPNOTSUPP);
    bytes[25] = 26; // An operation needs unavailable system state.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test"), -LINUX_EOPNOTSUPP);
}

int main(void) {
    check_admission();
    check_path();
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytecode, sizeof(bytecode), &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), 0);
    CHECK_EQ(decision(&profile, "svc.ab"), 1);
    CHECK_EQ(decision(&profile, "svc.b"), 0);
    CHECK_EQ(decision(&profile, "svc.b.more"), 0);
    CHECK_EQ(decision(&profile, "svc.c"), 1);
    CHECK_EQ(decision(&profile, "other.b"), 1);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, 0, DARWIN_SANDBOX_NAME_XPC, "svc.a"), 1);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, 1, DARWIN_SANDBOX_NAME_GLOBAL, "svc.a"), -LINUX_EINVAL);
    CHECK_EQ(darwin_sandbox_profile_decode(bytecode, 47, &profile), -LINUX_EINVAL);
    CHECK_EQ(darwin_sandbox_profile_decode(bytecode, sizeof(bytecode) - 1, &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), -LINUX_EINVAL);

    uint8_t malformed[sizeof(bytecode)];
    memcpy(malformed, bytecode, sizeof(malformed));
    malformed[16] = 3;
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), -LINUX_EINVAL);
    malformed[16] = 0;
    malformed[28] = 3;
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), -LINUX_EINVAL);
    malformed[28] = 0; // cycle on the matching branch
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), -LINUX_EINVAL);
    malformed[25] = 43; // requires a process attribute
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), -LINUX_EOPNOTSUPP);
    malformed[5] = 1; // supplemental table changes the format
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), -LINUX_EOPNOTSUPP);
    return check_result();
}
