#include "core/instance/user_namespace.h"
#include "core/linux_errno.h"

#include <assert.h>
#include <string.h>

static unsigned find_slot(const KernelUserNamespaces *store, KernelUserNamespaceId id) {
    for (unsigned slot = 0; slot < KERNEL_USERNS_MAX; ++slot)
        if (store->entries[slot].id == id) return slot;
    return KERNEL_USERNS_MAX;
}

const KernelUserNamespace *kernel_userns_find(const KernelUserNamespaces *store, KernelUserNamespaceId id) {
    if (!id) return NULL;
    unsigned slot = find_slot(store, id);
    return slot == KERNEL_USERNS_MAX ? NULL : &store->entries[slot];
}

static const KernelIdMap *id_map(const KernelUserNamespace *ns, KernelIdType type) {
    return type == KERNEL_UID_MAP ? &ns->uid_map : &ns->gid_map;
}

static int valid_range(uint32_t start, uint32_t length) {
    // Linux reserves (uid_t)-1, including in the initial namespace.
    return length && length <= UINT32_MAX - start;
}

static uint32_t lower_range(const KernelIdMap *map, uint32_t value, uint32_t length) {
    for (uint32_t i = 0; i < map->count; ++i) {
        const KernelIdExtent *extent = &map->extents[i];
        if (value < extent->inside) continue;
        uint32_t offset = value - extent->inside;
        if (offset < extent->length && length <= extent->length - offset) return extent->parent + offset;
    }
    return UINT32_MAX;
}

static uint32_t to_canonical(const KernelUserNamespaces *store, KernelUserNamespaceId id,
                             KernelIdType type, uint32_t value, uint32_t length) {
    if (!valid_range(value, length)) return UINT32_MAX;
    while (id) {
        const KernelUserNamespace *ns = kernel_userns_find(store, id);
        if (!ns) return UINT32_MAX;
        value = lower_range(id_map(ns, type), value, length);
        if (value == UINT32_MAX) return value;
        id = ns->parent;
    }
    return value;
}

uint32_t kernel_userns_to_canonical(const KernelUserNamespaces *store, KernelUserNamespaceId id,
                                   KernelIdType type, uint32_t value) {
    return to_canonical(store, id, type, value, 1);
}

uint32_t kernel_userns_from_canonical(const KernelUserNamespaces *store, KernelUserNamespaceId id,
                                     KernelIdType type, uint32_t value) {
    if (!id) return value;
    const KernelUserNamespace *ns = kernel_userns_find(store, id);
    if (!ns || value == UINT32_MAX) return UINT32_MAX;
    uint32_t lower = kernel_userns_from_canonical(store, ns->parent, type, value);
    if (lower == UINT32_MAX) return lower;
    const KernelIdMap *map = id_map(ns, type);
    for (uint32_t i = 0; i < map->count; ++i) {
        const KernelIdExtent *extent = &map->extents[i];
        if (lower >= extent->parent && lower - extent->parent < extent->length)
            return extent->inside + (lower - extent->parent);
    }
    return UINT32_MAX;
}

int kernel_userns_root_owns(const KernelUserNamespaces *store, KernelUserNamespaceId id, uint32_t rootid) {
    while (id) {
        if (kernel_userns_to_canonical(store, id, KERNEL_UID_MAP, 0) == rootid) return 1;
        const KernelUserNamespace *ns = kernel_userns_find(store, id);
        if (!ns) return 0;
        id = ns->parent;
    }
    return rootid == 0;
}

int kernel_userns_capable(const KernelUserNamespaces *store, const KernelCredentials *cred,
                          KernelUserNamespaceId target, int capability) {
    if (capability < 0 || capability > KERNEL_CAP_LAST) return 0;
    while (target) {
        const KernelUserNamespace *ns = kernel_userns_find(store, target);
        if (!ns) return 0;
        if (target == cred->user_namespace) return kernel_cred_effective_cap(cred, capability);
        // The creator's identity in the immediate parent has authority over that subtree.
        if (ns->parent == cred->user_namespace && ns->owner == cred->euid) return 1;
        target = ns->parent;
    }
    return kernel_cred_capable(cred, capability);
}

int kernel_userns_retain(KernelUserNamespaces *store, KernelUserNamespaceId id) {
    if (!id) return 0;
    unsigned slot = find_slot(store, id);
    if (slot == KERNEL_USERNS_MAX) return -LINUX_EINVAL;
    if (store->entries[slot].references == UINT32_MAX) return -LINUX_ENOSPC;
    ++store->entries[slot].references;
    return 0;
}

void kernel_userns_release(KernelUserNamespaces *store, KernelUserNamespaceId id) {
    while (id) {
        unsigned slot = find_slot(store, id);
        if (slot == KERNEL_USERNS_MAX) return;
        KernelUserNamespace *ns = &store->entries[slot];
        if (--ns->references) return;
        id = ns->parent;
        *ns = (KernelUserNamespace){0};
    }
}

