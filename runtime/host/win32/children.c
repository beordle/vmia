#include "children.h"
#include "signals.h"
#include "threads.h"
#include "../../core/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static struct {
    KernelBlockHooks block;
    HANDLE section;
    HANDLE changed; // this process's: set when a child of a process it runs changes
} children;

static void changed_name(int64_t host, wchar_t name[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(name, L"elfrun-children-%lld", (long long)host);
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
    wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
    changed_name(notice->host, name);
    HANDLE changed = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!changed) return;
    SetEvent(changed);
    CloseHandle(changed);
}

// A child's SIGCHLD went to this process's mailbox before the child became waitable: a wait that
// returns the child posts it first, as Linux has it pending by then. Without what the system call
// holds, as the mailbox's thread posts.
static void receive_signals(void *context) {
    (void)context;
    const KernelBlockHooks *block = &children.block;
    if (block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
    windows_signals_receive();
    if (block->lock_after_sleep) block->lock_after_sleep(block->ctx);
}

static const KernelProcessTableHost table_host = {
    .yield = yield_host, .alive = host_alive, .wait = wait_children, .notify = notify_parent,
    .receive = receive_signals, .post_signal = windows_signal_post_resolved};

const KernelProcessTableHost *windows_process_table_host(void) { return &table_host; }

static int commit_pipe_payload(void *bytes, size_t size) {
    return VirtualAlloc(bytes, size, MEM_COMMIT, PAGE_READWRITE) ? 0 : -LINUX_ENOMEM;
}

int windows_process_table_open(KernelLocalInstance *local, void *section, const KernelBlockHooks *block) {
    children.block = *block;
    children.section = section;
    KernelInstanceShared *shared = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(KernelInstanceShared));
    if (!shared) return -LINUX_ENOMEM;
    wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
    changed_name(GetCurrentProcessId(), name);
    if (!(children.changed = CreateEventW(NULL, TRUE, FALSE, name))) return -LINUX_ENOMEM;
    int error = kernel_local_instance_init(local, shared, 0, &table_host, kernel_wake_host(), NULL);
    if (!error) local->instance.commit_pipe_payload = commit_pipe_payload;
    return error;
}

void *windows_process_table_section(void) { return children.section; }
