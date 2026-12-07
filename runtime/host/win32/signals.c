#include "signals.h"
#include "threads.h"
#include "../../core/errno_map.h"
#include "../../core/host_sync.h"
#include "core/instance/process_table.h"
#include "core/task/sys_signal.h"
#include "core/task/vfork.h"
#include "core/event/waiter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <process.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum { SIGSTOP_ = 19, SIGTSTP_ = 20, SIGTTIN_ = 21, SIGTTOU_ = 22 };

enum { THREAD_SIGNAL_SLOTS = 128 };
enum { THREAD_SIGNAL_FREE, THREAD_SIGNAL_WRITING, THREAD_SIGNAL_READY };

typedef struct {
    _Atomic uint32_t state;
    int32_t tid;
    uint64_t order;
    LinuxSignalfdSiginfo info;
} ThreadSignal;

// A process's mailbox: what other processes send it. It holds no pointers, so it works mapped
// anywhere.
typedef struct {
    KernelSignalQueue queue;
    _Atomic uint64_t thread_order;
    ThreadSignal threads[THREAD_SIGNAL_SLOTS];
} Mailbox;

// The mailbox of a thread that runs a vfork child (windows_signals_vfork_begin): what other
// processes send the child, process-directed or to its one thread.
typedef struct {
    KernelSignalQueue process, thread;
} VforkMailbox;

// This process's vfork mailboxes, one for each thread that runs a vfork child now.
typedef struct VforkMailboxes {
    uint32_t thread;
    unsigned nested; // vforks on the thread that share it
    HANDLE mapping;
    VforkMailbox *mailbox;
    struct VforkMailboxes *next;
} VforkMailboxes;

static struct {
    KernelProcess *process;
    KernelBlockHooks block;
    KernelMutex lock;   // with `changed`: threads waiting for signals
    KernelCond changed;
    Mailbox *mailbox;
    HANDLE arrived;     // set when another process posts to the mailbox, or a vfork mailbox
    SRWLOCK vfork_lock; // vfork_mailboxes
    VforkMailboxes *vfork_mailboxes;
} signals = {.vfork_lock = SRWLOCK_INIT};

static wchar_t object_namespace[WINDOWS_OBJECT_NAME_CHARS / 2] = L"Local\\";

void windows_objects_set_namespace(const wchar_t *prefix) {
    swprintf(object_namespace, sizeof(object_namespace) / sizeof(*object_namespace), L"%ls", prefix);
}

void windows_object_name(wchar_t name[WINDOWS_OBJECT_NAME_CHARS], const wchar_t *format, ...) {
    int length = swprintf(name, WINDOWS_OBJECT_NAME_CHARS, L"%ls", object_namespace);
    va_list arguments;
    va_start(arguments, format);
    vswprintf(name + length, WINDOWS_OBJECT_NAME_CHARS - (size_t)length, format, arguments);
    va_end(arguments);
}

static void mailbox_names(int64_t host, wchar_t mapping[WINDOWS_OBJECT_NAME_CHARS],
                          wchar_t event[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(mapping, L"elfrun-signals-%lld", (long long)host);
    windows_object_name(event, L"elfrun-signals-%lld-event", (long long)host);
}

static void vfork_mailbox_name(int64_t host, uint32_t thread, wchar_t mapping[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(mapping, L"elfrun-signals-%lld-vfork-%lu", (long long)host, (unsigned long)thread);
}

// ---- HostThread ---------------------------------------------------------------------------------

static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    const KernelBlockHooks *block = &signals.block;
    if (block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
    int64_t start = kernel_clock_monotonic_ns();
    int result = 0;
    kernel_mutex_lock(&signals.lock);
    while (!result && atomic_load(&process->signal_events) == seen) {
        if (!timeout_ns) kernel_cond_wait(&signals.changed, &signals.lock);
        else result = kernel_cond_wait_ns(&signals.changed, &signals.lock,
                                          *timeout_ns - (kernel_clock_monotonic_ns() - start));
    }
    kernel_mutex_unlock(&signals.lock);
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    if (block->lock_after_sleep) block->lock_after_sleep(block->ctx);
    return result == -LINUX_ETIMEDOUT ? result : 0;
}

static void signal_posted(KernelProcess *process) {
    (void)process;
    kernel_mutex_lock(&signals.lock);
    kernel_cond_broadcast(&signals.changed);
    kernel_mutex_unlock(&signals.lock);
}

// ---- HostProc -----------------------------------------------------------------------------------

// The kernel handles job stops at guest safe points.
static void default_action(int signal) {
    if (signal == SIGSTOP_ || signal == SIGTSTP_ || signal == SIGTTIN_ || signal == SIGTTOU_) return;
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(), windows_signal_exit_code(signal));
}

static void job_stopped(int signal) {
    // Guest threads park cooperatively. The host broker stays runnable.
    (void)signal;
}

// Posts `info` to the queue at `offset` in `mapping`, a mailbox of `size` bytes of the worker with
// Windows process id `host`, and wakes the worker's mailbox thread. Closes `mapping`. Signal 0
// posts nothing.
static int64_t post_mapped(HANDLE mapping, int64_t host, size_t size, size_t offset, const LinuxSignalfdSiginfo *info) {
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS], event_name[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(host, mapping_name, event_name);
    int64_t result = 0;
    if (info->ssi_signo) {
        unsigned char *view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, size);
        HANDLE arrived = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name);
        if (!view || !arrived) result = -LINUX_ESRCH;
        else if (kernel_signal_queue_post((KernelSignalQueue *)(view + offset), info) < 0 &&
                 info->ssi_code != LINUX_SI_USER)
            result = -LINUX_EAGAIN;
        if (!result) SetEvent(arrived);
        if (arrived) CloseHandle(arrived);
        if (view) UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
    return result;
}

