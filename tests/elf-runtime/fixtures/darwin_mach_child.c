#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/memory_object_types.h>
#include <mach/notify.h>
#include <mach/task_policy.h>
#include <pthread.h>
#include <spawn.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../../runtime/abi/darwin/wire.h"
#include "../../../runtime/abi/darwin/sandbox.h"
#include "../../../runtime/core/instance/instance_limits.h"

extern mach_port_t mk_timer_create(void);
extern kern_return_t mk_timer_destroy(mach_port_t port);
extern kern_return_t mk_timer_arm(mach_port_t port, uint64_t deadline);
extern int guarded_open_np(const char *path, const uint64_t *guard, unsigned guard_flags, int flags, ...);
extern int guarded_close_np(int fd, const uint64_t *guard);
extern int responsibility_spawnattrs_setdisclaim(posix_spawnattr_t *attr, int disclaim);
extern pid_t responsibility_get_pid_responsible_for_pid(pid_t pid);
extern int proc_track_dirty(pid_t pid, uint32_t flags);
extern int proc_set_dirty(pid_t pid, bool dirty);
extern int proc_get_dirty(pid_t pid, uint32_t *flags);
extern int proc_clear_dirty(pid_t pid, uint32_t flags);
extern int sandbox_check_by_audit_token(audit_token_t token, const char *operation, int filter, ...);
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
extern int __mac_syscall(const char *policy, int call, void *request);

// The public Mach headers omit TASK_ACCESS_PORT.
enum { TASK_ACCESS_PORT_SELECTOR = 9, PROC_PID_BSD_WITH_UNIQUE_ID = 18, PROC_PID_COALITION_INFO = 20 };

static int verify_guarded_descriptors(void) {
    const uint64_t guard = 121, wrong = 122;
    int fd = guarded_open_np("/usr/bin/true", &guard, 31, O_CLOEXEC);
    char header[4];
    if (fd < 0 || read(fd, header, sizeof(header)) != sizeof(header) || fcntl(fd, F_GETFD) != FD_CLOEXEC)
        return 1;
    if (guarded_close_np(fd, &wrong) != -1 || errno != EPERM || close(fd) != -1 || errno != EPERM ||
        dup(fd) != -1 || errno != EPERM || fcntl(fd, F_SETFD, 0) != -1 || errno != EPERM)
        return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (child == 0) _exit(fcntl(fd, F_GETFD) != -1 || errno != EBADF);
    int status;
    if (waitpid(child, &status, 0) != child || status || guarded_close_np(fd, &guard)) return 1;
    fd = guarded_open_np("/usr/bin", &guard, 31, O_EVTONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISDIR(st.st_mode) || !(fcntl(fd, F_GETFL) & O_EVTONLY)) return 1;
    return guarded_close_np(fd, &guard) != 0;
}

static int verify_activity_tracking(void) {
    enum { TRACKED = 1, IDLE_EXIT = 2, DEFER = 4, LAUNCHING = 8, DIRTY = 4 };
    pid_t self = getpid();
    uint32_t state;
    if (proc_track_dirty(self, IDLE_EXIT) != EINVAL ||
        proc_track_dirty(self, TRACKED | IDLE_EXIT | DEFER | LAUNCHING) ||
        proc_set_dirty(self, true) || proc_set_dirty(self, true) != EALREADY ||
        proc_get_dirty(self, &state) || state != (TRACKED | IDLE_EXIT | DIRTY | LAUNCHING)) return 1;
    pid_t child = fork();
    if (!child) {
        uint32_t parent_state;
        _exit(proc_get_dirty(getpid(), &state) || state ||
              proc_get_dirty(self, &parent_state) || parent_state != (TRACKED | IDLE_EXIT | DIRTY | LAUNCHING));
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status ||
        proc_clear_dirty(self, DEFER | LAUNCHING) || proc_set_dirty(self, false) ||
        proc_get_dirty(self, &state) || state != (TRACKED | IDLE_EXIT)) return 1;
    return 0;
}

static int verify_directory_search(void) {
    char path[] = "/tmp/vmia-darwin-search.XXXXXX";
    if (!mkdtemp(path)) return 1;
    char alias[sizeof(path) + sizeof("/alias")];
    snprintf(alias, sizeof(alias), "%s/alias", path);
    int fd = open(path, DARWIN_O_EXEC | O_DIRECTORY | O_CLOEXEC);
    struct stat status;
    if (fd < 0 || fstat(fd, &status) || !S_ISDIR(status.st_mode) ||
        mkdirat(fd, "child", 0700) || symlink("child", alias) ||
        unlinkat(fd, "alias", DARWIN_AT_SYMLINK_NOFOLLOW_ANY) != -1 || errno != ELOOP ||
        unlinkat(fd, "alias", 0) || unlinkat(fd, "child", AT_REMOVEDIR | DARWIN_AT_SYMLINK_NOFOLLOW_ANY) ||
        close(fd) || unlinkat(AT_FDCWD, path, AT_REMOVEDIR)) return 1;
    return 0;
}

typedef struct {
    mach_port_t channel;
    dispatch_semaphore_t receipt;
} Fixture;

typedef struct {
    mach_msg_header_t header;
    uint32_t value;
    mach_msg_trailer_t trailer;
} Message;

static void receive_message(void *context) {
    Fixture *fixture = context;
    Message message = {0};
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), fixture->channel,
                 0, MACH_PORT_NULL) != KERN_SUCCESS || message.header.msgh_id != 1234 || message.value != 42 ||
        message.header.msgh_local_port != fixture->channel) _exit(2);
    dispatch_semaphore_signal(fixture->receipt);
}

static int verify_guard_mapping(size_t page) {
    mach_port_t task = mach_task_self();
    mach_vm_address_t guard = 0;
    if (mach_vm_map(task, &guard, 3 * page, 0, VM_FLAGS_ANYWHERE, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY)) return 1;
    if (mach_vm_protect(task, guard, 3 * page, FALSE, VM_PROT_READ) != KERN_PROTECTION_FAILURE) return 1;
    if (mach_vm_deallocate(task, guard + page, page)) return 1;
    if (mach_vm_protect(task, guard + 2 * page, page, FALSE, VM_PROT_WRITE) != KERN_PROTECTION_FAILURE) return 1;
    mach_vm_address_t middle = guard + page, occupied = guard;
    if (mach_vm_map(task, &occupied, page, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY) != KERN_NO_SPACE) return 1;
    if (mach_vm_map(task, &middle, page, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY) || middle != guard + page) return 1;
    return mach_vm_deallocate(task, guard, 3 * page) != KERN_SUCCESS;
}

