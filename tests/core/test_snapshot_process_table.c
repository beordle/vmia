// The PROCESS_TABLE section (core/snapshot/snapshot_process_table.h): version 1 reads back as the table it
// was written from, less what belonged to the old host; version 0 in both layouts it had (table
// versions 2 and 3) reads into this build's table, a table version 2 record taking the identity a
// fresh process gets on the restoring worker; version 13 keeps the resource limits; and damaged
// payloads are refused.

#include "check.h"
#include "abi/darwin/sandbox.h"
#include "linux_errno.h"
#include "personality/darwin/syscall.h"
#include "core/fd/fd_table.h"
#include "core/snapshot/snapshot_process_table.h"
#include "personality/darwin/ptable.h"

#include <stdlib.h>
#include <string.h>

enum { SECTION = 7, SIGCHLD_ = 17 };

typedef struct {
    unsigned char *data;
    size_t size;
} Stream;

static int collect(void *context, const void *data, size_t size) {
    Stream *stream = context;
    unsigned char *grown = realloc(stream->data, stream->size + size);
    if (!grown) return -LINUX_ENOMEM;
    memcpy(grown + stream->size, data, size);
    stream->data = grown;
    stream->size += size;
    return 0;
}

static KernelPidTable *empty_table(void) {
    struct { KernelPidTable table; KernelDarwinProcessArea darwin; } *memory = calloc(1, sizeof(*memory));
    kernel_ptable_format(&memory->table);
    kernel_ptable_darwin_format(&memory->table, &memory->darwin);
    return &memory->table;
}

// Reads `size` bytes of payload of `version` into a new table; its result in *error.
static KernelPidTable *read_payload(const void *data, size_t size, uint32_t version, int *error) {
    SnapshotReader in = {.data = data, .size = size};
    KernelPidTable *table = empty_table();
    const char *why = NULL;
    *error = kernel_snapshot_get_process_table(&in, version, table, &kernel_darwin_ptable_snapshot, &why);
    CHECK(why != NULL);
    return table;
}

static void check_oom_adjustment(void) {
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 50, 51, "init"), 1);
    CHECK_EQ(kernel_ptable_add_thread(&table, 1, 0, 52), 2);
    KernelPidRecord thread;
    CHECK_EQ(kernel_ptable_get(&table, 2, &thread), 0);
    int value = -800;
    CHECK_EQ(kernel_ptable_oom_adj(&table, 2, thread.identity + 1, &value, 1, 1), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_oom_adj(&table, 2, thread.identity, &value, 1, 1), 0);
    value = -801;
    CHECK_EQ(kernel_ptable_oom_adj(&table, 2, thread.identity, &value, 1, 0), -LINUX_EPERM);
    value = 500;
    CHECK_EQ(kernel_ptable_oom_adj(&table, 2, thread.identity, &value, 1, 0), 0);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 2, SIGCHLD_, 53, 54, "child"), 3);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 9);
    // So does a personality: the old value back, and a query that changes nothing.
    CHECK_EQ(kernel_ptable_personality(&table, 2, 0x0020000), 0);
    CHECK_EQ(kernel_ptable_personality(&table, 2, UINT32_MAX), 0x0020000);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 10);
    // A narrowed CPU affinity needs version 10, which carries it.
    KernelPidSched sched = {.cpus = 5, .ioprio = 2 << 13 | 4, .policy = KERNEL_SCHED_RR, .priority = 9,
                            .reset_on_fork = 1, .nice = -20};
    CHECK_EQ(kernel_ptable_set_sched(&table, 2, NULL, 0, &sched, KERNEL_SCHED_SET_CPUS | KERNEL_SCHED_SET_POLICY |
                                                              KERNEL_SCHED_SET_NICE | KERNEL_SCHED_SET_IOPRIO), 0);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 10);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *back = read_payload(payload.data, payload.size, 10, &error);
    CHECK_EQ(error, 0);
    KernelProcessTable restored;
    kernel_ptable_attach(&restored, back, NULL, NULL);
    kernel_ptable_darwin_attach(&restored);
    for (int id = 1; id <= 3; id += 2) {
        KernelPidRecord process;
        CHECK_EQ(kernel_ptable_get(&restored, id, &process), 0);
        CHECK_EQ(process.oom_score_adj, 500);
        CHECK_EQ(process.oom_score_adj_min, -800);
    }
    KernelPidSched back_sched;
    CHECK_EQ(kernel_ptable_get_sched(&restored, 2, 0, &back_sched), 0);
    CHECK_EQ(back_sched.cpus, 5u);
    CHECK_EQ(back_sched.ioprio, 2 << 13 | 4);
    CHECK_EQ(back_sched.policy, KERNEL_SCHED_RR);
    CHECK_EQ(back_sched.priority, 9);
    CHECK_EQ(back_sched.reset_on_fork, 1);
    CHECK_EQ(back_sched.nice, -20);
    CHECK_EQ(kernel_ptable_personality(&restored, 2, UINT32_MAX), 0x0020000);
    free(back);
    free(stream.data);
    free(records);
}

