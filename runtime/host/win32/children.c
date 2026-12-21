#include "children.h"
#include "signals.h"
#include "threads.h"
#include "host/win32/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// A thread of this process that waits for its process's counter to move (wait_children), with the
// event that wakes it: on its stack while it waits.
typedef struct Waiter {
    HANDLE event;
    struct Waiter *next;
} Waiter;

static struct {
    KernelBlockHooks block;
    HANDLE section;
    HANDLE changed; // this process's, auto-reset: set when a child of a process it runs changes
    SRWLOCK lock;   // over waiters
    Waiter *waiters;
} children = {.lock = SRWLOCK_INIT};

static void changed_name(int64_t host, wchar_t name[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(name, L"vmia-children-%lld", (long long)host);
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

// Every thread of the process that waits has an event of its own, which the watcher sets each time
// the process's event is set: one event that each waiter reset before it read its counter would
// lose a wake-up, as a second waiter's reset can clear the set meant for the first, which then
// sleeps on a counter that has moved (host/win32/children.h).
static DWORD WINAPI watch_changes(void *argument) {
    (void)argument;
    for (;;) {
        if (WaitForSingleObject(children.changed, INFINITE) != WAIT_OBJECT_0) continue;
        AcquireSRWLockShared(&children.lock);
        for (Waiter *waiter = children.waiters; waiter; waiter = waiter->next) SetEvent(waiter->event);
        ReleaseSRWLockShared(&children.lock);
    }
    return 0;
}

// The counter is the truth and the event a hint: a process that moves the counter and is then
// ended from outside (TerminateProcess: vmia stop, a crash) before it sets the event never sets
// it. A waiter looks again this often, so such a loss costs a delay, not a wait for good; the
// table's own changes are sent before a worker ends by itself (kernel_ptable_exit_begin).
enum { RELOOK_MS = 1000 };

// The thread is among the waiters, with an event made for this wait, before it reads the
// counter: a change after the read sets its event. It leaves the list before the event is closed,
// so the watcher never sets a closed handle.
static int wait_children(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context;
    Waiter waiter = {.event = CreateEventW(NULL, FALSE, FALSE, NULL)};
    if (!waiter.event) {
        Sleep(1); // no event: the caller looks again
        return 0;
    }
    AcquireSRWLockExclusive(&children.lock);
    waiter.next = children.waiters;
    children.waiters = &waiter;
    ReleaseSRWLockExclusive(&children.lock);
    int woken = 0;
    if (atomic_load(events) == seen) {
        const KernelBlockHooks *block = &children.block;
        if (block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
        woken = task ? windows_wait_interruptible(&waiter.event, 1, RELOOK_MS)
                     : (WaitForSingleObject(waiter.event, RELOOK_MS), 0); // signals do not end it
        if (block->lock_after_sleep) block->lock_after_sleep(block->ctx);
    }
    AcquireSRWLockExclusive(&children.lock);
    Waiter **link = &children.waiters;
    while (*link != &waiter) link = &(*link)->next;
    *link = waiter.next;
    ReleaseSRWLockExclusive(&children.lock);
    CloseHandle(waiter.event);
    return woken == -LINUX_EINTR ? woken : 0;
}

// The table holds the signal (core/instance/process_table.h, notify): this wakes the waits.
static void notify_parent(void *context, const KernelPidNotice *notice) {
    (void)context;
    wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
    changed_name(notice->host, name);
    HANDLE changed = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!changed) return;
    SetEvent(changed);
    CloseHandle(changed);
}

static const KernelProcessTableHost table_host = {
    .yield = yield_host, .alive = host_alive, .wait = wait_children, .notify = notify_parent};

const KernelProcessTableHost *windows_process_table_host(void) { return &table_host; }

static int commit_reserved(void *bytes, size_t size) {
    return VirtualAlloc(bytes, size, MEM_COMMIT, PAGE_READWRITE) ? 0 : -LINUX_ENOMEM;
}

int windows_process_table_open(KernelLocalInstance *local, void *section, const KernelBlockHooks *block) {
    children.block = *block;
    children.section = section;
    KernelInstanceShared *shared = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(KernelInstanceShared));
    if (!shared) return -LINUX_ENOMEM;
    wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
    changed_name(GetCurrentProcessId(), name);
    if (!(children.changed = CreateEventW(NULL, FALSE, FALSE, name))) return -LINUX_ENOMEM;
    HANDLE watcher = CreateThread(NULL, 64 * 1024, watch_changes, NULL, 0, NULL);
    if (!watcher) return -LINUX_EAGAIN;
    CloseHandle(watcher);
    int error = kernel_local_instance_init(local, shared, 0, &table_host, kernel_wake_host(), NULL);
    if (error) return error;
    local->instance.commit_reserved = commit_reserved;
    // Each worker is a Windows process that can be ended on its own (a SIGKILL is a
    // TerminateProcess): it holds the instance's shared locks under its Windows process id, which
    // host_alive asks about, from before it takes the first of them (joining the mounts takes the
    // tmpfs store's) and before it has a guest pid; a waiter then takes over a lock whose holder
    // was ended (core/instance/process_table.h, "Locking").
    local->processes.lock_host = (int32_t)GetCurrentProcessId();
    return 0;
}

void *windows_process_table_section(void) { return children.section; }
