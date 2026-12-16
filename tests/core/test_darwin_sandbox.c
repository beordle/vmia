#include "abi/darwin/sandbox.h"
#include "core/linux_errno.h"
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

static void check_builtin(void) {
    // Two records share the same nodes. Only the first applies the name predicate.
    enum { ROOTS = 18, RECORD_BYTES = 10, NODES = 40, DATA = NODES + 24,
           SIZE = DATA + 16 + sizeof(bytecode) - 48 };
    uint8_t collection[SIZE] = {
        [1] = 0x80, [2] = 3, [4] = 1, [5] = 1, [10] = 2,
        [ROOTS + RECORD_BYTES] = 1, [ROOTS + RECORD_BYTES + 8] = 2,
        [DATA] = 4, [DATA + 2] = 'o', [DATA + 3] = 'n', [DATA + 4] = 'e',
        [DATA + 8] = 4, [DATA + 10] = 't', [DATA + 11] = 'w', [DATA + 12] = 'o',
    };
    memcpy(collection + NODES, bytecode + 24, 24);
    collection[NODES + 2] = 2; // The pattern is after the two names.
    memcpy(collection + DATA + 16, bytecode + 48, sizeof(bytecode) - 48);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", NULL, NULL), 0);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "on", NULL, NULL), -LINUX_ENOENT);
    uint8_t output[SIZE];
    size_t size = 16;
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", output, &size), -LINUX_E2BIG);
    size = sizeof(output);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", output, &size), 0);
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(output, size, &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), 0);
    CHECK_EQ(decision(&profile, "svc.c"), 1);
    size = sizeof(output);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "two", output, &size), 0);
    CHECK_EQ(darwin_sandbox_profile_decode(output, size, &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), 1);
    collection[ROOTS + 2] = 1; // Preserve the compiler's disable-callouts flag.
    size = sizeof(output);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", output, &size), 0);
    CHECK_EQ(output[0], 1);
    collection[ROOTS + 2] = 2; // Unknown record flags do not hide an existing name.
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", NULL, NULL), 0);
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", output, &size), -LINUX_EOPNOTSUPP);
    collection[ROOTS + RECORD_BYTES] = 0; // Duplicate name.
    CHECK_EQ(darwin_sandbox_builtin_profile(collection, SIZE, "one", NULL, NULL), -LINUX_EINVAL);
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
    bytes[16] = 2; // the default record never substitutes for an operation root
    bytes[16 + 2 * DARWIN_SANDBOX_DYNAMIC_CODE_GENERATION] = 2; // guest MAP_JIT is unavailable
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * 11] = 2; // file* has independent entries for its concrete operations
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_CHROOT] = 2;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, DARWIN_SANDBOX_FILE_CHROOT, "/test"), 1);
    // A resolved path has no sandbox restriction until the target installs a profile.
    unsigned read_data = darwin_sandbox_path_operation("file-read-data");
    CHECK_EQ(read_data, DARWIN_SANDBOX_FILE_READ_DATA);
    CHECK_EQ(darwin_sandbox_query_decision(NULL, 0, DARWIN_SANDBOX_PLATFORM_UNKNOWN,
        read_data, DARWIN_SANDBOX_PATH, "/test", "/test"), 0);
    CHECK_EQ(darwin_sandbox_query_decision(NULL, 0, DARWIN_SANDBOX_PLATFORM_UNKNOWN,
        read_data, DARWIN_SANDBOX_NO_FILTER, "", NULL), -LINUX_ENOSYS);
    CHECK_EQ(darwin_sandbox_query_decision(bytes, sizeof(bytes), DARWIN_SANDBOX_PLATFORM_UNKNOWN,
        read_data, DARWIN_SANDBOX_PATH, "/test", "/test"), 0);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_READ_DATA] = 2;
    CHECK_EQ(darwin_sandbox_query_decision(bytes, sizeof(bytes), DARWIN_SANDBOX_PLATFORM_UNKNOWN,
        read_data, DARWIN_SANDBOX_PATH, "/test", "/test"), 1);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_READ_DATA] = 1;
    bytes[16 + 2 * 27] = 2; // The guest has no searchfs syscall.
    bytes[16 + 2 * DARWIN_SANDBOX_SYSV_MSG] = 2;
    bytes[16 + 2 * DARWIN_SANDBOX_SYSV_SEM] = 2;
    bytes[16 + 2 * DARWIN_SANDBOX_SYSV_SHM] = 2;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * DARWIN_SANDBOX_SYSV_SEM] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * DARWIN_SANDBOX_SYSV_SEM] = 2;
    bytes[16 + 2 * 27] = 0; // Unreachable operations need no guest predicate evaluator.
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * 27] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_CHROOT] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_CHROOT] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_APPLEEVENT_SEND] = 2;
    bytes[16 + 2 * DARWIN_SANDBOX_JOB_CREATION] = 2;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_APPLEEVENT_SEND,
                                        DARWIN_SANDBOX_APPLEEVENT_DESTINATION, "com.apple.finder"), 1);
    bytes[16 + 2 * DARWIN_SANDBOX_JOB_CREATION] = 0; // conditional service decisions are unsupported
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * DARWIN_SANDBOX_JOB_CREATION] = 2;
    bytes[16 + 2 * STORAGE_CLASS_MAP] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * STORAGE_CLASS_MAP] = 2;
    bytes[NODE_OFFSET + 4] = 0; // loop on the matched edge
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[NODE_OFFSET + 4] = 1;
    bytes[NODE_OFFSET + 1] = DARWIN_SANDBOX_PATH;
    bytes[16 + 2 * FILE_FLAGS] = 0;
    // Path predicate inside MACH_LOOKUP fails closed on its `no` branch.
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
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
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + 2 * FILE_UNLINK] = 1;
    bytes[16 + 2 * MACH_LOOKUP] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * MACH_LOOKUP] = 1;
    bytes[16 + 2 * FILE_CREATE] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_file_decision(&profile, DARWIN_SANDBOX_FILE_WRITE_CREATE,
                                          &(DarwinSandboxFile){.path = "/test", .mode = 0100600}), 0);
    CHECK_EQ(darwin_sandbox_file_decision(&profile, DARWIN_SANDBOX_FILE_WRITE_CREATE,
                                          &(DarwinSandboxFile){.path = "/test", .mode = 0040700}), 1);
    CHECK_EQ(darwin_sandbox_file_decision(&profile, DARWIN_SANDBOX_FILE_WRITE_CREATE,
                                          &(DarwinSandboxFile){.path = "/test", .mode = 0}), 1);
    bytes[NODE_OFFSET + 2] = 8;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * FILE_CREATE] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_SIGNAL] = 0;
    bytes[NODE_OFFSET + 1] = 14; // target
    bytes[NODE_OFFSET + 2] = DARWIN_SANDBOX_TARGET_CHILD;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_SIGNAL, DARWIN_SANDBOX_TARGET_CHILD), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_SIGNAL, 0), 1);
    bytes[16 + 2 * DARWIN_SANDBOX_PROCESS_DIRTYCONTROL] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_PROCESS_DIRTYCONTROL,
                                           DARWIN_SANDBOX_TARGET_CHILD), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_PROCESS_DIRTYCONTROL,
                                           DARWIN_SANDBOX_TARGET_SELF), 1);
    bytes[NODE_OFFSET + 2] = DARWIN_SANDBOX_TARGET_SAME_SANDBOX;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_SIGNAL, DARWIN_SANDBOX_TARGET_SAME_SANDBOX), 0);
    CHECK_EQ(darwin_sandbox_target_decision(&profile, DARWIN_SANDBOX_SIGNAL, DARWIN_SANDBOX_TARGET_OTHERS), 1);
    bytes[NODE_OFFSET + 2] = 7; // unknown target relation remains unsupported
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
}