static int verify_fixed_replace(size_t page) {
    mach_port_t task = mach_task_self();
    // This is above the original 4 GiB redirection window and below libmalloc's fixed range.
    const mach_vm_address_t base = UINT64_C(8) << 30;
    mach_vm_address_t reservation = base;
    if (mach_vm_map(task, &reservation, page, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY) || reservation != base) return 1;
    mach_vm_address_t target = base;
    if (mach_vm_map(task, &target, page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_COPY) || target != base) return 1;
    volatile unsigned char *byte = (volatile unsigned char *)(uintptr_t)base;
    byte[0] = 42;
    if (byte[0] != 42) return 1;
    volatile uint64_t *words = (volatile uint64_t *)(uintptr_t)base;
    words[5] = 55;
    uint64_t loaded, address = base;
    __asm__ volatile ("pacdza %1\n\tldraa %0, [%1, #40]!"
                      : "=&r"(loaded), "+r"(address) :: "memory");
    if (loaded != 55 || address != base + 40) return 1;
    __asm__ volatile ("mov x26, %1\n\tpacdzb x26\n\tldrab %0, [x26, #-4096]"
                      : "=&r"(loaded) : "r"(base + 4096 + 40) : "x26", "memory");
    if (loaded != 55) return 1;
    target = base;
    if (mach_vm_map(task, &target, page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_COPY) || target != base || byte[0] != 0) return 1;
    return mach_vm_deallocate(task, base, page) != KERN_SUCCESS;
}

static int verify_registered_port(void) {
    mach_port_t task = mach_task_self(), port;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_ports_register(task, &port, 1) || mach_port_deallocate(task, port)) return 1;
    mach_port_array_t inherited;
    mach_msg_type_number_t count;
    if (mach_ports_lookup(task, &inherited, &count) || !count || inherited[0] != port) return 1;
    if (mach_port_deallocate(task, inherited[0]) ||
        mach_vm_deallocate(task, (uintptr_t)inherited, count * sizeof(*inherited))) return 1;
    return mach_ports_register(task, NULL, 0) || mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1);
}

typedef struct {
    mach_msg_header_t header;
    uint32_t value;
    mach_msg_audit_trailer_t trailer;
} RegisteredPortMessage;

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    uint32_t value;
    mach_msg_audit_trailer_t trailer;
} RegisteredPortRequest;

enum { REGISTERED_PORT_REQUEST = 801, REGISTERED_PORT_REPLY = 802, REGISTERED_PORT_FOLLOWUP = 803 };

static mach_msg_return_t send_port_value_with_timeout(mach_port_t destination, uint32_t value,
                                                      mach_msg_option_t options, mach_msg_timeout_t timeout) {
    RegisteredPortMessage message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                   .msgh_size = offsetof(RegisteredPortMessage, trailer),
                   .msgh_remote_port = destination, .msgh_id = REGISTERED_PORT_FOLLOWUP},
        .value = value,
    };
    return mach_msg(&message.header, MACH_SEND_MSG | options, message.header.msgh_size, 0, MACH_PORT_NULL,
                    timeout, MACH_PORT_NULL);
}

static mach_msg_return_t send_port_value(mach_port_t destination, uint32_t value) {
    return send_port_value_with_timeout(destination, value, 0, MACH_MSG_TIMEOUT_NONE);
}

static int accept_backup_port(void) {
    mach_port_t task = mach_task_self(), reply;
    mach_port_array_t ports;
    mach_msg_type_number_t count;
    if (mach_ports_lookup(task, &ports, &count) || !count || !MACH_PORT_VALID(ports[0]) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 1;
    RegisteredPortRequest message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                   .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = ports[0],
                   .msgh_local_port = reply, .msgh_id = REGISTERED_PORT_REQUEST},
    };
    if (mach_msg(&message.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                 message.header.msgh_size, sizeof(message), reply, 5000, MACH_PORT_NULL)) return 2;
    return message.header.msgh_id != REGISTERED_PORT_REPLY || message.body.msgh_descriptor_count != 1 ||
           message.port.disposition != MACH_MSG_TYPE_MOVE_RECEIVE || !MACH_PORT_VALID(message.port.name);
}

static int verify_receive_backup(void) {
    mach_port_t task = mach_task_self(), port, carrier, previous;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &carrier) ||
        mach_port_insert_right(task, carrier, carrier, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_ports_register(task, &carrier, 1) ||
        mach_port_request_notification(task, port, MACH_NOTIFY_PORT_DESTROYED, 0, carrier,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) || previous) return 1;
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) _exit(accept_backup_port());
    RegisteredPortRequest message;
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), carrier, 5000, MACH_PORT_NULL) ||
        message.header.msgh_id != REGISTERED_PORT_REQUEST) return 3;
    message = (RegisteredPortRequest){
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = offsetof(RegisteredPortRequest, value), .msgh_remote_port = message.header.msgh_remote_port,
                   .msgh_id = REGISTERED_PORT_REPLY},
        .body = {.msgh_descriptor_count = 1},
        .port = {.name = port, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE, .type = MACH_MSG_PORT_DESCRIPTOR},
    };
    if (mach_msg_send(&message.header)) return 4;
    int status;
    if (waitpid(child, &status, 0) != child || status) return 5;
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), carrier, 5000, MACH_PORT_NULL) ||
        message.header.msgh_id != MACH_NOTIFY_PORT_DESTROYED || message.body.msgh_descriptor_count != 1 ||
        message.port.disposition != MACH_MSG_TYPE_MOVE_RECEIVE || message.port.name != port) return 6;
    RegisteredPortMessage value;
    if (send_port_value(port, 42) ||
        mach_msg(&value.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(value), port, 100, MACH_PORT_NULL) ||
        value.value != 42) return 7;
    return mach_ports_register(task, NULL, 0) ||
           mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1) || mach_port_deallocate(task, port) ||
           mach_port_mod_refs(task, carrier, MACH_PORT_RIGHT_RECEIVE, -1) || mach_port_deallocate(task, carrier);
}

static int fill_remote_queue(int ready, int proceed) {
    mach_port_array_t ports;
    mach_msg_type_number_t count;
    mach_port_t task = mach_task_self();
    if (mach_ports_lookup(task, &ports, &count) || !count || !MACH_PORT_VALID(ports[0])) return 1;
    mach_port_t port = ports[0];
    if (mach_port_insert_right(task, port, port, MACH_MSG_TYPE_COPY_SEND) ||
        mach_port_deallocate(task, port)) return 1;
    char byte;
    if (send_port_value(port, 0) || write(ready, "s", 1) != 1 || read(proceed, &byte, 1) != 1) return 2;
    // One sender reaches the per-channel limit before the shared pool fills.
    for (unsigned i = 1; i <= KERNEL_CHANNEL_QUEUE_LIMIT; ++i)
        if (send_port_value_with_timeout(port, i, MACH_SEND_TIMEOUT, 0)) return 3;
    if (send_port_value_with_timeout(port, UINT32_MAX, MACH_SEND_TIMEOUT, 0) != MACH_SEND_TIMED_OUT) return 4;
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase)) return 5;
    uint64_t start = mach_absolute_time();
    if (send_port_value_with_timeout(port, UINT32_MAX, MACH_SEND_TIMEOUT, 40) != MACH_SEND_TIMED_OUT ||
        (mach_absolute_time() - start) * timebase.numer / timebase.denom < 30000000) return 6;
    if (write(ready, "w", 1) != 1 || send_port_value(port, KERNEL_CHANNEL_QUEUE_LIMIT + 1)) return 7;
    return 0;
}

