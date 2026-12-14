// The FUSE connection (core/fs/fuse/conn.h) and the instance's mount namespace
// (core/fs/mount_space.h), over an instance in shared memory (core/instance/instance.h): INIT (offered flags,
// accepted and refused protocols, max_write), requests and replies with unique ids, the ENOSYS
// cache, notifications moving the cache generations, malformed replies, open file records and
// their holders (RELEASE once, also for a process that died), umount (DESTROY, then ENODEV),
// abort (ENOTCONN), passthrough backing files with and without the instance's handle import,
// and the mount table's capacities and type registry. This thread plays the daemon; requests are
// made on another.

#include "check.h"
#include "linux_errno.h"
#include "fs/fuse/conn.h"
#include "core/instance/instance.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { SIGCHLD_ = 17, BUFFER = KERNEL_CHANNEL_PAYLOAD };

static int futex_wait(void *context, struct KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context, (void)task;
    struct timespec pause = {0, 5 * 1000 * 1000};
    syscall(SYS_futex, (uint32_t *)events, FUTEX_WAIT, seen, &pause, NULL, 0);
    return 0;
}

static void futex_wake(void *context, const KernelPidNotice *notice) {
    (void)context;
    syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, 1 << 30, NULL, NULL, 0);
}

static void yield_host(void) { sched_yield(); }

static const KernelProcessTableHost host = {.yield = yield_host, .wait = futex_wait, .notify = futex_wake};

static KernelLocalInstance local;
static Instance *instance;
static unsigned char *buffer;

static void setup(void) {
    KernelInstanceShared *shared =
        mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) abort();
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, &host, NULL, NULL), 0);
    instance = &local.instance;
    local.processes.self = kernel_ptable_add_process(&local.processes, 0, 0, SIGCHLD_, getpid(), getpid(), "test");
    buffer = malloc(BUFFER);
}

// ---- The daemon's side --------------------------------------------------------------------------

static FuseInHeader read_request(KernelFuseConn *conn) {
    FuseInHeader header = {0};
    int64_t length = kernel_fuse_conn_read(conn, buffer, BUFFER, 0, NULL);
    CHECK(length >= (int64_t)sizeof(header));
    if (length >= (int64_t)sizeof(header)) memcpy(&header, buffer, sizeof(header));
    CHECK_EQ(header.len, length);
    return header;
}

static const void *body_of(void) { return buffer + sizeof(FuseInHeader); }

static int64_t answer(KernelFuseConn *conn, uint64_t unique, int32_t error, const void *body, size_t length) {
    unsigned char message[512];
    FuseOutHeader header = {.len = (uint32_t)(sizeof(header) + length), .error = error, .unique = unique};
    memcpy(message, &header, sizeof(header));
    if (length) memcpy(message + sizeof(header), body, length);
    return kernel_fuse_conn_write(conn, message, sizeof(header) + length);
}

// A new connection, mounted, with INIT read and answered as `out` says (`length` of it).
static KernelFuseConn mounted(const FuseInitOut *out, size_t length, FuseInitIn *offered) {
    KernelFuseConn conn;
    CHECK_EQ(kernel_fuse_conn_view(instance, 0, &conn), 0);
    int64_t channel = kernel_fuse_conn_open(instance);
    CHECK(channel > 0);
    conn.channel = (uint32_t)channel;
    // An unmounted connection has nothing to read yet; a buffer below Linux's minimum is EINVAL.
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, BUFFER, 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, FUSE_MIN_READ_BUFFER - 1, 1, NULL), -LINUX_EINVAL);
    CHECK_EQ(kernel_fuse_conn_mount(&conn, 0), 0);
    CHECK_EQ(kernel_fuse_conn_mount(&conn, 0), -LINUX_EINVAL); // mounted once only
    FuseInHeader in = read_request(&conn);
    CHECK_EQ(in.opcode, FUSE_INIT);
    memcpy(offered, body_of(), sizeof(*offered));
    CHECK_EQ(answer(&conn, in.unique, 0, out, length), (int64_t)(sizeof(FuseOutHeader) + length));
    return conn;
}