static void check_sysctl(void) {
    enum { OPERATIONS = 195, NODE_OFFSET = 408 };
    uint8_t bytes[NODE_OFFSET + sizeof(bytecode) - 24] = {0};
    memcpy(bytes, bytecode, 16);
    bytes[4] = OPERATIONS;
    for (unsigned i = 0; i < OPERATIONS; ++i) bytes[16 + 2 * i] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_SYSCTL] = 0;
    bytes[16 + 2 * DARWIN_SANDBOX_SYSCTL_WRITE] = 0;
    memcpy(bytes + NODE_OFFSET, bytecode + 24, sizeof(bytecode) - 24);
    bytes[NODE_OFFSET + 1] = DARWIN_SANDBOX_SYSCTL_NAME;
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_SYSCTL_WRITE, DARWIN_SANDBOX_SYSCTL_NAME,
                                        "svc.a"), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_SYSCTL_WRITE, DARWIN_SANDBOX_SYSCTL_NAME,
                                        "SVC.a"), 1);
    bytes[16 + 2 * DARWIN_SANDBOX_SYSCTL_READ] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_SYSCTL_READ, DARWIN_SANDBOX_SYSCTL_NAME,
                                           "svc.a"), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_SYSCTL_READ, DARWIN_SANDBOX_SYSCTL_NAME,
                                           "SVC.a"), 1);
}

