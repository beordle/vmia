// The process table's part that is Darwin's: coalitions, responsibility, policies, code signatures,
// sandboxes, containers and file extensions, by the table's records and under its lock.

#include "personality/darwin/ptable.h"
#include "personality/darwin/shared.h"
#include "core/instance/process_table_internal.h"
#include "core/fd/fd_table.h"
#include "core/task/clock.h"
#include "abi/darwin/sandbox.h"

#include <assert.h>
#include <string.h>

// ---- The area -----------------------------------------------------------------------------------

KernelDarwinProcessArea *kernel_ptable_darwin_area(const KernelPidTable *records) {
    return records->personality_area
               ? (KernelDarwinProcessArea *)((uintptr_t)records + (uintptr_t)records->personality_area) : NULL;
}

// For what only a Darwin program asks: its instance has the area.
static KernelDarwinProcessArea *area(const KernelPidTable *records) {
    KernelDarwinProcessArea *darwin = kernel_ptable_darwin_area(records);
    assert(darwin);
    return darwin;
}

unsigned kernel_ptable_darwin_sandbox_schema(const KernelProcessTable *table) {
    const KernelDarwinProcessArea *darwin = table ? kernel_ptable_darwin_area(table->records) : NULL;
    return darwin ? darwin->sandbox_schema : 0;
}

void kernel_ptable_darwin_format(KernelPidTable *records, KernelDarwinProcessArea *darwin) {
    assert((uintptr_t)darwin > (uintptr_t)records);
    records->personality_area = (uint64_t)((uintptr_t)darwin - (uintptr_t)records);
}

const KernelDarwinRecord *kernel_ptable_darwin_peek(const KernelPidTable *records, const KernelPidRecord *record) {
    static const KernelDarwinRecord none;
    const KernelDarwinProcessArea *darwin = kernel_ptable_darwin_area(records);
    if (!darwin || !atomic_load_explicit(&darwin->used, memory_order_relaxed)) return &none;
    const KernelDarwinRecord *state = &darwin->records[record - records->records];
    return state->identity == record->identity ? state : &none;
}

// Its state's bytes are the used part of its code signature's, which only the counts name.
static KernelDarwinEntitlements *entitlements_of(const KernelPidTable *records, const KernelPidRecord *record) {
    return &area(records)->entitlements[record - records->records];
}

KernelDarwinRecord *kernel_ptable_darwin_record(KernelPidTable *records, const KernelPidRecord *record) {
    KernelDarwinProcessArea *darwin = area(records);
    KernelDarwinRecord *state = &darwin->records[record - records->records];
    if (state->identity == record->identity) return state;
    *state = (KernelDarwinRecord){.identity = record->identity};
    memset(entitlements_of(records, record), 0, offsetof(KernelDarwinEntitlements, bytes));
    atomic_store_explicit(&darwin->used, 1, memory_order_relaxed);
    const KernelPidRecord *parent = record->kind == KERNEL_PID_PROCESS ? live_process(records, record->parent) : NULL;
    if (parent) {
        state->parent_identity = parent->identity;
        state->parent_version = kernel_darwin_process_version(parent, kernel_ptable_darwin_peek(records, parent));
    }
    return state;
}

static uint32_t version_of(const KernelPidTable *records, const KernelPidRecord *process) {
    return kernel_darwin_process_version(process, kernel_ptable_darwin_peek(records, process));
}

static KernelDarwinRecord *slot(KernelPidTable *records, const KernelPidRecord *record) {
    return kernel_ptable_darwin_record(records, record);
}

static void drop_sandbox(KernelPidTable *records, KernelDarwinRecord *state) {
    state->sandbox_permissive = 0;
    if (state->sandbox) --area(records)->sandbox_policies[state->sandbox - 1].references;
    state->sandbox = 0;
}

static void copy_entitlements(KernelDarwinEntitlements *to, const KernelDarwinEntitlements *from) {
    memcpy(to, from, offsetof(KernelDarwinEntitlements, bytes));
    memcpy(to->bytes, from->bytes, from->size <= sizeof(from->bytes) ? from->size : sizeof(from->bytes));
    memcpy(to->xml_bytes, from->xml_bytes, from->xml_size <= sizeof(from->xml_bytes) ? from->xml_size : sizeof(from->xml_bytes));
}

static void record_created(KernelPidTable *records, KernelPidRecord *record, const KernelPidRecord *creator) {
    KernelDarwinProcessArea *darwin = area(records);
    if (!creator) {
        if (!(records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) return;
        // XNU coalitions_init() assigns the root process (PID 1) to default root coalitions:
        // COALITION_TYPE_RESOURCE = 1 (COALITION_ID_KERNEL) and COALITION_TYPE_JETSAM = 2.
        if (darwin->last_coalition < 2) darwin->last_coalition = 2;
        KernelDarwinRecord *state = slot(records, record);
        state->coalitions.id[0] = 1;
        state->coalitions.id[1] = 2;
        return;
    }
    if (!atomic_load_explicit(&darwin->used, memory_order_relaxed)) return;
    const KernelDarwinRecord *from = kernel_ptable_darwin_peek(records, creator);
    if (!from->identity) return; // a Linux process's child is one until it runs a Darwin program
    KernelDarwinRecord *state = slot(records, record);
    memcpy(state->login, from->login, sizeof(state->login));
    memcpy(state->coalitions.id, from->coalitions.id, sizeof(state->coalitions.id));
    state->responsible_pid = from->responsible_pid;
    state->responsible_identity = from->responsible_identity;
    state->sandbox = from->sandbox;
    state->sandbox_permissive = from->sandbox_permissive;
    state->platform_binary = from->platform_binary;
    state->build_platform = from->build_platform;
    state->nice = from->nice;
    state->disk_policy = from->disk_policy;
    state->bg_disk_policy = from->bg_disk_policy;
    memcpy(state->vfs_policy, from->vfs_policy, sizeof(state->vfs_policy));
    memcpy(state->executable_uuid, from->executable_uuid, sizeof(state->executable_uuid));
    if (state->sandbox) ++darwin->sandbox_policies[state->sandbox - 1].references;
    copy_entitlements(entitlements_of(records, record), entitlements_of(records, creator));
}

static void record_released(KernelPidTable *records, KernelPidRecord *record) {
    if (!kernel_ptable_darwin_peek(records, record)->identity) return;
    KernelDarwinRecord *state = slot(records, record);
    if (record->kind == KERNEL_PID_PROCESS) drop_sandbox(records, state);
    state->identity = 0;
}

static void record_program(KernelPidTable *records, KernelPidRecord *record, const void *program) {
    const uint8_t *uuid = program;
    if (uuid) memcpy(slot(records, record)->executable_uuid, uuid, sizeof(slot(records, record)->executable_uuid));
    else if (kernel_ptable_darwin_peek(records, record)->identity)
        memset(slot(records, record)->executable_uuid, 0, sizeof(slot(records, record)->executable_uuid));
}

void kernel_ptable_darwin_attach(KernelProcessTable *table) {
    static const KernelPtablePersonality darwin = {
        .created = record_created, .released = record_released, .program = record_program};
    table->personality = table->records->personality_area ? &darwin : NULL;
}

void kernel_darwin_instance_attach(KernelLocalInstance *local) {
    if (!local->shared->processes.personality_area) return;
    local->instance.personality = kernel_darwin_shared_of(local->shared);
    kernel_ptable_darwin_attach(&local->processes);
}

void kernel_darwin_instance_add(KernelLocalInstance *local) {
    kernel_ptable_darwin_format(&local->shared->processes, &kernel_darwin_shared_of(local->shared)->processes);
    kernel_darwin_instance_attach(local);
}

int kernel_ptable_darwin_get(KernelProcessTable *table, int32_t id, KernelPidRecord *out, KernelDarwinRecord *darwin) {
    lock(table);
    const KernelPidRecord *record = find(table->records, id);
    if (record) {
        *out = *record;
        *darwin = *kernel_ptable_darwin_peek(table->records, record);
    }
    unlock(table);
    return record ? 0 : -LINUX_ESRCH;
}

// ---- What Darwin's calls ask --------------------------------------------------------------------

#define COALITION_MAX_WRITE_BYTES (UINT64_C(1) << 44)

int kernel_ptable_darwin_mempath(KernelProcessTable *table, char mempath[KERNEL_DARWIN_MEMPATH_BYTES], int set) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    if (set) memcpy(area(table->records)->mempath, mempath, KERNEL_DARWIN_MEMPATH_BYTES);
    else memcpy(mempath, area(table->records)->mempath, KERNEL_DARWIN_MEMPATH_BYTES);
    unlock(table);
    return 0;
}

int kernel_ptable_darwin_external_root(KernelProcessTable *table) {
    if (!table) return 0;
    lock(table);
    int external = (table->records->flags & KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT) != 0;
    unlock(table);
    return external;
}

void kernel_ptable_darwin_boot_salt(KernelProcessTable *table, uint64_t salt[2]) {
    lock(table);
    uint64_t *shared = area(table->records)->boot_salt;
    if (!shared[0] && !shared[1]) {
        shared[0] = salt[0];
        shared[1] = salt[1];
    }
    salt[0] = shared[0];
    salt[1] = shared[1];
    unlock(table);
}

static KernelDarwinCoalition *find_coalition(KernelPidTable *records, uint64_t id) {
    if (id)
        for (size_t i = 0; i < KERNEL_DARWIN_COALITIONS; ++i)
            if (area(records)->coalitions[i].id == id) return &area(records)->coalitions[i];
    return NULL;
}

static int coalition_has_members(KernelPidTable *records, const KernelDarwinCoalition *coalition) {
    FOR_EACH_PROCESS(records, process) {
        if (process->state != KERNEL_PID_ZOMBIE && kernel_ptable_darwin_peek(records, process)->coalitions.id[coalition->type] == coalition->id)
            return 1;
    }
    return 0;
}

int kernel_ptable_create_coalition(KernelProcessTable *table, int32_t pid, unsigned flags, uint64_t *id) {
    if (!table) return -LINUX_ENOSYS;
    unsigned type = (flags >> 4) & 15u;
    if ((flags & ~0xff3u) || type >= KERNEL_DARWIN_COALITION_TYPES) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *owner = live_process(records, pid);
    int error = owner ? -LINUX_ENOSPC : -LINUX_ESRCH;
    if (owner && area(records)->last_coalition != UINT64_MAX) {
        for (size_t i = 0; i < KERNEL_DARWIN_COALITIONS; ++i) {
            KernelDarwinCoalition *coalition = &area(records)->coalitions[i];
            if (coalition->id) {
                KernelPidRecord *previous = live_process(records, coalition->owner_pid);
                if ((previous && previous->identity == coalition->owner) || coalition_has_members(records, coalition))
                    continue;
            }
            *id = ++area(records)->last_coalition;
            *coalition = (KernelDarwinCoalition){.id = *id, .owner = owner->identity, .owner_pid = pid,
                                               .flags = flags, .type = type};
            error = 0;
            break;
        }
    }
    unlock(table);
    return error;
}

int kernel_ptable_end_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, int reap) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *caller = live_process(records, pid);
    KernelDarwinCoalition *coalition = find_coalition(records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (reap) {
        if (!coalition->terminating || coalition_has_members(records, coalition)) error = -LINUX_EBUSY;
        else *coalition = (KernelDarwinCoalition){0};
    } else if (coalition->terminating) error = -LINUX_EALREADY;
    else coalition->terminating = 1;
    unlock(table);
    return error;
}