static void unmounted(KernelFuseConn *conn) {
    kernel_fuse_conn_abort(conn);
    kernel_fuse_conn_unmount(conn);
    kernel_fuse_conn_release(conn);
}

// ---- The client's side: a request on a thread of its own ----------------------------------------

typedef struct {
    KernelFuseConn *conn;
    uint32_t opcode;
    uint64_t nodeid;
    int64_t result;
    unsigned char out[64];
    pthread_t thread;
} Request;

static void *request_main(void *argument) {
    Request *request = argument;
    uint32_t body = 7;
    KernelChannelPart part = {&body, sizeof(body)};
    request->result =
        kernel_fuse_request(request->conn, request->opcode, request->nodeid, &part, 1, request->out, sizeof(request->out));
    return NULL;
}

static Request *start(KernelFuseConn *conn, uint32_t opcode, uint64_t nodeid) {
    Request *request = calloc(1, sizeof(*request));
    *request = (Request){.conn = conn, .opcode = opcode, .nodeid = nodeid};
    pthread_create(&request->thread, NULL, request_main, request);
    return request;
}

static int64_t finish(Request *request) {
    pthread_join(request->thread, NULL);
    int64_t result = request->result;
    free(request);
    return result;
}

static void *unmount_main(void *conn) {
    kernel_fuse_conn_unmount(conn);
    return NULL;
}

static const FuseInitOut agreed = {.major = 7, .minor = 40, .flags = FUSE_BIG_WRITES | FUSE_INIT_EXT,
                                   .max_write = 64 * 1024};

static void check_init(void) {
    FuseInitIn offered;
    KernelFuseConn conn = mounted(&agreed, sizeof(agreed), &offered);
    CHECK_EQ(offered.major, 7);
    CHECK_EQ(offered.minor, 40);
    uint64_t flags = offered.flags | (uint64_t)offered.flags2 << 32;
    CHECK(flags & FUSE_INIT_EXT);
    CHECK(flags & FUSE_ATOMIC_O_TRUNC);
    CHECK(!(flags & FUSE_PASSTHROUGH)); // no handle import in this instance
    CHECK(!(flags & FUSE_POSIX_LOCKS));
    CHECK(!(flags & FUSE_WRITEBACK_CACHE));
    KernelFuseConnRecord record;
    CHECK_EQ(kernel_fuse_conn_record(&conn, &record), 0);
    CHECK_EQ(record.state, KERNEL_FUSE_CONN_READY);
    CHECK_EQ(record.max_write, 64 * 1024);
    CHECK_EQ(record.flags, FUSE_BIG_WRITES | FUSE_INIT_EXT); // what both sides agreed
    unmounted(&conn);

    // max_write is held to what a message carries.
    FuseInitOut large = agreed;
    large.max_write = 1 << 24;
    conn = mounted(&large, sizeof(large), &offered);
    CHECK_EQ(kernel_fuse_conn_record(&conn, &record), 0);
    CHECK_EQ(record.max_write, KERNEL_CHANNEL_DATA);
    unmounted(&conn);

    // An older daemon's shorter reply (7.12) is understood; another major is refused.
    FuseInitOut old = {.major = 7, .minor = 12, .max_write = 8192};
    conn = mounted(&old, 24 /* FUSE_COMPAT_22_INIT_OUT_SIZE */, &offered);
    CHECK_EQ(kernel_fuse_conn_record(&conn, &record), 0);
    CHECK_EQ(record.minor, 12);
    unmounted(&conn);
    FuseInitOut other = {.major = 8, .minor = 0};
    conn = mounted(&other, sizeof(other), &offered);
    CHECK_EQ(kernel_fuse_conn_record(&conn, &record), -LINUX_ECONNREFUSED);
    CHECK_EQ(kernel_fuse_request(&conn, FUSE_GETATTR, 1, NULL, 0, NULL, 0), -LINUX_ECONNREFUSED);
    unmounted(&conn);
}