static void check_system_socket(void) {
    enum { OPERATIONS = 195, NODES = 408 };
    uint8_t bytes[NODES + 24] = {0};
    bytes[2] = 3;
    bytes[4] = OPERATIONS;
    for (unsigned i = 0; i < OPERATIONS; ++i) bytes[16 + 2 * i] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_SYSTEM_SOCKET] = 0;
    const uint8_t nodes[] = {0, 11, 32, 0, 1, 0, 2, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0};
    memcpy(bytes + NODES, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_name_decision(&profile, DARWIN_SANDBOX_SYSTEM_SOCKET,
                                           DARWIN_SANDBOX_NO_FILTER, ""), 1);
}

static void check_local_socket(void) {
    enum { OPERATIONS = 195, NODES = 408, DATA = NODES + 32, SOCKET_LOCAL = 8 };
    uint8_t bytes[DATA + 12] = {[2] = 4, [4] = OPERATIONS};
    for (unsigned i = 0; i < OPERATIONS; ++i) bytes[16 + i * 2] = 3;
    bytes[16 + DARWIN_SANDBOX_NETWORK_BIND * 2] = 0;
    bytes[16 + DARWIN_SANDBOX_NETWORK_INBOUND * 2] = 1;
    const uint8_t body[] = {
        0, SOCKET_LOCAL, 1, 0, 3, 0, 2, 0,
        0, SOCKET_LOCAL, 0, 0, 3, 0, 2, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        11, 0, 0, 0, 0, 0, 0, 0, // (local udp)
        3, 0, 0, 0,              // (local ip)
    };
    memcpy(bytes + NODES, body, sizeof(body));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_BIND, NULL,
                                           DARWIN_SANDBOX_SOCKET_TCP), 0);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_BIND, NULL,
                                           DARWIN_SANDBOX_SOCKET_UDP), 0);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_BIND, "/tmp/sock",
                                           DARWIN_SANDBOX_SOCKET_OTHER), 1);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_INBOUND, NULL,
                                           DARWIN_SANDBOX_SOCKET_TCP), 1);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_INBOUND, NULL,
                                           DARWIN_SANDBOX_SOCKET_UDP), 0);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_INBOUND, NULL,
                                           DARWIN_SANDBOX_SOCKET_OTHER), 1);
    bytes[DATA + 2] = 53; // Concrete port rules validate on transport family/proto.
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[DATA + 2] = 0;
    bytes[16 + DARWIN_SANDBOX_NETWORK_OUTBOUND * 2] = 1;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    bytes[16 + DARWIN_SANDBOX_NETWORK_INBOUND * 2] = 3;
    bytes[NODES + 9] = 9; // remote UDP
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_OUTBOUND, NULL,
                                           DARWIN_SANDBOX_SOCKET_TCP), 1);
    CHECK_EQ(darwin_sandbox_socket_decision(&profile, DARWIN_SANDBOX_NETWORK_OUTBOUND, NULL,
                                           DARWIN_SANDBOX_SOCKET_UDP), 0);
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
    bytes[25] = 26; // system-attribute apple-internal, false on the public guest.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test"), 1);
    bytes[30] = 1; // An unconditional allow is reachable without a pathname.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, NULL), 0);
    bytes[26] = 1; // Other system attributes (e.g. debug-mode) also fail closed on the `no` branch.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/test"), 0);
}

static void check_wide_alternative(void) {
    enum { PATTERN_OFFSET = 50, LITERAL_BYTES = 125 };
    // Match one long exact name, with an independent short alternative under the same root.
    static const uint8_t start[] = {0x40, '/', 0x0f, 0x08, 0, 0, 0x04, LITERAL_BYTES - 65};
    static const uint8_t end[] = {0, 0x0a, 0x40, 'b', 0, 0x0a};
    uint8_t bytes[PATTERN_OFFSET + sizeof(start) + LITERAL_BYTES + sizeof(end)] = {0};
    memcpy(bytes, bytecode, PATTERN_OFFSET - 2);
    bytes[25] = DARWIN_SANDBOX_PATH;
    bytes[PATTERN_OFFSET - 2] = sizeof(bytes) - PATTERN_OFFSET;
    uint8_t *pattern = bytes + PATTERN_OFFSET;
    memcpy(pattern, start, sizeof(start));
    memset(pattern + sizeof(start), 'a', LITERAL_BYTES);
    memcpy(pattern + sizeof(start) + LITERAL_BYTES, end, sizeof(end));
    char name[LITERAL_BYTES + 2] = "/";
    memset(name + 1, 'a', LITERAL_BYTES);
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, name), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/b"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/bb"), 1);
    name[LITERAL_BYTES] = 'b';
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, name), 1);
    ++pattern[5]; // The wide branch's declared length exceeds the remaining program.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/b"), -LINUX_EINVAL);
}