int kernel_ptable_name_coalition(KernelProcessTable *table, int32_t pid, uint64_t id, const char *name) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidRecord *caller = live_process(table->records, pid);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (coalition->type != 1) error = -LINUX_EINVAL; // only a Jetsam coalition has a name
    else {
        memset(coalition->name, 0, sizeof(coalition->name));
        size_t length = strlen(name);
        if (length >= sizeof(coalition->name)) length = sizeof(coalition->name) - 1;
        memcpy(coalition->name, name, length);
    }
    unlock(table);
    return error;
}

int kernel_ptable_set_coalition_write_limit(KernelProcessTable *table, int32_t pid, uint64_t id, int64_t mib) {
    if (!table) return -LINUX_ENOSYS;
    if (mib < -1 || !mib || mib > (int64_t)(COALITION_MAX_WRITE_BYTES >> 20)) return -LINUX_EINVAL;
    lock(table);
    KernelPidRecord *caller = live_process(table->records, pid);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    int error = 0;
    if (!coalition || !caller) error = -LINUX_ESRCH;
    else if (coalition->owner != caller->identity) error = -LINUX_EPERM;
    else if (coalition->type != 0) error = -LINUX_EINVAL;
    else {
        coalition->write_threshold = mib > 0 ? (uint64_t)mib << 20 : 0;
        coalition->write_bytes = 0;
        coalition->write_epoch_ns = kernel_clock_monotonic_ns();
    }
    unlock(table);
    return error;
}

uint64_t kernel_ptable_charge_coalition_write(KernelProcessTable *table, uint64_t id, uint64_t bytes) {
    const int64_t day_ns = INT64_C(86400000000000);
    lock(table);
    KernelDarwinCoalition *coalition = find_coalition(table->records, id);
    uint64_t exceeded = 0;
    if (coalition && coalition->write_threshold) {
        int64_t now = kernel_clock_monotonic_ns();
        if (now - coalition->write_epoch_ns >= day_ns) {
            coalition->write_bytes = 0;
            coalition->write_epoch_ns = now;
        }
        coalition->write_bytes = bytes > UINT64_MAX - coalition->write_bytes ? UINT64_MAX : coalition->write_bytes + bytes;
        if (coalition->write_bytes >= coalition->write_threshold) {
            exceeded = coalition->write_threshold;
            coalition->write_threshold = exceeded <= COALITION_MAX_WRITE_BYTES / 4 ? exceeded * 4 : 0;
        }
    }
    unlock(table);
    return exceeded;
}

int kernel_ptable_join_spawn_coalitions(KernelProcessTable *table, int32_t pid,
                                        const KernelDarwinCoalitionMembership *membership) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *child = live_process(records, pid);
    KernelPidRecord *parent = child ? live_process(records, child->parent) : NULL;
    int error = parent ? 0 : -LINUX_ESRCH;
    for (unsigned type = 0; !error && type < KERNEL_DARWIN_COALITION_TYPES; ++type) {
        if (!membership->id[type]) continue;
        const KernelDarwinCoalition *coalition = find_coalition(records, membership->id[type]);
        if (!coalition || coalition->terminating) error = -LINUX_ESRCH;
        else if (coalition->owner != parent->identity) error = -LINUX_EPERM;
        else if (coalition->type != type || membership->role[type] > 3) error = -LINUX_EINVAL;
    }
    if (!error)
        for (unsigned type = 0; type < KERNEL_DARWIN_COALITION_TYPES; ++type) {
            if (!membership->id[type]) continue;
            slot(records, child)->coalitions.id[type] = membership->id[type];
            slot(records, child)->coalitions.role[type] = membership->role[type];
        }
    unlock(table);
    return error;
}