static void check_requests(void) {
    FuseInitIn offered;
    KernelFuseConn conn = mounted(&agreed, sizeof(agreed), &offered);
    // A request and its reply; unique ids go in steps of two.
    Request *request = start(&conn, FUSE_GETATTR, 5);
    FuseInHeader first = read_request(&conn);
    CHECK_EQ(first.opcode, FUSE_GETATTR);
    CHECK_EQ(first.nodeid, 5);
    CHECK_EQ(first.len, sizeof(FuseInHeader) + 4);
    CHECK_EQ(*(const uint32_t *)body_of(), 7);
    CHECK_EQ(answer(&conn, first.unique, 0, "attributes", 10), (int64_t)sizeof(FuseOutHeader) + 10);
    CHECK_EQ(finish(request), 10);
    request = start(&conn, FUSE_STATFS, 1);
    FuseInHeader second = read_request(&conn);
    CHECK_EQ(second.unique, first.unique + 2);
    // Replies that are not: a positive error, a wrong length, an unknown unique.
    unsigned char bad[sizeof(FuseOutHeader)];
    FuseOutHeader header = {.len = sizeof(header), .error = 5, .unique = second.unique};
    memcpy(bad, &header, sizeof(header));
    CHECK_EQ(kernel_fuse_conn_write(&conn, bad, sizeof(bad)), -LINUX_EINVAL);
    header = (FuseOutHeader){.len = sizeof(header) + 1, .unique = second.unique};
    memcpy(bad, &header, sizeof(header));
    CHECK_EQ(kernel_fuse_conn_write(&conn, bad, sizeof(bad)), -LINUX_EINVAL);
    CHECK_EQ(answer(&conn, second.unique + 100, 0, NULL, 0), -LINUX_ENOENT);
    CHECK_EQ(answer(&conn, second.unique, -LINUX_EACCES, NULL, 0), (int64_t)sizeof(FuseOutHeader));
    CHECK_EQ(finish(request), -LINUX_EACCES);

    // ENOSYS is remembered per opcode: the daemon is asked once.
    request = start(&conn, FUSE_GETXATTR, 1);
    FuseInHeader asked = read_request(&conn);
    CHECK_EQ(asked.opcode, FUSE_GETXATTR);
    answer(&conn, asked.unique, -LINUX_ENOSYS, NULL, 0);
    CHECK_EQ(finish(request), -LINUX_ENOSYS);
    CHECK_EQ(kernel_fuse_request(&conn, FUSE_GETXATTR, 1, NULL, 0, NULL, 0), -LINUX_ENOSYS);
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, BUFFER, 1, NULL), -LINUX_EAGAIN);

    // FORGET has no reply; notifications move the generations every process's cache checks.
    kernel_fuse_forget(&conn, 9, 3);
    FuseInHeader forget = read_request(&conn);
    CHECK_EQ(forget.opcode, FUSE_FORGET);
    CHECK_EQ(((const FuseForgetIn *)body_of())->nlookup, 3);
    uint32_t names, attributes, names_after, attributes_after;
    CHECK_EQ(kernel_fuse_conn_generation(&conn, &names, &attributes), 0);
    unsigned char notice[sizeof(FuseOutHeader) + sizeof(FuseNotifyInvalEntryOut) + 2];
    header = (FuseOutHeader){.len = sizeof(notice), .error = FUSE_NOTIFY_INVAL_ENTRY};
    memcpy(notice, &header, sizeof(header));
    CHECK_EQ(kernel_fuse_conn_write(&conn, notice, sizeof(notice)), (int64_t)sizeof(notice));
    CHECK_EQ(kernel_fuse_conn_generation(&conn, &names_after, &attributes_after), 0);
    CHECK_EQ(names_after, names + 1);
    header = (FuseOutHeader){.len = sizeof(header) + sizeof(FuseNotifyInvalInodeOut), .error = FUSE_NOTIFY_INVAL_INODE};
    memcpy(notice, &header, sizeof(header));
    CHECK_EQ(kernel_fuse_conn_write(&conn, notice, header.len), (int64_t)header.len);
    CHECK_EQ(kernel_fuse_conn_generation(&conn, &names, &attributes), 0);
    CHECK_EQ(names, names_after);
    CHECK_EQ(attributes, attributes_after + 1);
    header = (FuseOutHeader){.len = sizeof(header), .error = FUSE_NOTIFY_STORE};
    memcpy(notice, &header, sizeof(header));
    CHECK_EQ(kernel_fuse_conn_write(&conn, notice, sizeof(header)), -LINUX_ENOSYS); // no page cache

    // umount: DESTROY, which it waits for; then the daemon's reads end with ENODEV.
    pthread_t unmounting;
    pthread_create(&unmounting, NULL, unmount_main, &conn);
    FuseInHeader destroy = read_request(&conn);
    CHECK_EQ(destroy.opcode, FUSE_DESTROY);
    answer(&conn, destroy.unique, 0, NULL, 0);
    pthread_join(unmounting, NULL);
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, BUFFER, 0, NULL), -LINUX_ENODEV);
    kernel_fuse_conn_release(&conn);
}

