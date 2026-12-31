// The PROCESS_TABLE section of a snapshot (core/snapshot/snapshot_process_table.h).

#include "core/snapshot/snapshot_process_table.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

// ---- Versions 1 through 3: the table's records, field by field -----------------------------------

static int user_namespace_references(const KernelPidTable *table);

// A personality's part where it has nothing: this many zero bytes (an empty string is its length).
static const uint32_t empty_part[] = {
    [KERNEL_PTABLE_PART_LOGIN] = 4, [KERNEL_PTABLE_PART_RESPONSIBLE] = 12, [KERNEL_PTABLE_PART_PROGRAM] = 43,
    [KERNEL_PTABLE_PART_PLATFORM] = 4, [KERNEL_PTABLE_PART_BOOT] = 16, [KERNEL_PTABLE_PART_PATH] = 4,
    [KERNEL_PTABLE_PART_INIT] = 24, [KERNEL_PTABLE_PART_POLICIES] = KERNEL_PTABLE_POLICIES_BYTES,
    [KERNEL_PTABLE_PART_CONTAINERS] = 4,
};

static int is_zero(const unsigned char *bytes, size_t size) {
    return !size || (!bytes[0] && !memcmp(bytes, bytes + 1, size - 1));
}

static void put_part(SnapshotWriter *out, const KernelPtableSnapshot *codec, KernelPtablePart part,
                     const KernelPidTable *table, const KernelPidRecord *record) {
    static const unsigned char zeros[256];
    if (codec) {
        codec->put(out, part, table, record);
        return;
    }
    for (uint32_t left = empty_part[part]; left;) {
        uint32_t now = left < sizeof(zeros) ? left : (uint32_t)sizeof(zeros);
        snapshot_put_bytes(out, zeros, now);
        left -= now;
    }
}

// The codec for `table`: none where it has no area for one.
static const KernelPtableSnapshot *codec_of(const KernelPidTable *table, const KernelPtableSnapshot *codec) {
    return table->personality_area ? codec : NULL;
}

// The groups: a list of the instance's as the credentials' own (the format has no limit but Linux's).
static void put_credentials(SnapshotWriter *out, const KernelPidTable *table, const KernelCredentials *cred) {
    const uint32_t ids[] = {cred->uid, cred->euid, cred->suid, cred->fsuid, cred->gid, cred->egid, cred->sgid, cred->fsgid};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) snapshot_put_u32(out, ids[i]);
    const uint64_t caps[] = {cred->cap_inheritable, cred->cap_permitted, cred->cap_effective, cred->cap_bounding,
                             cred->cap_ambient};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) snapshot_put_u64(out, caps[i]);
    snapshot_put_u32(out, cred->securebits);
    snapshot_put_u8(out, cred->no_new_privs);
    const uint32_t *groups = cred->group_list ? kernel_group_lists_get(&table->group_lists, cred->group_list, cred->ngroups)
                                              : cred->groups;
    uint32_t count = !groups ? 0 : cred->group_list ? cred->ngroups
                                 : cred->ngroups < KERNEL_CRED_GROUPS_INLINE ? cred->ngroups : KERNEL_CRED_GROUPS_INLINE;
    snapshot_put_u32(out, count);
    for (uint32_t i = 0; i < count; ++i) snapshot_put_u32(out, groups[i]);
}

