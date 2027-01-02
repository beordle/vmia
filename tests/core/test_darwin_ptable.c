// The process table's Darwin part (personality/darwin/ptable.h): kept up with the table's records, and
// untouched by processes that no Darwin program has to do with.

#include "check.h"
#include "linux_errno.h"
#include "core/instance/process_table.h"
#include "personality/darwin/ptable.h"

#include <stdlib.h>
#include <string.h>

enum { SIGCHLD_ = 17 };

static KernelPidTable *new_table(KernelProcessTable *table) {
    struct { KernelPidTable table; KernelDarwinProcessArea darwin; } *memory = calloc(1, sizeof(*memory));
    KernelPidTable *records = &memory->table;
    kernel_ptable_format(records);
    kernel_ptable_darwin_format(records, &memory->darwin);
    kernel_ptable_attach(table, records, NULL, NULL);
    kernel_ptable_darwin_attach(table);
    return records;
}

static int32_t fork_of(KernelProcessTable *table, int32_t parent) {
    return kernel_ptable_add_process(table, 0, parent, SIGCHLD_, 1000 + parent, 0, NULL);
}

static void check_darwin_first_program(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, "client"), 1);
    table.self = 1;
    KernelPidRecord before, after;
    CHECK_EQ(kernel_ptable_get(&table, 1, &before), 0);
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), 500);
    CHECK_EQ(table.self, 500);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 500), 500);
    CHECK_EQ(kernel_ptable_get(&table, 1, &after), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_get(&table, 500, &after), 0);
    CHECK_EQ(after.identity, before.identity);
    CHECK_EQ(after.tgid, 500);
    CHECK_EQ(after.pgid, 500);
    CHECK_EQ(after.sid, 500);
    CHECK_EQ(kernel_ptable_add_thread(&table, 500, 0, 501), 2);
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), -LINUX_EINVAL);
    free(records);

    records = new_table(&table);
    records->flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 600, 600, "launchd"), 1);
    table.self = 1;
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 600), 1);
    free(records);
}

// Processes that no Darwin program has to do with never touch Darwin's area; one that has a state
// hands it to its children, and it goes with the record.
static void check_darwin_area(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table);
    const KernelDarwinProcessArea *area = kernel_ptable_darwin_area(records);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "init"), 1);
    for (int i = 0; i < 40; ++i) {
        int32_t child = fork_of(&table, 1);
        CHECK(child > 0 && kernel_ptable_add_thread(&table, child, 0, 77) > 0);
        CHECK_EQ(kernel_ptable_set_program(&table, child, "sh", "/bin/sh", 0, NULL, NULL), 0);
        KernelPidRecord record;
        KernelDarwinRecord state;
        CHECK_EQ(kernel_ptable_darwin_get(&table, child, &record, &state), 0);
        CHECK_EQ(state.identity, 0);
        CHECK_EQ(kernel_ptable_darwin_sandbox_fork(&table, child), 0);
        if (i % 2) kernel_ptable_discard(&table, child);
    }
    const unsigned char *bytes = (const unsigned char *)area;
    size_t touched = 0;
    for (size_t i = 0; i < offsetof(KernelDarwinProcessArea, entitlements); ++i) touched += bytes[i] != 0;
    for (size_t i = offsetof(KernelDarwinProcessArea, records); i < sizeof(*area); ++i) touched += bytes[i] != 0;
    CHECK_EQ(touched, 0);

    int32_t parent = fork_of(&table, 1);
    const uint8_t uuid[16] = {1, 2, 3};
    CHECK_EQ(kernel_ptable_set_program(&table, parent, "app", "/bin/app", 0, NULL, uuid), 0);
    const uint8_t digest[20] = {1};
    kernel_ptable_finish_darwin_exec(&table, parent, 0, NULL, 0, NULL, 0, digest, "org.example.test", NULL, 1, 7);
    int32_t child = fork_of(&table, parent);
    KernelPidRecord record;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, child, &record, &state), 0);
    CHECK_EQ(state.build_platform, 7);
    CHECK(!memcmp(state.executable_uuid, uuid, sizeof(uuid)));
    KernelDarwinEntitlements signature = {0};
    CHECK_EQ(kernel_ptable_darwin_signature(&table, child, child, 0, NULL, &signature, KERNEL_DARWIN_SIGNING_METADATA), 0);
    CHECK(!strcmp(signature.identity, "org.example.test"));
    KernelPidRecord *slot = NULL;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (records->records[i].state != KERNEL_PID_FREE && records->records[i].id == child) slot = &records->records[i];
    CHECK(slot && kernel_ptable_darwin_peek(records, slot)->identity == slot->identity);
    kernel_ptable_discard(&table, child);
    CHECK_EQ(area->records[slot - records->records].identity, 0);
    free(records);
}

