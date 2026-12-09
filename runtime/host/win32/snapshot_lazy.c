#include "host/win32/snapshot_lazy.h"

#include "core/linux_errno.h"

#include <stdio.h>
#include <string.h>

// ---- Local file SnapshotSource (ReadFile with OVERLAPPED offset) --------------------------------

static int win32_file_read(void *context, uint64_t offset, size_t length, void *out) {
    const Win32SnapshotFileSource *src = context;
    if (!src || src->handle == INVALID_HANDLE_VALUE || offset > src->size || length > src->size - offset)
        return -LINUX_EINVAL;
    unsigned char *dst = (unsigned char *)out;
    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done;
        if (chunk > 0x7fffffffu) chunk = 0x7fffffffu;
        uint64_t pos = offset + done;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.Offset = (DWORD)(pos & 0xffffffffu);
        ov.OffsetHigh = (DWORD)(pos >> 32);
        DWORD got = 0;
        if (!ReadFile(src->handle, dst + done, (DWORD)chunk, &got, &ov) || got == 0)
            return -LINUX_EIO;
        done += (size_t)got;
    }
    return 0;
}

int win32_snapshot_source_file_init(SnapshotSource *source, Win32SnapshotFileSource *backing, HANDLE handle) {
    if (!source || !backing || handle == INVALID_HANDLE_VALUE) return -LINUX_EINVAL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(handle, &sz) || sz.QuadPart < 0) return -LINUX_EINVAL;
    backing->handle = handle;
    backing->size = (uint64_t)sz.QuadPart;
    source->size = backing->size;
    source->read = win32_file_read;
    source->context = backing;
    return 0;
}

// ---- Win32 protection & lock ops ----------------------------------------------------------------

static DWORD win32_prot_from_guest(unsigned perms) {
    int r = (perms & GUEST_READ) != 0;
    int w = (perms & GUEST_WRITE) != 0;
    int x = (perms & GUEST_EXEC) != 0;
    if (x) {
        if (w) return PAGE_EXECUTE_READWRITE;
        if (r) return PAGE_EXECUTE_READ;
        return PAGE_EXECUTE;
    }
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
}

static void win32_lazy_lock(void *ctx) {
    Win32SnapshotLazyHost *host = ctx;
    AcquireSRWLockExclusive(&host->lock);
}

static void win32_lazy_unlock(void *ctx) {
    Win32SnapshotLazyHost *host = ctx;
    ReleaseSRWLockExclusive(&host->lock);
}

static void win32_lazy_wait(void *ctx) {
    Win32SnapshotLazyHost *host = ctx;
    SleepConditionVariableSRW(&host->cond, &host->lock, INFINITE, 0);
}

static void win32_lazy_wake(void *ctx) {
    Win32SnapshotLazyHost *host = ctx;
    WakeAllConditionVariable(&host->cond);
}

static int win32_lazy_arm(void *ctx, uint64_t start, size_t length, int shared) {
    (void)shared;
    Win32SnapshotLazyHost *host = ctx;
    void *addr = guest_memory_data(host->memory, start);
    DWORD old_prot = 0;
    if (!VirtualProtect(addr, length, PAGE_NOACCESS, &old_prot)) return -LINUX_EACCES;
    return 0;
}

static int win32_lazy_fill(void *ctx, uint64_t start, size_t length, const void *data,
                           unsigned perms, int shared) {
    (void)shared;
    Win32SnapshotLazyHost *host = ctx;
    void *addr = guest_memory_data(host->memory, start);
    DWORD final_prot = win32_prot_from_guest(perms);
    DWORD old_prot = 0;

    // Suspend other guest threads around the temporary RW window so they never observe half-filled
    // pages. No allocation or locking happens while threads are suspended.
    if (host->suspend_others) host->suspend_others(host->worker);
    int ok = VirtualProtect(addr, length, PAGE_READWRITE, &old_prot) != 0;
    if (ok) {
        memcpy(addr, data, length);
        if (final_prot != PAGE_READWRITE) {
            ok = VirtualProtect(addr, length, final_prot, &old_prot) != 0;
        }
    }
    if (host->resume_others) host->resume_others(host->worker);
    return ok ? 0 : -LINUX_EACCES;
}

static void win32_lazy_unarm(void *ctx, uint64_t start, size_t length, unsigned perms, int shared) {
    (void)shared;
    Win32SnapshotLazyHost *host = ctx;
    void *addr = guest_memory_data(host->memory, start);
    DWORD old_prot = 0;
    (void)VirtualProtect(addr, length, win32_prot_from_guest(perms), &old_prot);
}