static void check_abort(void) {
    FuseInitIn offered;
    KernelFuseConn conn = mounted(&agreed, sizeof(agreed), &offered);
    // A request the daemon took ends with ENOTCONN when the connection is aborted.
    Request *request = start(&conn, FUSE_READ, 2);
    read_request(&conn);
    kernel_fuse_conn_abort(&conn);
    CHECK_EQ(finish(request), -LINUX_ENOTCONN);
    CHECK_EQ(kernel_fuse_request(&conn, FUSE_GETATTR, 1, NULL, 0, NULL, 0), -LINUX_ENOTCONN);
    uint32_t names, attributes;
    CHECK_EQ(kernel_fuse_conn_generation(&conn, &names, &attributes), -LINUX_ENOTCONN);
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, BUFFER, 0, NULL), -LINUX_ENODEV);
    kernel_fuse_conn_unmount(&conn);
    kernel_fuse_conn_release(&conn);
}

static void check_open_files(void) {
    FuseInitIn offered;
    KernelFuseConn conn = mounted(&agreed, sizeof(agreed), &offered);
    KernelFuseFile file = {.fh = 77, .nodeid = 4, .daemon_flags = 2};
    int record = kernel_fuse_file_new(&conn, &file);
    CHECK(record > 0);
    // A fork child (pid 40) holds it too; this process closes it: no RELEASE yet.
    int32_t self = local.processes.self;
    local.processes.self = 40;
    CHECK_EQ(kernel_fuse_file_hold(&conn, record), 0);
    local.processes.self = self;
    kernel_fuse_file_set_offset(&conn, record, 123);
    CHECK_EQ(kernel_fuse_file_get(&conn, record).offset, 123);
    kernel_fuse_file_release(&conn, record);
    CHECK_EQ(kernel_fuse_conn_read(&conn, buffer, BUFFER, 1, NULL), -LINUX_EAGAIN);
    // The child dies without closing: its hold goes with it, and RELEASE (which nobody waits for)
    // and the open file's FORGET are sent.
    kernel_fuse_process_gone(instance, 40);
    FuseInHeader forget = read_request(&conn); // FORGET goes before requests, as on Linux
    CHECK_EQ(forget.opcode, FUSE_FORGET);
    CHECK_EQ(forget.nodeid, 4);
    FuseInHeader release = read_request(&conn);
    CHECK_EQ(release.opcode, FUSE_RELEASE);
    CHECK_EQ(release.nodeid, 4);
    CHECK_EQ(((const FuseReleaseIn *)body_of())->fh, 77);
    CHECK_EQ(((const FuseReleaseIn *)body_of())->flags, 2);
    CHECK_EQ(answer(&conn, release.unique, 0, NULL, 0), (int64_t)sizeof(FuseOutHeader)); // frees the slot
    CHECK_EQ(kernel_fuse_file_get(&conn, record).channel, 0);

    // Holders past KERNEL_FUSE_FILE_HOLDERS processes: ENFILE. Records past KERNEL_FUSE_FILES: ENFILE.
    record = kernel_fuse_file_new(&conn, &(KernelFuseFile){.fh = 1, .nodeid = FUSE_ROOT_ID, .no_release = 1});
    for (int pid = 2; pid <= KERNEL_FUSE_FILE_HOLDERS; ++pid) {
        local.processes.self = 100 + pid;
        CHECK_EQ(kernel_fuse_file_hold(&conn, record), 0);
    }
    local.processes.self = 999;
    CHECK_EQ(kernel_fuse_file_hold(&conn, record), -LINUX_ENFILE);
    local.processes.self = self;
    int records[KERNEL_FUSE_FILES];
    int made = 0;
    while (made < KERNEL_FUSE_FILES && (records[made] = kernel_fuse_file_new(&conn, &file)) > 0) ++made;
    CHECK_EQ(made, KERNEL_FUSE_FILES - 1);
    CHECK_EQ(kernel_fuse_file_new(&conn, &file), -LINUX_ENFILE);
    unmounted(&conn); // an aborted connection: the records' RELEASEs go nowhere
    for (int i = 0; i < made; ++i) kernel_fuse_file_release(&conn, records[i]);
    kernel_fuse_file_release(&conn, record);
    for (int pid = 2; pid <= KERNEL_FUSE_FILE_HOLDERS; ++pid) kernel_fuse_process_gone(instance, 100 + pid);
    for (unsigned i = 0; i < KERNEL_FUSE_FILES; ++i) CHECK_EQ(local.shared->fuse.files[i].channel, 0);
}