static int verify_shared_send_wait(void) {
    mach_port_t task = mach_task_self(), port;
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    mach_port_limits_t limit = {.mpl_qlimit = 1};
    mach_port_limits_t invalid = {.mpl_qlimit = MACH_PORT_QLIMIT_MAX + 1};
    int ready[2], proceed[2];
    if (mach_port_construct(task, &options, 0, &port) ||
        mach_port_set_attributes(task, port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limit,
                                 MACH_PORT_LIMITS_INFO_COUNT) ||
        mach_port_set_attributes(task, port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&invalid,
                                 MACH_PORT_LIMITS_INFO_COUNT) != KERN_INVALID_VALUE ||
        mach_ports_register(task, &port, 1) ||
        pipe(ready) || pipe(proceed)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        close(ready[0]);
        close(proceed[1]);
        _exit(fill_remote_queue(ready[1], proceed[0]));
    }
    close(ready[1]);
    close(proceed[0]);
    char byte;
    RegisteredPortMessage message;
    // Put the first packet in the private receive queue without dequeuing it.
    int failed = read(ready[0], &byte, 1) != 1 ||
        mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof(mach_msg_header_t),
                 port, 5000, MACH_PORT_NULL) != MACH_RCV_TOO_LARGE ||
        write(proceed[1], "g", 1) != 1 || read(ready[0], &byte, 1) != 1;
    close(ready[0]);
    close(proceed[1]);
    if (!failed) usleep(100000);
    for (unsigned i = 0; !failed && i <= KERNEL_CHANNEL_QUEUE_LIMIT + 1; ++i)
        failed = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), port, 5000,
                          MACH_PORT_NULL) || message.header.msgh_id != REGISTERED_PORT_FOLLOWUP || message.value != i;
    if (failed) kill(child, SIGKILL);
    int status;
    return waitpid(child, &status, 0) != child || status || failed || mach_ports_register(task, NULL, 0) ||
           mach_port_destruct(task, port, -1, 0);
}

static int receive_port_values(mach_port_t carrier) {
    RegisteredPortRequest transfer;
    if (mach_msg(&transfer.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof(mach_msg_header_t),
                 carrier, 5000, MACH_PORT_NULL) != MACH_RCV_TOO_LARGE ||
        mach_msg(&transfer.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(transfer), carrier, 5000, MACH_PORT_NULL) ||
        transfer.header.msgh_id != REGISTERED_PORT_FOLLOWUP || transfer.body.msgh_descriptor_count != 1 ||
        transfer.port.disposition != MACH_MSG_TYPE_MOVE_RECEIVE || !MACH_PORT_VALID(transfer.port.name)) return 1;
    mach_port_t port = transfer.port.name;
    mach_port_type_t type;
    mach_port_context_t context;
    if (mach_port_type(mach_task_self(), port, &type) || !(type & MACH_PORT_TYPE_RECEIVE) ||
        mach_port_get_context(mach_task_self(), port, &context) || context != 0) return 1;
    for (uint32_t expected = 44; expected <= 45; ++expected) {
        RegisteredPortMessage message;
        if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), port, 5000, MACH_PORT_NULL) ||
            message.header.msgh_id != REGISTERED_PORT_FOLLOWUP || message.value != expected) return 1;
    }
    return mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
}

static int move_receive_to(mach_port_t carrier) {
    mach_port_t task = mach_task_self(), port;
    mach_port_options_t options = {.flags = MPO_CONTEXT_AS_GUARD | MPO_TEMPOWNER | MPO_INSERT_SEND_RIGHT};
#ifdef MPO_ENFORCE_REPLY_PORT_SEMANTICS
    // XPC hands off a guarded receive right with reply enforcement but no immovable flag.
    options.flags |= MPO_STRICT | MPO_ENFORCE_REPLY_PORT_SEMANTICS;
#endif
    if (mach_port_construct(task, &options, 0x11223344, &port) || send_port_value(port, 44)) return 1;
    RegisteredPortRequest transfer = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = offsetof(RegisteredPortRequest, trailer),
                   .msgh_remote_port = carrier, .msgh_id = REGISTERED_PORT_FOLLOWUP},
        .body = {.msgh_descriptor_count = 1},
        .port = {.name = port, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE, .type = MACH_MSG_PORT_DESCRIPTOR},
    };
    if (mach_msg(&transfer.header, MACH_SEND_MSG, transfer.header.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL))
        return 1;
    mach_port_type_t type;
    if (mach_port_type(task, port, &type) || (type & MACH_PORT_TYPE_RECEIVE) || !(type & MACH_PORT_TYPE_SEND) ||
        send_port_value(port, 45)) return 1;
    return mach_port_deallocate(task, port);
}

static int port_client(mach_port_t server) {
    mach_port_t task = mach_task_self(), reply;
    if (!MACH_PORT_VALID(server) || mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 1;
    RegisteredPortRequest request = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                               MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = offsetof(RegisteredPortRequest, trailer), .msgh_remote_port = server,
                   .msgh_local_port = reply, .msgh_id = REGISTERED_PORT_REQUEST},
        .body = {.msgh_descriptor_count = 1},
        .port = {.name = reply, .disposition = MACH_MSG_TYPE_MAKE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .value = 42,
    };
    mach_msg_return_t result = mach_msg(&request.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                        request.header.msgh_size, sizeof(request), reply, 5000, MACH_PORT_NULL);
    if (result || request.header.msgh_id != REGISTERED_PORT_REPLY) return 1;
    return receive_port_values(reply);
}

static int registered_port_client(void) {
    mach_port_array_t registered;
    mach_msg_type_number_t count;
    if (mach_ports_lookup(mach_task_self(), &registered, &count) || !count) return 1;
    return port_client(registered[0]);
}