int32_t kernel_userns_max_user_namespaces(const KernelUserNamespaces *store, KernelUserNamespaceId id) {
    if (!id) return store->initial_limit_set ? store->initial_limit : KERNEL_USERNS_MAX;
    const KernelUserNamespace *ns = kernel_userns_find(store, id);
    return ns ? ns->max_user_namespaces : 0;
}

void kernel_userns_set_max_user_namespaces(KernelUserNamespaces *store, KernelUserNamespaceId id, int32_t limit) {
    if (!id) {
        store->initial_limit_set = 1;
        store->initial_limit = limit;
        return;
    }
    unsigned slot = find_slot(store, id);
    if (slot != KERNEL_USERNS_MAX) store->entries[slot].max_user_namespaces = limit;
}

uint32_t kernel_userns_charged(const KernelUserNamespaces *store, KernelUserNamespaceId id, uint32_t uid) {
    uint32_t count = 0;
    for (unsigned slot = 0; slot < KERNEL_USERNS_MAX; ++slot) {
        const KernelUserNamespace *below = &store->entries[slot];
        if (!below->id) continue;
        // The child of `id` on the way up from this one, if there is one.
        while (below && below->parent != id) below = kernel_userns_find(store, below->parent);
        count += below && below->owner == uid;
    }
    return count;
}

// Linux's inc_ucount for UCOUNT_USER_NAMESPACES: room for one more below `parent`, made by `uid`,
// at every level up.
static int user_namespace_room(const KernelUserNamespaces *store, KernelUserNamespaceId parent, uint32_t uid) {
    for (;;) {
        int32_t limit = kernel_userns_max_user_namespaces(store, parent);
        if ((int64_t)kernel_userns_charged(store, parent, uid) >= (int64_t)limit) return 0;
        const KernelUserNamespace *ns = kernel_userns_find(store, parent);
        if (!ns) return 1;
        uid = ns->owner;
        parent = ns->parent;
    }
}

int kernel_userns_create(KernelUserNamespaces *store, const KernelCredentials *creator, KernelCredentials *out) {
    assert(store); // the instance's; kernel_userns_find's NULL is "none", not a null store
    KernelUserNamespaceId parent_id = creator->user_namespace;
    const KernelUserNamespace *parent = kernel_userns_find(store, parent_id);
    if (kernel_userns_from_canonical(store, parent_id, KERNEL_UID_MAP, creator->euid) == UINT32_MAX ||
        kernel_userns_from_canonical(store, parent_id, KERNEL_GID_MAP, creator->egid) == UINT32_MAX)
        return -LINUX_EPERM;
    unsigned slot = find_slot(store, 0);
    uint32_t depth = parent ? parent->depth + 1 : 1;
    if (depth > KERNEL_USERNS_DEPTH || slot == KERNEL_USERNS_MAX || store->last == UINT32_MAX ||
        !user_namespace_room(store, parent_id, creator->euid))
        return -LINUX_ENOSPC;
    int error = kernel_userns_retain(store, parent_id);
    if (error) return error;
    KernelUserNamespaceId id = ++store->last;
    store->entries[slot] = (KernelUserNamespace){
        .parent = parent_id, .owner = creator->euid, .group = creator->egid,
        .depth = depth, .references = 1,
        .parent_could_setfcap = kernel_cred_effective_cap(creator, KERNEL_CAP_SETFCAP),
        .setgroups_allowed = !parent || parent->setgroups_allowed, .max_user_namespaces = INT32_MAX,
    };
    __atomic_store_n(&store->entries[slot].id, id, __ATOMIC_RELEASE);
    KernelCredentials cred = *creator;
    cred.user_namespace = id;
    cred.securebits = 0;
    cred.cap_inheritable = cred.cap_ambient = 0;
    cred.cap_permitted = cred.cap_effective = cred.cap_bounding = KERNEL_CAP_FULL;
    *out = cred;
    return 0;
}

static int overlap(uint32_t a, uint32_t a_length, uint32_t b, uint32_t b_length) {
    return a < b + b_length && b < a + a_length;
}

static int valid_map(const KernelIdMap *map) {
    if (map->count > KERNEL_ID_MAP_EXTENTS) return 0;
    for (uint32_t i = 0; i < map->count; ++i) {
        KernelIdExtent e = map->extents[i];
        if (!valid_range(e.inside, e.length) || !valid_range(e.parent, e.length)) return 0;
        for (uint32_t j = 0; j < i; ++j) {
            KernelIdExtent other = map->extents[j];
            if (overlap(e.inside, e.length, other.inside, other.length) ||
                overlap(e.parent, e.length, other.parent, other.length)) return 0;
        }
    }
    return 1;
}