static void check_byte_class(void) {
    // A fixed-width class from a path rule of the form ^/foo/[a-f0-9]\.txt$.
    enum { PATTERN_OFFSET = 50 };
    static const uint8_t pattern[] = {
        0x44, '/', 'f', 'o', 'o', '/', 0x0f, 0x0b, 1, 'a', 'f', '0', '9',
        0x0f, 0x43, '.', 't', 'x', 't', 0x0f, 0, 0x0f, 0x0a,
    };
    uint8_t bytes[PATTERN_OFFSET + sizeof(pattern)] = {0};
    memcpy(bytes, bytecode, PATTERN_OFFSET - 2);
    bytes[25] = DARWIN_SANDBOX_PATH;
    bytes[PATTERN_OFFSET - 2] = sizeof(pattern);
    memcpy(bytes + PATTERN_OFFSET, pattern, sizeof(pattern));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/B.txt"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/3.txt"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/g.txt"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/12.txt"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/3.txtmore"), 1);
    bytes[PATTERN_OFFSET + 10] = 'A'; // inverted bounds
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/elsewhere"), -LINUX_EINVAL);
    bytes[PATTERN_OFFSET + 8] |= 0x80; // repeating classes use a different encoding
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/3.txt"), -LINUX_EOPNOTSUPP);
}

static void check_mach_groups(void) {
    // A group of two service names, with case-sensitive literal comparison.
    static const uint8_t groups[] = {6, 0x40, 'X', 15, 0, 15, 10, 5, 0x40, 'y', 15, 0, 15, 10};
    uint8_t bytes[50 + sizeof(groups)] = {0};
    memcpy(bytes, bytecode, 48);
    bytes[48] = sizeof(groups);
    memcpy(bytes + 50, groups, sizeof(groups));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(decision(&profile, "X"), 0);
    CHECK_EQ(decision(&profile, "y"), 0);
    CHECK_EQ(decision(&profile, "x"), 1);
    CHECK_EQ(decision(&profile, "y.extra"), 1);
    bytes[sizeof(bytes)-1] = 0xff;
    CHECK(decision(&profile, "X") < 0);
}

static void check_path_groups(void) {
    // Compiled by macOS for (subpath "/sample/segment"), (literal "/other/tag"),
    // and (regex #"/needle$") in the same allow rule.
    enum { PATTERN_OFFSET = 50 };
    static const uint8_t pattern[] = {
        0x06, 0x40, '/', 0xa4,
        0x4d, 's', 'a', 'm', 'p', 'l', 'e', '/', 's', 'e', 'g', 'm', 'e', 'n', 't',
        0x86, 0x40, '/', 0x80, 0x0a, 0, 0x8e, 0x0a,
        0x48, 'o', 't', 'h', 'e', 'r', '/', 't', 'a', 'g', 0x82, 0, 0x80, 0x0a,
        0x05, 0x03, '/', 0x0f, 0x45, 'n', 'e', 'e', 'd', 'l', 'e', 0x0f, 0, 0x0f, 0x0a,
    };
    uint8_t bytes[PATTERN_OFFSET + sizeof(pattern)] = {0};
    memcpy(bytes, bytecode, PATTERN_OFFSET - 2);
    bytes[25] = DARWIN_SANDBOX_PATH;
    bytes[PATTERN_OFFSET - 2] = sizeof(pattern);
    memcpy(bytes + PATTERN_OFFSET, pattern, sizeof(pattern));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/sample/segment"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/sample/segment/test"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/sample/segments"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/other/tag"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/other/tag/test"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/needle/subdir/NEEDLE"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/needle/subdir/needles"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/subdir/preneedle"), 1);
    bytes[sizeof(bytes) - 1] = 0x0e; // A successful earlier group cannot hide an unsupported opcode.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/other/tag"), -LINUX_EOPNOTSUPP);
    bytes[sizeof(bytes) - 1] = 0x0a;
    bytes[PATTERN_OFFSET + 25] = 0xff; // Branch target past the end of the group.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/sample/segment"), -LINUX_EINVAL);
}