static void put_record(SnapshotWriter *out, uint32_t version, const KernelPtableSnapshot *codec,
                       const KernelPidTable *table, const KernelPidRecord *record, const KernelPidProgram *program) {
    size_t opened = snapshot_open_record(out);
    const int32_t ids[] = {record->id, record->tgid, record->parent, record->pgid, record->sid};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) snapshot_put_u32(out, (uint32_t)ids[i]);
    snapshot_put_u32(out, record->terminal);
    snapshot_put_u8(out, record->state);
    snapshot_put_u8(out, record->kind);
    snapshot_put_u8(out, record->exit_signal);
    // The mark of a change of RLIMIT_NOFILE not yet taken is not kept: the process took it as it
    // wrote its PROCESS section (snapshot.c, put_process), whose soft limit is the record's then.
    snapshot_put_u8(out, record->flags & (uint8_t)~(KERNEL_PID_HOST_GONE | KERNEL_PID_NOFILE_CHANGED));
    snapshot_put_u32(out, (uint32_t)record->status);
    snapshot_put_u64(out, record->user_ns);
    snapshot_put_u64(out, record->system_ns);
    snapshot_put_u64(out, record->start_ns);
    snapshot_put_u64(out, record->robust_list);
    char comm[KERNEL_PID_COMM + 1] = {0};
    memcpy(comm, record->comm, KERNEL_PID_COMM);
    snapshot_put_string(out, comm);
    put_credentials(out, table, &record->cred);
    char exe[KERNEL_PID_EXE + 1] = {0};
    memcpy(exe, program->exe, KERNEL_PID_EXE);
    snapshot_put_string(out, exe);
    uint32_t cmdline = program->cmdline_length < KERNEL_PID_CMDLINE ? program->cmdline_length : KERNEL_PID_CMDLINE;
    snapshot_put_u32(out, cmdline);
    snapshot_put_bytes(out, program->cmdline, cmdline);
    // Added at the end: RLIMIT_CORE and whether the process is dumpable.
    snapshot_put_u64(out, record->core_limit[0]);
    snapshot_put_u64(out, record->core_limit[1]);
    snapshot_put_u8(out, (uint8_t)record->dumpable);
    if (version >= 2) snapshot_put_u32(out, record->cred.user_namespace);
    snapshot_put_u64(out, record->identity);
    snapshot_put_u64(out, record->group_identity);
    if (version >= 4) put_part(out, codec, KERNEL_PTABLE_PART_LOGIN, table, record);
    if (version >= 6) put_part(out, codec, KERNEL_PTABLE_PART_RESPONSIBLE, table, record);
    if (version >= 7) {
        snapshot_put_u32(out, (uint32_t)record->parent_tid);
        snapshot_put_u32(out, record->leader_exited);
        snapshot_put_u64(out, record->children_user_ns);
        snapshot_put_u64(out, record->children_system_ns);
        snapshot_put_u32(out, record->pid_namespace);
        for (size_t d = 0; d < KERNEL_PID_NS_DEPTH; ++d) {
            snapshot_put_u16(out, record->ns_pid[d]);
            snapshot_put_u16(out, record->ns_pgid[d]);
            snapshot_put_u16(out, record->ns_sid[d]);
        }
        put_part(out, codec, KERNEL_PTABLE_PART_PROGRAM, table, record);
        put_part(out, codec, KERNEL_PTABLE_PART_PLATFORM, table, record);
        if (version >= 9) {
            snapshot_put_u16(out, (uint16_t)(record->oom_score_adj + 1000));
            snapshot_put_u16(out, (uint16_t)(record->oom_score_adj_min + 1000));
        }
        if (version >= 10) {
            const KernelPidSched *sched = &record->sched;
            snapshot_put_u64(out, sched->cpus);
            snapshot_put_u16(out, sched->ioprio);
            snapshot_put_u8(out, sched->policy);
            snapshot_put_u8(out, sched->priority);
            snapshot_put_u8(out, sched->reset_on_fork);
            snapshot_put_u8(out, (uint8_t)(sched->nice + 20));
            snapshot_put_u32(out, record->personality);
        }
        if (version >= 12) snapshot_put_u8(out, record->pdeath_signal);
        if (version >= 13) { // the limits the process set or inherited: a mask, then (soft, hard) of each
            uint32_t set = record->rlimits_set & 0xffffu;
            snapshot_put_u32(out, set);
            for (unsigned resource = 0; resource < 16; ++resource) {
                if (!(set & (1u << resource))) continue;
                snapshot_put_u64(out, record->rlimits[resource][0]);
                snapshot_put_u64(out, record->rlimits[resource][1]);
            }
        }
    } else {
        if (record->parent_tid || record->leader_exited || record->children_user_ns || record->children_system_ns) {
            snapshot_put_u32(out, (uint32_t)record->parent_tid);
            snapshot_put_u32(out, record->leader_exited);
        }
        if (record->children_user_ns || record->children_system_ns) {
            snapshot_put_u64(out, record->children_user_ns);
            snapshot_put_u64(out, record->children_system_ns);
        }
    }
    snapshot_close_record(out, opened);
}

static void put_id_map(SnapshotWriter *out, const KernelIdMap *map) {
    snapshot_put_u32(out, map->count);
    for (uint32_t i = 0; i < map->count; ++i) {
        const KernelIdExtent *extent = &map->extents[i];
        snapshot_put_u32(out, extent->inside);
        snapshot_put_u32(out, extent->parent);
        snapshot_put_u32(out, extent->length);
    }
}

static void put_user_namespaces(SnapshotWriter *out, const KernelUserNamespaces *store) {
    snapshot_put_u32(out, store->last);
    uint32_t count = 0;
    for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i) count += store->entries[i].id != 0;
    snapshot_put_u32(out, count);
    // Slot reuse is independent of lineage. Write in ID order so the parent comes first.
    KernelUserNamespaceId after = 0;
    for (uint32_t record = 0; record < count; ++record) {
        const KernelUserNamespace *ns = NULL;
        for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i) {
            const KernelUserNamespace *candidate = &store->entries[i];
            if (candidate->id > after && (!ns || candidate->id < ns->id)) ns = candidate;
        }
        if (!ns) { out->error = -LINUX_EINVAL; return; }
        snapshot_put_u32(out, ns->id);
        snapshot_put_u32(out, ns->parent);
        snapshot_put_u32(out, ns->owner);
        snapshot_put_u32(out, ns->group);
        snapshot_put_u32(out, ns->depth);
        snapshot_put_u32(out, ns->references);
        snapshot_put_u8(out, (uint8_t)ns->parent_could_setfcap);
        snapshot_put_u8(out, (uint8_t)ns->setgroups_allowed);
        put_id_map(out, &ns->uid_map);
        put_id_map(out, &ns->gid_map);
        after = ns->id;
    }
}

// Whether some user namespace's max_user_namespaces is not what it was made with.
static int user_namespace_limits_written(const KernelUserNamespaces *store) {
    if (store->initial_limit_set) return 1;
    for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i)
        if (store->entries[i].id && store->entries[i].max_user_namespaces != INT32_MAX) return 1;
    return 0;
}

// The limits, the initial namespace's and then each namespace's in id order, as
// put_user_namespaces writes the namespaces.
static void put_user_namespace_limits(SnapshotWriter *out, const KernelUserNamespaces *store) {
    snapshot_put_u8(out, (uint8_t)(store->initial_limit_set != 0));
    snapshot_put_u32(out, (uint32_t)store->initial_limit);
    for (KernelUserNamespaceId after = 0;;) {
        const KernelUserNamespace *ns = NULL;
        for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i) {
            const KernelUserNamespace *candidate = &store->entries[i];
            if (candidate->id > after && (!ns || candidate->id < ns->id)) ns = candidate;
        }
        if (!ns) return;
        snapshot_put_u32(out, (uint32_t)ns->max_user_namespaces);
        after = ns->id;
    }
}