// Version 13: each process's limits (a fork child's are its parent's) and the instance's
// RLIMIT_NOFILE read back as they were written; without a process's own limits the table is of an
// older version, the instance's RLIMIT_NOFILE alone (which the Linux worker always gives) too.
static void check_limits(void) {
    enum { RLIMIT_NPROC_ = 6, RLIMIT_NOFILE_ = 7 };
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 50, 51, "init"), 1);
    CHECK(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot) < 13);
    kernel_ptable_set_nofile(&table, 1024, 20000);
    CHECK(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot) < 13);
    const uint64_t files[2] = {300, 3000}, procs[2] = {77, 777};
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, NULL, 0, RLIMIT_NOFILE_, files, NULL, 0, 1024, 20000), 0);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 13);
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, NULL, 0, RLIMIT_NPROC_, procs, NULL, 0, 1024, 20000), 0);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 53, 54, "child"), 2);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 55, 56, "other"), 3);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *back = read_payload(payload.data, payload.size, 13, &error);
    CHECK_EQ(error, 0);
    KernelProcessTable restored;
    kernel_ptable_attach(&restored, back, NULL, NULL);
    kernel_ptable_darwin_attach(&restored);
    uint64_t limit[2];
    for (int id = 1; id <= 2; ++id) {
        CHECK_EQ(kernel_ptable_process_nofile(&restored, id, limit), 0);
        CHECK_EQ(limit[0], 300);
        CHECK_EQ(limit[1], 3000);
        CHECK_EQ(kernel_ptable_rlimit(&restored, id, NULL, 0, RLIMIT_NPROC_, NULL, limit, 0, 1, 1), 0);
        CHECK_EQ(limit[0], 77);
        CHECK_EQ(limit[1], 777);
    }
    CHECK_EQ(kernel_ptable_process_nofile(&restored, 3, limit), 0); // the instance's
    CHECK_EQ(limit[0], 1024);
    CHECK_EQ(limit[1], 20000);
    CHECK_EQ(kernel_ptable_rlimit(&restored, 3, NULL, 0, RLIMIT_NPROC_, NULL, limit, 0, 1, 1), 0);
    CHECK_EQ(limit[0], UINT64_MAX);
    free(back);
    free(read_payload(payload.data, payload.size - 1, 13, &error));
    CHECK_EQ(error, -LINUX_EINVAL);
    free(stream.data);
    free(records);
}

// The table `records` written as version 13 and read back.
static KernelPidTable *round_trip_13(const KernelPidTable *records) {
    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *back = read_payload(payload.data, payload.size, 13, &error);
    CHECK_EQ(error, 0);
    free(stream.data);
    return back;
}

// RLIMIT_NOFILE of {0, 0} is a limit (OpenSSH's preauth child sets it): a process's and the
// instance's read back as {0, 0}; an instance given none reads back as given none, Linux's defaults.
static void check_limits_zero(void) {
    enum { RLIMIT_NOFILE_ = 7 };
    const uint64_t zero[2] = {0, 0};
    for (int given = 0; given < 2; ++given) {
        KernelPidTable *records = empty_table();
        KernelProcessTable table;
        kernel_ptable_attach(&table, records, NULL, NULL);
        kernel_ptable_darwin_attach(&table);
        CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 50, 51, "init"), 1);
        CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 55, 56, "other"), 2);
        if (given) kernel_ptable_set_nofile(&table, 0, 0);
        CHECK_EQ(kernel_ptable_rlimit(&table, 1, NULL, 0, RLIMIT_NOFILE_, zero, NULL, 0, 1024, 20000), 0);
        KernelPidTable *back = round_trip_13(records);
        KernelProcessTable restored;
        kernel_ptable_attach(&restored, back, NULL, NULL);
        kernel_ptable_darwin_attach(&restored);
        uint64_t limit[2];
        CHECK_EQ(kernel_ptable_process_nofile(&restored, 1, limit), 0);
        CHECK_EQ(limit[0], 0);
        CHECK_EQ(limit[1], 0);
        CHECK_EQ(back->nofile_given, (uint32_t)given);
        CHECK_EQ(kernel_ptable_process_nofile(&restored, 2, limit), 0); // the instance's
        CHECK_EQ(limit[0], given ? 0 : GUEST_FD_DEFAULT_SOFT);
        CHECK_EQ(limit[1], given ? 0 : GUEST_FD_DEFAULT_HARD);
        free(back);
        free(records);
    }
}