static int mapped_in_parent(const KernelUserNamespaces *store, KernelUserNamespaceId parent,
                            KernelIdType type, const KernelIdMap *map) {
    for (uint32_t i = 0; i < map->count; ++i) {
        KernelIdExtent e = map->extents[i];
        if (to_canonical(store, parent, type, e.parent, e.length) == UINT32_MAX) return 0;
    }
    return 1;
}

static int map_root_allowed(const KernelUserNamespaces *store, const KernelUserNamespace *ns,
                            const KernelCredentials *opener, const KernelIdMap *map) {
    for (uint32_t i = 0; i < map->count; ++i) {
        if (map->extents[i].parent != 0) continue;
        if (opener->user_namespace == ns->id) return ns->parent_could_setfcap;
        return kernel_userns_capable(store, opener, ns->parent, KERNEL_CAP_SETFCAP);
    }
    return 1;
}

static int maps_own_id(const KernelUserNamespaces *store, const KernelUserNamespace *ns,
                       const KernelCredentials *opener, KernelIdType type, const KernelIdMap *map) {
    if (map->count != 1 || map->extents[0].length != 1 || ns->owner != opener->euid) return 0;
    uint32_t mapped = kernel_userns_to_canonical(store, ns->parent, type, map->extents[0].parent);
    if (mapped == UINT32_MAX) return 0;
    return type == KERNEL_UID_MAP ? mapped == opener->euid : !ns->setgroups_allowed && mapped == opener->egid;
}