static int bootstrap_client(void) {
    mach_port_t task = mach_task_self(), server, access;
    if (fcntl(8, F_GETFD) != 0 || fcntl(9, F_GETFD) != -1 || errno != EBADF ||
        responsibility_get_pid_responsible_for_pid(getpid()) != getpid() ||
        task_get_special_port(task, TASK_BOOTSTRAP_PORT, &server) ||
        task_get_special_port(task, TASK_ACCESS_PORT_SELECTOR, &access) || server != access) return 1;
    return port_client(access);
}

static int bootstrap_proxy(char *path) {
    enum { SETEXEC = 0x0040, CLOEXEC_DEFAULT = 0x4000 };
    mach_port_t task = mach_task_self(), original, current;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;
    char *const args[] = {path, "bootstrap-client", NULL};
    char *const env[] = {NULL};
    if (responsibility_get_pid_responsible_for_pid(getpid()) != getppid() ||
        task_get_special_port(task, TASK_BOOTSTRAP_PORT, &original) || !MACH_PORT_VALID(original) ||
        task_get_special_port(task, TASK_ACCESS_PORT_SELECTOR, &current) || current != MACH_PORT_NULL ||
        task_set_special_port(task, TASK_ACCESS_PORT_SELECTOR, original) ||
        task_set_special_port(task, TASK_ACCESS_PORT_SELECTOR, MACH_PORT_NULL) != KERN_NO_ACCESS ||
        posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, SETEXEC | CLOEXEC_DEFAULT) ||
        responsibility_spawnattrs_setdisclaim(&attr, 1) ||
        posix_spawnattr_setspecialport_np(&attr, MACH_PORT_NULL, TASK_BOOTSTRAP_PORT) ||
        posix_spawn_file_actions_init(&actions) || posix_spawn_file_actions_adddup2(&actions, 9, 8) ||
        posix_spawn_file_actions_addopen(&actions, 7, "/vmia-missing-spawn-file", O_RDONLY, 0)) return 1;
    int original_flags = fcntl(9, F_GETFD);
    if (original_flags < 0 || posix_spawn(NULL, path, &actions, &attr, args, env) != ENOENT ||
        fcntl(9, F_GETFD) != original_flags || fcntl(8, F_GETFD) != -1 || errno != EBADF ||
        responsibility_get_pid_responsible_for_pid(getpid()) != getppid() ||
        task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &current) || current != original) return 1;
    if (posix_spawn_file_actions_destroy(&actions) || posix_spawnattr_destroy(&attr) ||
        posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, SETEXEC | CLOEXEC_DEFAULT) ||
        responsibility_spawnattrs_setdisclaim(&attr, 1) ||
        posix_spawnattr_setspecialport_np(&attr, original, TASK_BOOTSTRAP_PORT) ||
        posix_spawn_file_actions_init(&actions) || posix_spawn_file_actions_adddup2(&actions, 9, 8)) return 1;
    posix_spawn(NULL, path, &actions, &attr, args, env);
    return 1;
}

static int verify_peer_process(pid_t pid, const audit_token_t *audit) {
    DarwinProcBsdUniqueInfo own, peer;
    struct proc_bsdshortinfo short_info;
    if (proc_pidinfo(getpid(), PROC_PID_BSD_WITH_UNIQUE_ID, 0, &own, sizeof(own)) != sizeof(own) ||
        proc_pidinfo(pid, PROC_PID_BSD_WITH_UNIQUE_ID, 0, &peer, sizeof(peer)) != sizeof(peer) ||
        proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &short_info, sizeof(short_info)) != sizeof(short_info))
        return 1;
    DarwinProcCoalitionInfo own_coalitions, peer_coalitions;
    memset(&peer_coalitions, 0xff, sizeof(peer_coalitions));
    static const uint64_t reserved[3];
    if (proc_pidinfo(getpid(), PROC_PID_COALITION_INFO, 0, &own_coalitions, sizeof(own_coalitions)) !=
            sizeof(own_coalitions) ||
        proc_pidinfo(pid, PROC_PID_COALITION_INFO, 1, &peer_coalitions, sizeof(peer_coalitions)) !=
            sizeof(peer_coalitions) ||
        memcmp(own_coalitions.id, peer_coalitions.id, sizeof(peer_coalitions.id)) ||
        memcmp(peer_coalitions.reserved, reserved, sizeof(reserved)))
        return 1;
    static const uint8_t no_uuid[16];
    audit_token_t stale = *audit;
    stale.val[7] = stale.val[7] == 1 ? 2 : 1;
    if (sandbox_check_by_audit_token(*audit, "mach-lookup", 2, "org.vmia.test") != 0 ||
        sandbox_check_by_audit_token(stale, "mach-lookup", 2, "org.vmia.test") != -1 || errno != ESRCH)
        return 1;
    return peer.bsd.pid != (uint32_t)pid || peer.bsd.parent_pid != (uint32_t)getpid() ||
           peer.unique.identity == own.unique.identity || peer.unique.parent_identity != own.unique.identity ||
           (uint32_t)peer.unique.version != audit->val[7] || peer.unique.parent_version != own.unique.version ||
           !memcmp(peer.unique.executable_uuid, no_uuid, sizeof(no_uuid)) ||
           memcmp(peer.unique.executable_uuid, own.unique.executable_uuid, sizeof(no_uuid)) ||
           short_info.pbsi_pid != peer.bsd.pid || short_info.pbsi_uid != peer.bsd.uid ||
           strcmp(short_info.pbsi_comm, peer.bsd.comm);
}

static int verify_sandbox_apply_validation(void) {
    unsigned char bytecode[32] = {[2] = 1, [4] = 1, [24] = 1, [25] = 5};
    DarwinSandboxApply request = {.bytecode = (uintptr_t)bytecode, .size = sizeof(bytecode)};
    if (__mac_syscall("Sandbox", DARWIN_SANDBOX_APPLY_PROFILE, &request) != -1 || errno != ENOTSUP) return 1;
    bytecode[16] = 1;
    return __mac_syscall("Sandbox", DARWIN_SANDBOX_APPLY_PROFILE, &request) != -1 || errno != EINVAL;
}

static const char blocked_service[] = "org.vmia.sandbox.blocked";
static const char allowed_service[] = "org.vmia.sandbox.allowed";
static const char blocked_local[] = "org.vmia.sandbox.local";
static const char platform_service[] = "org.vmia.sandbox.platform";
static const char nonplatform_service[] = "org.vmia.sandbox.nonplatform";

// The Apple compiler adds implicit rules for these three guest operations.
#define MACH_ONLY_POLICY "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info)"