static void check_version_1(void) {
    KernelIdentity identity = {1000, 100, 1};
    kernel_identity_configure(&identity);
    KernelProcessTable table;
    KernelPidTable *records = empty_table();
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    kernel_ptable_set_identity(&table, &identity);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 501, "/bin/init"), 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 600, 601, NULL), 2);
    CHECK_EQ(kernel_ptable_add_thread(&table, 2, 0, 602), 3);
    CHECK_EQ(kernel_ptable_add_thread(&table, 2, 0, 603), 4);
    kernel_ptable_remove_thread(&table, 4);
    static const char cmdline[] = "sh\0-c\0true";
    char *argv[] = {"sh", "-c", "true"};
    CHECK_EQ(kernel_ptable_set_program(&table, 2, "sh", "/bin/sh", 3, argv, NULL), 0);
    CHECK_EQ(kernel_ptable_set_robust_list(&table, 3, 0x7fff1230), 0);
    KernelCredentials cred = kernel_cred_make(1000, 100);
    cred.ngroups = 2;
    cred.groups[0] = 10, cred.groups[1] = 20;
    CHECK_EQ(kernel_ptable_set_cred(&table, 3, &cred), 0);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 3, SIGCHLD_, 700, 701, "/bin/child"), 5);
    CHECK_EQ(kernel_ptable_add_thread(&table, 2, 0, 604), 6);
    kernel_ptable_remove_thread(&table, 6);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 2, SIGCHLD_, 800, 801, NULL), 7);
    CHECK_EQ(kernel_ptable_host_exited(&table, 800, 0, 123000000, 456000, NULL, NULL, NULL), 7);
    KernelWaitResult used;
    CHECK_EQ(kernel_ptable_wait_once(&table, 2, 7, KERNEL_WEXITED, &used, NULL), 7);
    records->terminals[0] = (KernelPidTerminal){5, 1, 1, 0};
    records->records[0].flags |= KERNEL_PID_HOST_GONE;

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 1);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    // A few kilobytes, not the table's memory.
    CHECK(payload.size < 2048);
    int error;
    KernelPidTable *back = read_payload(payload.data, payload.size, 1, &error);
    CHECK_EQ(error, 0);
    CHECK_EQ(back->standard_uid, 1000);
    CHECK_EQ(back->standard_gid, 100);
    CHECK_EQ(back->flags, KERNEL_PID_TABLE_SETUID);
    CHECK_EQ(back->last, records->last);
    CHECK_EQ(back->last_identity, records->last_identity);
    CHECK(!memcmp(&back->terminals[0], &records->terminals[0], sizeof(back->terminals[0])));
    KernelProcessTable restored;
    kernel_ptable_attach(&restored, back, NULL, NULL);
    kernel_ptable_darwin_attach(&restored);
    uint64_t user, system;
    kernel_ptable_children_cpu(&restored, 2, &user, &system);
    CHECK_EQ(user, 123000000);
    CHECK_EQ(system, 456000);
    for (int32_t id = 1; id <= 3; ++id) {
        KernelPidRecord was, now;
        CHECK_EQ(kernel_ptable_get(&table, id, &was), 0);
        CHECK_EQ(kernel_ptable_get(&restored, id, &now), 0);
        CHECK_EQ(now.tgid, was.tgid);
        CHECK_EQ(now.parent, was.parent);
        CHECK_EQ(now.pgid, was.pgid);
        CHECK_EQ(now.sid, was.sid);
        CHECK_EQ(now.identity, was.identity);
        CHECK_EQ(now.group_identity, was.group_identity);
        CHECK_EQ(now.kind, was.kind);
        CHECK_EQ(now.state, was.state);
        CHECK(now.start_ns == was.start_ns && now.robust_list == was.robust_list);
        CHECK(!strcmp(now.comm, was.comm));
        CHECK(!memcmp(&now.cred, &was.cred, sizeof(now.cred)));
        // The old host's: its identities, and whether its process is gone.
        CHECK(now.host == 0 && now.host_thread == 0 && !(now.flags & KERNEL_PID_HOST_GONE));
    }
    KernelPidRecord child;
    CHECK_EQ(kernel_ptable_get(&restored, 5, &child), 0);
    CHECK_EQ(child.parent, 2);
    KernelWaitResult pending;
    CHECK_EQ(kernel_ptable_wait_once(&restored, 2, 5, KERNEL_WEXITED | KERNEL_WNOTHREAD, &pending, NULL),
             -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&restored, 3, 5, KERNEL_WEXITED | KERNEL_WNOTHREAD, &pending, NULL), 0);
    KernelPidView view;
    CHECK_EQ(kernel_ptable_view(&restored, 2, &view), 0);
    CHECK(!strcmp(view.program.exe, "/bin/sh"));
    CHECK_EQ(view.program.cmdline_length, sizeof(cmdline));
    CHECK(!memcmp(view.program.cmdline, cmdline, sizeof(cmdline)));

    // The allocation counter is a trailing field. Older snapshots recover it from their records.
    size_t before_counter = payload.size - sizeof(uint64_t);
    KernelPidTable *without_counter = read_payload(payload.data, before_counter, kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), &error);
    CHECK_EQ(error, 0);
    CHECK_EQ(without_counter->last_identity, child.identity);
    free(without_counter);
    for (size_t size = 0; size < payload.size; size += 7) {
        if (size == before_counter) continue;
        KernelPidTable *cut = read_payload(payload.data, size, 1, &error);
        CHECK_EQ(error, -LINUX_EINVAL);
        free(cut);
    }
    free(back);
    free(records);
    free(stream.data);
}