static void check_path_component(void) {
    // The native compiler uses opcode 2 for the delimiter after [^/]+.
    enum { PATTERN_OFFSET = 50 };
    static const uint8_t pattern[] = {
        0x44, '/', 'f', 'o', 'o', '/', 0x0f, 0x0b, 1, 0x30, 0xff, 0, 0x2e, 0x0f,
        0x02, '/', 0x0f, 0x45, 's', 'e', 'c', 'r', 'e', 't', 0x0f, 0, 0x0f, 0x0a,
    };
    uint8_t bytes[PATTERN_OFFSET + sizeof(pattern)] = {0};
    memcpy(bytes, bytecode, PATTERN_OFFSET - 2);
    bytes[25] = DARWIN_SANDBOX_PATH;
    bytes[PATTERN_OFFSET - 2] = sizeof(pattern);
    memcpy(bytes + PATTERN_OFFSET, pattern, sizeof(pattern));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/a/secret"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/Long.One/SECRET"), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/a/b/secret"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo//secret"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/secret"), 1);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/foo/a/secret-more"), 1);
    bytes[PATTERN_OFFSET - 2] = 15; // Missing the delimiter operand.
    CHECK_EQ(darwin_sandbox_path_decision(&profile, 0, "/elsewhere"), -LINUX_EINVAL);
}

static void check_platform_attribute(void) {
    enum { NODE_OFFSET = 408, PROCESS_ATTRIBUTE = 43, IS_PLATFORM_BINARY = 4 };
    uint8_t bytes[NODE_OFFSET + 24] = {[2] = 3, [4] = 195};
    for (unsigned i = 0; i < bytes[4]; ++i) bytes[16 + 2 * i] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_MACH_LOOKUP] = 0;
    uint8_t *node = bytes + NODE_OFFSET;
    const uint8_t nodes[24] = {
        0, PROCESS_ATTRIBUTE, IS_PLATFORM_BINARY, 0, 1, 0, 2, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
    };
    memcpy(node, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    const unsigned op = DARWIN_SANDBOX_MACH_LOOKUP, filter = DARWIN_SANDBOX_NAME_GLOBAL;
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM), 0);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_NONPLATFORM), 1);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM_UNKNOWN),
             -LINUX_EOPNOTSUPP);
    node[4] = 2;
    node[6] = 1;
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM_UNKNOWN),
             -LINUX_EOPNOTSUPP);
    node[4] = 1;
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM_UNKNOWN), 0);
    node[2] = 5; // is-sandboxed evaluates true for a sandboxed process
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_NONPLATFORM), 0);
}

static void check_system_attribute(void) {
    enum {
        NODE_OFFSET = 408,
        SYSTEM_ATTRIBUTE = 26,
        INTERNAL_BUILD = 3,
        DEVELOPER_MODE = 6,
        PLATFORM_BINARY = 7,
    };
    uint8_t bytes[NODE_OFFSET + 24] = {[2] = 3, [4] = 195};
    for (unsigned i = 0; i < bytes[4]; ++i) bytes[16 + 2 * i] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_MACH_LOOKUP] = 0;
    uint8_t *node = bytes + NODE_OFFSET;
    const uint8_t nodes[24] = {
        0, SYSTEM_ATTRIBUTE, INTERNAL_BUILD, 0, 1, 0, 2, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
    };
    memcpy(node, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    const unsigned op = DARWIN_SANDBOX_MACH_LOOKUP, filter = DARWIN_SANDBOX_NAME_GLOBAL;
    // internal-build and developer-mode always resolve to the false (no) branch = deny(1).
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM), 1);
    node[2] = DEVELOPER_MODE;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM), 1);
    // platform-binary (system-attribute 7) follows the caller's platform status.
    node[2] = PLATFORM_BINARY;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM), 0);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_NONPLATFORM), 1);
    CHECK_EQ(darwin_sandbox_mach_decision(&profile, op, filter, "svc", DARWIN_SANDBOX_PLATFORM_UNKNOWN),
             -LINUX_EOPNOTSUPP);
    // An unknown system-attribute predicate fails validation.
    node[2] = 99;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
}