static int get_user_namespace_limits(SnapshotReader *in, KernelUserNamespaces *store) {
    uint8_t set = snapshot_get_u8(in);
    int32_t initial = (int32_t)snapshot_get_u32(in);
    if (set > 1 || initial < 0) return -LINUX_EINVAL;
    store->initial_limit_set = set;
    store->initial_limit = set ? initial : 0;
    for (KernelUserNamespaceId after = 0;;) {
        KernelUserNamespace *ns = NULL;
        for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i) {
            KernelUserNamespace *candidate = &store->entries[i];
            if (candidate->id > after && (!ns || candidate->id < ns->id)) ns = candidate;
        }
        if (!ns) return in->error;
        int32_t limit = (int32_t)snapshot_get_u32(in);
        if (in->error || limit < 0) return -LINUX_EINVAL;
        ns->max_user_namespaces = limit;
        after = ns->id;
    }
}

uint32_t kernel_snapshot_process_table_version(const KernelPidTable *table, const KernelPtableSnapshot *codec) {
    // The instance's RLIMIT_NOFILE alone (the Linux worker always gives it, from its caller) does not
    // need version 13: each process's soft limit is in its PROCESS section and its hard one in its
    // LIMITS section, which a restore gives it (snapshot.c, finish_nofile), and a reader of 9 that
    // does not know LIMITS gives it its own caller's hard limit. A limit a process set does.
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (table->records[i].state != KERNEL_PID_FREE && table->records[i].rlimits_set) return 13;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (table->records[i].pdeath_signal) return 12;
    if (user_namespace_limits_written(&table->user_namespaces)) return 11;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) {
        const KernelPidSched *sched = &table->records[i].sched;
        if (sched->cpus || sched->ioprio || sched->policy || sched->priority || sched->reset_on_fork || sched->nice ||
            table->records[i].personality)
            return 10;
    }
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (table->records[i].oom_score_adj || table->records[i].oom_score_adj_min) return 9;
    uint32_t beside = codec_of(table, codec) ? codec->version(table) : 0;
    if (beside > 4) return beside;
    if (beside || table->hostname[0]) return 4;
    return table->user_namespaces.last ? 3 : 1;
}

void kernel_snapshot_put_process_table(SnapshotWriter *out, const KernelPidTable *table,
                                       const KernelPtableSnapshot *codec) {
    if (user_namespace_references(table)) {
        out->error = -LINUX_ENOTSUP;
        return;
    }
    codec = codec_of(table, codec);
    uint32_t version = kernel_snapshot_process_table_version(table, codec);
    snapshot_put_u32(out, table->standard_uid);
    snapshot_put_u32(out, table->standard_gid);
    snapshot_put_u32(out, table->flags);
    snapshot_put_u32(out, (uint32_t)table->last);
    uint32_t count = 0;
    for (size_t i = 0; i < KERNEL_PID_TERMINALS; ++i) count += table->terminals[i].id != 0;
    snapshot_put_u32(out, count);
    for (size_t i = 0; i < KERNEL_PID_TERMINALS; ++i) {
        const KernelPidTerminal *terminal = &table->terminals[i];
        if (!terminal->id) continue;
        size_t opened = snapshot_open_record(out);
        snapshot_put_u32(out, terminal->id);
        snapshot_put_u32(out, (uint32_t)terminal->sid);
        snapshot_put_u32(out, (uint32_t)terminal->foreground);
        snapshot_close_record(out, opened);
    }
    count = 0;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) count += table->records[i].state != KERNEL_PID_FREE;
    snapshot_put_u32(out, count);
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (table->records[i].state != KERNEL_PID_FREE)
            put_record(out, version, codec, table, &table->records[i], &table->programs[i]);
    snapshot_put_u64(out, table->last_identity);
    if (version >= 4) {
        put_part(out, codec, KERNEL_PTABLE_PART_BOOT, table, NULL);
        snapshot_put_string(out, table->hostname);
    }
    if (version >= 5) put_part(out, codec, KERNEL_PTABLE_PART_PATH, table, NULL);
    if (version >= 2) put_user_namespaces(out, &table->user_namespaces);
    if (version >= 7) {
        put_part(out, codec, KERNEL_PTABLE_PART_INIT, table, NULL);
        snapshot_put_bytes(out, table->pid_namespaces, sizeof(table->pid_namespaces));
        put_part(out, codec, KERNEL_PTABLE_PART_POLICIES, table, NULL);
    }
    if (version >= 8) put_part(out, codec, KERNEL_PTABLE_PART_CONTAINERS, table, NULL);
    if (version >= 11) put_user_namespace_limits(out, &table->user_namespaces);
    if (version >= 13) { // the RLIMIT_NOFILE a process that set none has, the instance's, where given
        snapshot_put_u8(out, table->nofile_given ? 1 : 0);
        snapshot_put_u64(out, table->nofile_given ? table->nofile[0] : 0);
        snapshot_put_u64(out, table->nofile_given ? table->nofile[1] : 0);
    }
}

// A string of at most `capacity - 1` bytes into a fixed field of `capacity`, NUL-padded.
static void get_field(SnapshotReader *in, char *out, size_t capacity) {
    _Static_assert(KERNEL_PID_EXE >= KERNEL_PID_COMM, "the buffer holds every field");
    char text[KERNEL_PID_EXE];
    snapshot_get_string(in, text, capacity <= sizeof(text) ? capacity : sizeof(text));
    memset(out, 0, capacity);
    memcpy(out, text, strlen(text));
}