// ---- Version 0, as builds of table versions 2 and 3 wrote it ---------------------------------------

static void le32(unsigned char *at, uint32_t value) {
    for (int i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

static void le64(unsigned char *at, uint64_t value) {
    le32(at, (uint32_t)value);
    le32(at + 4, (uint32_t)(value >> 32));
}

// A table's memory in the layout of table version `version` (2: 104-byte records, 3: 320), with
// process 1 (uid 77 in version 3) and its thread 2 running, and terminal 5 of session 1.
static unsigned char *raw_table(uint32_t version, size_t *size) {
    size_t record_size = version == 2 ? 104 : 320, records = 32 + 64 * 16, programs = records + 1024 * record_size;
    *size = programs + 1024 * 520;
    unsigned char *data = calloc(1, *size);
    le32(data, 0x50544b45);
    le32(data + 4, version);
    le32(data + 8, (uint32_t)*size);
    le32(data + 12, version == 2 ? 0 : KERNEL_PID_TABLE_SETUID);
    le32(data + 16, 1); // a lock its holder left
    le32(data + 20, 2);
    if (version == 3) le32(data + 24, 77), le32(data + 28, 7);
    le32(data + 32, 5), le32(data + 36, 1), le32(data + 40, 1);
    for (int32_t id = 1; id <= 2; ++id) {
        unsigned char *record = data + records + (size_t)(id - 1) * record_size;
        le32(record, (uint32_t)id);
        le32(record + 4, 1);
        le32(record + 8, 0);
        le32(record + 12, 1), le32(record + 16, 1), le32(record + 20, id == 1 ? 5 : 0);
        record[24] = KERNEL_PID_RUNNING;
        record[25] = id == 1 ? KERNEL_PID_PROCESS : KERNEL_PID_THREAD;
        record[26] = SIGCHLD_;
        record[27] = KERNEL_PID_HOST_GONE;
        le32(record + 32, 9);    // events
        le64(record + 40, 4321); // host
        le64(record + 72, 1000u * (uint32_t)id);
        memcpy(record + 80, "counter", 7);
        le64(record + 96, id == 2 ? 0x7fff0000 : 0);
        if (version == 3) {
            for (int i = 0; i < 8; ++i) le32(record + 104 + 4 * i, 77);
            le64(record + 136 + 3 * 8, ~0ull); // the bounding set
            le32(record + 184, 1);
            le32(record + 192, 7);
        }
    }
    unsigned char *program = data + programs;
    le32(program, 4);
    memcpy(program + 8, "/bin/counter", 12);
    memcpy(program + 8 + 256, "ctr", 4);
    return data;
}

static void check_version_0(uint32_t table_version) {
    KernelIdentity identity = {4242, 4243, 0};
    kernel_identity_configure(&identity);
    size_t size;
    unsigned char *data = raw_table(table_version, &size);
    int error;
    KernelPidTable *table = read_payload(data, size, 0, &error);
    CHECK_EQ(error, 0);
    CHECK_EQ(table->last, 2);
    CHECK_EQ(table->lock, 0);
    CHECK_EQ(table->terminals[0].id, 5);
    KernelProcessTable restored;
    kernel_ptable_attach(&restored, table, NULL, NULL);
    kernel_ptable_darwin_attach(&restored);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&restored, 1, &record), 0);
    CHECK(!strcmp(record.comm, "counter") && record.terminal == 5 && record.start_ns == 1000);
    CHECK(record.host == 0 && !(record.flags & KERNEL_PID_HOST_GONE) && record.events == 0);
    KernelPidRecord thread;
    CHECK_EQ(kernel_ptable_get(&restored, 2, &thread), 0);
    CHECK(thread.kind == KERNEL_PID_THREAD && thread.tgid == 1 && thread.robust_list == 0x7fff0000);
    KernelPidView view;
    CHECK_EQ(kernel_ptable_view(&restored, 1, &view), 0);
    CHECK(!strcmp(view.program.exe, "/bin/counter") && view.program.cmdline_length == 4);
    if (table_version == 2) {
        // No credentials, no instance identity: this worker's.
        CHECK(!memcmp(&record.cred, kernel_cred_initial(), sizeof(record.cred)));
        CHECK(!memcmp(&thread.cred, kernel_cred_initial(), sizeof(thread.cred)));
        CHECK_EQ(record.cred.uid, 4242);
        CHECK_EQ(table->standard_uid, 4242);
        CHECK_EQ(table->standard_gid, 4243);
        CHECK_EQ(table->flags, 0);
    } else {
        CHECK(record.cred.uid == 77 && record.cred.fsgid == 77 && record.cred.cap_bounding == ~0ull);
        CHECK(record.cred.ngroups == 1 && record.cred.groups[0] == 7);
        CHECK_EQ(table->standard_uid, 77);
        CHECK_EQ(table->standard_gid, 7);
        CHECK_EQ(table->flags, KERNEL_PID_TABLE_SETUID);
    }
    free(table);

    // A size that is not the layout's, and a table version that never was.
    table = read_payload(data, size - 1, 0, &error);
    CHECK_EQ(error, -LINUX_EINVAL);
    free(table);
    le32(data + 4, 4);
    table = read_payload(data, size, 0, &error);
    CHECK_EQ(error, -LINUX_EINVAL);
    free(table);
    free(data);
}