// Posts `info` to the mailbox of the worker with Windows process id `host`. Signal 0 only checks
// that the process is there.
static int64_t post_to_mailbox(int64_t host, const LinuxSignalfdSiginfo *info) {
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS], event_name[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(host, mapping_name, event_name);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name);
    if (!mapping) {
        // A fork child opens its mailbox as it starts: a signal sent before then waits for it,
        // as one sent on Linux is pending from the start (for a while: a process that is no
        // worker never opens one).
        enum { STARTUP_MS = 10000 };
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)host);
        if (!process) return -LINUX_ESRCH;
        ULONGLONG deadline = GetTickCount64() + STARTUP_MS;
        while (!(mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name)) && GetTickCount64() < deadline &&
               WaitForSingleObject(process, 1) == WAIT_TIMEOUT) {}
        CloseHandle(process);
        if (!mapping) return -LINUX_ESRCH;
    }
    return post_mapped(mapping, host, sizeof(Mailbox), offsetof(Mailbox, queue), info);
}

// Posts `info` to the vfork child that runs on thread `thread` of the worker with Windows process
// id `host`, through that thread's mailbox: dropped when there is none, the child being gone.
static int64_t post_to_vfork_mailbox(int64_t host, uint32_t thread, HostSignalTarget kind,
                                     const LinuxSignalfdSiginfo *info) {
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS];
    vfork_mailbox_name(host, thread, mapping_name);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name);
    if (!mapping) return 0;
    size_t offset = kind == HOST_SIGNAL_VFORK_THREAD ? offsetof(VforkMailbox, thread) : offsetof(VforkMailbox, process);
    return post_mapped(mapping, host, sizeof(VforkMailbox), offset, info);
}

// Thread-directed signals carry the destination separately from siginfo. Independent threads
// may have the same standard signal pending, so they cannot share the process queue's slots.
static int64_t queue_thread_signal(int64_t host, int32_t tid, const LinuxSignalfdSiginfo *info) {
    wchar_t name[WINDOWS_OBJECT_NAME_CHARS], event[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(host, name, event);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
    if (!mapping) return -LINUX_ESRCH;
    Mailbox *box = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(*box));
    HANDLE arrived = box ? OpenEventW(EVENT_MODIFY_STATE, FALSE, event) : NULL;
    int64_t result = -LINUX_ESRCH;
    if (arrived) {
        result = -LINUX_EAGAIN;
        for (unsigned i = 0; i < THREAD_SIGNAL_SLOTS; ++i) {
            ThreadSignal *entry = &box->threads[i];
            uint32_t free = THREAD_SIGNAL_FREE;
            if (!atomic_compare_exchange_strong(&entry->state, &free, THREAD_SIGNAL_WRITING)) continue;
            entry->tid = tid;
            entry->info = *info;
            entry->order = atomic_fetch_add(&box->thread_order, 1);
            atomic_store(&entry->state, THREAD_SIGNAL_READY);
            SetEvent(arrived);
            result = 0;
            break;
        }
        CloseHandle(arrived);
    }
    if (box) UnmapViewOfFile(box);
    CloseHandle(mapping);
    return result;
}