static void win32_lazy_fatal(void *ctx, uint64_t address, const char *reason) {
    (void)address;
    Win32SnapshotLazyHost *host = ctx;
    host->last_fatal = 1;
    snprintf(host->fatal_message, sizeof(host->fatal_message), "%s", reason ? reason : "lazy restore failed");
    if (host->fatal_exit) {
        fprintf(stderr, "vmia: %s\n", host->fatal_message);
        ExitProcess(125);
    }
}

// ---- Service thread & VEH fault handoff ---------------------------------------------------------

static DWORD WINAPI win32_service_main(LPVOID arg) {
    Win32SnapshotLazyHost *host = (Win32SnapshotLazyHost *)arg;
    for (;;) {
        DWORD timeout = (host->background_fetch && snapshot_lazy_active(host->lazy)) ? 0u : INFINITE;
        DWORD wait = WaitForSingleObject(host->req_event, timeout);
        if (wait == WAIT_OBJECT_0) {
            if (host->req_stop) break;
            host->req_reply = snapshot_lazy_fault(host->lazy, host->req_addr);
            SetEvent(host->ack_event);
            continue;
        }
        if (wait == WAIT_TIMEOUT && host->background_fetch && snapshot_lazy_active(host->lazy)) {
            int step = snapshot_lazy_step(host->lazy);
            if (step <= 0) host->background_fetch = 0;
            continue;
        }
        break;
    }
    return 0;
}

int win32_snapshot_lazy_host_init(Win32SnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops) {
    if (!host || !memory || !ops) return -LINUX_EINVAL;
    memset(host, 0, sizeof(*host));
    host->memory = memory;
    host->fatal_exit = 1;
    InitializeSRWLock(&host->lock);
    InitializeConditionVariable(&host->cond);
    InitializeCriticalSection(&host->fault_cs);
    host->req_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    host->ack_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!host->req_event || !host->ack_event) {
        win32_snapshot_lazy_host_destroy(host);
        return -LINUX_ENOMEM;
    }

    memset(ops, 0, sizeof(*ops));
    ops->lock = win32_lazy_lock;
    ops->unlock = win32_lazy_unlock;
    ops->wait = win32_lazy_wait;
    ops->wake = win32_lazy_wake;
    ops->arm = win32_lazy_arm;
    ops->fill = win32_lazy_fill;
    ops->unarm = win32_lazy_unarm;
    ops->fatal = win32_lazy_fatal;
    return 0;
}

int win32_snapshot_lazy_start(Win32SnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch) {
    if (!host || !lazy) return -LINUX_EINVAL;
    if (host->service_running) return 0;
    host->lazy = lazy;
    host->req_stop = 0;
    host->background_fetch = background_fetch ? 1 : 0;
    host->service_thread = CreateThread(NULL, 0, win32_service_main, host, 0, NULL);
    if (!host->service_thread) return -LINUX_EAGAIN;
    host->service_running = 1;
    return 0;
}

void win32_snapshot_lazy_stop(Win32SnapshotLazyHost *host) {
    if (!host || !host->service_running) return;
    if (host->lazy) snapshot_lazy_stop(host->lazy);
    EnterCriticalSection(&host->fault_cs);
    host->req_stop = 1;
    SetEvent(host->req_event);
    LeaveCriticalSection(&host->fault_cs);
    WaitForSingleObject(host->service_thread, INFINITE);
    CloseHandle(host->service_thread);
    host->service_thread = NULL;
    host->service_running = 0;
}

void win32_snapshot_lazy_host_destroy(Win32SnapshotLazyHost *host) {
    if (!host) return;
    win32_snapshot_lazy_stop(host);
    if (host->req_event) CloseHandle(host->req_event);
    if (host->ack_event) CloseHandle(host->ack_event);
    host->req_event = host->ack_event = NULL;
    DeleteCriticalSection(&host->fault_cs);
}

int win32_snapshot_lazy_fault(Win32SnapshotLazyHost *host, uint64_t fault_addr) {
    if (!host || !host->lazy || !snapshot_lazy_active(host->lazy)) return 0;
    if (!host->service_running) return snapshot_lazy_fault(host->lazy, fault_addr);
    EnterCriticalSection(&host->fault_cs);
    host->req_addr = fault_addr;
    host->req_stop = 0;
    SetEvent(host->req_event);
    WaitForSingleObject(host->ack_event, INFINITE);
    int reply = host->req_reply;
    LeaveCriticalSection(&host->fault_cs);
    return reply;
}