static void check_exec_transition(void) {
    enum { NODE_OFFSET = 408, NO_SANDBOX = 8 };
    uint8_t bytes[NODE_OFFSET + 16] = {[2] = 2, [4] = 195,
                                     [NODE_OFFSET] = 1, [NODE_OFFSET + 8] = 1, [NODE_OFFSET + 9] = NO_SANDBOX};
    bytes[16 + 2 * DARWIN_SANDBOX_PROCESS_EXEC] = 1;
    bytes[16 + 2 * DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER] = 1;
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC, "/bin/sh"),
             DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER, "/bin/sh"),
             DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_MAP_EXECUTABLE] = 1;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
    CHECK_EQ(darwin_sandbox_path_decision(&profile, DARWIN_SANDBOX_FILE_MAP_EXECUTABLE, "/bin/sh"),
             -LINUX_EOPNOTSUPP);
}

static void check_exec_subject(void) {
    enum { NODE_OFFSET = 408 };
    uint8_t bytes[NODE_OFFSET + 65] = {[2] = 4, [4] = 195};
    // (allow process-exec (require-all (literal "/bin/test") (process-path "/sbin/demo"))
    //   (with no-sandbox))
    const uint8_t nodes[] = {
        0, 1, 0, 0, 1, 0, 3, 0,
        0, 39, 2, 0, 2, 0, 3, 0,
        1, 8, 0, 0, 0, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        14, 0, 0x48, '/', 'b', 'i', 'n', '/', 't', 'e', 's', 't', 0x0f, 0, 0x0f, 0x0a,
        15, 0, 0x49, '/', 's', 'b', 'i', 'n', '/', 'd', 'e', 'm', 'o', 0x0f, 0, 0x0f, 0x0a,
    };
    for (unsigned op = 0; op < 195; ++op)
        bytes[16 + 2 * op] = 3;
    bytes[16 + 2 * DARWIN_SANDBOX_PROCESS_EXEC] = 0;
    bytes[16 + 2 * DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER] = 0;
    memcpy(bytes + NODE_OFFSET, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    const DarwinSandboxFile target = {.path = "/bin/test"};
    const DarwinSandboxFile other = {.path = "/bin/other"};
    CHECK_EQ(darwin_sandbox_exec_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC, &target, "/SBIN/DEMO"),
             DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE);
    CHECK_EQ(darwin_sandbox_exec_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER, &target, "/sbin/demo"),
             DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE);
    CHECK_EQ(darwin_sandbox_exec_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC, &other, "/sbin/demo"), 0);
    CHECK_EQ(darwin_sandbox_exec_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC, &target, "/sbin/demo2"), 0);
    CHECK_EQ(darwin_sandbox_exec_decision(&profile, DARWIN_SANDBOX_PROCESS_EXEC, &target, NULL), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_MAP_EXECUTABLE] = 1;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
}

static void check_mount_relative_path(void) {
    enum { NODE_OFFSET = 408, OP = DARWIN_SANDBOX_FILE_WRITE_DATA };
    uint8_t bytes[NODE_OFFSET + 41] = {[2] = 3, [4] = 195};
    // (deny file-write-data (mount-relative-subpath "/guard"))
    const uint8_t nodes[] = {
        0, 2, 0, 0, 1, 0, 2, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        15, 0, 0x45, '/', 'g', 'u', 'a', 'r', 'd', 0x0f, 0x40, '/', 0x80, 0x0a, 0, 0x0f, 0x0a,
    };
    for (unsigned op = 0; op < 195; ++op)
        bytes[16 + 2 * op] = 2;
    bytes[16 + 2 * OP] = 0;
    memcpy(bytes + NODE_OFFSET, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    DarwinSandboxFile file = {.path = "/volume/guard/child", .mount_path = "/GUARD/child"};
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    file.mount_path = file.path;
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
    file.mount_path = "/guarded";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
    file.mount_path = NULL;
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), -LINUX_EOPNOTSUPP);
    bytes[16 + 2 * DARWIN_SANDBOX_NETWORK_BIND] = 0;
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);
}