// More groups than the credentials keep become a list of `table`'s, which the record holds.
static void get_credentials(SnapshotReader *in, KernelPidTable *table, KernelCredentials *cred) {
    uint32_t *ids[] = {&cred->uid, &cred->euid, &cred->suid, &cred->fsuid, &cred->gid, &cred->egid, &cred->sgid, &cred->fsgid};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) *ids[i] = snapshot_get_u32(in);
    uint64_t *caps[] = {&cred->cap_inheritable, &cred->cap_permitted, &cred->cap_effective, &cred->cap_bounding,
                        &cred->cap_ambient};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) *caps[i] = snapshot_get_u64(in);
    cred->securebits = snapshot_get_u32(in);
    cred->no_new_privs = snapshot_get_u8(in);
    cred->ngroups = snapshot_get_u32(in);
    cred->group_list = 0;
    if (cred->ngroups > KERNEL_NGROUPS_MAX || (size_t)cred->ngroups * 4 > in->size - in->position) {
        in->error = -LINUX_EINVAL;
        return;
    }
    if (cred->ngroups <= KERNEL_CRED_GROUPS_INLINE) {
        for (uint32_t i = 0; i < cred->ngroups; ++i) cred->groups[i] = snapshot_get_u32(in);
        kernel_cred_sort_groups(cred->groups, cred->ngroups);
        return;
    }
    uint32_t *groups = malloc((size_t)cred->ngroups * sizeof(*groups));
    if (!groups) {
        in->error = -LINUX_ENOMEM;
        return;
    }
    for (uint32_t i = 0; i < cred->ngroups; ++i) groups[i] = snapshot_get_u32(in);
    kernel_cred_sort_groups(groups, cred->ngroups);
    if (!in->error && kernel_group_lists_add(&table->group_lists, groups, cred->ngroups, &cred->group_list))
        in->error = -LINUX_ENOMEM;
    free(groups);
}

// The parts of one record, for the codec once the record is in the table: absent ones have no bytes.
typedef struct { const unsigned char *data; size_t size; } RecordPart;

static void get_part(SnapshotReader *in, RecordPart parts[], KernelPtablePart part) {
    size_t from = in->position, size = empty_part[part];
    if (part == KERNEL_PTABLE_PART_LOGIN) (void)snapshot_get_view(in, snapshot_get_u32(in));
    else (void)snapshot_get_view(in, size);
    if (!in->error) parts[part] = (RecordPart){in->data + from, in->position - from};
}

static void get_record(SnapshotReader *in, uint32_t version, KernelPidTable *table, KernelPidRecord *record,
                       KernelPidProgram *program, RecordPart parts[]) {
    int32_t *ids[] = {&record->id, &record->tgid, &record->parent, &record->pgid, &record->sid};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) *ids[i] = (int32_t)snapshot_get_u32(in);
    record->terminal = snapshot_get_u32(in);
    record->state = snapshot_get_u8(in);
    record->kind = snapshot_get_u8(in);
    record->exit_signal = snapshot_get_u8(in);
    record->flags = snapshot_get_u8(in);
    record->status = (int32_t)snapshot_get_u32(in);
    record->user_ns = snapshot_get_u64(in);
    record->system_ns = snapshot_get_u64(in);
    record->start_ns = snapshot_get_u64(in);
    record->robust_list = snapshot_get_u64(in);
    get_field(in, record->comm, KERNEL_PID_COMM);
    get_credentials(in, table, &record->cred);
    get_field(in, program->exe, KERNEL_PID_EXE);
    program->cmdline_length = snapshot_get_u32(in);
    if (program->cmdline_length > KERNEL_PID_CMDLINE) {
        in->error = -LINUX_EINVAL;
        return;
    }
    snapshot_get_bytes(in, program->cmdline, program->cmdline_length);
    if (snapshot_more(in)) {
        record->core_limit[0] = snapshot_get_u64(in);
        record->core_limit[1] = snapshot_get_u64(in);
        record->dumpable = snapshot_get_u8(in);
    }
    if (version >= 2) record->cred.user_namespace = snapshot_get_u32(in);
    if (version != 2 && snapshot_more(in)) {
        record->identity = snapshot_get_u64(in);
        record->group_identity = snapshot_get_u64(in);
        if (version >= 4) get_part(in, parts, KERNEL_PTABLE_PART_LOGIN);
        if (version >= 6) get_part(in, parts, KERNEL_PTABLE_PART_RESPONSIBLE);
        if (version >= 7) {
            record->parent_tid = (int32_t)snapshot_get_u32(in);
            record->leader_exited = snapshot_get_u32(in);
            record->children_user_ns = snapshot_get_u64(in);
            record->children_system_ns = snapshot_get_u64(in);
            record->pid_namespace = snapshot_get_u32(in);
            for (size_t d = 0; d < KERNEL_PID_NS_DEPTH; ++d) {
                record->ns_pid[d] = snapshot_get_u16(in);
                record->ns_pgid[d] = snapshot_get_u16(in);
                record->ns_sid[d] = snapshot_get_u16(in);
            }
            get_part(in, parts, KERNEL_PTABLE_PART_PROGRAM);
            if (version >= 9 || snapshot_more(in)) get_part(in, parts, KERNEL_PTABLE_PART_PLATFORM);
            if (version >= 9) {
                int adj = (int)snapshot_get_u16(in) - 1000;
                int min = (int)snapshot_get_u16(in) - 1000;
                if (adj > 1000 || min > adj) in->error = -LINUX_EINVAL;
                record->oom_score_adj = (int16_t)adj;
                record->oom_score_adj_min = (int16_t)min;
            }
            if (version >= 10) {
                KernelPidSched *sched = &record->sched;
                sched->cpus = snapshot_get_u64(in);
                sched->ioprio = snapshot_get_u16(in);
                sched->policy = snapshot_get_u8(in);
                sched->priority = snapshot_get_u8(in);
                sched->reset_on_fork = snapshot_get_u8(in);
                int nice = (int)snapshot_get_u8(in) - 20;
                if (nice > 19 || sched->priority > 99 || sched->reset_on_fork > 1) in->error = -LINUX_EINVAL;
                sched->nice = (int8_t)nice;
                record->personality = snapshot_get_u32(in);
            }
            if (version >= 12) {
                record->pdeath_signal = snapshot_get_u8(in);
                if (record->pdeath_signal > KERNEL_PDEATH_SIGNAL_MAX) in->error = -LINUX_EINVAL;
            }
            if (version >= 13) {
                uint32_t set = snapshot_get_u32(in);
                if (set >> 16) in->error = -LINUX_EINVAL;
                record->rlimits_set = set & 0xffffu;
                for (unsigned resource = 0; resource < 16 && !in->error; ++resource) {
                    if (!(set & (1u << resource))) continue;
                    record->rlimits[resource][0] = snapshot_get_u64(in);
                    record->rlimits[resource][1] = snapshot_get_u64(in);
                    if (record->rlimits[resource][0] > record->rlimits[resource][1]) in->error = -LINUX_EINVAL;
                }
            }
        } else {
            if (snapshot_more(in)) {
                record->parent_tid = (int32_t)snapshot_get_u32(in);
                record->leader_exited = snapshot_get_u32(in);
            }
            if (snapshot_more(in)) {
                record->children_user_ns = snapshot_get_u64(in);
                record->children_system_ns = snapshot_get_u64(in);
            }
        }
    }
}