// Passthrough is offered only when the instance's broker can hold a daemon's handle for its
// clients (Instance.hold_handle and the rest). Without one, BACKING_OPEN is EOPNOTSUPP. The stub
// holds handle h as h + 1000 and counts what is held.
static int holds;
static int hold_stub(Instance *self, int64_t handle, int64_t *id) {
    (void)self;
    *id = handle + 1000;
    ++holds;
    return 0;
}
static int fetch_stub(Instance *self, int64_t id, int release, int64_t *out) {
    (void)self;
    *out = id - 1000;
    holds -= release != 0;
    return 0;
}
static int release_stub(Instance *self, int64_t id) {
    (void)self, (void)id;
    --holds;
    return 0;
}

static void check_passthrough(void) {
    FuseInitIn offered;
    FuseInitOut out = agreed;
    out.flags |= FUSE_PASSTHROUGH & 0xffffffffu; // NOLINT(misc-redundant-expression): the low half, zero today
    out.flags2 = (uint32_t)(FUSE_PASSTHROUGH >> 32);
    KernelFuseConn conn = mounted(&out, sizeof(out), &offered);
    CHECK_EQ(kernel_fuse_backing_open(&conn, 5), -LINUX_EOPNOTSUPP);
    unmounted(&conn);

    instance->hold_handle = hold_stub;
    instance->fetch_handle = fetch_stub;
    instance->release_handle = release_stub;
    conn = mounted(&agreed, sizeof(agreed), &offered); // the daemon does not take it up
    CHECK_EQ(kernel_fuse_backing_open(&conn, 5), -LINUX_EPERM);
    CHECK_EQ(kernel_fuse_backing_close(&conn, 1), -LINUX_EPERM);
    unmounted(&conn);
    conn = mounted(&out, sizeof(out), &offered);
    uint64_t flags = offered.flags | (uint64_t)offered.flags2 << 32;
    CHECK(flags & FUSE_PASSTHROUGH);
    int id = kernel_fuse_backing_open(&conn, 5);
    CHECK(id > 0);
    KernelFuseBacking backing;
    CHECK_EQ(kernel_fuse_backing_get(&conn, id, &backing), 0);
    CHECK_EQ(backing.hold, 1005);
    CHECK_EQ(backing.owner, local.processes.self);
    for (int i = 1; i < KERNEL_FUSE_BACKING; ++i) CHECK(kernel_fuse_backing_open(&conn, 6) > 0);
    CHECK_EQ(holds, KERNEL_FUSE_BACKING);
    CHECK_EQ(kernel_fuse_backing_open(&conn, 7), -LINUX_ENOMEM);
    CHECK_EQ(holds, KERNEL_FUSE_BACKING); // the hold of the one that did not fit went again
    CHECK_EQ(kernel_fuse_backing_close(&conn, id), 0);
    CHECK_EQ(holds, KERNEL_FUSE_BACKING - 1);
    CHECK_EQ(kernel_fuse_backing_close(&conn, id), -LINUX_ENOENT);
    // The connection's end releases the holds the daemon never closed.
    unmounted(&conn);
    CHECK_EQ(holds, 0);
    instance->hold_handle = NULL;
    instance->fetch_handle = NULL;
    instance->release_handle = NULL;
}

