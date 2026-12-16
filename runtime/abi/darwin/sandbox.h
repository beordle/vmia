#ifndef VMIA_GUEST_DARWIN_SANDBOX_H
#define VMIA_GUEST_DARWIN_SANDBOX_H

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_SANDBOX_APPLY_PROFILE = 0,
    DARWIN_SANDBOX_APPLY_BUILTIN = 1,
    DARWIN_SANDBOX_CHECK = 2,
    DARWIN_SANDBOX_EXTENSION_ISSUE = 5,
    DARWIN_SANDBOX_EXTENSION_CONSUME = 6,
    DARWIN_SANDBOX_EXTENSION_RELEASE = 7,
    DARWIN_SANDBOX_PASSTHROUGH_ACCESS = 12,
    DARWIN_SANDBOX_QUERY_BUILTIN = 22,
    DARWIN_SANDBOX_REFERENCE_RETAIN = 0x1c,
    DARWIN_SANDBOX_REFERENCE_RELEASE = 0x1d,
    DARWIN_SANDBOX_SANDCASTLE_PATTERN_SET = 0x1f,
    DARWIN_SANDBOX_REGISTER_APP_CONTAINER = 0x4b,
    DARWIN_SANDBOX_CHECK_APP_CONTAINER = 0x4d,
    DARWIN_SANDBOX_SET_STORAGE_LABEL = 0x105,
    DARWIN_SANDBOX_PROFILE_MAX = 1024 * 1024,
    DARWIN_SANDBOX_NO_FILTER = 0,
    DARWIN_SANDBOX_PATH = 1,
    DARWIN_SANDBOX_POSIX_NAME = 5,
    DARWIN_SANDBOX_NAME_GLOBAL = 6,
    DARWIN_SANDBOX_NAME_LOCAL = 7,
    DARWIN_SANDBOX_FSCTL_COMMAND = 15,
    DARWIN_SANDBOX_IOKIT_PROPERTY = 18,
    DARWIN_SANDBOX_APPLEEVENT_DESTINATION = 25,
    DARWIN_SANDBOX_RIGHT_NAME = 27,
    DARWIN_SANDBOX_PREFERENCE_DOMAIN = 28,
    DARWIN_SANDBOX_INFO_TYPE = 34,
    DARWIN_SANDBOX_NOTIFICATION_NAME = 35,
    DARWIN_SANDBOX_SYSCTL_NAME = 38,
    DARWIN_SANDBOX_NAME_XPC = 0x32,
    DARWIN_SANDBOX_MACOS_25A362 = 1,
};
// Entries in the operation table for the validated macOS 25A362 compiler.
enum {
    DARWIN_SANDBOX_APPLEEVENT_SEND = 1,
    DARWIN_SANDBOX_AUTHORIZATION_RIGHT = 2,
    DARWIN_SANDBOX_DEVICE_CAMERA = 6,
    DARWIN_SANDBOX_NOTIFICATION_POST = 8,
    DARWIN_SANDBOX_DISTRIBUTED_NOTIFICATION_POST = 9,
    DARWIN_SANDBOX_DYNAMIC_CODE_GENERATION = 10,
    DARWIN_SANDBOX_FILE_CHROOT = 12,
    DARWIN_SANDBOX_FILE_IOCTL = 14,
    DARWIN_SANDBOX_FILE_LINK = 16,
    DARWIN_SANDBOX_FILE_MAP_EXECUTABLE = 18,
    DARWIN_SANDBOX_FILE_MKNOD = 19,
    DARWIN_SANDBOX_FILE_MOUNT = 20, DARWIN_SANDBOX_FILE_MOUNT_UPDATE = 21,
    DARWIN_SANDBOX_FILE_READ = 22, DARWIN_SANDBOX_FILE_READ_DATA = 23,
    DARWIN_SANDBOX_FILE_READ_METADATA = 24, DARWIN_SANDBOX_FILE_READ_XATTR = 25,
    DARWIN_SANDBOX_FILE_TEST_EXISTENCE = 28,
    DARWIN_SANDBOX_FILE_UNMOUNT = 29, DARWIN_SANDBOX_FILE_WRITE = 30,
    DARWIN_SANDBOX_FILE_WRITE_ACL = 31,
    DARWIN_SANDBOX_FILE_WRITE_CREATE = 32, DARWIN_SANDBOX_FILE_WRITE_DATA = 33,
    DARWIN_SANDBOX_FILE_WRITE_FINDERINFO = 34,
    DARWIN_SANDBOX_FILE_WRITE_FLAGS = 35,
    DARWIN_SANDBOX_FILE_WRITE_MODE = 36, DARWIN_SANDBOX_FILE_WRITE_OWNER = 37, DARWIN_SANDBOX_SETUGID = 38,
    DARWIN_SANDBOX_FILE_WRITE_TIMES = 39, DARWIN_SANDBOX_FILE_WRITE_UNLINK = 40,
    DARWIN_SANDBOX_FILE_WRITE_XATTR = 41,
    DARWIN_SANDBOX_IO_GET_PROPERTIES = 61, DARWIN_SANDBOX_IO_OPEN = 63, DARWIN_SANDBOX_IO_OPEN_USER_CLIENT = 64,
    DARWIN_SANDBOX_IO_OPEN_SERVICE = 65,
    DARWIN_SANDBOX_SHM = 75, DARWIN_SANDBOX_SHM_READ = 76, DARWIN_SANDBOX_SHM_WRITE = 77,
    DARWIN_SANDBOX_SHM_CREATE = 78, DARWIN_SANDBOX_SHM_WRITE_DATA = 79, DARWIN_SANDBOX_SHM_UNLINK = 80,
    DARWIN_SANDBOX_SYSV_MSG = 82, DARWIN_SANDBOX_SYSV_SEM = 83, DARWIN_SANDBOX_SYSV_SHM = 84,
    DARWIN_SANDBOX_JOB_CREATION = 85,
    DARWIN_SANDBOX_LSOPEN = 86,
    DARWIN_SANDBOX_MACH_BOOTSTRAP = 88,
    DARWIN_SANDBOX_HOST_SPECIAL_PORT_SET = 93,
    DARWIN_SANDBOX_MACH_LOOKUP = 95, DARWIN_SANDBOX_MACH_REGISTER = 99,
    DARWIN_SANDBOX_NETWORK_INBOUND = 110, DARWIN_SANDBOX_NETWORK_BIND = 111,
    DARWIN_SANDBOX_NETWORK_OUTBOUND = 112,
    DARWIN_SANDBOX_DIRECTORY_USER_MODIFY = 117,
    DARWIN_SANDBOX_PROCESS_EXEC = 120, DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER = 121,
    DARWIN_SANDBOX_PROCESS_FORK = 122, DARWIN_SANDBOX_PROCESS_CODESIGNATURE = 124,
    DARWIN_SANDBOX_PROCESS_DIRTYCONTROL = 125,
    DARWIN_SANDBOX_PROCESS_LISTPIDS = 127, DARWIN_SANDBOX_PROCESS_PIDINFO = 128,
    DARWIN_SANDBOX_PROCESS_PIDFDINFO = 129, DARWIN_SANDBOX_PROCESS_RUSAGE = 131,
    DARWIN_SANDBOX_PROCESS_SETCONTROL = 133,
    DARWIN_SANDBOX_IOPOLICY_GET = 135, DARWIN_SANDBOX_IOPOLICY_SET = 136,
    DARWIN_SANDBOX_CS_DER_GET = 141, DARWIN_SANDBOX_CS_STATUS_GET = 144,
    DARWIN_SANDBOX_SIGNAL = 150,
    DARWIN_SANDBOX_SOCKET_OPTION_GET = 153, DARWIN_SANDBOX_SOCKET_OPTION_SET = 154,
    DARWIN_SANDBOX_SYSCALL_UNIX = 156, DARWIN_SANDBOX_SYSCALL_MACH = 157, DARWIN_SANDBOX_SYSCALL_MIG = 158,
    DARWIN_SANDBOX_SYSCTL = 159, DARWIN_SANDBOX_SYSCTL_READ = 160, DARWIN_SANDBOX_SYSCTL_WRITE = 161,
    DARWIN_SANDBOX_SYSTEM_AUDIT = 164,
    DARWIN_SANDBOX_SYSTEM_DEBUG = 166,
    DARWIN_SANDBOX_SYSTEM_FCNTL = 167,
    DARWIN_SANDBOX_SYSTEM_FSCTL = 168,
    DARWIN_SANDBOX_SYSTEM_INFO = 169,
    DARWIN_SANDBOX_SYSTEM_MAC_SYSCALL = 177,
    DARWIN_SANDBOX_SYSTEM_SCHED = 184,
    DARWIN_SANDBOX_SYSTEM_SOCKET = 186,
    DARWIN_SANDBOX_PREFERENCE_READ = 190,
    DARWIN_SANDBOX_MANAGED_PREFERENCE_READ = 191,
    DARWIN_SANDBOX_PREFERENCE_WRITE = 192,
};
#define DARWIN_SANDBOX_CHECK_AUDIT UINT64_C(0x40000000)
#define DARWIN_SANDBOX_CHECK_REFERENCE UINT64_C(0x80000000)