// ---- Version 0: the table's memory, in the layouts of table versions 2 and 3 ---------------------
//
// Both: a 32-byte header (u32 magic "EKTP", version, size; then version 2: u32 reserved, lock, i32
// last, u64 reserved; version 3: u32 flags, lock, i32 last, u32 standard uid, standard gid), 64
// terminals of 16 bytes (u32 id, i32 sid, i32 foreground, u32 reserved), 1024 records, and 1024
// programs of 520 bytes (u32 cmdline length, u32 reserved, exe[256], cmdline[256]) in the records'
// slots. A record: i32 id, tgid, parent, pgid, sid; u32 terminal; u8 state, kind, exit signal,
// flags; i32 status; u32 events; u32 (version 2: the parent's uid, unused here; version 3:
// reserved); i64 host, host thread; u64 user ns, system ns, start ns; comm[16]; u64 robust list:
// 104 bytes. Version 3 goes on with the credentials: u32 uid, euid, suid, fsuid, gid, egid, sgid,
// fsgid; u64 the five capability sets; u32 securebits; u8 no_new_privs, 3 reserved; u32 ngroups,
// u32 reserved; u32 groups[32]: 320 bytes.

enum {
    RAW_MAGIC = 0x50544b45,
    RAW_HEADER = 32, RAW_TERMINALS = 64, RAW_TERMINAL = 16, RAW_SLOTS = 1024,
    RAW_PROGRAM = 520, RAW_EXE = 256, RAW_CMDLINE = 256, RAW_COMM = 16, RAW_GROUPS = 32,
};

typedef struct {
    uint32_t version;
    uint32_t record_size;
    int credentials; // the records have credentials, and the header the instance's identity
} RawLayout;

static const RawLayout raw_layouts[] = {{2, 104, 0}, {3, 320, 1}};

static size_t raw_size(const RawLayout *layout) {
    return RAW_HEADER + RAW_TERMINALS * RAW_TERMINAL + (size_t)RAW_SLOTS * (layout->record_size + RAW_PROGRAM);
}

static SnapshotReader raw_at(const unsigned char *data, size_t offset, size_t size) {
    return (SnapshotReader){.data = data + offset, .size = size};
}

static void get_raw_record(SnapshotReader *in, const RawLayout *layout, KernelPidRecord *record) {
    int32_t *ids[] = {&record->id, &record->tgid, &record->parent, &record->pgid, &record->sid};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) *ids[i] = (int32_t)snapshot_get_u32(in);
    record->terminal = snapshot_get_u32(in);
    record->state = snapshot_get_u8(in);
    record->kind = snapshot_get_u8(in);
    record->exit_signal = snapshot_get_u8(in);
    record->flags = snapshot_get_u8(in);
    record->status = (int32_t)snapshot_get_u32(in);
    (void)snapshot_get_view(in, 4 + 4 + 8 + 8); // events, uid or reserved, the host identities
    record->user_ns = snapshot_get_u64(in);
    record->system_ns = snapshot_get_u64(in);
    record->start_ns = snapshot_get_u64(in);
    char comm[RAW_COMM];
    snapshot_get_bytes(in, comm, sizeof(comm));
    comm[sizeof(comm) - 1] = 0;
    size_t length = strlen(comm) < KERNEL_PID_COMM - 1 ? strlen(comm) : KERNEL_PID_COMM - 1;
    memcpy(record->comm, comm, length);
    record->robust_list = snapshot_get_u64(in);
    if (!layout->credentials) {
        // Table version 2 had none: the identity a fresh process gets on this worker.
        record->cred = *kernel_cred_initial();
        return;
    }
    KernelCredentials *cred = &record->cred;
    uint32_t *ids32[] = {&cred->uid, &cred->euid, &cred->suid, &cred->fsuid, &cred->gid, &cred->egid, &cred->sgid, &cred->fsgid};
    for (size_t i = 0; i < sizeof(ids32) / sizeof(ids32[0]); ++i) *ids32[i] = snapshot_get_u32(in);
    uint64_t *caps[] = {&cred->cap_inheritable, &cred->cap_permitted, &cred->cap_effective, &cred->cap_bounding,
                        &cred->cap_ambient};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) *caps[i] = snapshot_get_u64(in);
    cred->securebits = snapshot_get_u32(in);
    cred->no_new_privs = snapshot_get_u8(in);
    (void)snapshot_get_view(in, 3);
    cred->ngroups = snapshot_get_u32(in);
    (void)snapshot_get_u32(in);
    for (uint32_t i = 0; i < RAW_GROUPS; ++i) {
        uint32_t group = snapshot_get_u32(in);
        if (i < KERNEL_CRED_GROUPS_INLINE) cred->groups[i] = group;
    }
    // The format's limit and the credentials' own are equal today; each is checked so that either may change.
    if (cred->ngroups > RAW_GROUPS || cred->ngroups > KERNEL_CRED_GROUPS_INLINE) in->error = -LINUX_EINVAL; // NOLINT(misc-redundant-expression)
}