static void check_darwin_process_state(int responsibility) {
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 501, "/sbin/launchd"), 1);
    if (responsibility) kernel_ptable_darwin_responsibility_on_exec(&table, 1, 0);
    char login[KERNEL_DARWIN_LOGIN_BYTES] = "root", child_login[KERNEL_DARWIN_LOGIN_BYTES];
    CHECK_EQ(kernel_ptable_darwin_login(&table, 1, login, 1), 0);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 600, 601, NULL), 2);
    CHECK_EQ(kernel_ptable_darwin_login(&table, 2, child_login, 0), 0);
    CHECK(!strcmp(login, child_login));
    char hostname[KERNEL_HOSTNAME_BYTES] = "localhost";
    CHECK_EQ(kernel_ptable_hostname(&table, hostname, 1), 0);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), responsibility ? 6 : 4);
    records->flags |= KERNEL_PID_TABLE_DARWIN_EXTERNAL_ROOT;
    char mempath[KERNEL_DARWIN_MEMPATH_BYTES] = "/System/Library/LaunchDaemons/com.apple.jetsamproperties.NonUI.plist";
    CHECK_EQ(kernel_ptable_darwin_mempath(&table, mempath, 1), 0);
    uint64_t salt[2] = {23, 47}, other[2] = {71, 95};
    kernel_ptable_darwin_boot_salt(&table, salt);
    kernel_ptable_darwin_boot_salt(&table, other);
    CHECK_EQ(other[0], 23);
    CHECK_EQ(other[1], 47);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    uint32_t version = responsibility ? 6 : 5;
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), version);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *restored = read_payload(payload.data, payload.size, version, &error);
    CHECK_EQ(error, 0);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->boot_salt[0], 23);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->boot_salt[1], 47);
    CHECK(!strcmp(restored->hostname, hostname));
    kernel_ptable_attach(&table, restored, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK(kernel_ptable_darwin_external_root(&table));
    CHECK(!strcmp(kernel_ptable_darwin_area(restored)->mempath, mempath));
    CHECK_EQ(kernel_ptable_darwin_login(&table, 2, child_login, 0), 0);
    CHECK(!strcmp(login, child_login));
    if (responsibility) {
        KernelPidRecord init;
        CHECK_EQ(kernel_ptable_get(&table, 1, &init), 0);
        uint64_t pid, identity;
        CHECK_EQ(kernel_ptable_darwin_responsibility(&table, 2, 2, &pid, &identity), 0);
        CHECK_EQ(pid, 1);
        CHECK_EQ(identity, init.identity);
    }
    free(restored);
    free(stream.data);
    free(records);
}