int64_t windows_signal_post_resolved(const KernelSignalTarget *target, int to_thread, const LinuxSignalfdSiginfo *info) {
    if (target->vfork)
        return post_to_vfork_mailbox(target->host, (uint32_t)target->host_thread,
                                     to_thread ? HOST_SIGNAL_VFORK_THREAD : HOST_SIGNAL_VFORK, info);
    if (to_thread) return queue_thread_signal(target->host, (int32_t)target->host_thread, info);
    return post_to_mailbox(target->host, info);
}

// Posting, with the registry locked so that the receivers stay: the threads a signal is for
// wake from an interruptible wait (windows_thread_interrupt), as Windows interrupts none of them.
typedef struct {
    KernelProcess *process;
    KernelTask *poster; // the receiver of a process-directed signal, as kernel_signal_post takes it
    int32_t tid;        // the thread a thread-directed signal is for; 0 for the process
    const LinuxSignalfdSiginfo *info;
    int64_t result;
    KernelTask *chosen; // the receiver a process-directed signal goes to (choose_receiver)
    int posted;
} Posting;

static void interrupt_thread(KernelTask *task, void *context) {
    (void)context;
    windows_thread_interrupt(task);
}

static void post_to_thread(KernelTask *task, void *context) {
    Posting *posting = context;
    if (posting->result != -LINUX_ESRCH || windows_thread_tid(task) != posting->tid) return;
    // The kernel interrupts the thread when it may take the signal (HostThread.interrupt).
    posting->result = kernel_signal_post(posting->process, task, HOST_SIGNAL_THREAD, posting->info);
}

// Prefer a thread running the target process, then an unblocked signal. A
// suspended thread still represents the parent's mask when no other thread
// can receive the signal. The registry lock protects the vfork records.
static void choose_receiver(KernelTask *task, void *context) {
    Posting *posting = context;
    KernelProcess *process = posting->process;
    if (!kernel_vfork_thread_pending(task, process)) return;
    KernelTask *chosen = posting->chosen;
    int running = task->process == process;
    int chosen_running = chosen && chosen->process == process;
    uint64_t bit = UINT64_C(1) << (posting->info->ssi_signo - 1);
    if (!chosen || running > chosen_running ||
        (running == chosen_running && (kernel_vfork_thread_mask(chosen, process) & bit) &&
         !(kernel_vfork_thread_mask(task, process) & bit)))
        posting->chosen = task;
}

static void post_to_chosen(KernelTask *task, void *context) {
    Posting *posting = context;
    if (task != posting->chosen || posting->posted) return;
    posting->result = kernel_signal_post(posting->process, task, HOST_SIGNAL_PROCESS, posting->info);
    posting->posted = 1;
}

static int64_t post(Posting posting) {
    if (posting.tid) {
        posting.result = -LINUX_ESRCH;
        windows_threads_for_each(post_to_thread, &posting);
        return posting.result;
    }
    posting.chosen = posting.poster;
    if (posting.info->ssi_signo >= 1 && posting.info->ssi_signo <= 64) {
        windows_threads_for_each(choose_receiver, &posting);
        if (posting.chosen != posting.poster) windows_threads_for_each(post_to_chosen, &posting);
    }
    if (!posting.posted) posting.result = kernel_signal_post(posting.process, posting.poster, HOST_SIGNAL_PROCESS, posting.info);
    windows_threads_for_each(interrupt_thread, NULL);
    return posting.result;
}

// A signal for the vfork child that runs on registered thread `thread` now, from this process or
// from its vfork mailbox: the child takes it, or nobody when the thread is back as this process's.
typedef struct {
    uint32_t thread;
    HostSignalTarget kind; // HOST_SIGNAL_VFORK or HOST_SIGNAL_VFORK_THREAD
    const LinuxSignalfdSiginfo *info;
    int64_t result;
} VforkPosting;

static void post_to_vfork_thread(KernelTask *task, void *context) {
    VforkPosting *posting = context;
    if ((uint32_t)windows_thread_tid(task) != posting->thread || task->process == signals.process) return;
    HostSignalTarget to = posting->kind == HOST_SIGNAL_VFORK_THREAD ? HOST_SIGNAL_THREAD : HOST_SIGNAL_PROCESS;
    posting->result = kernel_signal_post(task->process, task, to, posting->info);
    windows_thread_interrupt(task);
}

static int64_t post_to_vfork(uint32_t thread, HostSignalTarget kind, const LinuxSignalfdSiginfo *info) {
    VforkPosting posting = {.thread = thread, .kind = kind, .info = info};
    windows_threads_for_each(post_to_vfork_thread, &posting);
    return posting.result;
}