static void check_darwin_coalitions(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "launchd"), 1);
    uint64_t resource, jetsam;
    CHECK_EQ(kernel_ptable_create_coalition(&table, 1, 0x400, &resource), 0);
    CHECK_EQ(kernel_ptable_create_coalition(&table, 1, 0x410, &jetsam), 0);
    CHECK(resource && jetsam && resource != jetsam);
    CHECK_EQ(kernel_ptable_name_coalition(&table, 1, jetsam, "service"), 0);
    CHECK_EQ(kernel_ptable_name_coalition(&table, 1, resource, "service"), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_set_coalition_write_limit(&table, 1, jetsam, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_set_coalition_write_limit(&table, 1, resource, 1), 0);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, 1024), 0);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, (1u << 20) - 1024), 1u << 20);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, 1), 0);
    int32_t child = fork_of(&table, 1);
    KernelDarwinCoalitionMembership membership = {.id = {resource, jetsam}, .role = {1, 1}};
    CHECK_EQ(kernel_ptable_join_spawn_coalitions(&table, child, &membership), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, child, resource, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 0), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), -LINUX_EBUSY);
    int32_t grandchild = fork_of(&table, child);
    KernelPidRecord record;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, grandchild, &record, &state), 0);
    CHECK_EQ(state.coalitions.id[0], resource);
    CHECK_EQ(state.coalitions.role[0], 0);
    CHECK_EQ(kernel_ptable_join_spawn_coalitions(&table, fork_of(&table, 1), &membership), -LINUX_ESRCH);
    kernel_ptable_exit(&table, child, 0);
    kernel_ptable_exit(&table, grandchild, 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), -LINUX_ESRCH);
    free(records);
}

static void check_darwin_jetsam_tiers(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "launchd"), 1);
    int32_t rb = fork_of(&table, 1);
    // Use a small budget=10 (susp_cap=6, bg_cap=7) to exercise all 3 eviction tiers.
    kernel_ptable_darwin_set_jetsam_budget(&table, 10);
    // 3 unmanaged daemons (+ launchd + rb = 5 unmanaged)
    for (int i = 0; i < 3; ++i) (void)fork_of(&table, 1);
    int managed = 1;
    uint64_t t0 = UINT64_C(10000000000);
    int32_t app_bg4 = fork_of(&table, 1);
    int32_t app_bg9 = fork_of(&table, 1);
    int32_t app_fg  = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, app_bg4, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, app_bg9, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, app_fg, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, app_bg4, 4, t0), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, app_bg9, 9, t0 + 100), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, app_fg, 10, t0 + 200), 0);
    // live_count = 8 >= bg_cap (7): within grace period, nothing evicted yet.
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t0 + UINT64_C(100000000)), 0);
    // After grace period: Tier 3 evicts lowest-priority non-foreground (app_bg4, prio 4), then app_bg9 (prio 9).
    uint64_t t1 = t0 + UINT64_C(3000000000);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t1), app_bg4);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t1), app_bg9);
    // Foreground app (JETSAM_PRIORITY_FOREGROUND = 10) is NEVER evicted.
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t1), 0);

    // Clean PROC_DIRTY_ALLOW_IDLE_EXIT XPC daemons are reaped like idle band 0, whereas dirty
    // XPC daemons (active transaction) remain protected; and at live_count >= budget - 1
    // (hard cliff), zero-grace eviction prevents crossing the phantom-process ceiling.
    KernelCredentials root_cred = {0};
    int32_t xpc_dirty = fork_of(&table, 1);
    int32_t xpc_clean = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_darwin_dirty(&table, xpc_dirty, &root_cred, xpc_dirty, KERNEL_DARWIN_DIRTY_TRACK, 1 | 2), 0);
    CHECK_EQ(kernel_ptable_darwin_dirty(&table, xpc_dirty, &root_cred, xpc_dirty, KERNEL_DARWIN_DIRTY_SET, 1), 0);
    CHECK_EQ(kernel_ptable_darwin_dirty(&table, xpc_clean, &root_cred, xpc_clean, KERNEL_DARWIN_DIRTY_TRACK, 1 | 2), 0);
    int32_t ext_burst1 = fork_of(&table, 1);
    int32_t ext_burst2 = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, ext_burst1, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, ext_burst2, 1, &managed), 0);
    uint64_t t_now = UINT64_C(9000000000000000000);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, ext_burst1, 3, t_now), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, ext_burst2, 3, t_now), 0);
    // live_count is now 10 (>= budget - 1 = 9): managed burst extensions are reaped first (zero grace),
    // then clean idle-exit XPC daemon when no managed background victim remains, while dirty XPC daemon
    // and foreground app remain untouched.
    int32_t xpc_clean2 = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_darwin_dirty(&table, xpc_clean2, &root_cred, xpc_clean2, KERNEL_DARWIN_DIRTY_TRACK, 1 | 2), 0);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t_now), ext_burst1);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t_now), ext_burst2);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, t_now), xpc_clean);

    // A newly spawned extension at priority 0 within its 400ms bootstrap check-in window is
    // spared ahead of an already-launched background extension (priority 4).
    int32_t old_ext = fork_of(&table, 1);
    KernelPidRecord old_rec;
    CHECK_EQ(kernel_ptable_get(&table, old_ext, &old_rec), 0);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, old_ext, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, old_ext, 4, old_rec.start_ns), 0);
    int32_t infant_ext = fork_of(&table, 1);
    KernelPidRecord infant_rec;
    CHECK_EQ(kernel_ptable_get(&table, infant_ext, &infant_rec), 0);
    CHECK_EQ(kernel_ptable_darwin_memorystatus_managed(&table, rb, infant_ext, 1, &managed), 0);
    CHECK_EQ(kernel_ptable_darwin_set_jetsam_priority(&table, rb, infant_ext, 0, infant_rec.start_ns), 0);
    CHECK_EQ(kernel_ptable_darwin_pick_jetsam_victim(&table, rb, 0, 10, infant_rec.start_ns + UINT64_C(20000000)),
             old_ext);
    free(records);
}

int main(void) {
    check_darwin_first_program();
    check_darwin_area();
    check_darwin_coalitions();
    check_darwin_jetsam_tiers();
    return check_result();
}
