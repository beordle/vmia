#include "children.h"
#include "signals.h"
#include "threads.h"
#include "../core/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdlib.h>
#include <wchar.h>

static struct {
    Instance *instance; // where a dead child is reported (kernel_instance_process_gone)
    KernelBlockHooks block;
    HANDLE section;
    HANDLE changed; // this process's: set when a child of a process it runs changes
} children;

static void changed_name(int64_t host, wchar_t name[64]) {
    swprintf(name, 64, L"Local\\elfrun-children-%lld", (long long)host);
}

// ---- The table's host part (KernelProcessTableHost) ---------------------------------------------

static void yield_host(void) { SwitchToThread(); }

static int host_alive(void *context, int64_t host) {
    (void)context;
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)host);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    int alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}

// The event is reset before the counter is read: a change after that sets it again.
static int wait_children(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context, (void)task;
    ResetEvent(children.changed);
    if (atomic_load(events) != seen) return 0;
    const KernelBlockHooks *block = &children.block;
    if (block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
    int woken = task ? windows_wait_interruptible(&children.changed, 1, INFINITE)
                     : (WaitForSingleObject(children.changed, INFINITE), 0); // signals do not end it
    if (block->lock_after_sleep) block->lock_after_sleep(block->ctx);
    return woken == -LINUX_EINTR ? woken : 0;
}

static void notify_parent(void *context, const KernelPidNotice *notice) {
    (void)context;
    if (notice->signal) windows_signal_post_to(notice->host, &notice->info);
    wchar_t name[64];
    changed_name(notice->host, name);
    HANDLE changed = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!changed) return;
    SetEvent(changed);
    CloseHandle(changed);
}

static const KernelProcessTableHost table_host = {
    .yield = yield_host, .alive = host_alive, .wait = wait_children, .notify = notify_parent};

int windows_process_table_open(KernelLocalInstance *local, void *section, const KernelBlockHooks *block) {
    children.block = *block;
    int format = !section;
    if (format) {
        SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(KernelInstanceShared),
                                     NULL);
        if (!section) return -LINUX_ENOMEM;
    }
    children.section = section;
    KernelInstanceShared *shared = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(KernelInstanceShared));
    if (!shared) return -LINUX_ENOMEM;
    wchar_t name[64];
    changed_name(GetCurrentProcessId(), name);
    if (!(children.changed = CreateEventW(NULL, TRUE, FALSE, name))) return -LINUX_ENOMEM;
    int error = kernel_local_instance_init(local, shared, format, &table_host, NULL);
    if (!error) children.instance = &local->instance;
    return error;
}

void *windows_process_table_section(void) { return children.section; }

// ---- Host processes started -----------------------------------------------------------------------

typedef struct {
    HANDLE process;
    int64_t host;
    HANDLE watch;
    LONG stage; // the registration and the callback: the second of the two releases the child
} Child;

static uint64_t time_ns(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime) * 100;
}

static void release(Child *child) {
    if (InterlockedIncrement(&child->stage) != 2) return;
    if (child->watch) UnregisterWait(child->watch);
    CloseHandle(child->process);
    free(child);
}

// The host process ended: the table learns how, unless the worker ended the guest process itself.
static void CALLBACK child_ended(void *context, BOOLEAN timed_out) {
    (void)timed_out;
    Child *child = context;
    DWORD code = 0;
    GetExitCodeProcess(child->process, &code);
    int signal = windows_exit_signal(code);
    FILETIME created, exited, kernel, user;
    uint64_t user_ns = 0, system_ns = 0;
    if (GetProcessTimes(child->process, &created, &exited, &kernel, &user)) {
        user_ns = time_ns(user);
        system_ns = time_ns(kernel);
    }
    kernel_instance_process_gone(children.instance, child->host, signal ? signal : (int32_t)((code & 0xff) << 8),
                                 user_ns, system_ns);
    release(child);
}

int windows_child_add(void *process, int64_t host) {
    Child *child = calloc(1, sizeof(*child));
    if (!child) {
        CloseHandle(process);
        return -LINUX_ENOMEM;
    }
    *child = (Child){.process = process, .host = host};
    if (!RegisterWaitForSingleObject(&child->watch, process, child_ended, child, INFINITE, WT_EXECUTEONLYONCE)) {
        // Without a watch, only an exit through the table is seen.
        CloseHandle(process);
        free(child);
        return 0;
    }
    release(child);
    return 0;
}