static void get_raw_program(SnapshotReader *in, KernelPidProgram *program) {
    program->cmdline_length = snapshot_get_u32(in);
    (void)snapshot_get_u32(in);
    char exe[RAW_EXE];
    snapshot_get_bytes(in, exe, sizeof(exe));
    exe[sizeof(exe) - 1] = 0;
    if (strlen(exe) < KERNEL_PID_EXE) memcpy(program->exe, exe, strlen(exe) + 1);
    // Equal limits today, as for the groups above.
    if (program->cmdline_length > RAW_CMDLINE || program->cmdline_length > KERNEL_PID_CMDLINE) { // NOLINT(misc-redundant-expression)
        in->error = -LINUX_EINVAL;
        return;
    }
    snapshot_get_bytes(in, program->cmdline, program->cmdline_length);
}

// ---- Reading -------------------------------------------------------------------------------------

// What every form's record must be, whatever wrote it; and what of it was the old host's.
static int take_record(KernelPidTable *table, KernelPidRecord *record, const KernelPidProgram *program,
                       const char **why) {
    if (record->id <= 0 || (record->kind != KERNEL_PID_PROCESS && record->kind != KERNEL_PID_THREAD) ||
        record->state == KERNEL_PID_FREE || record->state > KERNEL_PID_ZOMBIE) {
        *why = "a process or thread has no valid id, kind or state";
        return -LINUX_EINVAL;
    }
    record->flags &= (uint8_t)~KERNEL_PID_HOST_GONE;
    record->host = record->host_thread = 0;
    atomic_store(&record->events, 0);
    int error = kernel_ptable_insert(table, record, program);
    if (error) *why = error == -LINUX_EEXIST ? "two records have the same id" : "it has more records than this table holds";
    return error;
}

static int get_raw(SnapshotReader *in, KernelPidTable *table, const char **why) {
    size_t size = in->size - in->position;
    const unsigned char *data = snapshot_get_view(in, size);
    SnapshotReader header = raw_at(data, 0, size < RAW_HEADER ? size : RAW_HEADER);
    uint32_t magic = snapshot_get_u32(&header), version = snapshot_get_u32(&header), recorded = snapshot_get_u32(&header);
    const RawLayout *layout = NULL;
    for (size_t i = 0; i < sizeof(raw_layouts) / sizeof(raw_layouts[0]); ++i)
        if (raw_layouts[i].version == version) layout = &raw_layouts[i];
    if (header.error || magic != RAW_MAGIC || !layout || recorded != raw_size(layout) || size != recorded) {
        *why = "it is not a process table of version 2 or 3";
        return -LINUX_EINVAL;
    }
    uint32_t flags = snapshot_get_u32(&header);
    (void)snapshot_get_u32(&header); // the lock
    table->last = (int32_t)snapshot_get_u32(&header);
    if (layout->credentials) {
        table->flags = flags;
        table->standard_uid = snapshot_get_u32(&header);
        table->standard_gid = snapshot_get_u32(&header);
    } else {
        const KernelIdentity *identity = kernel_identity();
        table->flags = identity->allow_setuid ? KERNEL_PID_TABLE_SETUID : 0;
        table->standard_uid = identity->uid;
        table->standard_gid = identity->gid;
    }
    // Equal limits today, as for the groups above.
    for (size_t i = 0; i < RAW_TERMINALS && i < KERNEL_PID_TERMINALS; ++i) { // NOLINT(misc-redundant-expression)
        SnapshotReader terminal = raw_at(data, RAW_HEADER + i * RAW_TERMINAL, RAW_TERMINAL);
        table->terminals[i].id = snapshot_get_u32(&terminal);
        table->terminals[i].sid = (int32_t)snapshot_get_u32(&terminal);
        table->terminals[i].foreground = (int32_t)snapshot_get_u32(&terminal);
    }
    size_t records = RAW_HEADER + RAW_TERMINALS * RAW_TERMINAL;
    size_t programs = records + (size_t)RAW_SLOTS * layout->record_size;
    for (size_t slot = 0; slot < RAW_SLOTS; ++slot) {
        SnapshotReader in_record = raw_at(data, records + slot * layout->record_size, layout->record_size);
        SnapshotReader in_program = raw_at(data, programs + slot * RAW_PROGRAM, RAW_PROGRAM);
        KernelPidRecord record = {.core_limit = KERNEL_PID_CORE_LIMIT_DEFAULT, .dumpable = KERNEL_PID_DUMPABLE_DEFAULT};
        KernelPidProgram program = {0};
        get_raw_record(&in_record, layout, &record);
        if (record.state == KERNEL_PID_FREE) continue;
        get_raw_program(&in_program, &program);
        if (in_record.error || in_program.error) {
            *why = "a record is damaged";
            return -LINUX_EINVAL;
        }
        int error = take_record(table, &record, &program, why);
        if (error) return error;
    }
    return 0;
}

