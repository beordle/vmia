#ifndef ELF_RUNTIME_CORE_USER_NAMESPACE_H
#define ELF_RUNTIME_CORE_USER_NAMESPACE_H

#include "core/task/cred.h"

// One record per Linux user namespace in an instance. IDs in credentials and in
// resource ownership stay canonical; the maps translate only at the ABI boundary.
// A map is installed once, in its entirety. Its lower IDs are in the parent namespace.
enum {
    KERNEL_USERNS_MAX = 64,
    KERNEL_USERNS_DEPTH = 32,
    KERNEL_ID_MAP_EXTENTS = 340,
    KERNEL_OVERFLOW_ID = 65534,
    KERNEL_USERNS_FILES = 128,
    KERNEL_USERNS_FILE_HOLDS = 512,
};

typedef enum { KERNEL_UID_MAP, KERNEL_GID_MAP } KernelIdType;
typedef enum {
    KERNEL_USERNS_UID, KERNEL_USERNS_GID, KERNEL_USERNS_SETGROUPS, KERNEL_USERNS_HANDLE, KERNEL_PIDNS_HANDLE, KERNEL_MOUNTNS_HANDLE
} KernelUserNsFileKind;

static inline uint64_t kernel_userns_ino(KernelUserNamespaceId id) {
    return id ? UINT64_C(0x100000000) + id : UINT64_C(0xeffffffd);
}

typedef struct {
    uint32_t inside, parent, length;
} KernelIdExtent;

typedef struct {
    uint32_t count;
    KernelIdExtent extents[KERNEL_ID_MAP_EXTENTS];
} KernelIdMap;

typedef struct {
    KernelUserNamespaceId id, parent;
    uint32_t owner, group;
    uint32_t depth, references;
    int parent_could_setfcap, setgroups_allowed;
    KernelIdMap uid_map, gid_map;
} KernelUserNamespace;

typedef struct {
    uint32_t id;
    KernelUserNamespaceId target;
    uint32_t pid_target;
    KernelUserNsFileKind kind;
    unsigned flags, holders;
    int64_t position;
    uint64_t ino;
    uint32_t uid, gid;
    KernelCredentials opener;
} KernelUserNsFile;

typedef struct {
    uint32_t id;
    int32_t pid;
} KernelUserNsFileHold;

// Pointer-free, initially zeroed storage. The instance serializes its operations
// under the process table lock. A task, an open namespace file and a child namespace
// each hold a reference. The initial user namespace is implicit and permanent.
typedef struct {
    KernelUserNamespaceId last;
    KernelUserNamespace entries[KERNEL_USERNS_MAX];
    uint32_t last_file;
    KernelUserNsFile files[KERNEL_USERNS_FILES];
    KernelUserNsFileHold holds[KERNEL_USERNS_FILE_HOLDS];
} KernelUserNamespaces;

const KernelUserNamespace *kernel_userns_find(const KernelUserNamespaces *store, KernelUserNamespaceId id);
int kernel_userns_retain(KernelUserNamespaces *store, KernelUserNamespaceId id);
void kernel_userns_release(KernelUserNamespaces *store, KernelUserNamespaceId id);
// Creates one child namespace with a reference for the new credentials. The caller
// owns that reference on success, even when it has to roll back creation of a task.
int kernel_userns_create(KernelUserNamespaces *store, const KernelCredentials *creator, KernelCredentials *out);

// UINT32_MAX means an unmapped ID. Only presentation paths substitute overflowuid/gid.
uint32_t kernel_userns_to_canonical(const KernelUserNamespaces *store, KernelUserNamespaceId id,
                                   KernelIdType type, uint32_t value);
uint32_t kernel_userns_from_canonical(const KernelUserNamespaces *store, KernelUserNamespaceId id,
                                     KernelIdType type, uint32_t value);
int kernel_userns_capable(const KernelUserNamespaces *store, const KernelCredentials *cred,
                          KernelUserNamespaceId target, int capability);
// rootid_owns_currentns: whether canonical uid `rootid` is root (uid 0) of namespace `id` or of
// one of its ancestors, the initial namespace's being canonical uid 0. File capabilities count only
// for such a root (refactor/15-credentials.md, section 26).
int kernel_userns_root_owns(const KernelUserNamespaces *store, KernelUserNamespaceId id, uint32_t rootid);

// The open file pins the target and records the opener's credentials. Privileged
// map writes require authority both when opening and when writing the file.
int kernel_userns_write_map(KernelUserNamespaces *store, KernelUserNamespaceId target, KernelIdType type,
                            const KernelCredentials *opener, const KernelCredentials *writer,
                            const KernelIdMap *map);
// Applies a write after procfs has opened the file for writing.
int kernel_userns_setgroups(KernelUserNamespaces *store, KernelUserNamespaceId target, int allow);
int kernel_userns_may_setgroups(const KernelUserNamespaces *store, KernelUserNamespaceId id);

// Snapshot records are imported parent-first, before any credentials can refer to them.
int kernel_userns_import(KernelUserNamespaces *store, const KernelUserNamespace *entry);

// One open description shared by dup and fork, with one hold per guest process.
KernelUserNsFile *kernel_userns_file(KernelUserNamespaces *store, uint32_t id);
int kernel_userns_ancestor(const KernelUserNamespaces *store, KernelUserNamespaceId ancestor, KernelUserNamespaceId child);
int kernel_userns_file_open(KernelUserNamespaces *store, int32_t pid, const KernelUserNsFile *file, uint32_t *id);
int kernel_userns_file_inherit(KernelUserNamespaces *store, int32_t pid, uint32_t id);
void kernel_userns_file_close(KernelUserNamespaces *store, int32_t pid, uint32_t id);
void kernel_userns_files_exit(KernelUserNamespaces *store, int32_t pid);

#endif
