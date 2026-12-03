#include "children.h"
#include "signals.h"
#include "threads.h"
#include "../core/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdlib.h>
#include <string.h>

enum { WNOHANG_ = 1, CLD_EXITED_ = 1, CLD_KILLED_ = 2, SIGCHLD_ = 17, RUSAGE_BYTES = 144 };

typedef struct Child {
    HANDLE process;
    int32_t pid;
    HANDLE watch;   // the thread-pool wait that sends SIGCHLD
    LONG notified;  // SIGCHLD was sent: by the wait, or by the reaper that got there first
    struct Child *next;
} Child;

static struct {
    SRWLOCK lock; // the list
    Child *children;
    int32_t parent;
} family = {SRWLOCK_INIT, NULL, 1};

void windows_children_init(int32_t parent) { family.parent = parent; }
int32_t windows_parent_pid(void) { return family.parent; }

// The wait status Linux reports for an exit code, and how SIGCHLD says it ended.
static int wait_status(DWORD code, int32_t *child_code, int32_t *child_status) {
    int signal = windows_exit_signal(code);
    *child_code = signal ? CLD_KILLED_ : CLD_EXITED_;
    *child_status = signal ? signal : (int32_t)(code & 0xff);
    return signal ? signal : (int)((code & 0xff) << 8);
}

// Sends SIGCHLD for a child that ended, once.
static void notify(Child *child) {
    if (InterlockedExchange(&child->notified, 1)) return;
    DWORD code = 0;
    GetExitCodeProcess(child->process, &code);
    LinuxSignalfdSiginfo info = {.ssi_signo = SIGCHLD_, .ssi_pid = (uint32_t)child->pid};
    int32_t how, status;
    wait_status(code, &how, &status);
    info.ssi_code = how;
    info.ssi_status = status;
    windows_signal_post(&info);
}

static void CALLBACK child_ended(void *context, BOOLEAN timed_out) {
    (void)timed_out;
    notify(context);
}

int windows_child_add(void *process, int32_t pid) {
    Child *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    *child = (Child){.process = process, .pid = pid};
    AcquireSRWLockExclusive(&family.lock);
    child->next = family.children;
    family.children = child;
    ReleaseSRWLockExclusive(&family.lock);
    // The callback runs at most once; the child stays allocated until the reaper has unregistered
    // the wait, which waits for a callback that is running.
    if (!RegisterWaitForSingleObject(&child->watch, process, child_ended, child, INFINITE,
                                     WT_EXECUTEONLYONCE))
        child->watch = NULL;
    return 0;
}

static int selected(const Child *child, int32_t pid) {
    // There are no process groups: every child is in its parent's.
    return pid <= 0 || child->pid == pid;
}

// Takes an ended child that `pid` selects off the list; with none, fills `waited` with copies of
// the handles of those still running (at most MAXIMUM_WAIT_OBJECTS - 1), the caller's to close,
// for another thread may reap them meanwhile. -ECHILD when none is selected.
static int reap(int32_t pid, Child **ended, HANDLE *waited, unsigned *count) {
    *ended = NULL;
    *count = 0;
    int any = 0;
    AcquireSRWLockExclusive(&family.lock);
    for (Child **link = &family.children; *link; link = &(*link)->next) {
        Child *child = *link;
        if (!selected(child, pid)) continue;
        any = 1;
        if (WaitForSingleObject(child->process, 0) == WAIT_OBJECT_0) {
            *link = child->next;
            *ended = child;
            break;
        }
        HANDLE self = GetCurrentProcess();
        if (*count < MAXIMUM_WAIT_OBJECTS - 1 &&
            DuplicateHandle(self, child->process, self, &waited[*count], SYNCHRONIZE, FALSE, 0))
            ++*count;
    }
    ReleaseSRWLockExclusive(&family.lock);
    return any ? 0 : -LINUX_ECHILD;
}

int64_t windows_children_wait(const GuestMemory *memory, const uint64_t args[6], const KernelBlockHooks *block) {
    int32_t pid = (int32_t)args[0];
    uint64_t status_address = args[1], options = args[2], usage_address = args[3];
    if (status_address && guest_memory_prefix(memory, (GuestAddress){status_address}, 4, GUEST_WRITE) != 4)
        return -LINUX_EFAULT;
    if (usage_address && guest_memory_prefix(memory, (GuestAddress){usage_address}, RUSAGE_BYTES, GUEST_WRITE) !=
                         RUSAGE_BYTES)
        return -LINUX_EFAULT;
    for (;;) {
        Child *child;
        HANDLE waited[MAXIMUM_WAIT_OBJECTS];
        unsigned count;
        int error = reap(pid, &child, waited, &count);
        if (error) return error;
        if (child) {
            DWORD code = 0;
            GetExitCodeProcess(child->process, &code);
            int32_t how, child_status;
            int status = wait_status(code, &how, &child_status);
            if (child->watch) UnregisterWaitEx(child->watch, INVALID_HANDLE_VALUE); // waits for the callback
            notify(child); // unless the callback did: Linux sends it whether or not one waits
            CloseHandle(child->process);
            int32_t reaped = child->pid;
            free(child);
            if (status_address) memcpy(guest_memory_data(memory, status_address), &status, sizeof(status));
            if (usage_address) memset(guest_memory_data(memory, usage_address), 0, RUSAGE_BYTES);
            return reaped;
        }
        if (options & WNOHANG_) return 0;
        if (block && block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
        int woken = windows_wait_interruptible(waited, count, INFINITE);
        if (block && block->lock_after_sleep) block->lock_after_sleep(block->ctx);
        for (unsigned index = 0; index < count; ++index) CloseHandle(waited[index]);
        if (woken == -LINUX_EINTR) return woken;
    }
}