static int verify_sandbox_queries(pid_t pid) {
    return sandbox_check(pid, NULL, 0) != 1 ||
           sandbox_check(pid, "mach-lookup", 2, blocked_service) != 1 ||
           sandbox_check(pid, "mach-lookup", 2, allowed_service) != 0 ||
           sandbox_check(pid, "mach-lookup", 2, platform_service) != 1 ||
           sandbox_check(pid, "mach-lookup", 2, nonplatform_service) != 1 ||
           sandbox_check(pid, "mach-register", 2, blocked_service) != 0 ||
           sandbox_check(pid, "mach-register", 2, allowed_service) != 1 ||
           sandbox_check(pid, "mach-register", 3, allowed_service) != 0 ||
           sandbox_check(pid, "mach-register", 3, blocked_local) != 1 ||
           sandbox_check(pid, "mach-register", 0) != 0;
}

static int verify_sandbox_lookup(void) {
    mach_port_t port;
    return bootstrap_look_up(bootstrap_port, blocked_service, &port) != BOOTSTRAP_NOT_PRIVILEGED ||
           bootstrap_look_up(bootstrap_port, platform_service, &port) != BOOTSTRAP_NOT_PRIVILEGED ||
           bootstrap_look_up(bootstrap_port, nonplatform_service, &port) != BOOTSTRAP_NOT_PRIVILEGED ||
           bootstrap_look_up(bootstrap_port, allowed_service, &port) != BOOTSTRAP_UNKNOWN_SERVICE;
}

static int verify_sandbox_child_policy(pid_t child) {
    DarwinProcBsdUniqueInfo info;
    if (verify_sandbox_queries(child) ||
        proc_pidinfo(child, PROC_PID_BSD_WITH_UNIQUE_ID, 0, &info, sizeof(info)) != sizeof(info)) return 1;
    audit_token_t token = {.val = {[5] = (uint32_t)child, [7] = (uint32_t)info.unique.version}};
    if (sandbox_check_by_audit_token(token, "mach-lookup", 2, blocked_service) != 1 ||
        sandbox_check_by_audit_token(token, "mach-lookup", 2, allowed_service) != 0 ||
        sandbox_check_by_audit_token(token, "mach-register", 3, blocked_local) != 1 ||
        sandbox_check_by_audit_token(token, "mach-register", 2, blocked_service) != 0) return 1;
    token.val[7] = token.val[7] == 1 ? 2 : 1;
    return sandbox_check_by_audit_token(token, "mach-lookup", 2, allowed_service) != -1 || errno != ESRCH ||
           sandbox_check_by_audit_token(token, "mach-register", 2, allowed_service) != -1 || errno != ESRCH;
}

#if VMIA_MACH_PLATFORM_SMOKE
static int verify_platform_guest(pid_t pid) {
    return sandbox_check(pid, "mach-lookup", 2, platform_service) ||
           sandbox_check(pid, "mach-lookup", 2, nonplatform_service) != 1;
}

static int verify_platform_exec(const char *path) {
    int command[2], output[2];
    if (pipe(command)) return 1;
    if (pipe(output)) {
        close(command[0]);
        close(command[1]);
        return 1;
    }
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    pid_t child = -1;
    if (!error) {
        // Apple Perl loads its own libperl.dylib outside the dyld shared cache.
        static const char perl[] =
            "syswrite(STDOUT, 'p') == 1 or exit 1; "
            "my ($n, $hold); do { $n = sysread(STDIN, $hold, 1); } while (!defined($n) && $! == 4); "
            "$n == 1 or exit 1; exec {$ARGV[0]} $ARGV[0], 'platform-replacement'; exit 1;";
        char *const args[] = {"sh", "-c",
                              "( read -r hold <&5 ) & p=$!; printf '%s\\n' \"$p\"; "
                              "wait \"$p\" && printf r && read -r go && exec /usr/bin/perl5.34 -e \"$1\" \"$0\"",
                               (char *)path, (char *)perl, NULL};
        char *const env[] = {NULL};
        error = posix_spawn_file_actions_adddup2(&actions, command[0], STDIN_FILENO);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
        // The fork child reads through a dedicated copy of stdin. The shell keeps
        // both processes alive until the parent has checked their inherited policy.
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, 5);
        if (!error && command[1] != 5) error = posix_spawn_file_actions_addclose(&actions, command[1]);
        if (!error && output[0] != 5) error = posix_spawn_file_actions_addclose(&actions, output[0]);
        if (!error) error = posix_spawn(&child, "/bin/sh", &actions, NULL, args, env);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(command[0]);
    close(output[1]);
    if (!error) {
        FILE *stream = fdopen(output[0], "r");
        if (!stream) error = 1;
        else {
            char line[32];
            int descendant;
            error = !fgets(line, sizeof(line), stream) || sscanf(line, "%d", &descendant) != 1 ||
                    descendant <= 0 || descendant == child || verify_platform_guest(child) ||
                    verify_platform_guest(descendant) || write(command[1], "fork\n", 5) != 5 ||
                    fgetc(stream) != 'r' || write(command[1], "go\n", 3) != 3 ||
                    fgetc(stream) != 'p' || verify_platform_guest(child) || write(command[1], "x", 1) != 1 ||
                    fgetc(stream) != 'u' || verify_sandbox_queries(child);
            fclose(stream);
            output[0] = -1;
        }
    }
    close(command[1]);
    if (output[0] >= 0) close(output[0]);
    int status = 0;
    if (child >= 0 && waitpid(child, &status, 0) != child) return 1;
    return error || status;
}
#endif

static int verify_sandbox_enforcement(const char *path) {
    struct SandboxProfile { char *builtin; const unsigned char *data; size_t size; };
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile_profile)(const char *, void *, char **) =
        dlsym(library, "sandbox_compile_string");
    int (*apply_profile)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*free_profile)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile_profile || !apply_profile || !free_profile) return 1;
    static const char source[] = MACH_ONLY_POLICY
        " (disable-callouts)"
        " (deny mach-lookup (global-name \"org.vmia.sandbox.platform\" \"org.vmia.sandbox.nonplatform\"))"
        " (allow mach-lookup (require-all (global-name \"org.vmia.sandbox.platform\")"
        " (process-attribute is-platform-binary)))"
        " (allow mach-lookup (require-all (global-name \"org.vmia.sandbox.nonplatform\")"
        " (require-not (process-attribute is-platform-binary))))"
        " (deny mach-lookup (global-name \"org.vmia.sandbox.blocked\"))"
        " (deny mach-register (global-name \"org.vmia.sandbox.allowed\") (local-name \"org.vmia.sandbox.local\"))";
    char *error = NULL;
    struct SandboxProfile *profile = compile_profile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply_profile(profile);
    free_profile(profile);
    if (result || verify_sandbox_queries(getpid()) || verify_sandbox_lookup()) return 1;
#if VMIA_MACH_PLATFORM_SMOKE
    if (verify_platform_exec(path)) return 1;