static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    int32_t self = (int32_t)GetCurrentProcessId();
    if (kind == HOST_SIGNAL_VFORK || kind == HOST_SIGNAL_VFORK_THREAD) {
        if (group && group != self) return post_to_vfork_mailbox(group, (uint32_t)target, kind, info);
        return info->ssi_signo ? post_to_vfork((uint32_t)target, kind, info) : 0;
    }
    // A thread is this host process's own thread, whatever process it runs now (core/host.h).
    if (kind == HOST_SIGNAL_THREAD) {
        if (group && group != self) return post_to_mailbox(group, info);
        return post((Posting){.process = signals.process, .tid = target, .info = info});
    }
    // Without a process table (the ARM64 worker), there are no process groups: this process is its
    // own. A vfork child's sender is no thread of it.
    if (target == 0 || target == -1 || target == self || target == -self)
        return post((Posting){.process = signals.process,
                              .poster = sender->process == signals.process ? sender : NULL, .info = info});
    return post_to_mailbox(target < 0 ? -target : target, info);
}

void windows_signal_post(const LinuxSignalfdSiginfo *info) {
    post((Posting){.process = signals.process, .info = info});
}

int64_t windows_signal_post_to(int64_t host, const LinuxSignalfdSiginfo *info) {
    if (host == (int64_t)GetCurrentProcessId()) return post((Posting){.process = signals.process, .info = info});
    return post_to_mailbox(host, info);
}

// The kernel interrupts threads of the process list (KernelProcess.tasks) for the signals it
// passes on to them and for execve, which ends them (core/task/sys_process.h).
// HostThread.named: the calling thread's description (SetThreadDescription, Windows 10 1607 and
// later; looked up each time, a rare call, so that older systems keep the thread unnamed), which
// debuggers and profilers show.
static void named(KernelTask *task, const char *name) {
    (void)task;
    typedef HRESULT(WINAPI * Describe)(HANDLE, PCWSTR);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    Describe describe = kernel32 ? (Describe)(void (*)(void))GetProcAddress(kernel32, "SetThreadDescription") : NULL;
    WCHAR wide[16];
    if (describe && MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 16) > 0)
        describe(GetCurrentThread(), wide);
}

// HostThread.start: a thread of the worker that is no guest thread (none of the registry's), so that
// no guest signal is posted to it.
typedef struct {
    void (*run)(void *argument);
    void *argument;
} KernelThreadStart;

static unsigned __stdcall kernel_thread_main(void *start) {
    KernelThreadStart begun = *(KernelThreadStart *)start;
    free(start);
    begun.run(begun.argument);
    return 0;
}

static int start_kernel_thread(void (*run)(void *argument), void *argument) {
    KernelThreadStart *start = malloc(sizeof(*start));
    if (!start) return -LINUX_ENOMEM;
    *start = (KernelThreadStart){run, argument};
    uintptr_t thread = _beginthreadex(NULL, 0, kernel_thread_main, start, 0, NULL);
    if (!thread) {
        free(start);
        return -LINUX_EAGAIN;
    }
    CloseHandle((HANDLE)thread);
    return 0;
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = windows_thread_interrupt, .start = start_kernel_thread,
                                       .named = named};
static HostProc host_proc = {
    .default_action = default_action, .send_signal = send_signal, .job_stopped = job_stopped,
}; // and start_exec
static const Host host = {.thread = &host_thread, .proc = &host_proc};

// ---- The mailbox --------------------------------------------------------------------------------

// Hands what other processes sent to the kernel, as signals to the process. One thread at a time:
// a signal taken from the mailbox is posted before another thread finds the mailbox empty.
static SRWLOCK draining = SRWLOCK_INIT;

static void drain_threads(Mailbox *box) {
    for (;;) {
        ThreadSignal *next = NULL;
        for (unsigned i = 0; i < THREAD_SIGNAL_SLOTS; ++i) {
            ThreadSignal *entry = &box->threads[i];
            if (atomic_load(&entry->state) == THREAD_SIGNAL_READY && (!next || entry->order < next->order))
                next = entry;
        }
        if (!next) return;
        int32_t tid = next->tid;
        LinuxSignalfdSiginfo info = next->info;
        atomic_store(&next->state, THREAD_SIGNAL_FREE);
        post((Posting){.process = signals.process, .tid = tid, .info = &info});
    }
}