enum {
    DARWIN_SANDBOX_TARGET_SELF = 1,
    DARWIN_SANDBOX_TARGET_PGRP = 2,
    DARWIN_SANDBOX_TARGET_OTHERS = 3,
    DARWIN_SANDBOX_TARGET_CHILD = 4,
    DARWIN_SANDBOX_TARGET_SAME_SANDBOX = 5,
    DARWIN_SANDBOX_TARGET_INITPROC = 6,
};
enum { DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE = 2 };

typedef struct {
    uint64_t bytecode, size, container, container_size;
} DarwinSandboxApply;

typedef struct {
    uint64_t decision, pid, operation, filter, argument, flags, pid_version;
} DarwinSandboxQuery;

// View of a single compiled profile, with bytecode owned by the caller.
typedef struct {
    const uint8_t *bytes;
    size_t size, regex_offset, operations_offset, nodes, data;
    unsigned operations, node_count, vars, regex_count;
} DarwinSandboxProfile;

typedef struct DarwinSandboxIOClient {
    const char *const *client_classes;
    const char *const *service_classes;
} DarwinSandboxIOClient;

enum DarwinSandboxSocket {
    DARWIN_SANDBOX_SOCKET_OTHER,
    DARWIN_SANDBOX_SOCKET_TCP,
    DARWIN_SANDBOX_SOCKET_UDP,
};

