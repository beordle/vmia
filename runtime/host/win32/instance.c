// A Windows worker's part in its instance (instance.h).

#include "instance.h"
#include "broker.h"
#include "children.h"
#include "fd_events.h"
#include "host_file.h"
#include "serial.h"
#include "host/win32/errno_map.h"
#include "core/task/sys_signal.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

const char *windows_instance_configure(WindowsInstance *instance, const char *egress, const char *dns) {
    const char *message = kernel_egress_parse(egress, &instance->egress);
    if (!message && egress && !(instance->egress_setting = _strdup(egress))) message = "cannot keep the egress setting";
    unsigned line = 0;
    if (!message && (message = kernel_egress_set_dns(&instance->egress, dns, &line)) && line) {
        static char located[160];
        snprintf(located, sizeof(located), "--dns, line %u: %s", line, message);
        message = located;
    }
    if (!message && dns && !(instance->dns_setting = _strdup(dns))) message = "cannot keep the DNS rules";
    return message;
}

static WindowsInstance *of(Instance *shared) {
    return (WindowsInstance *)((char *)shared - offsetof(WindowsInstance, local.instance));
}

// Instance.open_handle (FUSE passthrough, a host file received in SCM_RIGHTS): a handle is a host
// file as it is, opened with `kflags`.
static int open_handle(Instance *shared, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    return windows_file_open((HANDLE)(uintptr_t)handle, kflags, 0, NULL, of(shared)->block, out);
}

int windows_instance_open(WindowsInstance *instance, void *section, const char *broker,
                          const WindowsInstanceMember *member, const KernelBlockHooks *block) {
    instance->block = block;
    int error = windows_process_table_open(&instance->local, section, block);
    if (!error) error = windows_broker_join(broker);
    if (error) return error;
    Instance *shared = &instance->local.instance;
    kernel_host_ready_set_poll(&instance->local.host_ready, windows_events_poll_ready);
    member->process->instance = shared;
    // Shared mappings are of the instance's objects, and their futexes wait in its table.
    member->memory->objects = shared->objects;
    kernel_futex_share(member->futex, shared->futexes);
    kernel_futex_table_words(member->futex_words, member->futex, block, 1);
    member->process->futex_words = member->futex_words;
    if (kernel_egress_attach(&instance->egress, shared->dns_map, shared->dns_cache)) return -LINUX_EINVAL;
    shared->egress = kernel_egress_of(&instance->egress);
    shared->import_handle = windows_broker_import;
    shared->hold_handle = windows_broker_hold;
    shared->fetch_handle = windows_broker_fetch;
    shared->release_handle = windows_broker_release;
    shared->pin_socket = windows_broker_pin_socket;
    shared->export_socket = windows_broker_export_socket;
    shared->fetch_socket = windows_broker_fetch_socket;
    shared->dial = windows_broker_dial;
    shared->reap_sockets = windows_broker_reap_sockets;
    shared->open_handle = open_handle;
    // The mount table joins the instance: its tmpfs mounts are the instance's, which all its
    // processes share, and /proc shows the instance (its loopback names in /proc/net/tcp and udp).
    error = windows_mounts_join(member->mounts, shared, member->files);
    if (!error) error = windows_serial_devices(&member->mounts->table.vfs.dev.serial, block);
    return error;
}

int windows_instance_join(WindowsInstance *instance, KernelTask *task, int32_t pid, const KernelExec *program) {
    int32_t host = (int32_t)GetCurrentProcessId();
    if (pid) {
        kernel_process_forked(task, pid, host, pid);
    } else {
        int error = kernel_process_start(task, host, 0, program);
        if (!error) error = kernel_ptable_set_host(&instance->local.processes, task->process->pid, host, task->process->pid);
        if (error) return error;
    }
    return 0;
}

void windows_instance_receive(WindowsInstance *instance, KernelProcess *process) {
    // What other processes send it waits in the table, for the doorbell's relay to take: from
    // now on, and once now for what came before.
    kernel_wake_set_receiver(&instance->local.wake, kernel_signal_relay, process);
}

int32_t windows_instance_parent(WindowsInstance *instance, int32_t pid) {
    int32_t parent = kernel_ptable_parent(&instance->local.processes, pid);
    return parent < 0 ? 0 : parent;
}