#endif

    profile = compile_profile(MACH_ONLY_POLICY, NULL, &error);
    if (!profile) return 1;
    result = apply_profile(profile);
    int apply_errno = errno;
    free_profile(profile);
    if (result != -1 || apply_errno != EPERM || verify_sandbox_queries(getpid())) return 1;

    atomic_int *gate = mmap(NULL, sizeof(*gate), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (gate == MAP_FAILED) return 1;
    atomic_init(gate, 0);
    pid_t child = fork();
    if (child < 0) {
        munmap(gate, sizeof(*gate));
        return 1;
    }
    if (!child) {
        if (verify_sandbox_queries(getpid())) _exit(1);
        while (!atomic_load_explicit(gate, memory_order_acquire)) {}
        execl(path, path, "sandbox-child", (char *)NULL);
        _exit(2);
    }
    result = verify_sandbox_child_policy(child);
    atomic_store_explicit(gate, 1, memory_order_release);
    munmap(gate, sizeof(*gate));
    int status;
    return waitpid(child, &status, 0) != child || status || result;
}

static int verify_port_exec(char *path, int bootstrap) {
    mach_port_t task = mach_task_self(), port;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND)) return 1;

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr)) return 1;
    if (bootstrap ? posix_spawnattr_setspecialport_np(&attr, port, TASK_BOOTSTRAP_PORT) :
        mach_ports_register(task, &port, 1)) return 1;
    char *const args[] = {path, bootstrap ? "bootstrap-proxy" : "registered-port-client", NULL};
    char *const env[] = {NULL};
    pid_t child;
    int spawn_error = posix_spawn(&child, path, NULL, &attr, args, env);
    posix_spawnattr_destroy(&attr);
    if (spawn_error) return 1;
    RegisteredPortRequest request;
    mach_msg_return_t result = mach_msg(&request.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0, sizeof(request), port, 5000, MACH_PORT_NULL);
    if (!result && request.header.msgh_id == REGISTERED_PORT_REQUEST && request.value == 42 &&
        request.trailer.msgh_audit.val[5] == (uint32_t)child && request.body.msgh_descriptor_count == 1 &&
        request.port.disposition == MACH_MSG_TYPE_MOVE_SEND && MACH_PORT_VALID(request.port.name)) {
        int identity_error = verify_peer_process(child, &request.trailer.msgh_audit);
        RegisteredPortMessage reply = {
            .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                       .msgh_size = offsetof(RegisteredPortMessage, trailer),
                       .msgh_remote_port = request.header.msgh_remote_port, .msgh_id = REGISTERED_PORT_REPLY},
            .value = 43,
        };
        result = mach_msg(&reply.header, MACH_SEND_MSG, reply.header.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        if (!result) result = move_receive_to(request.port.name);
        if (!result && identity_error) result = KERN_FAILURE;
    } else {
        result = KERN_FAILURE;
    }
    int status;
    if (waitpid(child, &status, 0) != child || status || result) return 1;
    return (!bootstrap && mach_ports_register(task, NULL, 0)) ||
           mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1);
}

typedef struct {
    dispatch_source_t source;
    dispatch_semaphore_t registered, exited;
    atomic_ulong events;
} ProcessEventTest;

static void process_monitor_registered(void *context) {
    ProcessEventTest *test = context;
    dispatch_semaphore_signal(test->registered);
}

static void process_monitor_delivered(void *context) {
    ProcessEventTest *test = context;
    unsigned long events = dispatch_source_get_data(test->source);
    atomic_fetch_or(&test->events, events);
    if (events & DISPATCH_PROC_EXIT) dispatch_semaphore_signal(test->exited);
}

static int verify_process_events(void) {
    atomic_int *gate = mmap(NULL, sizeof(*gate), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (gate == MAP_FAILED) return 1;
    atomic_init(gate, 0);
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        int start;
        do { start = atomic_load_explicit(gate, memory_order_acquire); } while (!start);
        if (start < 0) _exit(125);
        pid_t grandchild = fork();
        if (grandchild < 0) _exit(124);
        if (!grandchild) _exit(0);
        if (waitpid(grandchild, NULL, 0) != grandchild) _exit(123);
        execl("/usr/bin/true", "true", (char *)NULL);
        _exit(126);
    }
    const unsigned long expected = DISPATCH_PROC_FORK | DISPATCH_PROC_EXEC | DISPATCH_PROC_EXIT;
    static ProcessEventTest test;
    test.source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)child, expected,
                                         dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    test.registered = dispatch_semaphore_create(0);
    test.exited = dispatch_semaphore_create(0);
    if (!test.source || !test.registered || !test.exited) {
        atomic_store_explicit(gate, -1, memory_order_release);
        waitpid(child, NULL, 0);
        return 1;
    }
    dispatch_set_context(test.source, &test);
    dispatch_source_set_registration_handler_f(test.source, process_monitor_registered);
    dispatch_source_set_event_handler_f(test.source, process_monitor_delivered);
    dispatch_activate(test.source);
    int failed = dispatch_semaphore_wait(test.registered, DISPATCH_TIME_FOREVER) != 0;
    atomic_store_explicit(gate, failed ? -1 : 1, memory_order_release);
    int status;
    if (waitpid(child, &status, 0) != child || status) failed = 1;
    if (dispatch_semaphore_wait(test.exited, DISPATCH_TIME_FOREVER) != 0 ||
        (atomic_load(&test.events) & expected) != expected) failed = 1;
    munmap(gate, sizeof(*gate));
    // The source can call its handlers until this fixture exits.
    return failed;
}

enum { MEMORY_ENTRY_REQUEST = 811, MEMORY_ENTRY_REPLY = 812 };

static int receive_memory_entry(mach_vm_address_t original, size_t page, int notify, int gate) {
    const mach_port_t task = mach_task_self();
    if (mach_vm_protect(task, original, page, FALSE, VM_PROT_READ) != KERN_INVALID_ADDRESS) return 1;
    mach_port_array_t registered;
    mach_msg_type_number_t count;
    mach_port_t reply;
    if (mach_ports_lookup(task, &registered, &count) || !count || !MACH_PORT_VALID(registered[0]) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 1;
    RegisteredPortRequest exchange = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                   .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = registered[0],
                   .msgh_local_port = reply, .msgh_id = MEMORY_ENTRY_REQUEST},
    };
    if (mach_msg(&exchange.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, exchange.header.msgh_size,
                 sizeof(exchange), reply, 5000, MACH_PORT_NULL) || exchange.header.msgh_id != MEMORY_ENTRY_REPLY ||
        exchange.body.msgh_descriptor_count != 1 || exchange.port.disposition != MACH_MSG_TYPE_MOVE_SEND)
        return 1;
    mach_vm_address_t alias = 0;
    mach_port_t entry = exchange.port.name;
    if (mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) != KERN_INVALID_RIGHT ||
        mach_vm_map(task, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                    VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE) ||
        mach_vm_protect(task, alias, page, FALSE, VM_PROT_DEFAULT) != KERN_PROTECTION_FAILURE ||
        mach_vm_protect(task, alias, page, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_PROTECTION_FAILURE ||
        mach_port_deallocate(task, entry)) return 1;
    volatile const unsigned char *view = (volatile const unsigned char *)(uintptr_t)alias;
    char ready = 0;
    if (view[0] != 42 || write(notify, &ready, 1) != 1 || read(gate, &ready, 1) != 1 || view[0] != 23) return 1;
    return mach_vm_deallocate(task, alias, page) != KERN_SUCCESS;
}