static void check_vnode_type_write(void) {
    enum { NODE_OFFSET = 408, OP = DARWIN_SANDBOX_FILE_WRITE_MODE };
    uint8_t bytes[NODE_OFFSET + 48] = {[2] = 4, [4] = 195};
    // (allow file-write-mode (require-all (vnode-type DIRECTORY) (literal "/dir")))
    const uint8_t nodes[] = {
        0, 29, 2, 0, 1, 0, 3, 0,
        0, 1, 0, 0, 2, 0, 3, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
        9, 0, 0x43, '/', 'd', 'i', 'r', 0x0f, 0, 0x0f, 0x0a,
    };
    for (unsigned op = 0; op < 195; ++op)
        bytes[16 + 2 * op] = 2;
    bytes[16 + 2 * OP] = 0;
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_WRITE_UNLINK] = 0;
    bytes[16 + 2 * DARWIN_SANDBOX_FILE_WRITE_XATTR] = 0;
    memcpy(bytes + NODE_OFFSET, nodes, sizeof(nodes));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    DarwinSandboxFile file = {.path = "/dir", .mode = 0040755};
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
    CHECK_EQ(darwin_sandbox_file_decision(&profile, DARWIN_SANDBOX_FILE_WRITE_UNLINK, &file), 0);
    CHECK_EQ(darwin_sandbox_file_decision(&profile, DARWIN_SANDBOX_FILE_WRITE_XATTR, &file), 0);
    file.mode = 0100644;
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    file.mode = 0;
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    bytes[16 + 2 * DARWIN_SANDBOX_NETWORK_BIND] = 0; // Unix socket vnode-type rules are supported on network-bind
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
}

static void check_any_uuid(void) {
    // 16 header + 2 vars table + 195*2 ops = 408 (8-byte aligned)
    enum { NODE_OFFSET = 408, OP = DARWIN_SANDBOX_FILE_WRITE_UNLINK };
    uint8_t bytes[NODE_OFFSET + 64] = {[2] = 3, [4] = 195, [5] = 1};
    // var[0] at data + 3*8 (offset 24 into data): "any_uuid"
    bytes[16] = 3;
    for (unsigned op = 0; op < 195; ++op)
        bytes[18 + 2 * op] = 1;
    bytes[18 + 2 * OP] = 0;
    const uint8_t nodes_and_data[] = {
        0, 1, 0, 0, 1, 0, 2, 0,
        1, 0, 0, 0, 0, 0, 0, 0,
        1, 5, 0, 0, 0, 0, 0, 0,
        // data + 0: pattern "/u/${ANY_UUID}" subpath (len 14, padded to 24 bytes)
        14, 0, 0x42, '/', 'u', '/', 0x0f, 0x10, 0x0f, 0x40, '/', 0x80, 0x0a, 0, 0x0f, 0x0a,
        0, 0, 0, 0, 0, 0, 0, 0,
        // data + 24 (index 3): "any_uuid\0"
        9, 0, 'a', 'n', 'y', '_', 'u', 'u', 'i', 'd', 0,
    };
    memcpy(bytes + NODE_OFFSET, nodes_and_data, sizeof(nodes_and_data));
    DarwinSandboxProfile profile;
    CHECK_EQ(darwin_sandbox_profile_decode(bytes, sizeof(bytes), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    DarwinSandboxFile file = {.path = "/u/01234567-89ab-cdef-0123-456789abcdef", .mode = 0100644};
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
    file.path = "/u/01234567-89AB-CDEF-0123-456789ABCDEF/child";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
    file.path = "/u/01234567-89ab-cdef-0123-456789abcdeg";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    file.path = "/u/01234567-89ab-cdef-0123-456789abcde";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    file.path = "/u/01234567_89ab-cdef-0123-456789abcdef";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 1);
    // An unknown variable name must be rejected during validation.
    bytes[NODE_OFFSET + 24 + 24 + 2] = 'x';
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), -LINUX_EOPNOTSUPP);

    // When both regexes (bytes[12..13]) and variables (bytes[5]) are present, the regex table
    // precedes the variable table in macOS 25A362 bytecode.
    enum { R_NODE_OFFSET = 416 };
    uint8_t both[R_NODE_OFFSET + 64] = {[2] = 3, [4] = 195, [5] = 1, [12] = 1};
    both[16] = 0; // regex[0] at data + 0
    both[18] = 3; // var[0] at data + 24 ("any_uuid")
    for (unsigned op = 0; op < 195; ++op)
        both[20 + 2 * op] = 1;
    both[20 + 2 * OP] = 0;
    memcpy(both + R_NODE_OFFSET, nodes_and_data, sizeof(nodes_and_data));
    both[R_NODE_OFFSET + 24 + 24 + 2] = 'a';
    CHECK_EQ(darwin_sandbox_profile_decode(both, sizeof(both), &profile), 0);
    CHECK_EQ(darwin_sandbox_check_guest_profile(&profile, DARWIN_SANDBOX_MACOS_25A362), 0);
    file.path = "/u/01234567-89ab-cdef-0123-456789abcdef";
    CHECK_EQ(darwin_sandbox_file_decision(&profile, OP, &file), 0);
}

