// Linux non-privileged Landlock LSM filesystem allowlist (core/host_sandbox.h,
// refactor/45-sandbox.md). Uses raw unified Linux syscall numbers (444..446) so it builds
// against any libc/kernel header version and degrades gracefully on Linux < 5.13 (ENOSYS).

#include "core/host_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    LANDLOCK_SYS_CREATE_RULESET = 444,
    LANDLOCK_SYS_ADD_RULE = 445,
    LANDLOCK_SYS_RESTRICT_SELF = 446,
    LANDLOCK_FLAG_VERSION = 1u << 0,
    LANDLOCK_RULE_PATH_BENEATH = 1,
};

enum {
    LL_FS_EXECUTE     = 1ULL << 0,
    LL_FS_WRITE_FILE  = 1ULL << 1,
    LL_FS_READ_FILE   = 1ULL << 2,
    LL_FS_READ_DIR    = 1ULL << 3,
    LL_FS_REMOVE_DIR  = 1ULL << 4,
    LL_FS_REMOVE_FILE = 1ULL << 5,
    LL_FS_MAKE_CHAR   = 1ULL << 6,
    LL_FS_MAKE_DIR    = 1ULL << 7,
    LL_FS_MAKE_REG    = 1ULL << 8,
    LL_FS_MAKE_SOCK   = 1ULL << 9,
    LL_FS_MAKE_FIFO   = 1ULL << 10,
    LL_FS_MAKE_BLOCK  = 1ULL << 11,
    LL_FS_MAKE_SYM    = 1ULL << 12,
    LL_FS_REFER       = 1ULL << 13, // ABI v2
    LL_FS_TRUNCATE    = 1ULL << 14, // ABI v3
};

struct landlock_ruleset_attr_raw {
    uint64_t handled_access_fs;
};

struct landlock_path_beneath_attr_raw {
    uint64_t allowed_access;
    int32_t parent_fd;
} __attribute__((packed));

static int landlock_active;

int linux_sandbox_landlock_active(void) { return landlock_active; }

#ifndef __ANDROID__
static void add_path_rule(int ruleset_fd, const char *path, uint64_t access) {
    if (!path || !*path) return;
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode)) {
        // Non-directory paths (e.g. rootfs.pack, /dev/null) cannot take directory-only rights.
        access &= (LL_FS_EXECUTE | LL_FS_WRITE_FILE | LL_FS_READ_FILE | LL_FS_TRUNCATE);
    }
    struct landlock_path_beneath_attr_raw rule = {.allowed_access = access, .parent_fd = fd};
    (void)syscall(LANDLOCK_SYS_ADD_RULE, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
    close(fd);
}
#endif

int host_sandbox_enter(const HostSandboxPolicy *policy) {
#ifdef __ANDROID__
    // Android's untrusted_app seccomp filter kills processes with SIGSYS on Landlock syscalls (444+).
    (void)policy;
    return 0;
#else
    if (!policy) return 0;
    // If any allowed path is "/", the guest explicitly mounted the entire host root.
    for (size_t i = 0; i < policy->read_count; ++i)
        if (policy->read_paths[i] && strcmp(policy->read_paths[i], "/") == 0) return 0;
    for (size_t i = 0; i < policy->write_count; ++i)
        if (policy->write_paths[i] && strcmp(policy->write_paths[i], "/") == 0) return 0;

    long abi = syscall(LANDLOCK_SYS_CREATE_RULESET, NULL, 0, LANDLOCK_FLAG_VERSION);
    if (abi < 0) {
        // Pre-5.13 kernel or Landlock disabled: seccomp-bpf allowlist remains active.
        if (errno == ENOSYS || errno == EOPNOTSUPP) return 0;
        return -1;
    }

    uint64_t read_rights = LL_FS_EXECUTE | LL_FS_READ_FILE | LL_FS_READ_DIR;
    uint64_t write_rights = read_rights | LL_FS_WRITE_FILE | LL_FS_REMOVE_DIR | LL_FS_REMOVE_FILE |
                            LL_FS_MAKE_CHAR | LL_FS_MAKE_DIR | LL_FS_MAKE_REG | LL_FS_MAKE_SOCK |
                            LL_FS_MAKE_FIFO | LL_FS_MAKE_BLOCK | LL_FS_MAKE_SYM;
    if (abi >= 2) write_rights |= LL_FS_REFER;
    if (abi >= 3) write_rights |= LL_FS_TRUNCATE;

    struct landlock_ruleset_attr_raw attr = {.handled_access_fs = write_rights};
    int ruleset_fd = (int)syscall(LANDLOCK_SYS_CREATE_RULESET, &attr, sizeof(attr), 0);
    if (ruleset_fd < 0) return -1;

    for (size_t i = 0; i < policy->read_count; ++i)
        add_path_rule(ruleset_fd, policy->read_paths[i], read_rights);
    for (size_t i = 0; i < policy->write_count; ++i)
        add_path_rule(ruleset_fd, policy->write_paths[i], write_rights);
    // Worker internals: /proc/self (for /proc/self/mem write_guest & pagemap) and /dev/null.
    add_path_rule(ruleset_fd, "/proc/self", read_rights | LL_FS_WRITE_FILE);
    add_path_rule(ruleset_fd, "/dev/null", LL_FS_READ_FILE | LL_FS_WRITE_FILE);

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) {
        int saved = errno;
        close(ruleset_fd);
        errno = saved;
        return -1;
    }
    int rc = (int)syscall(LANDLOCK_SYS_RESTRICT_SELF, ruleset_fd, 0);
    int saved = errno;
    close(ruleset_fd);
    if (rc < 0) {
        errno = saved;
        return -1;
    }
    landlock_active = 1;
    return 0;
#endif
}