static int verify_vm_region_order(size_t page) {
    unsigned char *base = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) return 1;
    unsigned char *high = base + 3 * page;
    if (mmap(high, page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) != high ||
        mmap(base, page, PROT_READ, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) != base) {
        munmap(base, 4 * page);
        return 1;
    }
    mach_port_t task = mach_task_self(), object = MACH_PORT_NULL;
    mach_vm_address_t address = (uintptr_t)base + 8;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info = {0};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    kern_return_t result = mach_vm_region(task, &address, &size, VM_REGION_BASIC_INFO_64,
                                         (vm_region_info_t)&info, &count, &object);
    mach_port_deallocate(task, object);
    munmap(base, 4 * page);
    return result || address != (uintptr_t)base || size != page || info.protection != VM_PROT_READ;
}

static int verify_purgable_mapping(size_t page) {
    const mach_port_t task = mach_task_self();
    mach_vm_address_t address = page;
    int flags = VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE | VM_MAKE_TAG(VM_MEMORY_GENEALOGY);
    if (mach_vm_map(task, &address, page, 0, flags, MACH_PORT_NULL, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_ALL, VM_INHERIT_NONE) || !address) return 1;
    volatile unsigned char *bytes = (volatile unsigned char *)(uintptr_t)address;
    if (bytes[0]) return 1;
    bytes[0] = 42;
    mach_port_t entry, carrier;
    memory_object_size_t size = page;
    int notify[2], gate[2];
    if (mach_make_memory_entry_64(task, &size, address, MAP_MEM_VM_SHARE | VM_PROT_READ, &entry, MACH_PORT_NULL) ||
        size != page || pipe(notify) || pipe(gate) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &carrier) ||
        mach_port_insert_right(task, carrier, carrier, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_ports_register(task, &carrier, 1)) return 1;
    pid_t child = fork();
    if (!child) {
        close(notify[0]);
        close(gate[1]);
        _exit(receive_memory_entry(address, page, notify[1], gate[0]));
    }
    close(notify[1]);
    close(gate[0]);
    RegisteredPortRequest exchange;
    int error = child < 0 || mach_msg(&exchange.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(exchange),
                                     carrier, 5000, MACH_PORT_NULL) ||
                exchange.header.msgh_id != MEMORY_ENTRY_REQUEST;
    if (!error) {
        exchange = (RegisteredPortRequest){
            .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                       .msgh_size = offsetof(RegisteredPortRequest, value),
                       .msgh_remote_port = exchange.header.msgh_remote_port, .msgh_id = MEMORY_ENTRY_REPLY},
            .body = {.msgh_descriptor_count = 1},
            .port = {.name = entry, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        };
        char ready;
        error = mach_msg_send(&exchange.header) || read(notify[0], &ready, 1) != 1;
        if (!error) {
            bytes[0] = 23;
            error = mach_vm_deallocate(task, address, page) || write(gate[1], &ready, 1) != 1;
        }
    }
    close(notify[0]);
    close(gate[1]);
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status || error) return 1;
    return mach_ports_register(task, NULL, 0) || mach_port_deallocate(task, carrier) ||
           mach_port_mod_refs(task, carrier, MACH_PORT_RIGHT_RECEIVE, -1);
}

static int verify_shared_remap(size_t page) {
    void *mapping = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) return 1;
    volatile unsigned char *original = (volatile unsigned char *)mapping + page;
    original[0] = 42;
    mach_port_t task = mach_task_self();
    mach_vm_address_t target = 0;
    vm_prot_t current, maximum;
    if (mach_vm_remap(task, &target, page, 0, VM_FLAGS_ANYWHERE, task, (uintptr_t)original,
                      FALSE, &current, &maximum, VM_INHERIT_SHARE) ||
        (current & VM_PROT_DEFAULT) != VM_PROT_DEFAULT || (maximum & VM_PROT_DEFAULT) != VM_PROT_DEFAULT)
        return 1;
    volatile unsigned char *alias = (volatile unsigned char *)(uintptr_t)target;
    if (alias == original || alias[0] != 42) return 1;
    alias[1] = 43;
    if (original[1] != 43) return 1;
    original[2] = 44;
    if (alias[2] != 44 || munmap(mapping, 2 * page) || alias[2] != 44) return 1;
    return mach_vm_deallocate(task, target, page) != KERN_SUCCESS;
}

static int verify_port_set(void) {
    mach_port_t task = mach_task_self(), port, set;
    mach_port_t fillers[320];
    for (size_t i = 0; i < sizeof(fillers) / sizeof(fillers[0]); ++i)
        if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &fillers[i])) return 1;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set) ||
        mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_insert_member(task, port, set)) return 1;

    mach_port_context_t context;
    const mach_port_context_t guard = UINT64_C(0x0123456789abcdef);
    if (mach_port_guard(task, port, guard, 0) || mach_port_get_context(task, port, &context) ||
        context != guard || mach_port_unguard(task, port, guard)) return 1;
    if (mach_port_guard(task, port, guard, 1) || mach_port_get_context(task, port, &context) ||
        context != 0 || mach_port_unguard(task, port, guard)) return 1;

    Message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                   .msgh_size = sizeof(mach_msg_header_t) + sizeof(uint32_t),
                   .msgh_remote_port = port, .msgh_id = 1235},
        .value = 43,
    };
    if (mach_msg_send(&message.header)) return 1;
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), set,
                 0, MACH_PORT_NULL) != KERN_SUCCESS || message.header.msgh_id != 1235 ||
        message.header.msgh_local_port != port || message.value != 43) return 1;
    if (mach_port_extract_member(task, port, set)) return 1;

    mach_port_t timer = mk_timer_create();
    mach_timebase_info_data_t timebase;
    if (!timer || mach_port_insert_member(task, timer, set) || mach_timebase_info(&timebase)) return 1;
    uint64_t deadline = mach_absolute_time() + UINT64_C(15000000) * timebase.denom / timebase.numer;
    if (mk_timer_arm(timer, deadline)) return 1;
    union { mach_msg_header_t header; unsigned char bytes[128]; } expiration;
    if (mach_msg(&expiration.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(expiration), set,
                 500, MACH_PORT_NULL) != KERN_SUCCESS || expiration.header.msgh_local_port != timer ||
        expiration.header.msgh_id != 0 || mach_absolute_time() < deadline) return 1;
    if (mk_timer_destroy(timer) || mach_port_mod_refs(task, set, MACH_PORT_RIGHT_PORT_SET, -1)) return 1;
    for (size_t i = 0; i < sizeof(fillers) / sizeof(fillers[0]); ++i)
        if (mach_port_mod_refs(task, fillers[i], MACH_PORT_RIGHT_RECEIVE, -1)) return 1;
    return 0;
}