// What the snapshot says of `record` (which take_record put in `table`) beyond core's.
static int take_parts(KernelPidTable *table, const KernelPtableSnapshot *codec, uint32_t version,
                      const KernelPidRecord *record, const RecordPart parts[]) {
    int empty = 1;
    for (int part = 0; part < KERNEL_PTABLE_RECORD_PARTS; ++part) empty &= is_zero(parts[part].data, parts[part].size);
    if (empty) return 0;
    if (!codec) return -LINUX_ENOTSUP;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) {
        KernelPidRecord *own = &table->records[i];
        if (own->state == KERNEL_PID_FREE || own->id != record->id) continue;
        for (int part = 0; part < KERNEL_PTABLE_RECORD_PARTS; ++part) {
            if (!parts[part].size) continue;
            SnapshotReader in = {.data = parts[part].data, .size = parts[part].size};
            int error = codec->get(&in, version, (KernelPtablePart)part, table, own);
            if (error || in.error) return error ? error : in.error;
        }
        return 0;
    }
    return -LINUX_EINVAL;
}

static const char other_system[] = "it is of another system's programs, which this worker does not run";

static int get_records(SnapshotReader *in, uint32_t version, KernelPidTable *table, const KernelPtableSnapshot *codec,
                       const char **why) {
    table->standard_uid = snapshot_get_u32(in);
    table->standard_gid = snapshot_get_u32(in);
    table->flags = snapshot_get_u32(in);
    table->last = (int32_t)snapshot_get_u32(in);
    uint32_t count = snapshot_get_u32(in);
    if (count > KERNEL_PID_TERMINALS) {
        *why = "it has more terminals than this table holds";
        return -LINUX_EINVAL;
    }
    for (uint32_t i = 0; i < count; ++i) {
        SnapshotReader record;
        if (snapshot_get_record(in, &record)) break;
        table->terminals[i].id = snapshot_get_u32(&record);
        table->terminals[i].sid = (int32_t)snapshot_get_u32(&record);
        table->terminals[i].foreground = (int32_t)snapshot_get_u32(&record);
        if (record.error) in->error = record.error;
    }
    count = snapshot_get_u32(in);
    if (count > KERNEL_PID_SLOTS) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < count && !in->error; ++i) {
        SnapshotReader in_record;
        if (snapshot_get_record(in, &in_record)) break;
        KernelPidRecord record = {.core_limit = KERNEL_PID_CORE_LIMIT_DEFAULT, .dumpable = KERNEL_PID_DUMPABLE_DEFAULT};
        KernelPidProgram program = {0};
        RecordPart parts[KERNEL_PTABLE_RECORD_PARTS] = {0};
        get_record(&in_record, version, table, &record, &program, parts);
        if (in_record.error) {
            *why = "a record is damaged";
            return -LINUX_EINVAL;
        }
        int error = take_record(table, &record, &program, why);
        if (error) return error;
        if ((error = take_parts(table, codec, version, &record, parts))) {
            *why = error == -LINUX_ENOTSUP ? other_system : "a process's state is damaged";
            return error;
        }
    }
    if (version >= 3 || (version == 1 && snapshot_more(in))) table->last_identity = snapshot_get_u64(in);
    if (in->error) *why = "it is cut short";
    return in->error ? -LINUX_EINVAL : 0;
}

static void get_id_map(SnapshotReader *in, KernelIdMap *map) {
    map->count = snapshot_get_u32(in);
    if (map->count > KERNEL_ID_MAP_EXTENTS) { in->error = -LINUX_EINVAL; return; }
    for (uint32_t i = 0; i < map->count; ++i) {
        KernelIdExtent *extent = &map->extents[i];
        extent->inside = snapshot_get_u32(in);
        extent->parent = snapshot_get_u32(in);
        extent->length = snapshot_get_u32(in);
    }
}

static int user_namespace_references(const KernelPidTable *table) {
    const KernelUserNamespaces *store = &table->user_namespaces;
    uint32_t references[KERNEL_USERNS_MAX] = {0};
    for (unsigned i = 0; i < KERNEL_PID_SLOTS; ++i) {
        const KernelPidRecord *record = &table->records[i];
        if (record->state == KERNEL_PID_FREE || !record->cred.user_namespace) continue;
        const KernelUserNamespace *ns = kernel_userns_find(store, record->cred.user_namespace);
        if (!ns) return -LINUX_EINVAL;
        ++references[ns - store->entries];
    }
    for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i) {
        const KernelUserNamespace *ns = &store->entries[i];
        if (ns->id && ns->parent) {
            const KernelUserNamespace *parent = kernel_userns_find(store, ns->parent);
            if (!parent) return -LINUX_EINVAL;
            ++references[parent - store->entries];
        }
    }
    for (unsigned i = 0; i < KERNEL_USERNS_MAX; ++i)
        if (store->entries[i].id && store->entries[i].references != references[i]) return -LINUX_EINVAL;
    return 0;
}

static int get_user_namespaces(SnapshotReader *in, KernelPidTable *table) {
    KernelUserNamespaces *store = &table->user_namespaces;
    uint32_t last = snapshot_get_u32(in), count = snapshot_get_u32(in);
    if (count > KERNEL_USERNS_MAX) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        KernelUserNamespace ns = {0};
        ns.id = snapshot_get_u32(in);
        ns.parent = snapshot_get_u32(in);
        ns.owner = snapshot_get_u32(in);
        ns.group = snapshot_get_u32(in);
        ns.depth = snapshot_get_u32(in);
        ns.references = snapshot_get_u32(in);
        ns.parent_could_setfcap = snapshot_get_u8(in);
        ns.setgroups_allowed = snapshot_get_u8(in);
        ns.max_user_namespaces = INT32_MAX; // version 11 says otherwise (get_user_namespace_limits)
        get_id_map(in, &ns.uid_map);
        get_id_map(in, &ns.gid_map);
        if (in->error || ns.id > last || ns.id <= store->last || kernel_userns_import(store, &ns)) return -LINUX_EINVAL;
    }
    if (in->error) return -LINUX_EINVAL;
    store->last = last;
    return user_namespace_references(table);
}