static void check_app_container(void) {
    char id[40];
    const char *data = "/Users/test/Library/Containers/com.example.agent/Data";
    CHECK(darwin_sandbox_container_id(data, id, sizeof(id)));
    CHECK(!strcmp(id, "com.example.agent"));
    CHECK(!darwin_sandbox_container_id(data, id, strlen("com.example.agent")));
    CHECK(darwin_sandbox_container_id("/private/var/root/Library/Containers/test/Data", id, sizeof(id)));
    CHECK(!darwin_sandbox_container_id("/Users/test/Library/Containers/test", id, sizeof(id)));
    CHECK(!darwin_sandbox_container_id("/Users/test/Library/Containers/../Data", id, sizeof(id)));
    CHECK(!darwin_sandbox_container_id("/Users/../Library/Containers/test/Data", id, sizeof(id)));
    CHECK(!darwin_sandbox_container_id("/Users/test/Library/Containers/test/Data/sub", id, sizeof(id)));
    CHECK(!darwin_sandbox_container_id("/tmp/Library/Containers/test/Data", id, sizeof(id)));
    CHECK(darwin_sandbox_path_contains(data, data));
    CHECK(darwin_sandbox_path_contains(data, "/users/TEST/Library/Containers/com.example.agent/Data/a"));
    CHECK(!darwin_sandbox_path_contains(data, "/Users/test/Library/Containers/com.example.agent/Data2"));
    CHECK(!darwin_sandbox_path_contains(data, "/Users/test"));
}

static void check_vault_key(void) {
    static const char path[] = "/private/var/folders/zz/user/0/test.example.dv";
    char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE];
    CHECK(darwin_sandbox_vault_key(path, "test.example.dv", key));
    CHECK(!strcmp(key, "com.apple.rootless.storage.test.example.dv"));
    CHECK(darwin_sandbox_vault_key(path, NULL, key));
    CHECK(!strcmp(key, "com.apple.rootless.storage.test.example.dv"));
    CHECK(darwin_sandbox_vault_key("/private/var/folders/zz/user/0/Store", "test.example", key));
    CHECK(!strcmp(key, "com.apple.rootless.storage.test.example"));
    CHECK(!darwin_sandbox_vault_key(path, "folders", key));
    CHECK(!darwin_sandbox_vault_key(path, "bad/name", key));
    CHECK(!darwin_sandbox_vault_key(path, "", key));
    CHECK(!darwin_sandbox_vault_key(path, "..", key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/zz/user/0/a/sub", "test.example", key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/zz/user/0/folders", NULL, key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/zz/user/0/name/sub", NULL, key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/zz/user/T/name", NULL, key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/zz//0/name", NULL, key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders/z/user/0/name", NULL, key));
    CHECK(!darwin_sandbox_vault_key("/private/var/folders2/zz/user/0/name", NULL, key));
    char limit[] = "/private/var/folders/zz/user/0/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    CHECK(!darwin_sandbox_vault_key(limit, NULL, key));
    limit[sizeof(limit) - 2] = 0;
    CHECK(darwin_sandbox_vault_key(limit, NULL, key));
    CHECK_EQ(strlen(key), sizeof(key) - 1);
}

int main(void) {
    check_app_container();
    check_vault_key();
    check_builtin();
    check_admission();
    check_platform_attribute();
    check_system_attribute();
    check_exec_transition();
    check_exec_subject();
    check_mount_relative_path();
    check_vnode_type_write();
    check_any_uuid();
    check_sysctl();
    check_system_socket();
    check_local_socket();
    check_path();
    check_wide_alternative();
    check_byte_class();
    check_mach_groups();
    check_path_groups();
    check_path_component();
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
    malformed[25] = 0x7f; // unsupported filter id
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), 0);
    CHECK_EQ(decision(&profile, "svc.a"), -LINUX_EOPNOTSUPP);
    malformed[6] = 1; // supplemental table changes the format
    CHECK_EQ(darwin_sandbox_profile_decode(malformed, sizeof(malformed), &profile), -LINUX_EOPNOTSUPP);
    return check_result();
}