static void drain(void) {
    AcquireSRWLockExclusive(&draining);
    LinuxSignalfdSiginfo info;
    while (kernel_signal_queue_take(&signals.mailbox->queue, ~UINT64_C(0), &info))
        post((Posting){.process = signals.process, .info = &info});
    drain_threads(signals.mailbox);
    AcquireSRWLockShared(&signals.vfork_lock);
    for (VforkMailboxes *entry = signals.vfork_mailboxes; entry; entry = entry->next) {
        while (kernel_signal_queue_take(&entry->mailbox->process, ~UINT64_C(0), &info))
            post_to_vfork(entry->thread, HOST_SIGNAL_VFORK, &info);
        while (kernel_signal_queue_take(&entry->mailbox->thread, ~UINT64_C(0), &info))
            post_to_vfork(entry->thread, HOST_SIGNAL_VFORK_THREAD, &info);
    }
    ReleaseSRWLockShared(&signals.vfork_lock);
    ReleaseSRWLockExclusive(&draining);
}

int windows_signals_vfork_begin(uint32_t thread) {
    AcquireSRWLockExclusive(&signals.vfork_lock);
    VforkMailboxes *entry = signals.vfork_mailboxes;
    while (entry && entry->thread != thread) entry = entry->next;
    int error = 0;
    if (entry) {
        ++entry->nested;
    } else if (!(entry = calloc(1, sizeof(*entry)))) {
        error = -LINUX_ENOMEM;
    } else {
        wchar_t name[WINDOWS_OBJECT_NAME_CHARS];
        vfork_mailbox_name(GetCurrentProcessId(), thread, name);
        entry->mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(VforkMailbox), name);
        // One that a sender still holds from an earlier child of the thread: what it has is that
        // child's.
        int stale = entry->mapping && GetLastError() == ERROR_ALREADY_EXISTS;
        entry->mailbox = entry->mapping ? MapViewOfFile(entry->mapping, FILE_MAP_WRITE, 0, 0, sizeof(VforkMailbox)) : NULL;
        if (!entry->mailbox) {
            if (entry->mapping) CloseHandle(entry->mapping);
            free(entry);
            error = -LINUX_ENOMEM;
        } else {
            if (stale) {
                kernel_signal_queue_clear(&entry->mailbox->process);
                kernel_signal_queue_clear(&entry->mailbox->thread);
            }
            entry->thread = thread;
            entry->next = signals.vfork_mailboxes;
            signals.vfork_mailboxes = entry;
        }
    }
    ReleaseSRWLockExclusive(&signals.vfork_lock);
    return error;
}

void windows_signals_vfork_end(uint32_t thread) {
    AcquireSRWLockExclusive(&signals.vfork_lock);
    VforkMailboxes **link = &signals.vfork_mailboxes;
    while (*link && (*link)->thread != thread) link = &(*link)->next;
    VforkMailboxes *entry = *link;
    if (entry && !entry->nested--) {
        *link = entry->next;
        UnmapViewOfFile(entry->mailbox);
        CloseHandle(entry->mapping);
        free(entry);
    }
    ReleaseSRWLockExclusive(&signals.vfork_lock);
}

static DWORD WINAPI drain_mailbox(void *argument) {
    (void)argument;
    for (;;) {
        if (WaitForSingleObject(signals.arrived, INFINITE) != WAIT_OBJECT_0) return 1;
        drain();
    }
}

void windows_signals_receive(void) {
    if (signals.mailbox) drain();
}

int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block,
                         int64_t (*start_exec)(KernelTask *task, int32_t pid, const struct KernelHandoff *record)) {
    host_proc.start_exec = start_exec;
    signals.process = process;
    signals.block = *block;
    kernel_mutex_init(&signals.lock);
    kernel_cond_init(&signals.changed);
    process->host = &host;
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS], event_name[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(GetCurrentProcessId(), mapping_name, event_name);
    // The event first: a sender that finds the mailbox finds it too. A new mailbox is empty
    // (zeroed), and what a sender posts once it is there stays; one left by a process this
    // Windows process id named before is emptied.
    signals.arrived = CreateEventW(NULL, FALSE, FALSE, event_name);
    if (!signals.arrived) return -1;
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(Mailbox),
                                        mapping_name);
    if (!mapping) return -1;
    int stale = GetLastError() == ERROR_ALREADY_EXISTS;
    signals.mailbox = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox));
    if (!signals.mailbox) return -1;
    if (stale) {
        kernel_signal_queue_clear(&signals.mailbox->queue);
        atomic_store(&signals.mailbox->thread_order, 0);
        for (unsigned i = 0; i < THREAD_SIGNAL_SLOTS; ++i)
            atomic_store(&signals.mailbox->threads[i].state, THREAD_SIGNAL_FREE);
    }
    HANDLE thread = CreateThread(NULL, 64 * 1024, drain_mailbox, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}
