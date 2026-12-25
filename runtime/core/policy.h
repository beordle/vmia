#ifndef VMIA_CORE_POLICY_H
#define VMIA_CORE_POLICY_H

// What a personality's own policy (KernelPersonality.policy) refuses beyond Linux's permissions.
// core/ asks where it does the thing (core/task/policy.h), in its own terms; the personality knows what its rules call
// it. A process without a policy is refused nothing, at the cost of a test of a pointer.
//
// An answer is 0 for allowed, positive for denied (the caller's errno for it is -EPERM), or a
// negative errno where the policy could not decide.

#include <stdint.h>

struct KernelProcess;
struct KernelSignalTarget;

typedef enum {
    KERNEL_POLICY_WRITE_FLAGS,
    KERNEL_POLICY_UNLINK,
    KERNEL_POLICY_CREATE,
    KERNEL_POLICY_READ_DATA,
    KERNEL_POLICY_WRITE_DATA,
    KERNEL_POLICY_WRITE_MODE,
    KERNEL_POLICY_WRITE_OWNER,
    KERNEL_POLICY_MAP_EXECUTABLE,
    KERNEL_POLICY_WRITE_TIMES,
    KERNEL_POLICY_IOCTL,
    KERNEL_POLICY_READ_XATTR,
    KERNEL_POLICY_WRITE_XATTR,
    KERNEL_POLICY_WRITE_ACL,
    KERNEL_POLICY_MOUNT,
    KERNEL_POLICY_UNMOUNT,
    KERNEL_POLICY_CHROOT,
    KERNEL_POLICY_EXEC,             // through KernelPolicy.exec
    KERNEL_POLICY_EXEC_INTERPRETER, // of a #! file, likewise
} KernelPolicyFileOp;

// A file the guest names. Without a path the question is whether the operation is allowed of every
// file, so that the caller need not find the name.
typedef struct {
    const char *path;       // resolved, from the guest's root
    const char *mount_path; // from its mount's root
    const char *xattr;      // the attribute, for the operations on one
    uint32_t mode;          // st_mode; for a creation, of the new object; 0: not known
} KernelPolicyFile;

typedef enum {
    KERNEL_POLICY_SOCKET_CREATE,
    KERNEL_POLICY_SOCKET_BIND,
    KERNEL_POLICY_SOCKET_CONNECT, // or a send to an address
    KERNEL_POLICY_SOCKET_RECEIVE, // or listen
    KERNEL_POLICY_SOCKET_GETOPT,
    KERNEL_POLICY_SOCKET_SETOPT,
} KernelPolicySocketOp;

typedef enum { KERNEL_POLICY_SOCKET_OTHER, KERNEL_POLICY_SOCKET_TCP, KERNEL_POLICY_SOCKET_UDP } KernelPolicyTransport;

typedef enum {
    KERNEL_POLICY_SHM_READ,
    KERNEL_POLICY_SHM_CREATE,
    KERNEL_POLICY_SHM_WRITE,
    KERNEL_POLICY_SHM_UNLINK,
} KernelPolicyShmOp;

typedef enum {
    KERNEL_POLICY_PROCESS_LIST, // the ids of all
    KERNEL_POLICY_PROCESS_INFO,
    KERNEL_POLICY_PROCESS_FILES, // its descriptors
    KERNEL_POLICY_PROCESS_USAGE,
    KERNEL_POLICY_PROCESS_CONTROL, // its name
    KERNEL_POLICY_PROCESS_TRACE,
} KernelPolicyProcessOp;

typedef enum {
    KERNEL_POLICY_FORK,
    KERNEL_POLICY_SETUGID, // to leave set-user-ID or set-group-ID bits on a file
    KERNEL_POLICY_CAMERA,
    KERNEL_POLICY_HOSTNAME,     // to read it
    KERNEL_POLICY_LINK_ADDRESS, // to see a network interface's
} KernelPolicyOp;

enum { KERNEL_POLICY_EXEC_LEAVES = 2 }; // KernelPolicy.exec: allowed, and the new program leaves the policy

typedef struct KernelPolicy {
    int (*active)(struct KernelProcess *process); // whether the process has any rules: 0 or 1
    int (*operation)(struct KernelProcess *process, KernelPolicyOp op);
    int (*file)(struct KernelProcess *process, KernelPolicyFileOp op, const KernelPolicyFile *file);
    // An exec (`op` one of the two) of `file` by the program at `subject` (NULL: not known).
    // `release` gets what kernel_exec carries to the new program's start, 0 for nothing.
    int (*exec)(struct KernelProcess *process, KernelPolicyFileOp op, const KernelPolicyFile *file,
                const char *subject, uint16_t *release);
    // A path walk of the user `uid` ended at `path`: 0 or a negative errno.
    int (*walk)(struct KernelProcess *process, uint32_t uid, const char *path);
    int (*socket)(struct KernelProcess *process, KernelPolicySocketOp op, const char *path,
                  KernelPolicyTransport transport);
    int (*shm)(struct KernelProcess *process, KernelPolicyShmOp op, const char *name);
    // Process `target` (0: none in particular), by its id in the process table.
    int (*process)(struct KernelProcess *process, int32_t target, KernelPolicyProcessOp op);
    int (*signal)(struct KernelProcess *process, const struct KernelSignalTarget *target); // 0 or a negative errno
} KernelPolicy;

#endif