static unsigned char *payload_of(const KernelPidTable *records, const KernelPtableSnapshot *codec, size_t *size) {
    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, codec);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    *size = stream.size;
    return stream.data;
}

// A worker without the personality writes a Linux instance's table as one with it does, and takes
// it; a table that holds something of the personality's it refuses.
static void check_without_codec(void) {
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 50, 51, "init"), 1);
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (records->records[i].id == 1) records->records[i].pdeath_signal = 9;
    size_t with_size, without_size;
    unsigned char *with = payload_of(records, &kernel_darwin_ptable_snapshot, &with_size);
    unsigned char *without = payload_of(records, NULL, &without_size);
    CHECK_EQ(with_size, without_size);
    CHECK(!memcmp(with, without, with_size));
    free(without);
    for (int darwin = 0; darwin < 3; ++darwin) {
        if (darwin == 1) kernel_ptable_darwin_area(records)->boot_salt[0] = 23; // of the table's
        if (darwin == 2) {
            kernel_ptable_darwin_area(records)->boot_salt[0] = 0;
            char login[KERNEL_DARWIN_LOGIN_BYTES] = "root"; // of a record's
            CHECK_EQ(kernel_ptable_darwin_login(&table, 1, login, 1), 0);
        }
        free(with);
        with = payload_of(records, &kernel_darwin_ptable_snapshot, &with_size);
        SnapshotReader reader, payload;
        uint32_t type, flags;
        CHECK_EQ(snapshot_reader_init(&reader, with, with_size), 0);
        CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
        KernelPidTable *linux_table = kernel_snapshot_process_table_new(records, NULL);
        const char *why;
        CHECK_EQ(kernel_snapshot_get_process_table(&payload, 12, linux_table, NULL, &why), darwin ? -LINUX_ENOTSUP : 0);
        int signals = 0;
        for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i) signals += linux_table->records[i].pdeath_signal;
        if (!darwin) CHECK_EQ(signals, 9);
        free(linux_table);
    }
    free(with);
    free(records);
}

static void check_version_7(void) {
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 501, "/bin/test"), 1);
    const uint8_t digest[20] = {1};
    kernel_ptable_finish_darwin_exec(&table, 1, 0, NULL, 0, NULL, 0, digest, "org.example.test", NULL, 1, 7);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 600, 601, NULL), 2);
    KernelDarwinEntitlements info = {0};
    CHECK_EQ(kernel_ptable_darwin_signature(&table, 1, 2, 0, NULL, &info, KERNEL_DARWIN_SIGNING_METADATA), 0);
    CHECK(!strcmp(info.identity, "org.example.test"));
    CHECK_EQ(info.size, 0);
    CHECK_EQ(kernel_ptable_darwin_signature(&table, 1, 2, 0, NULL, &info, KERNEL_DARWIN_SIGNING_BLOBS), -LINUX_EINVAL);
    KernelPidRecord parent = {0};
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, 1, &parent, &state), 0);
    uint32_t version = kernel_darwin_process_version(&parent, &state);
    kernel_ptable_finish_darwin_exec(&table, 1, 0, NULL, 0, NULL, 0, digest, "org.example.test", NULL, 0, 0);
    CHECK_EQ(kernel_ptable_darwin_signature(&table, 1, 1, version, NULL, &info, KERNEL_DARWIN_SIGNING_METADATA),
             -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_darwin_signature(&table, 1, 1, 0, NULL, &info, KERNEL_DARWIN_SIGNING_METADATA),
             -LINUX_EINVAL);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 7);
    kernel_ptable_darwin_area(records)->sandbox_policies[0] = (KernelDarwinSandboxPolicy){.offset = 0, .size = 2, .references = 1};
    kernel_ptable_darwin_area(records)->sandbox_pool[0] = 7;
    kernel_ptable_darwin_area(records)->sandbox_pool[1] = 42;
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 7);
    SnapshotWriter writer;
    Stream stream = {0};
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *restored = read_payload(payload.data, payload.size, 7, &error);
    CHECK_EQ(error, 0);
    kernel_ptable_attach(&table, restored, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    KernelPidRecord child = {0};
    CHECK_EQ(kernel_ptable_darwin_pidinfo(&table, 1, 2, 0, NULL, &child, &state), 0);
    CHECK_EQ(state.build_platform, 7);
    CHECK_EQ(state.platform_binary, 0);
    // Deployment targets survive snapshots. A host verification result does not.
    CHECK_EQ(kernel_ptable_darwin_signature(&table, 1, 2, 0, NULL, &info, KERNEL_DARWIN_SIGNING_METADATA),
             -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->sandbox_policies[0].references, 1);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->sandbox_policies[0].size, 2);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->sandbox_pool[kernel_ptable_darwin_area(restored)->sandbox_policies[0].offset], 7);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->sandbox_pool[kernel_ptable_darwin_area(restored)->sandbox_policies[0].offset + 1], 42);
    free(restored);
    free(read_payload(payload.data, payload.size - 1, 7, &error));
    CHECK_EQ(error, -LINUX_EINVAL);
    free(stream.data);
    free(records);
}