int kernel_ptable_darwin_start_client(KernelProcessTable *table) {
    // The supervisor registers the first worker before it knows whether the
    // image is ELF or Mach-O. dyld treats PID 1 as launchd. Keep a standalone
    // Mach-O in the root namespace with the worker's ordinary native PID.
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *root = live_process(records, 1);
    int result = -LINUX_EINVAL;
    if (table->self == 1 && root && !root->parent && !root->pid_namespace &&
        root->identity == records->last_identity &&
        !(records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && root->host > 1 && root->host <= INT32_MAX &&
        !find(records, (int32_t)root->host)) {
        result = (int32_t)root->host;
        index_unlink(records, root);
        root->id = root->tgid = result;
        index_link(records, root);
        if (root->pgid == 1) root->pgid = result;
        if (root->sid == 1) root->sid = result;
        if (!records->last) records->last = 1;
        table->self = result;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_start_init(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidTable *records = table->records;
    KernelDarwinProcessArea *darwin = kernel_ptable_darwin_area(records);
    int error = darwin && (records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && !darwin->init ? 0 : -LINUX_EINVAL;
    if (!error) error = kernel_ptable_new_pid_namespace_locked(table, pid, 0);
    if (!error) {
        darwin->init = pid;
        darwin->init_identity = live_process(records, pid)->identity;
    }
    unlock(table);
    return error;
}

int kernel_ptable_darwin_join_init(KernelProcessTable *table, int32_t pid) {
    lock(table);
    KernelPidTable *records = table->records;
    int error = 0;
    if ((records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && !area(records)->init) error = -LINUX_EAGAIN;
    if (area(records)->init) {
        const KernelPidRecord *init = live_process(records, area(records)->init);
        KernelPidRecord *member = live_process(records, pid);
        KernelPidNamespace *ns = init ? pidns_find(records, init->pid_namespace) : NULL;
        if (!init || init->identity != area(records)->init_identity || !ns || ns->dead) error = -LINUX_ESRCH;
        else if (!member || member->parent || member->pid_namespace) error = -LINUX_EINVAL;
        else {
            uint16_t ids[KERNEL_PID_NS_DEPTH] = {0};
            error = pidns_assign(records, init, ids);
            if (!error) {
                ++ns->references;
                member->pid_namespace = ns->id;
                memcpy(member->ns_pid, ids, sizeof(ids));
                memcpy(member->ns_pgid, ids, sizeof(ids));
                memcpy(member->ns_sid, ids, sizeof(ids));
            }
        }
    }
    unlock(table);
    return error;
}

int kernel_ptable_darwin_is_init(KernelProcessTable *table, int32_t pid) {
    if (!table) return 0;
    lock(table);
    const KernelPidRecord *process = live_process(table->records, pid);
    int init = process && area(table->records)->init == pid &&
               area(table->records)->init_identity == process->identity;
    unlock(table);
    return init;
}

void kernel_ptable_darwin_responsibility_on_exec(KernelProcessTable *table, int32_t pid, int disclaim) {
    if (!table) return;
    lock(table);
    KernelPidRecord *record = live_process(table->records, pid);
    if (record && (disclaim || !kernel_ptable_darwin_peek(table->records, record)->responsible_identity)) {
        slot(table->records, record)->responsible_pid = pid;
        slot(table->records, record)->responsible_identity = record->identity;
    }
    unlock(table);
}

int kernel_ptable_darwin_responsibility(KernelProcessTable *table, int32_t observer, int32_t target,
                                       uint64_t *pid, uint64_t *identity) {
    if (!table) return -LINUX_EOPNOTSUPP;
    if (target <= 0) return -LINUX_ESRCH;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, ns, target));
    int error = -LINUX_ESRCH;
    if (process) {
        int32_t owner = kernel_ptable_darwin_peek(records, process)->responsible_pid ? kernel_ptable_darwin_peek(records, process)->responsible_pid : process->id;
        *identity = kernel_ptable_darwin_peek(records, process)->responsible_identity ? kernel_ptable_darwin_peek(records, process)->responsible_identity : process->identity;
        const KernelPidRecord *record = live_process(records, owner);
        *pid = record && record->identity == *identity ? (uint64_t)pidns_visible(records, ns, owner) : 0;
        if (!*pid) *identity = 0;
        error = 0;
    }
    unlock(table);
    return error;
}

static int darwin_dirty_change(KernelPidTable *records, KernelPidRecord *process, int self, uint32_t operation, uint32_t flags) {
    enum {
        TRACKED = 1, ALLOWS_IDLE_EXIT = 2, DEFER = 4, LAUNCH_IN_PROGRESS = 8, DEFER_ALWAYS = 0x10,
        SHUTDOWN_ON_CLEAN = 0x20, IS_DIRTY = 0x100, REPORT_DIRTY = 4,
        DEFERRALS = DEFER | DEFER_ALWAYS,
    };
    uint16_t state = kernel_ptable_darwin_peek(records, process)->dirty_flags;
    if (operation != KERNEL_DARWIN_DIRTY_GET && process->exiting) return -LINUX_EBUSY;
    uint16_t next = state;
    switch (operation) {
    case KERNEL_DARWIN_DIRTY_TRACK:
        if (flags & SHUTDOWN_ON_CLEAN) return -LINUX_EOPNOTSUPP; // requires an idle termination policy
        if (flags & ~(TRACKED | ALLOWS_IDLE_EXIT | DEFERRALS | LAUNCH_IN_PROGRESS) ||
            ((flags & (ALLOWS_IDLE_EXIT | LAUNCH_IN_PROGRESS)) && !(flags & TRACKED)) ||
            ((flags & DEFERRALS) && (!(flags & ALLOWS_IDLE_EXIT) || (flags & DEFERRALS) == DEFERRALS)))
            return -LINUX_EINVAL;
        next = state | (uint16_t)flags;
        break;
    case KERNEL_DARWIN_DIRTY_SET:
        if (!self) return -LINUX_EOPNOTSUPP; // remote dirty updates participate in shutdown
        if (!(state & TRACKED)) return -LINUX_EINVAL;
        if (!!flags == !!(state & IS_DIRTY)) return -LINUX_EALREADY;
        next = flags ? (uint16_t)(state | IS_DIRTY) : (uint16_t)(state & ~IS_DIRTY);
        break;
    case KERNEL_DARWIN_DIRTY_GET:
        return (state & (TRACKED | ALLOWS_IDLE_EXIT | LAUNCH_IN_PROGRESS)) |
               (state & IS_DIRTY ? REPORT_DIRTY : 0);
    case KERNEL_DARWIN_DIRTY_CLEAR:
        if (!(state & TRACKED) || !(flags & (LAUNCH_IN_PROGRESS | DEFERRALS))) return -LINUX_EINVAL;
        if (flags & DEFERRALS) state &= ~DEFERRALS;
        if (flags & LAUNCH_IN_PROGRESS) state &= ~LAUNCH_IN_PROGRESS;
        next = state;
        break;
    default:
        return -LINUX_EINVAL;
    }
    KernelDarwinRecord *dr = slot(records, process);
    dr->dirty_flags = next;
    int idle_clean = (next & (TRACKED | ALLOWS_IDLE_EXIT)) == (TRACKED | ALLOWS_IDLE_EXIT) &&
                     !(next & (IS_DIRTY | LAUNCH_IN_PROGRESS));
    if (idle_clean) {
        if (!dr->clean_since_ns) {
            int64_t now = kernel_clock_monotonic_ns();
            dr->clean_since_ns = now > 0 ? (uint64_t)now : 1u;
        }
    } else {
        dr->clean_since_ns = 0;
    }
    return 0;
}

static const uint8_t *sandbox_policy_bytes(const KernelPidTable *records, const KernelDarwinSandboxPolicy *policy) {
    if (!records || !policy || !policy->size) return NULL;
    if (policy->offset > KERNEL_DARWIN_SANDBOX_POOL_BYTES ||
        policy->size > KERNEL_DARWIN_SANDBOX_POOL_BYTES - policy->offset)
        return NULL;
    return area(records)->sandbox_pool + policy->offset;
}

static int sandbox_pool_alloc(const KernelPidTable *records, size_t size, uint32_t *out_offset) {
    size_t need = (size + 7u) & ~(size_t)7u;
    if (!need || need > KERNEL_DARWIN_SANDBOX_POOL_BYTES) return -LINUX_ENOSPC;
    struct { uint32_t start, end; } used[KERNEL_DARWIN_SANDBOX_SLOTS];
    unsigned count = 0;
    for (unsigned i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i) {
        const KernelDarwinSandboxPolicy *p = &area(records)->sandbox_policies[i];
        if (!p->references || !p->size) continue;
        uint32_t start = p->offset;
        size_t aligned = ((size_t)p->size + 7u) & ~(size_t)7u;
        uint32_t end = (start <= KERNEL_DARWIN_SANDBOX_POOL_BYTES && aligned <= KERNEL_DARWIN_SANDBOX_POOL_BYTES - start)
            ? (uint32_t)(start + aligned) : KERNEL_DARWIN_SANDBOX_POOL_BYTES;
        unsigned pos = count++;
        while (pos > 0 && used[pos - 1].start > start) {
            used[pos] = used[pos - 1];
            --pos;
        }
        used[pos].start = start;
        used[pos].end = end;
    }
    uint32_t cursor = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (used[i].start > cursor && (size_t)(used[i].start - cursor) >= need) {
            *out_offset = cursor;
            return 0;
        }
        if (used[i].end > cursor) cursor = used[i].end;
    }
    if ((size_t)(KERNEL_DARWIN_SANDBOX_POOL_BYTES - cursor) >= need) {
        *out_offset = cursor;
        return 0;
    }
    return -LINUX_ENOSPC;
}

// The policy `record`'s process runs under, NULL for none. The slot number is read once.
static const KernelDarwinSandboxPolicy *sandbox_policy_of(const KernelPidTable *records, const KernelPidRecord *record) {
    unsigned number = kernel_ptable_darwin_peek(records, record)->sandbox;
    return number ? &area(records)->sandbox_policies[number - 1] : NULL;
}

static int sandbox_process_target(const KernelPidTable *records, const KernelPidRecord *actor,
                                  unsigned operation, unsigned relation) {
    const KernelDarwinSandboxPolicy *policy = actor ? sandbox_policy_of(records, actor) : NULL;
    if (!policy) return 0;
    DarwinSandboxProfile profile;
    int denied = darwin_sandbox_profile_decode(sandbox_policy_bytes(records, policy), policy->size, &profile);
    if (!denied) denied = darwin_sandbox_target_decision(&profile, operation, relation);
    return denied ? -LINUX_EPERM : 0;
}

static unsigned process_relation(const KernelPidTable *records, const KernelPidRecord *actor, const KernelPidRecord *target) {
    if (!actor || !target) return DARWIN_SANDBOX_TARGET_OTHERS;
    if (target->id == actor->id) return DARWIN_SANDBOX_TARGET_SELF;
    if (target->id == 1) return DARWIN_SANDBOX_TARGET_INITPROC;
    if (target->parent == actor->id) return DARWIN_SANDBOX_TARGET_CHILD;
    unsigned sandbox = kernel_ptable_darwin_peek(records, actor)->sandbox;
    if (sandbox && kernel_ptable_darwin_peek(records, target)->sandbox == sandbox)
        return DARWIN_SANDBOX_TARGET_SAME_SANDBOX;
    if (target->pgid == actor->pgid) return DARWIN_SANDBOX_TARGET_PGRP;
    return DARWIN_SANDBOX_TARGET_OTHERS;
}

int kernel_ptable_darwin_proc_access(KernelProcessTable *table, int32_t observer, int32_t target,
                                     unsigned operation) {
    if (!table || !kernel_ptable_darwin_sandbox_schema(table)) return 0;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *actor = live_process(records, observer);
    const KernelPidRecord *process = target == observer ? actor : find_process(records, target);
    int result = sandbox_process_target(records, actor, operation, process_relation(table->records, actor, process));
    unlock(table);
    return result;
}

int kernel_ptable_darwin_dirty(KernelProcessTable *table, int32_t observer, int32_t target,
                              const KernelCredentials *caller, uint32_t operation, uint32_t flags) {
    if (!table) return -LINUX_EOPNOTSUPP;
    lock(table);
    KernelPidTable *records = table->records;
    int32_t pid = pidns_resolve(records, pidns_for(records, observer), target);
    KernelPidRecord *process = find_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && (operation == KERNEL_DARWIN_DIRTY_GET || process->state != KERNEL_PID_ZOMBIE)) {
        const int self = observer == pid;
        result = 0;
        if (!self && operation == KERNEL_DARWIN_DIRTY_TRACK && process->parent != observer &&
            !kernel_userns_capable(&records->user_namespaces, caller, process->cred.user_namespace, KERNEL_CAP_KILL))
            result = -LINUX_EPERM;
        if (!self && (operation == KERNEL_DARWIN_DIRTY_SET || operation == KERNEL_DARWIN_DIRTY_CLEAR))
            result = kernel_cred_may_signal(caller, process->cred.uid, process->cred.suid, 9, 0);
        if (!result) {
            const KernelPidRecord *actor = live_process(records, observer);
            result = sandbox_process_target(records, actor,
                                            DARWIN_SANDBOX_PROCESS_DIRTYCONTROL, process_relation(table->records, actor, process));
        }
        if (!result) result = darwin_dirty_change(table->records, process, self, operation, flags);
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_memorystatus_managed(KernelProcessTable *table, int32_t observer, int32_t target,
                                              int set, int *managed) {
    if (!table) return -LINUX_EOPNOTSUPP;
    lock(table);
    KernelPidTable *records = table->records;
    int32_t pid = pidns_resolve(records, pidns_for(records, observer), target);
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process) {
        if (set) slot(records, process)->memorystatus_managed = (uint8_t)(*managed != 0);
        else if (managed) *managed = (int)kernel_ptable_darwin_peek(records, process)->memorystatus_managed;
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_set_suspended(KernelProcessTable *table, int32_t observer, int32_t target,
                                       int suspended, uint64_t now_ns) {
    if (!table) return -LINUX_EOPNOTSUPP;
    lock(table);
    KernelPidTable *records = table->records;
    int32_t pid = pidns_resolve(records, pidns_for(records, observer), target);
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process) {
        KernelDarwinRecord *dr = slot(records, process);
        dr->pid_suspended = (uint8_t)(suspended != 0);
        dr->suspended_at_ns = suspended ? now_ns : 0;
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_set_jetsam_priority(KernelProcessTable *table, int32_t observer, int32_t target,
                                             int32_t priority, uint64_t now_ns) {
    if (!table) return -LINUX_EOPNOTSUPP;
    lock(table);
    KernelPidTable *records = table->records;
    int32_t pid = pidns_resolve(records, pidns_for(records, observer), target);
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process) {
        KernelDarwinRecord *dr = slot(records, process);
        dr->jetsam_priority_set = 1;
        dr->jetsam_priority = priority;
        if (priority < 10) { // below JETSAM_PRIORITY_FOREGROUND (10)
            if (!dr->suspended_at_ns) dr->suspended_at_ns = now_ns;
        } else if (!dr->pid_suspended) {
            dr->suspended_at_ns = 0;
        }
        result = 0;
    }
    unlock(table);
    return result;
}

void kernel_ptable_darwin_set_jetsam_budget(KernelProcessTable *table, uint32_t budget) {
    if (!table) return;
    lock(table);
    area(table->records)->jetsam_budget = budget;
    area(table->records)->jetsam_budget_set = 1;
    unlock(table);
}

int32_t kernel_ptable_darwin_pick_jetsam_victim(KernelProcessTable *table, int32_t observer,
                                                int32_t exclude_pid, uint32_t default_budget,
                                                uint64_t now_ns) {
    if (!table) return 0;
    lock(table);
    KernelPidTable *records = table->records;
    uint32_t budget = area(records)->jetsam_budget_set ? area(records)->jetsam_budget : default_budget;
    if (!budget) {
        unlock(table);
        return 0;
    }
    const KernelPidNamespace *ns = pidns_for(records, observer);
    // Require un-suspended background processes to remain idle at priority <= 3 for a grace
    // period before eviction so active ExtensionKit/RunningBoard transitions are never killed
    // mid-flight (2s normally; 500ms when within 2 processes of the hard budget cliff).
    enum { DIRTY_TRACK = 1u, DIRTY_ALLOW_IDLE = 2u, DIRTY_LAUNCHING = 8u, DIRTY_IS_DIRTY = 0x100u };
    const uint64_t normal_grace_ns = UINT64_C(2000000000);
    const uint64_t urgent_grace_ns = UINT64_C(500000000);
    uint32_t live_count = 0;
    uint32_t unmanaged_count = 0;
    FOR_EACH_PROCESS(records, process) {
        if (process->state == KERNEL_PID_ZOMBIE || (process->flags & KERNEL_PID_HOST_GONE) ||
            !pidns_visible(records, ns, process->id))
            continue;
        const KernelDarwinRecord *dr = kernel_ptable_darwin_peek(records, process);
        if (dr->jetsam_evicted) continue;
        live_count++;
        int idle_clean = (dr->dirty_flags & (DIRTY_TRACK | DIRTY_ALLOW_IDLE | DIRTY_LAUNCHING | DIRTY_IS_DIRTY)) ==
                         (DIRTY_TRACK | DIRTY_ALLOW_IDLE);
        if (process->id <= 1 || (!dr->memorystatus_managed && !idle_clean)) unmanaged_count++;
    }
    const int at_hard_cliff = (budget > 1u && live_count >= budget - 1u);
    const uint64_t bg_grace_ns = at_hard_cliff ? 0u
                               : ((budget > 2u && live_count >= budget - 2u) ? urgent_grace_ns : normal_grace_ns);
    const uint64_t idle_xpc_grace_ns = at_hard_cliff ? 0u : UINT64_C(15000000000);
    KernelPidRecord *oldest_idle_xpc = NULL;
    uint64_t oldest_idle_xpc_ns = UINT64_MAX;
    int oldest_idle_xpc_core = 1;
    KernelPidRecord *oldest_susp = NULL;
    uint64_t oldest_susp_ns = UINT64_MAX;
    KernelPidRecord *oldest_bg = NULL;
    int32_t lowest_bg_prio = INT32_MAX;
    uint64_t oldest_bg_ns = UINT64_MAX;
    KernelPidRecord *oldest_nonfg = NULL;
    int32_t lowest_nonfg_prio = INT32_MAX;
    uint64_t oldest_nonfg_ns = UINT64_MAX;
    KernelPidRecord *oldest_young_bg = NULL;
    int32_t lowest_young_bg_prio = INT32_MAX;
    uint64_t oldest_young_bg_start_ns = UINT64_MAX;
    KernelPidRecord *oldest_cliff_managed = NULL;
    uint64_t oldest_cliff_start_ns = UINT64_MAX;
    KernelPidRecord *oldest_launching = NULL;
    uint64_t oldest_launching_start_ns = UINT64_MAX;
    KernelPidRecord *oldest_overcap_fg = NULL;
    uint64_t oldest_overcap_fg_ns = UINT64_MAX;
    uint32_t fg_managed_count = 0;
    const uint64_t launch_protect_ns = UINT64_C(400000000); // 400ms bootstrap check-in window
    FOR_EACH_PROCESS(records, process) {
        if (process->state == KERNEL_PID_ZOMBIE || process->exiting || process->fatal_signal ||
            (process->flags & KERNEL_PID_HOST_GONE) || !pidns_visible(records, ns, process->id))
            continue;
        if (process->id <= 1 || process->id == observer || process->id == exclude_pid) continue;
        const KernelDarwinRecord *dr = kernel_ptable_darwin_peek(records, process);
        if (dr->jetsam_evicted) continue;
        int idle_clean = (dr->dirty_flags & (DIRTY_TRACK | DIRTY_ALLOW_IDLE | DIRTY_LAUNCHING | DIRTY_IS_DIRTY)) ==
                         (DIRTY_TRACK | DIRTY_ALLOW_IDLE);
        if (idle_clean && !dr->memorystatus_managed) {
            uint64_t since = dr->clean_since_ns ? dr->clean_since_ns : process->start_ns;
            if (now_ns >= since + idle_xpc_grace_ns) {
                int is_core_svc = (!strncmp(process->comm, "tccd", 4) ||
                                   !strncmp(process->comm, "containermanage", 15) ||
                                   !strncmp(process->comm, "iconservicesage", 15) ||
                                   !strncmp(process->comm, "fontservicesd", 13) ||
                                   !strncmp(process->comm, "UserFontManager", 15) ||
                                   !strncmp(process->comm, "lsd", 3) ||
                                   !strncmp(process->comm, "cfprefsd", 8) ||
                                   !strncmp(process->comm, "pkd", 3) ||
                                   !strncmp(process->comm, "trustd", 6) ||
                                   !strncmp(process->comm, "systemstatusd", 13));
                if (!oldest_idle_xpc || (is_core_svc < oldest_idle_xpc_core) ||
                    (is_core_svc == oldest_idle_xpc_core && since < oldest_idle_xpc_ns)) {
                    oldest_idle_xpc_core = is_core_svc;
                    oldest_idle_xpc_ns = since;
                    oldest_idle_xpc = process;
                }
            }
            continue;
        }
        if (!dr->memorystatus_managed) continue;
        int is_launching = (!strncmp(process->comm, "xpcproxy", 8) ||
                            (dr->dirty_flags & DIRTY_LAUNCHING) != 0 ||
                            ((!dr->jetsam_priority_set || dr->jetsam_priority == 0) &&
                             !dr->pid_suspended && process->start_ns > 0 &&
                             now_ns >= process->start_ns &&
                             now_ns - process->start_ns < launch_protect_ns));
        if (is_launching) {
            if (process->start_ns < oldest_launching_start_ns) {
                oldest_launching_start_ns = process->start_ns;
                oldest_launching = process;
            }
            continue;
        }
        if (dr->pid_suspended && dr->suspended_at_ns < oldest_susp_ns) {
            oldest_susp_ns = dr->suspended_at_ns;
            oldest_susp = process;
        } else if (dr->jetsam_priority_set && dr->jetsam_priority <= 3 &&
                   (at_hard_cliff || (dr->suspended_at_ns > 0 && now_ns >= dr->suspended_at_ns + bg_grace_ns)) &&
                   (dr->jetsam_priority < lowest_bg_prio ||
                    (dr->jetsam_priority == lowest_bg_prio && dr->suspended_at_ns < oldest_bg_ns))) {
            lowest_bg_prio = dr->jetsam_priority;
            oldest_bg_ns = dr->suspended_at_ns;
            oldest_bg = process;
        } else if (dr->jetsam_priority_set && dr->jetsam_priority <= 4 &&
                   (dr->jetsam_priority < lowest_young_bg_prio ||
                    (dr->jetsam_priority == lowest_young_bg_prio && process->start_ns < oldest_young_bg_start_ns))) {
            lowest_young_bg_prio = dr->jetsam_priority;
            oldest_young_bg_start_ns = process->start_ns;
            oldest_young_bg = process;
        } else if (dr->jetsam_priority_set && dr->jetsam_priority > 3 && dr->jetsam_priority < 10 &&
                   (at_hard_cliff || (dr->suspended_at_ns > 0 && now_ns >= dr->suspended_at_ns + bg_grace_ns)) &&
                   (dr->jetsam_priority < lowest_nonfg_prio ||
                    (dr->jetsam_priority == lowest_nonfg_prio && dr->suspended_at_ns < oldest_nonfg_ns))) {
            lowest_nonfg_prio = dr->jetsam_priority;
            oldest_nonfg_ns = dr->suspended_at_ns;
            oldest_nonfg = process;
        } else if (at_hard_cliff && !dr->jetsam_priority_set) {
            if (process->start_ns < oldest_cliff_start_ns) {
                oldest_cliff_start_ns = process->start_ns;
                oldest_cliff_managed = process;
            }
        } else if (dr->jetsam_priority_set && dr->jetsam_priority >= 10) {
            fg_managed_count++;
            if (strcmp(process->comm, "SpringBoard") != 0 && strcmp(process->comm, "backboardd") != 0 &&
                process->start_ns < oldest_overcap_fg_ns) {
                oldest_overcap_fg_ns = process->start_ns;
                oldest_overcap_fg = process;
            }
        }
    }
    uint32_t susp_cap = budget > 4u ? budget - 4u : budget;
    uint32_t susp_thresh = budget > 8u ? budget - 8u : budget;
    if (susp_thresh < unmanaged_count + 1u) susp_thresh = unmanaged_count + 1u;
    if (susp_thresh > susp_cap) susp_thresh = susp_cap;

    uint32_t bg_cap = budget > 3u ? budget - 3u : budget;
    uint32_t bg_thresh = budget > 5u ? budget - 5u : budget;
    if (bg_thresh < unmanaged_count + 2u) bg_thresh = unmanaged_count + 2u;
    if (bg_thresh > bg_cap) bg_thresh = bg_cap;

    int32_t victim = 0;
    KernelPidRecord *pick = NULL;
    // Always evict RunningBoard-managed suspended/background apps & widget .appexes BEFORE
    // reaping warm idle-exit XPC daemons, so SpringBoard boot services (iconservicesagent,
    // containermanagerd, tccd, fontservicesd) never thrash-respawn during Home Screen load.
    if (oldest_susp && (live_count > susp_thresh || at_hard_cliff)) {
        pick = oldest_susp;
    } else if (oldest_bg && (live_count > bg_thresh || at_hard_cliff)) {
        pick = oldest_bg;
    } else if (oldest_nonfg && (live_count >= bg_cap || at_hard_cliff)) {
        pick = oldest_nonfg;
    } else if (oldest_young_bg && at_hard_cliff) {
        pick = oldest_young_bg;
    } else if (oldest_cliff_managed && at_hard_cliff) {
        pick = oldest_cliff_managed;
    } else if (oldest_idle_xpc && !oldest_idle_xpc_core && (at_hard_cliff || (budget > 2u && live_count >= budget - 2u))) {
        pick = oldest_idle_xpc;
    } else if (oldest_idle_xpc && live_count >= budget) {
        pick = oldest_idle_xpc;
    } else if (oldest_launching && live_count >= budget) {
        pick = oldest_launching;
    } else if (live_count >= budget && fg_managed_count >= 3u && oldest_overcap_fg) {
        pick = oldest_overcap_fg;
    }
    if (pick) {
        KernelDarwinRecord *dr = slot(records, pick);
        dr->jetsam_evicted = 1;
        dr->pid_suspended = 0;
        dr->jetsam_priority_set = 0;
        dr->clean_since_ns = 0;
        victim = pick->id;
    }
    unlock(table);
    return victim;
}

static int darwin_set_priority(KernelPidTable *records, const KernelPidRecord *actor, KernelPidRecord *target,
                               const KernelCredentials *caller, int nice) {
    int error = sandbox_process_target(records, actor, DARWIN_SANDBOX_SYSTEM_SCHED, process_relation(records, actor, target));
    if (error) return error;
    int privileged = kernel_userns_capable(&records->user_namespaces, caller, target->cred.user_namespace,
                                           KERNEL_CAP_SYS_NICE);
    if (target->cred.euid != caller->euid && target->cred.euid != caller->uid && !privileged) return -LINUX_EPERM;
    if (nice < kernel_ptable_darwin_peek(records, target)->nice && !privileged) return -LINUX_EACCES;
    slot(records, target)->nice = (int8_t)nice;
    return 0;
}

int kernel_ptable_darwin_priority(KernelProcessTable *table, int32_t observer, const KernelCredentials *caller,
                                 enum KernelDarwinPriorityScope scope, uint32_t who, int set, int *nice) {
    if (!table) return -LINUX_EOPNOTSUPP;
    enum { NICE_MIN = -20, NICE_MAX = 20 };
    if (set && *nice < NICE_MIN) *nice = NICE_MIN;
    if (set && *nice > NICE_MAX) *nice = NICE_MAX;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *actor = live_process(records, observer);
    int result = -LINUX_ESRCH;
    if (actor && scope == DARWIN_PRIORITY_PROCESS) {
        const KernelPidNamespace *ns = pidns_for(records, observer);
        KernelPidRecord *target = who ? live_process(records, pidns_resolve(records, ns, (int32_t)who)) : actor;
        if (target) {
            result = set ? darwin_set_priority(records, actor, target, caller, *nice) : 0;
            if (!set) *nice = kernel_ptable_darwin_peek(records, target)->nice;
        }
    } else if (actor) {
        const KernelPidNamespace *ns = pidns_for(records, observer);
        int32_t group = scope == DARWIN_PRIORITY_GROUP
            ? (who ? pidns_group(records, ns, (int32_t)who, 0, 1) : actor->pgid) : 0;
        int minimum = NICE_MAX;
        FOR_EACH_PROCESS(records, target) {
            if (target->state == KERNEL_PID_ZOMBIE || target->exiting ||
                !pidns_visible(records, ns, target->id)) continue;
            if (scope == DARWIN_PRIORITY_GROUP ? !group || target->pgid != group : target->cred.euid != who) continue;
            if (result == -LINUX_ESRCH) result = 0;
            if (set) {
                int error = darwin_set_priority(records, actor, target, caller, *nice);
                if (error && !result) result = error;
            } else if (kernel_ptable_darwin_peek(records, target)->nice < minimum) {
                minimum = kernel_ptable_darwin_peek(records, target)->nice;
            }
        }
        if (!set && !result) *nice = minimum;
    }
    unlock(table);
    return result;
}

// The caller has already verified receipt of the child's self port. Check
// the live parent/child relationship and image version under the update lock.
int kernel_ptable_darwin_task_policy(KernelProcessTable *table, int32_t caller, int32_t child,
                                     uint64_t identity, uint32_t version, int suppression, int set,
                                     KernelDarwinTaskPolicy *policy) {
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *owner = live_process(records, caller);
    KernelPidRecord *target = child ? live_process(records, pidns_resolve(records, pidns_for(records, caller), child)) : owner;
    int result = -LINUX_ESRCH;
    if (owner && target && !target->exiting &&
        (!child || (target->parent == caller && slot(records, target)->parent_identity == owner->identity &&
                    target->identity == identity && version_of(records, target) == version))) {
        KernelDarwinTaskPolicy *stored = &slot(records, target)->task_policy;
        if (!set) *policy = *stored;
        else if (suppression) memcpy(stored->suppression, policy->suppression, sizeof(stored->suppression));
        else stored->role = policy->role;
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_disk_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                    enum KernelDarwinDiskScope scope, int set, int32_t *policy) {
    if (!table) return -LINUX_EOPNOTSUPP;
    enum { DISK_DEFAULT, DISK_IMPORTANT, DISK_PASSIVE, DISK_THROTTLE, DISK_UTILITY, DISK_STANDARD };
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = process ? sandbox_process_target(records, process,
        set ? DARWIN_SANDBOX_IOPOLICY_SET : DARWIN_SANDBOX_IOPOLICY_GET, DARWIN_SANDBOX_TARGET_SELF) : -LINUX_ESRCH;
    if (!result) {
        uint8_t *stored = &slot(records, process)->disk_policy;
        if (scope == DARWIN_DISK_BACKGROUND) stored = &slot(records, process)->bg_disk_policy;
        if (scope == DARWIN_DISK_THREAD) {
            KernelPidRecord *thread = find(records, tid);
            stored = thread && thread->tgid == pid ? &slot(records, thread)->thread_disk_policy : NULL;
        }
        if (!stored) {
            result = -LINUX_ESRCH;
        } else if (!set) {
            *policy = scope == DARWIN_DISK_BACKGROUND && *stored == DISK_DEFAULT ? DISK_UTILITY : *stored;
        } else if (*policy < DISK_DEFAULT || *policy > DISK_STANDARD ||
                   (scope == DARWIN_DISK_BACKGROUND && *policy != DISK_DEFAULT &&
                    *policy != DISK_THROTTLE && *policy != DISK_UTILITY)) {
            result = -LINUX_EINVAL;
        } else {
            *stored = *policy == DISK_IMPORTANT ? DISK_DEFAULT : (uint8_t)*policy;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_vfs_policy(KernelProcessTable *table, int32_t pid, int32_t tid,
                                   enum KernelDarwinDiskScope scope, int32_t type, int set, int32_t *policy) {
    if (!table) return -LINUX_EOPNOTSUPP;
    if (type < 0 || type >= 16 || (scope != DARWIN_DISK_PROCESS && scope != DARWIN_DISK_THREAD))
        return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = process ? sandbox_process_target(records, process,
        set ? DARWIN_SANDBOX_IOPOLICY_SET : DARWIN_SANDBOX_IOPOLICY_GET, DARWIN_SANDBOX_TARGET_SELF) : -LINUX_ESRCH;
    if (!result) {
        uint8_t *stored = &slot(records, process)->vfs_policy[type];
        if (scope == DARWIN_DISK_THREAD) {
            KernelPidRecord *thread = find(records, tid);
            stored = thread && thread->tgid == pid ? &slot(records, thread)->thread_vfs_policy[type] : NULL;
        }
        if (!stored) {
            result = -LINUX_ESRCH;
        } else if (!set) {
            *policy = *stored;
        } else if (*policy < 0 || *policy > UINT8_MAX) {
            result = -LINUX_EINVAL;
        } else {
            *stored = (uint8_t)*policy;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_pidinfo(KernelProcessTable *table, int32_t observer, int32_t pid, int include_zombie,
                                 const KernelCredentials *same_user, KernelPidRecord *out,
                                 KernelDarwinRecord *darwin) {
    if (pid <= 0) return -LINUX_ESRCH;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *record = find_process(records, pidns_resolve(records, ns, pid));
    int result = -LINUX_ESRCH;
    if (record && (include_zombie || record->state != KERNEL_PID_ZOMBIE)) {
        const KernelPidRecord *actor = live_process(records, observer);
        result = sandbox_process_target(records, actor, DARWIN_SANDBOX_PROCESS_PIDINFO,
                                        process_relation(table->records, actor, record));
        if (!result && same_user && same_user->euid != record->cred.euid &&
            !kernel_userns_capable(&records->user_namespaces, same_user, record->cred.user_namespace, KERNEL_CAP_SYS_PTRACE))
            result = -LINUX_EPERM;
        if (!result) {
            *out = *record;
            *darwin = *kernel_ptable_darwin_peek(records, record);
            out->id = pid;
            out->parent = pidns_visible(records, ns, record->parent);
            out->pgid = pidns_group(records, ns, record->pgid, 0, 0);
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_pidpath(KernelProcessTable *table, int32_t observer, int32_t pid,
                                 char *out, size_t capacity) {
    if (pid <= 0) return -LINUX_ESRCH;
    if (!capacity) return -LINUX_ENOMEM;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidNamespace *ns = pidns_for(records, observer);
    const KernelPidRecord *record = find_process(records, pidns_resolve(records, ns, pid));
    int result = -LINUX_ESRCH;
    if (record && record->state != KERNEL_PID_ZOMBIE) {
        const KernelPidRecord *actor = live_process(records, observer);
        result = sandbox_process_target(records, actor, DARWIN_SANDBOX_PROCESS_PIDINFO,
                                        process_relation(table->records, actor, record));
        if (!result) {
            const char *exe = program_of(records, record)->exe;
            size_t length = strlen(exe);
            if (!length) result = -LINUX_ENOENT;
            else if (length >= capacity) result = -LINUX_ENOMEM;
            else memcpy(out, exe, length + 1);
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_listpids(KernelProcessTable *table, int32_t observer, unsigned type, uint32_t filter,
                                  int32_t *ids, unsigned capacity) {
    if (!table) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    int count = sandbox_process_target(records, live_process(records, observer), DARWIN_SANDBOX_PROCESS_LISTPIDS, 0);
    if (count || (ids && !capacity)) {
        unlock(table);
        return count ? count : -LINUX_ENOMEM;
    }
    const KernelPidNamespace *ns = pidns_for(records, observer);
    FOR_EACH_PROCESS(records, record) {
        int32_t pid = pidns_visible(records, ns, record->id);
        if (!pid) continue;
        if (ids) {
            switch (type) {
            case KERNEL_DARWIN_PROC_ALL: break;
            case KERNEL_DARWIN_PROC_PGRP:
                if ((uint32_t)(ns ? record->ns_pgid[ns->depth - 1] : record->pgid) != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_UID:
                if (record->cred.euid != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_RUID:
                if (record->cred.uid != filter) continue;
                break;
            case KERNEL_DARWIN_PROC_PPID:
                if ((uint32_t)pidns_visible(records, ns, record->parent) != filter) continue;
                break;
            default:
                // There are no Darwin device numbers for controlling TTYs or kdebug-marked processes.
                continue;
            }
            ids[count] = pid;
        }
        ++count;
        if (ids && (unsigned)count == capacity) break;
    }
    unlock(table);
    return count;
}

int kernel_ptable_install_darwin_sandbox(KernelProcessTable *table, int32_t pid, const uint8_t *bytes, size_t size) {
    if (!table) return -LINUX_EOPNOTSUPP;
    KernelPidTable *records = table->records;
    int permissive = 0;
    if (!kernel_ptable_darwin_sandbox_schema(table)) {
        permissive = 1;
    } else if (!bytes || size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (!(records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED)) return -LINUX_E2BIG;
        permissive = 1;
    } else {
        DarwinSandboxProfile profile;
        int result = darwin_sandbox_profile_decode(bytes, size, &profile);
        if (!result) result = darwin_sandbox_check_guest_profile(&profile, area(records)->sandbox_schema);
        if (result == -LINUX_EOPNOTSUPP && (records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))
            permissive = 1;
        else if (result)
            return result;
    }

    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && !process->exiting) {
        if (permissive) {
            if (!kernel_ptable_darwin_peek(records, process)->sandbox) slot(records, process)->sandbox_permissive = 1;
            result = 0;
        } else {
            // Replacing a live profile could remove restrictions. Stacking is not implemented.
            result = -LINUX_EPERM;
            if (!kernel_ptable_darwin_peek(records, process)->sandbox) {
                unsigned free_slot = KERNEL_DARWIN_SANDBOX_SLOTS, match = KERNEL_DARWIN_SANDBOX_SLOTS;
                for (unsigned i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i) {
                    const KernelDarwinSandboxPolicy *policy = &area(records)->sandbox_policies[i];
                    if (!policy->references) {
                        if (free_slot == KERNEL_DARWIN_SANDBOX_SLOTS) free_slot = i;
                    } else if (policy->size == size) {
                        const uint8_t *stored = sandbox_policy_bytes(records, policy);
                        if (stored && !memcmp(stored, bytes, size)) {
                            match = i;
                            break;
                        }
                    }
                }
                unsigned at = match == KERNEL_DARWIN_SANDBOX_SLOTS ? free_slot : match;
                result = -LINUX_ENOSPC;
                if (at < KERNEL_DARWIN_SANDBOX_SLOTS) {
                    KernelDarwinSandboxPolicy *policy = &area(records)->sandbox_policies[at];
                    uint32_t offset = 0;
                    int alloc_err = policy->references ? 0 : sandbox_pool_alloc(records, size, &offset);
                    if (!alloc_err) {
                        if (!policy->references) {
                            memcpy(area(records)->sandbox_pool + offset, bytes, size);
                            policy->offset = offset;
                            policy->size = (uint32_t)size;
                        }
                        ++policy->references;
                        slot(records, process)->sandbox = (uint16_t)(at + 1);
                        result = 0;
                    } else {
                        result = alloc_err;
                    }
                }
            }
        }
    }
    unlock(table);
    return result;
}

void kernel_ptable_set_darwin_platform(KernelProcessTable *table, int32_t pid, int verified) {
    if (!table) return;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && !process->exiting) slot(table->records, process)->platform_binary = !!verified;
    unlock(table);
}

int kernel_ptable_darwin_signature(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                  uint32_t *status, KernelDarwinEntitlements *entitlements,
                                  enum KernelDarwinSignatureQuery query) {
    enum {
        CS_VALID = 1, CS_ADHOC = 2, CS_DYLD_PLATFORM = 0x200, CS_ENTITLEMENTS_VALIDATED = 0x4000,
        CS_PLATFORM_BINARY = 0x04000000, CS_SIGNED = 0x20000000,
    };
    if (!table) return -LINUX_ENOSYS;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && (!version || version == version_of(records, process))) {
        const KernelDarwinEntitlements *source = entitlements_of(records, process);
        if (status) {
            *status = kernel_ptable_darwin_peek(records, process)->platform_binary
                          ? CS_VALID | CS_DYLD_PLATFORM | CS_SIGNED | CS_PLATFORM_BINARY
                          : (source->identity_verified
                                 ? (CS_VALID | CS_SIGNED | (source->team_id[0] ? 0u : CS_ADHOC))
                                 : 0);
            if (kernel_ptable_darwin_peek(records, process)->platform_binary &&
                ((source->size && source->size <= sizeof(source->bytes)) ||
                 (source->xml_size && source->xml_size <= sizeof(source->xml_bytes))))
                *status |= CS_ENTITLEMENTS_VALIDATED;
            result = 0;
        } else if (!kernel_ptable_darwin_peek(records, process)->platform_binary &&
                   (query != KERNEL_DARWIN_SIGNING_METADATA || !source->identity_verified)) {
            result = -LINUX_EINVAL;
        } else if (query == KERNEL_DARWIN_SIGNING_BLOBS && source->size > sizeof(source->bytes)) {
            result = -LINUX_EOVERFLOW;
        } else {
            // Executable identity alone conveys neither platform status nor entitlements.
            entitlements->size = query == KERNEL_DARWIN_SIGNING_BLOBS ? source->size : 0;
            entitlements->xml_size = query == KERNEL_DARWIN_SIGNING_BLOBS && source->xml_size <= sizeof(source->xml_bytes)
                                         ? source->xml_size : 0;
            entitlements->has_cdhash = source->has_cdhash;
            memcpy(entitlements->cdhash, source->cdhash, sizeof(entitlements->cdhash));
            memcpy(entitlements->identity, source->identity, sizeof(entitlements->identity));
            memcpy(entitlements->team_id, source->team_id, sizeof(entitlements->team_id));
            if (entitlements->size) memcpy(entitlements->bytes, source->bytes, entitlements->size);
            if (entitlements->xml_size) memcpy(entitlements->xml_bytes, source->xml_bytes, entitlements->xml_size);
            result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_get_entitlements(KernelProcessTable *table, int32_t pid, KernelDarwinEntitlements *out,
                                          uint32_t *audit_version) {
    if (!table || !out || pid <= 0) return -LINUX_EINVAL;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process) {
        copy_entitlements(out, entitlements_of(records, process));
        if (audit_version) *audit_version = kernel_ptable_darwin_peek(records, process)->audit_version;
        result = 0;
    }
    unlock(table);
    return result;
}

void kernel_ptable_darwin_restore_entitlements(KernelProcessTable *table, int32_t pid,
                                               const KernelDarwinEntitlements *in, uint32_t audit_version) {
    if (!table || !in || pid <= 0) return;
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *process = live_process(records, pid);
    if (process) {
        KernelDarwinRecord *drec = kernel_ptable_darwin_record(records, process);
        if (audit_version) drec->audit_version = audit_version;
        copy_entitlements(entitlements_of(records, process), in);
    }
    unlock(table);
}

int kernel_ptable_register_darwin_container(KernelProcessTable *table, int32_t pid, uint32_t owner, const char *path) {
    if (!table || !(table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) return -LINUX_EOPNOTSUPP;
    if (!kernel_ptable_darwin_sandbox_schema(table)) return 0;
    if (kernel_ptable_darwin_sandbox_schema(table) != DARWIN_SANDBOX_MACOS_25A362) return -LINUX_EOPNOTSUPP;
    KernelDarwinContainer entry = {.owner = owner};
    if (strlen(path) >= sizeof(entry.path) ||
        !darwin_sandbox_container_id(path, entry.identity, sizeof(entry.identity))) return -LINUX_EINVAL;
    strcpy(entry.path, path);
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (process && !process->exiting && kernel_ptable_darwin_peek(records, process)->platform_binary &&
        (process->cred.euid == owner || process->cred.euid == 0)) {
        uint32_t count = atomic_load_explicit(&area(records)->container_count, memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i) {
            const KernelDarwinContainer *old = &area(records)->containers[i];
            if (!darwin_sandbox_path_contains(old->path, path)) continue;
            result = old->owner == owner && !strcmp(old->identity, entry.identity) ? 0 : -LINUX_EPERM;
            goto done;
        }
        result = -LINUX_ENOSPC;
        if (count < KERNEL_DARWIN_CONTAINERS) {
            area(records)->containers[count] = entry;
            atomic_store_explicit(&area(records)->container_count, count + 1, memory_order_release);
            result = 0;
        }
    }
done:
    unlock(table);
    return result;
}

static int file_extension_allows_op(const KernelPidTable *records, const KernelPidRecord *process,
                                    unsigned operation, const char *path) {
    if (!records || !process || !path || !path[0]) return 0;
    int needs_write = (operation == DARWIN_SANDBOX_FILE_WRITE || operation == DARWIN_SANDBOX_FILE_WRITE_DATA ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_CREATE || operation == DARWIN_SANDBOX_FILE_WRITE_UNLINK ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_MODE || operation == DARWIN_SANDBOX_FILE_WRITE_OWNER ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_TIMES || operation == DARWIN_SANDBOX_FILE_WRITE_FLAGS ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_XATTR || operation == DARWIN_SANDBOX_FILE_WRITE_ACL ||
                       operation == DARWIN_SANDBOX_FILE_WRITE_FINDERINFO || operation == DARWIN_SANDBOX_FILE_LINK);
    int is_read = (operation == DARWIN_SANDBOX_FILE_READ || operation == DARWIN_SANDBOX_FILE_READ_DATA ||
                   operation == DARWIN_SANDBOX_FILE_READ_METADATA || operation == DARWIN_SANDBOX_FILE_READ_XATTR ||
                   operation == DARWIN_SANDBOX_FILE_TEST_EXISTENCE || operation == DARWIN_SANDBOX_FILE_MAP_EXECUTABLE);
    if (!needs_write && !is_read) return 0;
    uint32_t ver = version_of(records, process);
    for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
        const KernelDarwinFileExtension *ext = &area(records)->file_extensions[i];
        if (!ext->handle || ext->owner_pid != process->id || ext->owner_version != ver) continue;
        if (needs_write && !ext->writable) continue;
        if (darwin_sandbox_path_contains(ext->path, path)) return 1;
    }
    return 0;
}

static int container_allowed(const KernelPidTable *records, const KernelPidRecord *process,
                             const KernelDarwinContainer *entry, uint32_t uid) {
    if (!process || process->exiting || !kernel_ptable_darwin_peek(records, process)->platform_binary) return 0;
    const KernelDarwinEntitlements *ent = entitlements_of(records, process);
    const char *identity = ent->identity;
    if ((process->cred.euid == entry->owner || process->cred.euid == 0) &&
        (!strcmp(identity, "com.apple.containermanagerd") ||
         !strcmp(identity, "com.apple.containermanagerd_system") ||
         darwin_der_entitlement_enabled(ent->bytes, ent->size, "com.apple.private.security.storage.containers") ||
         darwin_der_entitlement_enabled(ent->bytes, ent->size, "com.apple.private.security.appcontainer-authority")))
        return 1;
    if (uid != entry->owner || process->cred.euid != entry->owner) return 0;
    if (!strcmp(identity, "com.apple.secinitd")) return 1;
    if (kernel_ptable_darwin_peek(records, process)->container_handle &&
        kernel_ptable_darwin_peek(records, process)->container_slot == 1 + (entry - area(records)->containers))
        return 1;
    return file_extension_allows_op(records, process, DARWIN_SANDBOX_FILE_READ_DATA, entry->path);
}

static const KernelDarwinContainer *container_for_path(const KernelPidTable *records, const char *path) {
    const KernelDarwinProcessArea *darwin = kernel_ptable_darwin_area(records);
    uint32_t count = darwin ? atomic_load_explicit(&darwin->container_count, memory_order_acquire) : 0;
    if (!count || (!darwin_sandbox_path_contains("/Users", path) &&
                   !darwin_sandbox_path_contains("/private/var", path))) return NULL;
    for (uint32_t i = 0; i < count; ++i)
        if (darwin_sandbox_path_contains(area(records)->containers[i].path, path)) return &area(records)->containers[i];
    return NULL;
}

int kernel_ptable_darwin_container_registered(KernelProcessTable *table, const char *path) {
    if (!table || !path || !path[0]) return 0;
    return container_for_path(table->records, path) != NULL;
}

static void clear_darwin_container(KernelPidTable *records, KernelPidRecord *process) {
    slot(records, process)->container_slot = 0;
    slot(records, process)->container_handle = 0;
    memset(slot(records, process)->container_token, 0, sizeof(kernel_ptable_darwin_peek(records, process)->container_token));
}

int kernel_ptable_issue_darwin_container(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, const char token[KERNEL_DARWIN_CONTAINER_TOKEN]) {
    if (!table || !version || !token[0]) return -LINUX_EINVAL;
    KernelPidTable *records = table->records;
    const KernelDarwinContainer *entry = container_for_path(records, path);
    if (!entry || strcmp(entry->path, path)) return -LINUX_EPERM;
    lock(table);
    const KernelPidRecord *source = live_process(records, issuer);
    KernelPidRecord *target = live_process(records, pidns_resolve(records, pidns_for(records, issuer), pid));
    int result = -LINUX_ESRCH;
    if (target && !target->exiting && version_of(records, target) == version) {
        result = -LINUX_EPERM;
        const KernelDarwinEntitlements *src_ent =
            source ? entitlements_of(records, source) : NULL;
        int issuer_ok = src_ent &&
            (!strcmp(src_ent->identity, "com.apple.secinitd") ||
             !strcmp(src_ent->identity, "com.apple.containermanagerd") ||
             !strcmp(src_ent->identity, "com.apple.containermanagerd_system") ||
             darwin_der_entitlement_enabled(src_ent->bytes, src_ent->size, "com.apple.private.security.appcontainer-authority"));
        if (source && !source->exiting && kernel_ptable_darwin_peek(records, source)->platform_binary && issuer_ok &&
            (source->cred.euid == entry->owner || source->cred.euid == 0) &&
            kernel_ptable_darwin_peek(records, target)->platform_binary && target->cred.euid == entry->owner &&
            !strcmp(entitlements_of(records, target)->identity, entry->identity)) {
            result = -LINUX_EBUSY;
            if (!kernel_ptable_darwin_peek(records, target)->container_handle) {
                slot(records, target)->container_slot = 1 + (entry - area(records)->containers);
                memcpy(slot(records, target)->container_token, token, sizeof(kernel_ptable_darwin_peek(records, target)->container_token));
                result = 0;
            }
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_consume_darwin_container(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_CONTAINER_TOKEN], uint64_t handle) {
    if (!table || !handle || !token[0]) return -LINUX_EINVAL;
    KernelPidTable *records = table->records;
    lock(table);
    KernelPidRecord *target = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (target && !target->exiting && kernel_ptable_darwin_peek(records, target)->platform_binary && kernel_ptable_darwin_peek(records, target)->container_slot &&
        !memcmp(kernel_ptable_darwin_peek(records, target)->container_token, token, sizeof(kernel_ptable_darwin_peek(records, target)->container_token))) {
        const KernelDarwinContainer *entry = &area(records)->containers[kernel_ptable_darwin_peek(records, target)->container_slot - 1];
        if (target->cred.euid == entry->owner) {
            memset(slot(records, target)->container_token, 0, sizeof(kernel_ptable_darwin_peek(records, target)->container_token));
            slot(records, target)->container_handle = handle;
            result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_release_darwin_container(KernelProcessTable *table, int32_t pid, uint64_t handle) {
    if (!table || !handle) return -LINUX_EINVAL;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    int result = -LINUX_EINVAL;
    if (process && !process->exiting && kernel_ptable_darwin_peek(table->records, process)->container_handle == handle) {
        clear_darwin_container(table->records, process);
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_container_access(KernelProcessTable *table, int32_t pid, uint32_t uid, const char *path) {
    if (!table) return 0;
    const KernelDarwinContainer *entry = container_for_path(table->records, path);
    if (!entry) return 0;
    lock(table);
    int allowed = container_allowed(table->records, live_process(table->records, pid), entry, uid);
    unlock(table);
    return allowed ? 0 : -LINUX_EPERM;
}

int kernel_ptable_issue_darwin_extension(KernelProcessTable *table, int32_t issuer, int32_t pid, uint32_t version,
                                         const char *path, int writable,
                                         const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN]) {
    if (!table || !path || !path[0] || !token[0]) return -LINUX_EINVAL;
    size_t len = strlen(path);
    if (len >= KERNEL_DARWIN_MEMPATH_BYTES) return -LINUX_ENAMETOOLONG;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *source = live_process(records, issuer);
    int result = -LINUX_ESRCH;
    if (source && !source->exiting) {
        int32_t target_pid = 0;
        uint32_t target_ver = 0;
        if (pid) {
            const KernelPidRecord *target = live_process(records, pidns_resolve(records, pidns_for(records, issuer), pid));
            if (!target || target->exiting || (version && version_of(records, target) != version)) {
                unlock(table);
                return -LINUX_ESRCH;
            }
            target_pid = target->id;
            target_ver = version_of(records, target);
        }
        unsigned at = area(records)->file_extension_next % KERNEL_DARWIN_FILE_EXTENSIONS;
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            unsigned idx = (at + i) % KERNEL_DARWIN_FILE_EXTENSIONS;
            if (!area(records)->file_extensions[idx].token[0] && !area(records)->file_extensions[idx].handle) {
                at = idx;
                break;
            }
        }
        area(records)->file_extension_next = (at + 1) % KERNEL_DARWIN_FILE_EXTENSIONS;
        KernelDarwinFileExtension *ext = &area(records)->file_extensions[at];
        memset(ext, 0, sizeof(*ext));
        ext->issuer_pid = source->id;
        ext->target_pid = target_pid;
        ext->target_version = target_ver;
        ext->writable = writable ? 1u : 0u;
        memcpy(ext->token, token, sizeof(ext->token));
        memcpy(ext->path, path, len + 1);
        result = 0;
    }
    unlock(table);
    return result;
}

int kernel_ptable_consume_darwin_extension(KernelProcessTable *table, int32_t pid,
                                           const char token[KERNEL_DARWIN_FILE_EXTENSION_TOKEN], uint64_t handle) {
    if (!table || !handle || !token[0]) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EPERM;
    if (process && !process->exiting) {
        uint32_t ver = version_of(records, process);
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            KernelDarwinFileExtension *ext = &area(records)->file_extensions[i];
            if (!ext->token[0] || memcmp(ext->token, token, sizeof(ext->token))) continue;
            if (ext->target_pid && (ext->target_pid != process->id ||
                                    (ext->target_version && ext->target_version != ver)))
                continue;
            // XNU sandbox extension tokens are reusable across multiple consume calls;
            // keep the template token intact and allocate a consumer at if already active.
            KernelDarwinFileExtension *target = ext;
            if (ext->handle) {
                unsigned at = area(records)->file_extension_next % KERNEL_DARWIN_FILE_EXTENSIONS;
                for (unsigned j = 0; j < KERNEL_DARWIN_FILE_EXTENSIONS; ++j) {
                    unsigned idx = (at + j) % KERNEL_DARWIN_FILE_EXTENSIONS;
                    if (!area(records)->file_extensions[idx].token[0] &&
                        !area(records)->file_extensions[idx].handle) {
                        at = idx;
                        break;
                    }
                }
                area(records)->file_extension_next = (at + 1) % KERNEL_DARWIN_FILE_EXTENSIONS;
                target = &area(records)->file_extensions[at];
                if (target != ext) {
                    *target = *ext;
                    memset(target->token, 0, sizeof(target->token));
                }
            }
            target->owner_pid = process->id;
            target->owner_version = ver;
            target->handle = handle;
            result = 0;
            break;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_release_darwin_extension(KernelProcessTable *table, int32_t pid, uint64_t handle) {
    if (!table || !handle) return -LINUX_EINVAL;
    lock(table);
    KernelPidTable *records = table->records;
    KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_EINVAL;
    if (process && !process->exiting) {
        uint32_t ver = version_of(records, process);
        for (unsigned i = 0; i < KERNEL_DARWIN_FILE_EXTENSIONS; ++i) {
            KernelDarwinFileExtension *ext = &area(records)->file_extensions[i];
            if (ext->handle == handle && ext->owner_pid == process->id && ext->owner_version == ver) {
                if (ext->token[0]) {
                    ext->owner_pid = 0;
                    ext->owner_version = 0;
                    ext->handle = 0;
                } else {
                    memset(ext, 0, sizeof(*ext));
                }
                result = 0;
                break;
            }
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_check_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, int32_t version,
                                     unsigned operation, unsigned filter, const char *argument, const char *mount_path) {
    if (!table) return -LINUX_ENOSYS;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && (version < 0 || (uint32_t)version == version_of(records, process))) {
        const KernelDarwinRecord *state = kernel_ptable_darwin_peek(records, process);
        size_t at = (size_t)(process - records->records);
        const KernelDarwinContainer *entry = mount_path && argument ? container_for_path(records, argument) : NULL;
        if (entry && !container_allowed(records, process, entry, process->cred.euid)) {
            unlock(table);
            return 1;
        }
        // Apple's com.apple.opendirectoryd-deny-default.sb omits com.apple.bsd.dirhelper because
        // dirhelper calls getpwuid(0) back into opendirectoryd; denying the lookup avoids that deadlock.
        if (operation == DARWIN_SANDBOX_MACH_LOOKUP && argument && !strcmp(argument, "com.apple.bsd.dirhelper") &&
            (!strcmp(area(records)->entitlements[at].identity, "com.apple.opendirectoryd") ||
             !strcmp(records->programs[at].exe, "/usr/libexec/opendirectoryd"))) {
            result = 1;
        } else if (!state->sandbox && state->sandbox_permissive) {
            // Permissive sandbox (--unsandboxed / host without builtin profiles):
            // report sandboxed for NULL-op queries, allow operations.
            result = operation ? 0 : 1;
        } else {
            const KernelDarwinSandboxPolicy *policy = state->sandbox
                ? &area(records)->sandbox_policies[state->sandbox - 1] : NULL;
            result = darwin_sandbox_query_decision(policy ? sandbox_policy_bytes(records, policy) : NULL,
                policy ? policy->size : 0,
                state->platform_binary ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_PLATFORM_UNKNOWN,
                operation, filter, argument, mount_path);
            if (result > 0 && filter == DARWIN_SANDBOX_PATH && argument &&
                file_extension_allows_op(records, process, operation, argument))
                result = 0;
        }
    }
    unlock(table);
    return result;
}

int kernel_ptable_capture_darwin_sandbox(KernelProcessTable *table, int32_t observer, int32_t pid, uint32_t version,
                                        uint8_t *out, size_t capacity, size_t *out_size, int *platform) {
    if (!table || !out_size) return -LINUX_ENOSYS;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *process = live_process(records, pidns_resolve(records, pidns_for(records, observer), pid));
    int result = -LINUX_ESRCH;
    if (process && !process->exiting && version && version == version_of(records, process)) {
        *platform = kernel_ptable_darwin_peek(records, process)->platform_binary;
        *out_size = 0;
        result = 0;
        const KernelDarwinSandboxPolicy *policy = sandbox_policy_of(records, process);
        if (policy) {
            const uint8_t *stored = sandbox_policy_bytes(records, policy);
            *out_size = policy->size;
            if (out) {
                if (capacity < policy->size) result = -LINUX_ERANGE;
                else if (stored) memcpy(out, stored, policy->size);
            }
        }
    }
    unlock(table);
    return result;
}

static int process_sandbox_access_context(KernelProcessTable *table, int32_t pid, unsigned operation,
                                          unsigned filter, const char *argument, uint32_t selector,
                                          const DarwinSandboxIOClient *client, uint16_t *release_policy,
                                          const DarwinSandboxFile *file, const char *subject_path) {
    if (!table || kernel_ptable_darwin_sandbox_schema(table) != DARWIN_SANDBOX_MACOS_25A362) return 0;
    KernelPidTable *records = table->records;
    lock(table);
    const KernelPidRecord *process = live_process(records, pid);
    int result = -LINUX_ESRCH;
    if (process && !process->exiting) {
        result = 0;
        const KernelDarwinSandboxPolicy *policy = sandbox_policy_of(records, process);
        if (policy) {
            DarwinSandboxProfile profile;
            result = darwin_sandbox_profile_decode(sandbox_policy_bytes(records, policy), policy->size, &profile);
            if (!result) {
                if (client)
                    result = darwin_sandbox_iokit_open_decision(
                        &profile, client,
                        kernel_ptable_darwin_peek(records, process)->platform_binary ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_NONPLATFORM);
                else if (operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_INBOUND ||
                         operation == DARWIN_SANDBOX_NETWORK_OUTBOUND)
                    result = darwin_sandbox_socket_decision(&profile, operation, argument, selector);
                else if (release_policy)
                    result = darwin_sandbox_exec_decision(&profile, operation, file, subject_path);
                else if (filter == DARWIN_SANDBOX_PATH)
                    result = darwin_sandbox_file_decision(&profile, operation, file);
                else if (filter == DARWIN_SANDBOX_FSCTL_COMMAND)
                    result = darwin_sandbox_fsctl_decision(&profile, selector);
                else
                    result = darwin_sandbox_name_decision(&profile, operation, filter, argument);
            }
            if (result < 0) result = 1;
            if (result == DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE && release_policy) {
                *release_policy = kernel_ptable_darwin_peek(records, process)->sandbox;
                result = 0;
            }
        }
    }
    unlock(table);
    return result;
}

static int process_sandbox_access(KernelProcessTable *table, int32_t pid, unsigned operation,
                                  unsigned filter, const char *argument, uint32_t selector,
                                  const DarwinSandboxIOClient *client, uint16_t *release_policy) {
    return process_sandbox_access_context(table, pid, operation, filter, argument, selector,
                                          client, release_policy, NULL, NULL);
}

int kernel_ptable_prepare_darwin_exec(KernelProcessTable *table, int32_t pid, int interpreter,
                                     const DarwinSandboxFile *file, const char *subject_path, uint16_t *release_policy) {
    unsigned operation = interpreter ? DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER : DARWIN_SANDBOX_PROCESS_EXEC;
    *release_policy = 0;
    return process_sandbox_access_context(table, pid, operation, DARWIN_SANDBOX_PATH, NULL, 0, NULL,
                                          release_policy, file, subject_path);
}

void kernel_ptable_finish_darwin_exec(KernelProcessTable *table, int32_t pid, uint16_t release_policy,
                                     const void *entitlements, uint32_t size,
                                     const void *xml_entitlements, uint32_t xml_size,
                                     const uint8_t *cdhash, const char *identity, const char *team_id,
                                     int identity_verified, uint32_t build_platform) {
    if (!table) return;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && !process->exiting) {
        if (kernel_ptable_darwin_peek(table->records, process)->sandbox == release_policy) drop_sandbox(table->records, slot(table->records, process));
        clear_darwin_container(table->records, process);
        slot(table->records, process)->platform_binary = 0;
        slot(table->records, process)->build_platform = build_platform;
        slot(table->records, process)->task_policy = (KernelDarwinTaskPolicy){0};
        slot(table->records, process)->audit_version = kernel_darwin_pid_version(++table->records->last_identity);
        KernelDarwinEntitlements *record = &area(table->records)->entitlements[process - table->records->records];
        memset(record, 0, sizeof(*record));
        record->size = size;
        record->xml_size = xml_size;
        record->has_cdhash = cdhash != NULL;
        if (cdhash) memcpy(record->cdhash, cdhash, sizeof(record->cdhash));
        if (identity && identity[0]) {
            size_t len = strlen(identity);
            record->identity_verified = identity_verified && cdhash && len < sizeof(record->identity);
            if (len >= sizeof(record->identity)) len = sizeof(record->identity) - 1;
            memcpy(record->identity, identity, len);
        }
        if (team_id && team_id[0]) {
            size_t len = strlen(team_id);
            if (len >= sizeof(record->team_id)) len = sizeof(record->team_id) - 1;
            memcpy(record->team_id, team_id, len);
        }
        if (size && size <= sizeof(record->bytes)) memcpy(record->bytes, entitlements, size);
        if (xml_size && xml_size <= sizeof(record->xml_bytes)) memcpy(record->xml_bytes, xml_entitlements, xml_size);
    }
    unlock(table);
}

int kernel_ptable_darwin_sandbox_signal(KernelProcessTable *table, int32_t caller, const KernelSignalTarget *target) {
    if (!table || kernel_ptable_darwin_sandbox_schema(table) != DARWIN_SANDBOX_MACOS_25A362 || target->tgid == caller)
        return 0;
    lock(table);
    KernelPidTable *records = table->records;
    const KernelPidRecord *sender = live_process(records, caller);
    const KernelPidRecord *recipient = find(records, target->id);
    int result = 0;
    if (!sender || !recipient || recipient->identity != target->identity) {
        result = -LINUX_ESRCH;
    } else if (kernel_ptable_darwin_peek(records, sender)->sandbox) {
        const KernelPidRecord *process = find_process(records, target->tgid);
        unsigned relation = process_relation(table->records, sender, process);
        result = sandbox_process_target(records, sender, DARWIN_SANDBOX_SIGNAL, relation);
    }
    unlock(table);
    return result;
}

int kernel_ptable_darwin_sandbox_file(KernelProcessTable *table, int32_t pid, KernelPolicyFileOp op,
                                     const DarwinSandboxFile *file) {
    static const unsigned operations[] = {
        [KERNEL_POLICY_WRITE_FLAGS] = DARWIN_SANDBOX_FILE_WRITE_FLAGS,
        [KERNEL_POLICY_UNLINK] = DARWIN_SANDBOX_FILE_WRITE_UNLINK,
        [KERNEL_POLICY_CREATE] = DARWIN_SANDBOX_FILE_WRITE_CREATE,
        [KERNEL_POLICY_READ_DATA] = DARWIN_SANDBOX_FILE_READ_DATA,
        [KERNEL_POLICY_WRITE_DATA] = DARWIN_SANDBOX_FILE_WRITE_DATA,
        [KERNEL_POLICY_WRITE_MODE] = DARWIN_SANDBOX_FILE_WRITE_MODE,
        [KERNEL_POLICY_WRITE_OWNER] = DARWIN_SANDBOX_FILE_WRITE_OWNER,
        [KERNEL_POLICY_MAP_EXECUTABLE] = DARWIN_SANDBOX_FILE_MAP_EXECUTABLE,
        [KERNEL_POLICY_WRITE_TIMES] = DARWIN_SANDBOX_FILE_WRITE_TIMES,
        [KERNEL_POLICY_IOCTL] = DARWIN_SANDBOX_FILE_IOCTL,
        [KERNEL_POLICY_EXEC] = DARWIN_SANDBOX_PROCESS_EXEC,
        [KERNEL_POLICY_EXEC_INTERPRETER] = DARWIN_SANDBOX_PROCESS_EXEC_INTERPRETER,
        [KERNEL_POLICY_READ_XATTR] = DARWIN_SANDBOX_FILE_READ_XATTR,
        [KERNEL_POLICY_WRITE_XATTR] = DARWIN_SANDBOX_FILE_WRITE_XATTR,
        [KERNEL_POLICY_WRITE_ACL] = DARWIN_SANDBOX_FILE_WRITE_ACL,
        [KERNEL_POLICY_MOUNT] = DARWIN_SANDBOX_FILE_MOUNT,
        [KERNEL_POLICY_UNMOUNT] = DARWIN_SANDBOX_FILE_UNMOUNT,
        [KERNEL_POLICY_CHROOT] = DARWIN_SANDBOX_FILE_CHROOT,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    // Do not let rename or unlink detach a protected subtree from its registered name.
    if (op == KERNEL_POLICY_UNLINK && table && kernel_ptable_darwin_area(table->records)) {
        const KernelPidTable *records = table->records;
        uint32_t count = atomic_load_explicit(&area(records)->container_count, memory_order_acquire);
        if (count && (!file || !file->path)) return 1;
        for (uint32_t i = 0; i < count; ++i)
            if (darwin_sandbox_path_contains(file->path, area(records)->containers[i].path)) return 1;
    }
    int access = process_sandbox_access_context(table, pid, operations[op], DARWIN_SANDBOX_PATH, NULL, 0,
                                                NULL, NULL, file, NULL);
    if (access > 0 && file && file->path) {
        lock(table);
        const KernelPidRecord *process = live_process(table->records, pid);
        if (file_extension_allows_op(table->records, process, operations[op], file->path)) access = 0;
        unlock(table);
    }
    return access;
}

int kernel_ptable_darwin_sandbox_path(KernelProcessTable *table, int32_t pid, KernelPolicyFileOp op,
                                     const char *path, const char *mount_path) {
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path};
    return kernel_ptable_darwin_sandbox_file(table, pid, op, &file);
}

int kernel_ptable_darwin_sandbox_socket(KernelProcessTable *table, int32_t pid, unsigned operation,
                                       const char *path, unsigned socket) {
    if (operation == DARWIN_SANDBOX_NETWORK_BIND || operation == DARWIN_SANDBOX_NETWORK_INBOUND ||
        operation == DARWIN_SANDBOX_NETWORK_OUTBOUND)
        return process_sandbox_access(table, pid, operation, DARWIN_SANDBOX_PATH, path, socket, NULL, NULL);
    return process_sandbox_access(table, pid, operation, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_shm(KernelProcessTable *table, int32_t pid,
                                    KernelPolicyShmOp op, const char *name) {
    static const unsigned operations[] = {
        [KERNEL_POLICY_SHM_READ] = DARWIN_SANDBOX_SHM_READ,
        [KERNEL_POLICY_SHM_CREATE] = DARWIN_SANDBOX_SHM_CREATE,
        [KERNEL_POLICY_SHM_WRITE] = DARWIN_SANDBOX_SHM_WRITE_DATA,
        [KERNEL_POLICY_SHM_UNLINK] = DARWIN_SANDBOX_SHM_UNLINK,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    return process_sandbox_access(table, pid, operations[op], DARWIN_SANDBOX_POSIX_NAME, name, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_sysv(KernelProcessTable *table, int32_t pid, enum KernelDarwinSandboxSysVOp op) {
    static const unsigned operations[] = {
        [KERNEL_DARWIN_SYSV_MSG] = DARWIN_SANDBOX_SYSV_MSG,
        [KERNEL_DARWIN_SYSV_SEM] = DARWIN_SANDBOX_SYSV_SEM,
        [KERNEL_DARWIN_SYSV_SHM] = DARWIN_SANDBOX_SYSV_SHM,
    };
    if ((unsigned)op >= sizeof(operations) / sizeof(operations[0])) return -LINUX_EINVAL;
    return process_sandbox_access(table, pid, operations[op], DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_host_port(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_HOST_SPECIAL_PORT_SET,
                                  DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_codesign(KernelProcessTable *table, int32_t observer, int32_t target, int entitlements) {
    unsigned operation = entitlements ? DARWIN_SANDBOX_CS_DER_GET : DARWIN_SANDBOX_CS_STATUS_GET;
    int result = process_sandbox_access(table, observer, operation, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    if (result > 0) {
        lock(table);
        KernelPidTable *records = table->records;
        const KernelPidRecord *obs = live_process(records, observer);
        const KernelPidRecord *tgt = find_process(records, pidns_resolve(records, pidns_for(records, observer), target));
        unsigned rel = tgt ? process_relation(table->records, obs, tgt) : DARWIN_SANDBOX_TARGET_OTHERS;
        result = sandbox_process_target(records, obs, DARWIN_SANDBOX_PROCESS_CODESIGNATURE, rel);
        unlock(table);
    }
    return result;
}

int kernel_ptable_darwin_sandbox_setugid(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SETUGID, DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_fork(KernelProcessTable *table, int32_t pid) {
    int access = process_sandbox_access(table, pid, DARWIN_SANDBOX_PROCESS_FORK,
                                        DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    return access > 0 ? -LINUX_EPERM : access;
}

int kernel_ptable_darwin_sandbox_sysctl(KernelProcessTable *table, int32_t pid, const char *name, int write) {
    unsigned op = write ? DARWIN_SANDBOX_SYSCTL_WRITE : DARWIN_SANDBOX_SYSCTL_READ;
    return process_sandbox_access(table, pid, op, DARWIN_SANDBOX_SYSCTL_NAME, name, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_fsctl(KernelProcessTable *table, int32_t pid, uint32_t command) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_FSCTL, DARWIN_SANDBOX_FSCTL_COMMAND,
                                  NULL, command, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_camera(KernelProcessTable *table, int32_t pid) {
    int access = process_sandbox_access(table, pid, DARWIN_SANDBOX_DEVICE_CAMERA,
                                        DARWIN_SANDBOX_NO_FILTER, "", 0, NULL, NULL);
    return access > 0 ? -LINUX_EPERM : access;
}

int kernel_ptable_darwin_sandbox_info(KernelProcessTable *table, int32_t pid, const char *type) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_INFO, DARWIN_SANDBOX_INFO_TYPE, type, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_iokit_open(KernelProcessTable *table, int32_t pid,
                                          const DarwinSandboxIOClient *client) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_IO_OPEN_USER_CLIENT, 0, NULL, 0, client, NULL);
}

int kernel_ptable_darwin_sandbox_iokit_property(KernelProcessTable *table, int32_t pid, const char *key) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_IO_GET_PROPERTIES, DARWIN_SANDBOX_IOKIT_PROPERTY,
                                  key, 0, NULL, NULL);
}

int kernel_ptable_darwin_sandbox_audit(KernelProcessTable *table, int32_t pid) {
    return process_sandbox_access(table, pid, DARWIN_SANDBOX_SYSTEM_AUDIT, DARWIN_SANDBOX_NO_FILTER,
                                  "", 0, NULL, NULL);
}

int kernel_ptable_darwin_login(KernelProcessTable *table, int32_t pid,
                              char login[KERNEL_DARWIN_LOGIN_BYTES], int set) {
    if (!table) return -LINUX_ESRCH;
    lock(table);
    KernelPidRecord *process = live_process(table->records, pid);
    if (process && set) {
        FOR_EACH_PROCESS(table->records, record)
            if (record->sid == process->sid) memcpy(slot(table->records, record)->login, login, KERNEL_DARWIN_LOGIN_BYTES);
    } else if (process) {
        memcpy(login, kernel_ptable_darwin_peek(table->records, process)->login, KERNEL_DARWIN_LOGIN_BYTES);
    }
    unlock(table);
    return process ? 0 : -LINUX_ESRCH;
}
