// Darwin's parts of a snapshot's process table (core/snapshot/snapshot_process_table.h, KernelPtablePart).

#include "abi/darwin/sandbox.h"
#include "core/instance/darwin_ptable.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot_process_table.h"
#include "core/task/darwin_syscall.h"

#include <assert.h>
#include <string.h>

_Static_assert(sizeof(((KernelDarwinRecord *)0)->coalitions) + 2 + 1 + sizeof(((KernelDarwinRecord *)0)->executable_uuid) == 43,
               "KERNEL_PTABLE_PART_PROGRAM's bytes");
_Static_assert(sizeof(((KernelDarwinProcessArea *)0)->coalitions) + sizeof(((KernelDarwinProcessArea *)0)->sandbox_policies) ==
               KERNEL_PTABLE_POLICIES_BYTES, "KERNEL_PTABLE_PART_POLICIES's bytes");

static uint32_t darwin_version(const KernelPidTable *table) {
    const KernelDarwinProcessArea *area = kernel_ptable_darwin_area(table);
    if (atomic_load_explicit(&area->container_count, memory_order_acquire)) return 8;
    if ((table->flags & KERNEL_PID_TABLE_DARWIN_BOOT) || area->init || area->last_coalition) return 7;
    for (size_t i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i)
        if (area->sandbox_policies[i].references) return 7;
    uint32_t version = area->mempath[0] ? 5 : area->boot_salt[0] || area->boot_salt[1] ? 4 : 0;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) {
        const KernelDarwinRecord *state = kernel_ptable_darwin_peek(table, &table->records[i]);
        if (state->build_platform) return 7;
        if (state->responsible_identity) version = 6;
        if (state->login[0] && version < 4) version = 4;
    }
    return version;
}

static int pooled(const KernelDarwinSandboxPolicy *policy) {
    return policy->offset <= KERNEL_DARWIN_SANDBOX_POOL_BYTES && policy->size <= KERNEL_DARWIN_SANDBOX_POOL_BYTES - policy->offset;
}

static void darwin_put(SnapshotWriter *out, KernelPtablePart part, const KernelPidTable *table,
                       const KernelPidRecord *record) {
    const KernelDarwinProcessArea *area = kernel_ptable_darwin_area(table);
    const KernelDarwinRecord *state = record ? kernel_ptable_darwin_peek(table, record) : NULL;
    assert(!state == (part >= KERNEL_PTABLE_RECORD_PARTS));
    switch (part) {
    case KERNEL_PTABLE_PART_LOGIN: snapshot_put_string(out, state->login); break;
    case KERNEL_PTABLE_PART_RESPONSIBLE:
        snapshot_put_u32(out, (uint32_t)state->responsible_pid);
        snapshot_put_u64(out, state->responsible_identity);
        break;
    case KERNEL_PTABLE_PART_PROGRAM:
        snapshot_put_bytes(out, &state->coalitions, sizeof(state->coalitions));
        snapshot_put_u16(out, state->sandbox);
        snapshot_put_u8(out, state->platform_binary);
        snapshot_put_bytes(out, state->executable_uuid, sizeof(state->executable_uuid));
        break;
    case KERNEL_PTABLE_PART_PLATFORM: snapshot_put_u32(out, state->build_platform); break;
    case KERNEL_PTABLE_PART_BOOT:
        snapshot_put_u64(out, area->boot_salt[0]);
        snapshot_put_u64(out, area->boot_salt[1]);
        break;
    case KERNEL_PTABLE_PART_PATH: snapshot_put_string(out, area->mempath); break;
    case KERNEL_PTABLE_PART_INIT:
        snapshot_put_u32(out, (uint32_t)area->init);
        snapshot_put_u64(out, area->init_identity);
        snapshot_put_u32(out, area->sandbox_schema);
        snapshot_put_u64(out, area->last_coalition);
        break;
    case KERNEL_PTABLE_PART_POLICIES:
        snapshot_put_bytes(out, area->coalitions, sizeof(area->coalitions));
        snapshot_put_bytes(out, area->sandbox_policies, sizeof(area->sandbox_policies));
        for (size_t i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS; ++i) {
            const KernelDarwinSandboxPolicy *policy = &area->sandbox_policies[i];
            if (policy->references && policy->size && pooled(policy))
                snapshot_put_bytes(out, area->sandbox_pool + policy->offset, policy->size);
        }
        break;
    case KERNEL_PTABLE_PART_CONTAINERS: {
        uint32_t count = atomic_load_explicit(&area->container_count, memory_order_acquire);
        snapshot_put_u32(out, count);
        for (uint32_t i = 0; i < count; ++i) {
            snapshot_put_u32(out, area->containers[i].owner);
            snapshot_put_string(out, area->containers[i].path);
        }
        break;
    }
    }
}