static void check_version_8(void) {
    static const char path[] = "/Users/test/Library/Containers/com.example.app/Data";
    static const char file[] = "/Users/test/Library/Containers/com.example.app/Data/Documents/file";
    KernelPidTable *records = empty_table();
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 501, "/bin/test"), 1);
    records->flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
    kernel_ptable_darwin_area(records)->sandbox_schema = DARWIN_SANDBOX_MACOS_25A362;
    KernelCredentials owner = kernel_cred_make(501, 20);
    CHECK_EQ(kernel_ptable_set_cred(&table, 1, &owner), 0);
    CHECK_EQ(kernel_ptable_register_darwin_container(&table, 1, 501, path), -LINUX_EPERM);
    kernel_ptable_set_darwin_platform(&table, 1, 1);
    CHECK_EQ(kernel_ptable_register_darwin_container(&table, 1, 502, path), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_register_darwin_container(&table, 1, 501, file), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_register_darwin_container(&table, 1, 501, path), 0);
    CHECK_EQ(kernel_ptable_register_darwin_container(&table, 1, 501, path), 0);
    CHECK_EQ(kernel_ptable_darwin_area(records)->container_count, 1);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501,
             "/users/test/library/containers/com.example.app/data"), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501,
             "/Users/test/Library/Containers/com.example.app/Data2"), 0);
    CHECK_EQ(kernel_ptable_darwin_sandbox_path(&table, 1, KERNEL_POLICY_UNLINK,
             "/Users/test/Library/Containers/com.example.app", NULL), 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 600, 601, NULL), 2);
    kernel_ptable_finish_darwin_exec(&table, 2, 0, NULL, 0, NULL, 0, NULL, "com.apple.secinitd", NULL, 0, 0);
    kernel_ptable_set_darwin_platform(&table, 2, 1);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 2, 501, file), 0);
    KernelPidRecord target;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, 1, &target, &state), 0);
    uint32_t version = kernel_darwin_process_version(&target, &state);
    static const char token[KERNEL_DARWIN_CONTAINER_TOKEN] = "0123456789abcdef0123456789abcdef";
    static const char other[KERNEL_DARWIN_CONTAINER_TOKEN] = "0123456789abcdef0123456789abcdee";
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, token), -LINUX_EPERM);
    kernel_ptable_finish_darwin_exec(&table, 1, 0, NULL, 0, NULL, 0, NULL, "com.example.app", NULL, 0, 0);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, token), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_darwin_get(&table, 1, &target, &state), 0);
    version = kernel_darwin_process_version(&target, &state);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, token), -LINUX_EPERM);
    kernel_ptable_set_darwin_platform(&table, 1, 1);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 1, 1, version, path, token), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, file, token), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, token), 0);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&table, 2, token, 25), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&table, 1, other, 25), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&table, 1, token, 25), 0);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&table, 1, token, 26), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, other), -LINUX_EBUSY);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), 0);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 502, file), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_release_darwin_container(&table, 1, 26), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_release_darwin_container(&table, 1, 25), 0);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_issue_darwin_container(&table, 2, 1, version, path, other), 0);
    CHECK_EQ(kernel_ptable_consume_darwin_container(&table, 1, other, 27), 0);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 700, 701, NULL), 3);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 3, 501, file), -LINUX_EPERM);
    CHECK_EQ(kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), 8);
    SnapshotWriter writer;
    Stream stream = {0};
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    // Even executing the same signed image starts a new authorization lifetime.
    kernel_ptable_finish_darwin_exec(&table, 1, 0, NULL, 0, NULL, 0, NULL, "com.example.app", NULL, 0, 0);
    kernel_ptable_set_darwin_platform(&table, 1, 1);
    CHECK_EQ(kernel_ptable_release_darwin_container(&table, 1, 27), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), -LINUX_EPERM);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *restored = read_payload(payload.data, payload.size, 8, &error);
    CHECK_EQ(error, 0);
    kernel_ptable_attach(&table, restored, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_darwin_area(restored)->container_count, 1);
    CHECK_EQ(kernel_ptable_release_darwin_container(&table, 1, 27), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_darwin_container_access(&table, 1, 501, file), -LINUX_EPERM);
    free(restored);
    free(read_payload(payload.data, payload.size - 1, 8, &error));
    CHECK_EQ(error, -LINUX_EINVAL);
    free(stream.data);
    free(records);
}