// A part of the table that is not a record's; without a codec it must be empty.
static int get_table_part(SnapshotReader *in, uint32_t version, KernelPtablePart part, KernelPidTable *table,
                          const KernelPtableSnapshot *codec, const char *damaged, const char **why) {
    int error;
    if (codec) {
        error = codec->get(in, version, part, table, NULL);
    } else {
        const unsigned char *bytes = snapshot_get_view(in, empty_part[part]);
        error = !in->error && !is_zero(bytes, empty_part[part]) ? -LINUX_ENOTSUP : 0;
    }
    if (error || in->error) *why = error == -LINUX_ENOTSUP ? other_system : damaged;
    return error ? error : in->error;
}

int kernel_snapshot_get_process_table(SnapshotReader *in, uint32_t version, KernelPidTable *table,
                                      const KernelPtableSnapshot *codec, const char **why) {
    *why = "";
    if (version > SNAPSHOT_PROCESS_TABLE_VERSION) return -LINUX_ENOTSUP;
    codec = codec_of(table, codec);
    int error = version == 0 ? get_raw(in, table, why) : get_records(in, version, table, codec, why);
    if (!error && version >= 4) {
        error = get_table_part(in, version, KERNEL_PTABLE_PART_BOOT, table, codec, "the guest boot identity is damaged", why);
        get_field(in, table->hostname, sizeof(table->hostname));
        if (!error && (error = in->error)) *why = "the hostname is damaged";
    }
    if (!error && version >= 5)
        error = get_table_part(in, version, KERNEL_PTABLE_PART_PATH, table, codec,
                               "the path of the guest's memory limits is damaged", why);
    if (!error && version >= 2 && (error = get_user_namespaces(in, table))) *why = "user namespaces are damaged";
    if (!error && version >= 7) {
        error = get_table_part(in, version, KERNEL_PTABLE_PART_INIT, table, codec, "the guest's init is damaged", why);
        snapshot_get_bytes(in, table->pid_namespaces, sizeof(table->pid_namespaces));
        uint32_t max_ns = 0;
        for (size_t ns = 0; ns < KERNEL_PID_NAMESPACES; ++ns)
            if (table->pid_namespaces[ns].id > max_ns) max_ns = table->pid_namespaces[ns].id;
        __atomic_store_n(&table->last_pid_namespace, max_ns, __ATOMIC_RELEASE);
        if (!error && (error = in->error)) *why = "the PID namespaces are damaged";
        if (!error)
            error = get_table_part(in, version, KERNEL_PTABLE_PART_POLICIES, table, codec,
                                   "the policies of the guest's processes are damaged", why);
    }
    if (!error && version >= 8)
        error = get_table_part(in, version, KERNEL_PTABLE_PART_CONTAINERS, table, codec, "invalid app container list", why);
    if (!error && version >= 11 && (error = get_user_namespace_limits(in, &table->user_namespaces)))
        *why = "the user namespaces' limits are damaged";
    if (!error && version >= 13) {
        uint8_t given = snapshot_get_u8(in);
        table->nofile[0] = snapshot_get_u64(in);
        table->nofile[1] = snapshot_get_u64(in);
        table->nofile_given = given;
        if (in->error || given > 1 || table->nofile[0] > table->nofile[1] ||
            (!given && (table->nofile[0] || table->nofile[1]))) {
            *why = "its RLIMIT_NOFILE is damaged";
            return -LINUX_EINVAL;
        }
    }
    if (!error && snapshot_more(in)) {
        *why = "trailing bytes in process table";
        return -LINUX_EINVAL;
    }
    if (error) return error;
    error = kernel_ptable_restore_identities(table);
    if (error) *why = "its process identity counter is invalid";
    return error;
}

// ---- A table to read into ------------------------------------------------------------------------

KernelPidTable *kernel_snapshot_process_table_new(const KernelPidTable *like, const KernelPtableSnapshot *codec) {
    codec = codec_of(like, codec);
    KernelPidTable *spare = calloc(1, sizeof(*spare) + (codec ? codec->area_size : 0));
    if (!spare) return NULL;
    kernel_ptable_format(spare);
    if (codec) spare->personality_area = sizeof(*spare);
    return spare;
}

// Copies what `from` holds over `to`, which is zero but for what `from` holds too: the parts that are
// zero in `from` are left alone, so that a table's free slots stay pages the instance does not have
// (core/instance/instance.h, "Zeroed is empty").
static void take_held(void *to, const void *from, size_t size) {
    static const unsigned char empty[4096];
    for (size_t at = 0; at < size; at += sizeof(empty)) {
        size_t part = size - at < sizeof(empty) ? size - at : sizeof(empty);
        if (memcmp((const unsigned char *)from + at, empty, part))
            memcpy((unsigned char *)to + at, (const unsigned char *)from + at, part);
    }
}

void kernel_snapshot_process_table_take(KernelPidTable *table, const KernelPidTable *from,
                                        const KernelPtableSnapshot *codec) {
    uint64_t offset = table->personality_area;
    take_held(table, from, sizeof(*table));
    // The settings a worker gives a table before any process is in it, which `from` may not have.
    memcpy(table->hostname, from->hostname, sizeof(table->hostname));
    memcpy(table->nofile, from->nofile, sizeof(table->nofile));
    table->nofile_given = from->nofile_given;
    table->personality_area = offset;
    if (codec_of(from, codec) && codec->version(from))
        memcpy((unsigned char *)table + offset, (const unsigned char *)from + from->personality_area, codec->area_size);
}