int darwin_sandbox_profile_decode(const uint8_t *bytes, size_t size, DarwinSandboxProfile *profile);
// Locate a built-in by name. If output is provided, flatten its operation table and shared
// nodes into a single profile. The caller must still validate the resulting policy.
int darwin_sandbox_builtin_profile(const uint8_t *bytes, size_t size, const char *name,
                                   uint8_t *output, size_t *output_size);
unsigned darwin_sandbox_mach_operation(const char *name);
unsigned darwin_sandbox_shm_operation(const char *name);
// The platform app's signing identifier is the component immediately above Data.
int darwin_sandbox_container_id(const char *path, char *identity, size_t capacity);
int darwin_sandbox_path_contains(const char *directory, const char *path);

// Validate the resolved directory and derive the entitlement from the storage
// label, falling back to the leaf for flag-only calls. Caller verifies ownership and signature.
enum {
    DARWIN_SANDBOX_STORAGE_LABEL_SIZE = 64,
    DARWIN_SANDBOX_STORAGE_KEY_SIZE = sizeof("com.apple.rootless.storage.") - 1 + DARWIN_SANDBOX_STORAGE_LABEL_SIZE,
};
int darwin_sandbox_vault_key(const char *path, const char *label, char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE]);

unsigned darwin_sandbox_path_operation(const char *name);
unsigned darwin_sandbox_service_operation(const char *name);
int darwin_sandbox_service_filter(unsigned operation, uint64_t filter);
int darwin_sandbox_check_guest_profile(const DarwinSandboxProfile *profile, unsigned schema);
int darwin_sandbox_check_guest_profile_diag(const DarwinSandboxProfile *profile, unsigned schema,
                                            uint32_t *bad_op, uint32_t *bad_filter, uint32_t *bad_arg);
static inline int darwin_sandbox_is_name_filter(uint64_t type) {
    return type == DARWIN_SANDBOX_NAME_GLOBAL || type == DARWIN_SANDBOX_NAME_LOCAL ||
           type == DARWIN_SANDBOX_NAME_XPC;
}
// Operation numbers belong to the guest's compiler build. Return 0 for allow, 1 for deny,
// or a negative errno if the bytes are malformed or a required predicate is unsupported.
int darwin_sandbox_name_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                  unsigned filter, const char *name);
enum DarwinSandboxPlatform {
    DARWIN_SANDBOX_PLATFORM_UNKNOWN, DARWIN_SANDBOX_NONPLATFORM, DARWIN_SANDBOX_PLATFORM,
};
int darwin_sandbox_query_decision(const uint8_t *bytes, size_t size, enum DarwinSandboxPlatform platform,
                                  unsigned operation, unsigned filter, const char *argument, const char *mount_path);
int darwin_sandbox_mach_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                unsigned filter, const char *name, enum DarwinSandboxPlatform platform);
// The caller supplies the resolved, absolute guest path. Matching folds ASCII case.
// A NULL path tests whether the operation is unconditionally allowed.
// Exec decisions may also return DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE.
int darwin_sandbox_path_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                const char *path);
typedef struct DarwinSandboxFile {
    const char *path;
    const char *mount_path;
    const char *xattr;
    uint32_t mode;
} DarwinSandboxFile;
// For creation, mode is the type of the new object. With no stable type (mode 0),
// every supported vnode type must be allowed at the destination.
int darwin_sandbox_file_decision(const DarwinSandboxProfile *profile, unsigned operation, const DarwinSandboxFile *file);
// The subject is the guest executable of the process requesting exec.
int darwin_sandbox_exec_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                 const DarwinSandboxFile *file, const char *subject_path);
int darwin_sandbox_socket_decision(const DarwinSandboxProfile *profile, unsigned operation,
                                   const char *path, enum DarwinSandboxSocket socket);
int darwin_sandbox_fsctl_decision(const DarwinSandboxProfile *profile, uint32_t command);
int darwin_sandbox_target_decision(const DarwinSandboxProfile *profile, unsigned operation, unsigned target);
int darwin_sandbox_iokit_open_decision(const DarwinSandboxProfile *profile, const DarwinSandboxIOClient *client,
                                       enum DarwinSandboxPlatform platform);
int darwin_sandbox_bitmap_decision(const DarwinSandboxProfile *profile, unsigned operation, uint64_t value);
int darwin_der_entitlement_enabled(const uint8_t *bytes, size_t size, const char *name);

#endif