static int verify_dead_port_refs(void) {
    const mach_port_t task = mach_task_self();
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    mach_port_t port;
    mach_port_type_t type;
    if (mach_port_construct(task, &options, 0, &port) ||
        mach_port_mod_refs(task, port, MACH_PORT_RIGHT_SEND, 2) || mach_port_destruct(task, port, -1, 0) ||
        mach_port_type(task, port, &type) || type != MACH_PORT_TYPE_DEAD_NAME) return 1;
    mach_msg_header_t message = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                                 .msgh_size = sizeof(message), .msgh_remote_port = port};
    if (mach_msg(&message, MACH_SEND_MSG, sizeof(message), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) != MACH_SEND_INVALID_DEST ||
        mach_port_deallocate(task, port) || mach_port_type(task, port, &type) || type != MACH_PORT_TYPE_DEAD_NAME ||
        mach_port_deallocate(task, port) || mach_port_type(task, port, &type) != KERN_INVALID_NAME) return 1;
    return mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
           mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) ||
           mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1) ||
           mach_port_type(task, port, &type) || type != MACH_PORT_TYPE_DEAD_NAME || mach_port_deallocate(task, port);
}

int main(int argc, char **argv) {
    if (argc == 2) {
        if (!strcmp(argv[1], "sandbox-child")) return verify_sandbox_queries(getpid()) || verify_sandbox_lookup();
        if (!strcmp(argv[1], "platform-replacement")) {
            char unused;
            if (write(STDOUT_FILENO, "u", 1) != 1) return 1;
            ssize_t size;
            do { size = read(STDIN_FILENO, &unused, 1); } while (size < 0 && errno == EINTR);
            return size != 0;
        }
        if (!strcmp(argv[1], "bootstrap-proxy")) return bootstrap_proxy(argv[0]);
        if (!strcmp(argv[1], "bootstrap-client")) return bootstrap_client();
        return registered_port_client();
    }
    semaphore_t semaphore;
    mach_port_t task = mach_task_self();
    if (mach_port_deallocate(task, MACH_PORT_NULL) || mach_port_deallocate(task, MACH_PORT_DEAD)) return 4;
    if (semaphore_create(task, &semaphore, SYNC_POLICY_FIFO, 1) || semaphore_wait(semaphore) ||
        semaphore_destroy(task, semaphore) || semaphore_signal(semaphore) == KERN_SUCCESS) return 4;

    Fixture fixture = {.receipt = dispatch_semaphore_create(0)};
    if (!fixture.receipt || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &fixture.channel) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), fixture.channel, fixture.channel, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS)
        return 1;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, fixture.channel, 0, queue);
    if (!source) return 1;
    dispatch_set_context(source, &fixture);
    dispatch_source_set_event_handler_f(source, receive_message);
    dispatch_activate(source);

    Message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
                   .msgh_size = sizeof(mach_msg_header_t) + sizeof(uint32_t),
                   .msgh_remote_port = fixture.channel, .msgh_id = 1234},
        .value = 42,
    };
    if (mach_msg(&message.header, MACH_SEND_MSG, message.header.msgh_size, 0, MACH_PORT_NULL,
                 0, MACH_PORT_NULL) != KERN_SUCCESS || dispatch_semaphore_wait(fixture.receipt, DISPATCH_TIME_FOREVER))
        return 1;
    if (verify_port_set()) return 3;
    int page_size, page_mib[] = {CTL_HW, HW_PAGESIZE};
    size_t length = sizeof(page_size);
    if (sysctl(page_mib, 2, &page_size, &length, NULL, 0) || length != sizeof(page_size) ||
        getpagesize() != page_size) return 5;
    int64_t wide_page_size = 0;
    length = sizeof(wide_page_size);
    if (sysctlbyname("hw.pagesize", &wide_page_size, &length, NULL, 0) ||
        length != sizeof(wide_page_size) || page_size != wide_page_size) return 5;
    if (verify_shared_remap((size_t)page_size)) return 5;
    if (verify_guard_mapping((size_t)page_size)) return 6;
    if (verify_purgable_mapping((size_t)page_size) || verify_vm_region_order((size_t)page_size)) return 21;
    if (verify_fixed_replace((size_t)page_size)) return 7;
    if (verify_registered_port()) return 8;
    if (verify_shared_send_wait()) return 22;
    int backup_error = verify_receive_backup();
    if (backup_error) {
        fprintf(stderr, "Mach receive backup failed at step %d\n", backup_error);
        return 23;
    }
    if (verify_guarded_descriptors()) return 9;
    if (verify_port_exec(argv[0], 0)) return 10;
    if (verify_port_exec(argv[0], 1)) return 15;
    if (verify_process_events()) return 11;
    if (verify_activity_tracking()) return 16;
    if (verify_directory_search()) return 17;
    if (verify_sandbox_apply_validation()) return 18;
    if (pthread_setname_np("VMIA Mach process observer")) return 12;
    struct task_qos_policy qos = {LATENCY_QOS_TIER_2, THROUGHPUT_QOS_TIER_3};
    if (task_policy_set(mach_task_self(), TASK_BASE_QOS_POLICY, (task_policy_t)&qos, TASK_QOS_POLICY_COUNT)) return 13;
    struct task_qos_policy readback = {0};
    mach_msg_type_number_t count = TASK_QOS_POLICY_COUNT;
    boolean_t defaults = FALSE;
    if (task_policy_get(mach_task_self(), TASK_BASE_QOS_POLICY, (task_policy_t)&readback, &count, &defaults) ||
        count != TASK_QOS_POLICY_COUNT || readback.task_latency_qos_tier != qos.task_latency_qos_tier ||
        readback.task_throughput_qos_tier != qos.task_throughput_qos_tier) return 14;
    if (verify_dead_port_refs()) return 20;
    if (verify_sandbox_enforcement(argv[0])) return 19;
    static const char result[] = "Darwin child wrote this\n";
    return write(9, result, sizeof(result) - 1) != sizeof(result) - 1;
}