// Credentials of more groups than they keep name a list of the table's (core/task/group_lists.h):
// records hold it, a fork and a thread inherit it, an exec by a thread moves it to the leader, and
// a snapshot writes the groups themselves, which a restore makes into a list of its own table.
static void check_group_lists(void) {
    kernel_identity_configure(&(KernelIdentity){0});
    KernelProcessTable table;
    KernelPidTable *records = empty_table();
    kernel_ptable_attach(&table, records, NULL, NULL);
    kernel_ptable_darwin_attach(&table);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 501, "init"), 1);
    enum { COUNT = 1000 };
    static uint32_t groups[COUNT], back[COUNT];
    for (uint32_t i = 0; i < COUNT; ++i) groups[i] = 5000 + 3 * i;
    uint32_t list = 0;
    CHECK_EQ(kernel_ptable_group_list_add(&table, groups, COUNT, &list), 0);
    KernelCredentials cred = *kernel_cred_initial();
    CHECK_EQ(kernel_cred_set_group_list(&cred, list, COUNT), 0);
    CHECK_EQ(kernel_ptable_set_cred(&table, 1, &cred), 0);
    kernel_ptable_group_list_release(&table, list);
    const KernelGroupList *held = &records->group_lists.lists[list - 1];
    CHECK_EQ(held->references, 1);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 600, 601, NULL), 2);
    CHECK_EQ(kernel_ptable_add_thread(&table, 2, 2, 602), 3);
    CHECK_EQ(held->references, 3);
    CHECK_EQ(kernel_ptable_cred_groups(&table, 3, back, COUNT), COUNT);
    CHECK(!memcmp(back, groups, sizeof(back)));
    CHECK_EQ(kernel_ptable_exec(&table, 2, 3, "exec"), 2); // the thread's list moves to the leader
    CHECK_EQ(held->references, 2);
    CHECK_EQ(kernel_ptable_cred_groups(&table, 2, back, COUNT), COUNT);
    // setgroups back to none: the record lets the list go.
    KernelCredentials none = *kernel_cred_initial();
    CHECK_EQ(kernel_ptable_set_cred(&table, 2, &none), 0);
    CHECK_EQ(held->references, 1);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SECTION, 0);
    kernel_snapshot_put_process_table(&writer, records, &kernel_darwin_ptable_snapshot);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    int error;
    KernelPidTable *restored_records = read_payload(payload.data, payload.size,
                                                    kernel_snapshot_process_table_version(records, &kernel_darwin_ptable_snapshot), &error);
    CHECK_EQ(error, 0);
    KernelProcessTable restored;
    kernel_ptable_attach(&restored, restored_records, NULL, NULL);
    kernel_ptable_darwin_attach(&restored);
    memset(back, 0, sizeof(back));
    CHECK_EQ(kernel_ptable_cred_groups(&restored, 1, back, COUNT), COUNT);
    CHECK(!memcmp(back, groups, sizeof(back)));
    CHECK_EQ(kernel_ptable_cred_groups(&restored, 2, back, COUNT), 0);
    free(restored_records);
    free(stream.data);
    free(records);
}

int main(void) {
    check_version_8();
    check_without_codec();
    check_version_7();
    check_darwin_process_state(0);
    check_darwin_process_state(1);
    check_oom_adjustment();
    check_limits();
    check_limits_zero();
    check_version_1();
    check_group_lists();
    check_version_0(2);
    check_version_0(3);
    return check_result();
}