int kernel_userns_write_map(KernelUserNamespaces *store, KernelUserNamespaceId target, KernelIdType type,
                            const KernelCredentials *opener, const KernelCredentials *writer,
                            const KernelIdMap *map) {
    if (type != KERNEL_UID_MAP && type != KERNEL_GID_MAP) return -LINUX_EINVAL;
    if (!target) return -LINUX_EPERM;
    unsigned slot = find_slot(store, target);
    if (slot == KERNEL_USERNS_MAX) return -LINUX_EINVAL;
    KernelUserNamespace *ns = &store->entries[slot];
    KernelIdMap *destination = type == KERNEL_UID_MAP ? &ns->uid_map : &ns->gid_map;
    if (destination->count || (opener->user_namespace != target && opener->user_namespace != ns->parent) ||
        !kernel_userns_capable(store, opener, target, KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
    if (!map->count || !valid_map(map)) return -LINUX_EINVAL;
    if (!mapped_in_parent(store, ns->parent, type, map)) return -LINUX_EPERM;
    if (type == KERNEL_UID_MAP && !map_root_allowed(store, ns, opener, map)) return -LINUX_EPERM;
    int cap = type == KERNEL_UID_MAP ? KERNEL_CAP_SETUID : KERNEL_CAP_SETGID;
    if (!maps_own_id(store, ns, opener, type, map) &&
        (!kernel_userns_capable(store, opener, ns->parent, cap) ||
         !kernel_userns_capable(store, writer, ns->parent, cap))) return -LINUX_EPERM;
    memcpy(destination->extents, map->extents, map->count * sizeof(map->extents[0]));
    // The table lock can be recovered if its host worker dies. Publish the
    // count last so a recovered lock never exposes a partially installed map.
    __atomic_store_n(&destination->count, map->count, __ATOMIC_RELEASE);
    return 0;
}

int kernel_userns_setgroups(KernelUserNamespaces *store, KernelUserNamespaceId target, int allow) {
    if (!target) return allow ? 0 : -LINUX_EPERM;
    unsigned slot = find_slot(store, target);
    if (slot == KERNEL_USERNS_MAX) return -LINUX_EINVAL;
    KernelUserNamespace *ns = &store->entries[slot];
    if (allow) return ns->setgroups_allowed ? 0 : -LINUX_EPERM;
    if (ns->gid_map.count) return -LINUX_EPERM;
    ns->setgroups_allowed = 0;
    return 0;
}

int kernel_userns_may_setgroups(const KernelUserNamespaces *store, KernelUserNamespaceId id) {
    if (!id) return 1;
    const KernelUserNamespace *ns = kernel_userns_find(store, id);
    return ns && ns->setgroups_allowed && ns->gid_map.count;
}

int kernel_userns_import(KernelUserNamespaces *store, const KernelUserNamespace *entry) {
    assert(store); // the instance's; kernel_userns_find's NULL is "none", not a null store
    if (!entry->id || entry->parent >= entry->id || !entry->references ||
        (unsigned)entry->parent_could_setfcap > 1 || (unsigned)entry->setgroups_allowed > 1 ||
        entry->max_user_namespaces < 0 || !valid_map(&entry->uid_map) || !valid_map(&entry->gid_map) || kernel_userns_find(store, entry->id))
        return -LINUX_EINVAL;
    const KernelUserNamespace *parent = kernel_userns_find(store, entry->parent);
    if ((entry->parent && !parent) || entry->depth != (parent ? parent->depth + 1 : 1) ||
        entry->depth > KERNEL_USERNS_DEPTH ||
        (parent && !parent->setgroups_allowed && entry->setgroups_allowed) ||
        kernel_userns_from_canonical(store, entry->parent, KERNEL_UID_MAP, entry->owner) == UINT32_MAX ||
        kernel_userns_from_canonical(store, entry->parent, KERNEL_GID_MAP, entry->group) == UINT32_MAX ||
        !mapped_in_parent(store, entry->parent, KERNEL_UID_MAP, &entry->uid_map) ||
        !mapped_in_parent(store, entry->parent, KERNEL_GID_MAP, &entry->gid_map)) return -LINUX_EINVAL;
    unsigned slot = find_slot(store, 0);
    if (slot == KERNEL_USERNS_MAX) return -LINUX_ENOSPC;
    store->entries[slot] = *entry;
    if (store->last < entry->id) store->last = entry->id;
    return 0;
}

int kernel_userns_ancestor(const KernelUserNamespaces *store, KernelUserNamespaceId ancestor, KernelUserNamespaceId child) {
    while (child) {
        const KernelUserNamespace *ns = kernel_userns_find(store, child);
        if (!ns) return 0;
        if (child == ancestor) return 1;
        child = ns->parent;
    }
    return ancestor == 0;
}

KernelUserNsFile *kernel_userns_file(KernelUserNamespaces *store, uint32_t id) {
    if (id)
        for (unsigned i = 0; i < KERNEL_USERNS_FILES; ++i)
            if (store->files[i].id == id) return &store->files[i];
    return NULL;
}

int kernel_userns_file_inherit(KernelUserNamespaces *store, int32_t pid, uint32_t id) {
    KernelUserNsFile *file = kernel_userns_file(store, id);
    if (!file || pid <= 0) return -LINUX_EBADF;
    KernelUserNsFileHold *free_hold = NULL;
    for (unsigned i = 0; i < KERNEL_USERNS_FILE_HOLDS; ++i) {
        KernelUserNsFileHold *hold = &store->holds[i];
        if (hold->id == id && hold->pid == pid) return 0;
        if (!hold->id && !free_hold) free_hold = hold;
    }
    if (!free_hold) return -LINUX_ENFILE;
    *free_hold = (KernelUserNsFileHold){id, pid};
    ++file->holders;
    return 0;
}

int kernel_userns_file_open(KernelUserNamespaces *store, int32_t pid, const KernelUserNsFile *file, uint32_t *id) {
    KernelUserNsFile *slot = NULL;
    for (unsigned i = 0; i < KERNEL_USERNS_FILES; ++i)
        if (!store->files[i].id) { slot = &store->files[i]; break; }
    if (!slot || store->last_file == UINT32_MAX) return -LINUX_ENFILE;
    int error = kernel_userns_retain(store, file->target);
    if (error) return error;
    error = kernel_userns_retain(store, file->opener.user_namespace);
    if (error) { kernel_userns_release(store, file->target); return error; }
    *slot = *file;
    slot->id = ++store->last_file;
    error = kernel_userns_file_inherit(store, pid, slot->id);
    if (error) {
        kernel_userns_release(store, file->opener.user_namespace);
        kernel_userns_release(store, file->target);
        *slot = (KernelUserNsFile){0};
        return error;
    }
    *id = slot->id;
    return 0;
}

static void file_release(KernelUserNamespaces *store, KernelUserNsFileHold *hold) {
    KernelUserNsFile *file = kernel_userns_file(store, hold->id);
    *hold = (KernelUserNsFileHold){0};
    if (file && !--file->holders) {
        kernel_userns_release(store, file->target);
        kernel_userns_release(store, file->opener.user_namespace);
        *file = (KernelUserNsFile){0};
    }
}

void kernel_userns_file_close(KernelUserNamespaces *store, int32_t pid, uint32_t id) {
    for (unsigned i = 0; i < KERNEL_USERNS_FILE_HOLDS; ++i) {
        KernelUserNsFileHold *hold = &store->holds[i];
        if (hold->id == id && hold->pid == pid) { file_release(store, hold); return; }
    }
}

void kernel_userns_files_exit(KernelUserNamespaces *store, int32_t pid) {
    if (!store->last_file) return;
    for (unsigned i = 0; i < KERNEL_USERNS_FILE_HOLDS; ++i)
        if (store->holds[i].id && store->holds[i].pid == pid) file_release(store, &store->holds[i]);
}