static void check_mount_space(void) {
    uint32_t index;
    CHECK(kernel_fs_type_named("fuse", &index) != NULL);
    CHECK(kernel_fs_type_named("fuse.sshfs", &index) == kernel_fs_type_named("fuse", NULL));
    CHECK(kernel_fs_type_named("fuseblk", NULL) == NULL);
    CHECK(kernel_fs_type_named("fuse.", NULL) == NULL);
    CHECK(kernel_fs_type_named("ext4", NULL) == NULL);

    KernelMountRecord record = {.type = index}, found;
    CHECK_EQ(kernel_mount_space_any(instance, &found), -LINUX_ENOENT);
    uint32_t generation = atomic_load(&local.shared->mounts[0].generation);
    for (int i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        snprintf(record.prefix, sizeof(record.prefix), "/mnt/%d", i);
        CHECK(kernel_mount_space_add(instance, &record) > 0);
    }
    CHECK_EQ(atomic_load(&local.shared->mounts[0].generation), generation + KERNEL_RUNTIME_MOUNTS);
    CHECK_EQ(kernel_mount_space_add(instance, &record), -LINUX_EBUSY);
    snprintf(record.prefix, sizeof(record.prefix), "/mnt/full");
    CHECK_EQ(kernel_mount_space_add(instance, &record), -LINUX_ENOSPC);
    CHECK_EQ(kernel_mount_space_any(instance, &found), 0);
    CHECK_EQ(kernel_mount_space_find(instance, "/mnt/3", &found), 0);
    CHECK(!strcmp(found.prefix, "/mnt/3"));
    for (int i = 0; i < KERNEL_RUNTIME_MOUNTS; ++i) {
        char prefix[64];
        snprintf(prefix, sizeof(prefix), "/mnt/%d", i);
        CHECK_EQ(kernel_mount_space_find(instance, prefix, &found), 0);
        CHECK_EQ(kernel_mount_space_remove(instance, &found, 0, 0), 0);
    }
    CHECK_EQ(kernel_mount_space_remove(instance, &found, 0, 0), -LINUX_EINVAL);
    CHECK_EQ(kernel_mount_space_any(instance, &found), -LINUX_ENOENT);
    CHECK(kernel_mount_space_add(instance, &found) > 0);
    CHECK_EQ(kernel_mount_space_remove(instance, &found, 0, 0), -LINUX_EINVAL);
    CHECK_EQ(kernel_mount_space_find(instance, found.prefix, &found), 0);
    CHECK_EQ(kernel_mount_space_remove(instance, &found, 0, 0), 0);
}

int main(void) {
    setup();
    check_init();
    check_requests();
    check_abort();
    check_open_files();
    check_passthrough();
    check_mount_space();
    return check_result();
}