// Paths and owners only: no program is trusted again because one was before.
static int get_containers(SnapshotReader *in, uint32_t version, const KernelPidTable *table, KernelDarwinProcessArea *area) {
    uint32_t count = snapshot_get_u32(in);
    // Version 8 was written only with containers; a later one may have none.
    if (in->error || (!count && version == 8) || count > KERNEL_DARWIN_CONTAINERS ||
        (count && (!(table->flags & KERNEL_PID_TABLE_DARWIN_BOOT) || area->sandbox_schema != DARWIN_SANDBOX_MACOS_25A362)))
        return -LINUX_EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        KernelDarwinContainer *entry = &area->containers[i];
        entry->owner = snapshot_get_u32(in);
        snapshot_get_string(in, entry->path, sizeof(entry->path));
        if (in->error || !darwin_sandbox_container_id(entry->path, entry->identity, sizeof(entry->identity))) return -LINUX_EINVAL;
        for (uint32_t j = 0; j < i; ++j)
            if (darwin_sandbox_path_contains(area->containers[j].path, entry->path)) return -LINUX_EINVAL;
    }
    atomic_store_explicit(&area->container_count, count, memory_order_release);
    return 0;
}

static int darwin_get(SnapshotReader *in, uint32_t version, KernelPtablePart part, KernelPidTable *table,
                      KernelPidRecord *record) {
    KernelDarwinProcessArea *area = kernel_ptable_darwin_area(table);
    KernelDarwinRecord *state = NULL;
    if (record) {
        if (!record->identity) return -LINUX_EINVAL;
        int new = !kernel_ptable_darwin_peek(table, record)->identity;
        state = kernel_ptable_darwin_record(table, record);
        if (new) *state = (KernelDarwinRecord){.identity = record->identity};
    }
    assert(!state == (part >= KERNEL_PTABLE_RECORD_PARTS));
    switch (part) {
    case KERNEL_PTABLE_PART_LOGIN: snapshot_get_string(in, state->login, sizeof(state->login)); break;
    case KERNEL_PTABLE_PART_RESPONSIBLE:
        state->responsible_pid = (int32_t)snapshot_get_u32(in);
        state->responsible_identity = snapshot_get_u64(in);
        if (state->responsible_pid < 0 || !state->responsible_pid != !state->responsible_identity) return -LINUX_EINVAL;
        break;
    case KERNEL_PTABLE_PART_PROGRAM:
        snapshot_get_bytes(in, &state->coalitions, sizeof(state->coalitions));
        state->sandbox = snapshot_get_u16(in);
        state->platform_binary = snapshot_get_u8(in);
        snapshot_get_bytes(in, state->executable_uuid, sizeof(state->executable_uuid));
        break;
    case KERNEL_PTABLE_PART_PLATFORM: state->build_platform = snapshot_get_u32(in); break;
    case KERNEL_PTABLE_PART_BOOT:
        area->boot_salt[0] = snapshot_get_u64(in);
        area->boot_salt[1] = snapshot_get_u64(in);
        break;
    case KERNEL_PTABLE_PART_PATH: snapshot_get_string(in, area->mempath, sizeof(area->mempath)); break;
    case KERNEL_PTABLE_PART_INIT:
        area->init = (int32_t)snapshot_get_u32(in);
        area->init_identity = snapshot_get_u64(in);
        area->sandbox_schema = snapshot_get_u32(in);
        area->last_coalition = snapshot_get_u64(in);
        break;
    case KERNEL_PTABLE_PART_POLICIES:
        snapshot_get_bytes(in, area->coalitions, sizeof(area->coalitions));
        snapshot_get_bytes(in, area->sandbox_policies, sizeof(area->sandbox_policies));
        for (size_t i = 0; i < KERNEL_DARWIN_SANDBOX_SLOTS && !in->error; ++i) {
            const KernelDarwinSandboxPolicy *policy = &area->sandbox_policies[i];
            if (!policy->references || !policy->size) continue;
            if (!pooled(policy)) return -LINUX_EINVAL;
            snapshot_get_bytes(in, area->sandbox_pool + policy->offset, policy->size);
        }
        break;
    case KERNEL_PTABLE_PART_CONTAINERS: return get_containers(in, version, table, area);
    }
    return in->error;
}

const KernelPtableSnapshot kernel_darwin_ptable_snapshot = {
    .area_size = sizeof(KernelDarwinProcessArea),
    .version = darwin_version,
    .put = darwin_put,
    .get = darwin_get,
};
