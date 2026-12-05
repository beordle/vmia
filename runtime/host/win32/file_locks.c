// Linux advisory file locks on Windows files, kept in tables that processes share (file_locks.h).

#include "file_locks.h"
#include "threads.h"
#include "../../core/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <limits.h>
#include <stdlib.h>
#include <wchar.h>

enum { TABLE_MAGIC = 0x324b434c, NAME_CHARS = 96 }; // "LCK2": inclusive lock ends

// A file's table, as every process that maps it sees it. Only a thread that owns the table's
// mutex reads or writes it.
typedef struct {
    uint32_t magic; // 0 in a table just made
    uint32_t count;
    uint32_t waiters; // threads (of any process) waiting for a change, which releases the semaphore as often
    uint32_t reserved;
    KernelLockRecord records[WINDOWS_FILE_LOCK_RECORDS];
} Table;

struct WindowsLockTable {
    HANDLE mapping, mutex, wake;
    Table *shared;
    KernelFileId file;
};

// The process as an owner: its id, and its handle to its owner's event, made at its first lock.
static struct {
    INIT_ONCE once;
    uint64_t id;
    volatile LONG64 descriptions; // ids given to descriptions so far
    HANDLE hold;
} self = {.once = INIT_ONCE_STATIC_INIT};

// Guards the lazy parts of every WindowsFileLocks of the process.
static SRWLOCK setup = SRWLOCK_INIT;

static uint64_t mix(uint64_t value) {
    value += 0x9e3779b97f4a7c15u;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9u;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebu;
    return value ^ (value >> 31);
}

static void hold_name(uint64_t owner, wchar_t name[NAME_CHARS]) {
    swprintf(name, NAME_CHARS, L"Local\\elfrun-lock-owner-%016llx", (unsigned long long)owner);
}

// A handle to the event of `owner`, made when no process holds one; NULL on failure.
static HANDLE hold_owner(uint64_t owner) {
    wchar_t name[NAME_CHARS];
    hold_name(owner, name);
    return CreateEventW(NULL, TRUE, FALSE, name);
}

// Whether some process still holds `owner`'s event. When that cannot be told, it does.
static int owner_alive(uint64_t owner) {
    wchar_t name[NAME_CHARS];
    hold_name(owner, name);
    HANDLE event = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (event) {
        CloseHandle(event);
        return 1;
    }
    return GetLastError() != ERROR_FILE_NOT_FOUND;
}

// The process's id is made from its pid and creation time, which together no other process has
// had; the descriptions' ids count up from it.
static BOOL CALLBACK init_self(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once, (void)parameter, (void)context;
    FILETIME created = {0}, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    uint64_t time = (uint64_t)created.dwHighDateTime << 32 | created.dwLowDateTime;
    self.id = mix(mix(time) ^ GetCurrentProcessId()) | 1;
    self.hold = hold_owner(self.id);
    return TRUE;
}

static int ensure_self(void) {
    InitOnceExecuteOnce(&self.once, init_self, NULL, NULL);
    return self.hold ? 0 : -LINUX_ENOLCK;
}

// Gives the description its id and event, if it has none yet. Called with `setup` held.
static int ensure_description(WindowsFileLocks *locks) {
    int error = ensure_self();
    if (error) return error;
    if (!locks->description) locks->description = self.id + (uint64_t)InterlockedIncrement64(&self.descriptions);
    if (!locks->hold && !(locks->hold = hold_owner(locks->description))) return -LINUX_ENOLCK;
    return 0;
}

// ---- Tables -------------------------------------------------------------------------------------

// Takes the table's mutex. A thread that ended holding it may have left a change half made: what
// cannot be a lock goes.
static int enter(WindowsLockTable *table) {
    DWORD waited = WaitForSingleObject(table->mutex, INFINITE);
    if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return -LINUX_ENOLCK;
    Table *shared = table->shared;
    if (shared->magic && shared->magic != TABLE_MAGIC) {
        ReleaseMutex(table->mutex);
        return -LINUX_ENOLCK;
    }
    if (waited == WAIT_ABANDONED) {
        size_t count = shared->count <= WINDOWS_FILE_LOCK_RECORDS ? shared->count : WINDOWS_FILE_LOCK_RECORDS, kept = 0;
        for (size_t index = 0; index < count; ++index) {
            const KernelLockRecord *lock = &shared->records[index];
            if (lock->start >= 0 && lock->start <= lock->end && lock->kind <= KERNEL_LOCK_FLOCK)
                shared->records[kept++] = *lock;
        }
        shared->count = (uint32_t)kept;
    }
    return 0;
}

// Lets the table go, after waking its waiters when it changed.
static void leave(WindowsLockTable *table, int changed) {
    Table *shared = table->shared;
    if (changed && shared->waiters) {
        ReleaseSemaphore(table->wake, (LONG)shared->waiters, NULL);
        shared->waiters = 0;
    }
    ReleaseMutex(table->mutex);
}

static void detach(WindowsLockTable *table) {
    if (table->shared) UnmapViewOfFile(table->shared);
    if (table->mapping) CloseHandle(table->mapping);
    if (table->mutex) CloseHandle(table->mutex);
    if (table->wake) CloseHandle(table->wake);
    free(table);
}

// Maps the table of the file `handle`, made empty by the first process that asks.
static int attach(HANDLE handle, WindowsLockTable **out) {
    BY_HANDLE_FILE_INFORMATION identity;
    if (!GetFileInformationByHandle(handle, &identity)) return -LINUX_EBADF;
    uint64_t index = (uint64_t)identity.nFileIndexHigh << 32 | identity.nFileIndexLow;
    WindowsLockTable *table = calloc(1, sizeof(*table));
    if (!table) return -LINUX_ENOMEM;
    table->file = (KernelFileId){identity.dwVolumeSerialNumber, index};
    wchar_t name[NAME_CHARS];
    int length = swprintf(name, NAME_CHARS, L"Local\\elfrun-locks-%08lx-%016llx", identity.dwVolumeSerialNumber,
                          (unsigned long long)index);
    wcscpy(name + length, L"-mutex");
    table->mutex = CreateMutexW(NULL, FALSE, name);
    wcscpy(name + length, L"-wake");
    table->wake = CreateSemaphoreW(NULL, 0, LONG_MAX, name);
    name[length] = 0;
    table->mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(Table), name);
    if (table->mapping) table->shared = MapViewOfFile(table->mapping, FILE_MAP_WRITE, 0, 0, sizeof(Table));
    int error = table->mutex && table->wake && table->shared ? enter(table) : -LINUX_ENOLCK;
    if (!error) {
        if (!table->shared->magic) table->shared->magic = TABLE_MAGIC;
        leave(table, 0);
    }
    if (error) {
        detach(table);
        return error;
    }
    *out = table;
    return 0;
}

// Drops the locks of every owner that is gone. Returns whether any went.
static int drop_departed(Table *shared, size_t *count) {
    int dropped = 0;
    for (size_t index = 0; index < *count;) {
        const KernelLockRecord *lock = &shared->records[index];
        if (owner_alive(lock->owner)) {
            ++index;
            continue;
        }
        kernel_lock_set_drop(shared->records, count, lock->kind == KERNEL_LOCK_POSIX, lock->owner);
        dropped = 1;
        index = 0; // the records moved
    }
    return dropped;
}

// Sleeps until the table may have changed for a request that `conflict` is in the way of: 0, or
// -LINUX_EINTR.
static int wait_for_change(WindowsLockTable *table, const KernelLockRecord *conflict, const KernelBlockHooks *block) {
    HANDLE objects[2] = {table->wake, NULL};
    unsigned count = 1;
    if (conflict->kind == KERNEL_LOCK_POSIX && conflict->pid > 0 &&
        (objects[1] = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)conflict->pid)))
        count = 2;
    if (block && block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
    int waited = windows_wait_interruptible(objects, count, WINDOWS_FILE_LOCK_RECHECK_MS);
    if (block && block->lock_after_sleep) block->lock_after_sleep(block->ctx);
    if (count == 2) CloseHandle(objects[1]);
    return waited == -LINUX_EINTR ? waited : 0;
}

// ---- Requests -----------------------------------------------------------------------------------

// Makes ready what a request of `kind` needs: the process's or the description's event, and the
// file's table.
static int prepare(HANDLE handle, WindowsFileLocks *locks, KernelLockKind kind) {
    AcquireSRWLockExclusive(&setup);
    int error = kind == KERNEL_LOCK_POSIX ? ensure_self() : ensure_description(locks);
    if (!error && !locks->table) error = attach(handle, &locks->table);
    ReleaseSRWLockExclusive(&setup);
    return error;
}

int windows_file_lock(void *handle, WindowsFileLocks *locks, KernelLockKind kind, KernelLockMode mode, int type,
                      int64_t start, int64_t end, KernelLockRecord *conflict, const KernelBlockHooks *block) {
    int error = prepare(handle, locks, kind);
    if (error) return error;
    WindowsLockTable *table = locks->table;
    KernelLockRecord request = {
        .file = table->file, .owner = kind == KERNEL_LOCK_POSIX ? self.id : locks->description, .start = start,
        .end = end, .pid = kind == KERNEL_LOCK_POSIX ? (int32_t)GetCurrentProcessId() : -1, .kind = (uint8_t)kind};
    for (;;) {
        if ((error = enter(table))) return error;
        Table *shared = table->shared;
        size_t count = shared->count;
        KernelLockRecord found;
        int changed = 0, result;
        for (;;) {
            int moved;
            result = kernel_lock_set_try(shared->records, &count, WINDOWS_FILE_LOCK_RECORDS, mode, type, &request,
                                         &found, &moved);
            changed |= moved;
            // A lock whose owner is gone is in nobody's way: it goes, and the request looks again.
            if (result == -LINUX_EAGAIN && !owner_alive(found.owner)) {
                kernel_lock_set_drop(shared->records, &count, found.kind == KERNEL_LOCK_POSIX, found.owner);
                changed = 1;
                continue;
            }
            if (result == -LINUX_ENOLCK && drop_departed(shared, &count)) {
                changed = 1;
                continue;
            }
            break;
        }
        shared->count = (uint32_t)count;
        int waits = result == -LINUX_EAGAIN && mode == KERNEL_LOCK_WAIT;
        if (waits) ++shared->waiters;
        leave(table, changed);
        if (mode == KERNEL_LOCK_TEST && result == -LINUX_EAGAIN) {
            *conflict = found;
            return 1;
        }
        if (!waits) return result;
        if ((error = wait_for_change(table, &found, block))) return error;
    }
}

void windows_file_locks_close(WindowsFileLocks *locks) {
    WindowsLockTable *table = locks->table;
    if (table && !enter(table)) {
        Table *shared = table->shared;
        size_t count = shared->count;
        int changed = kernel_lock_set_drop(shared->records, &count, 1, self.id);
        if (locks->hold) {
            CloseHandle(locks->hold);
            locks->hold = NULL;
            if (!owner_alive(locks->description))
                changed |= kernel_lock_set_drop(shared->records, &count, 0, locks->description);
        }
        shared->count = (uint32_t)count;
        leave(table, changed);
    }
    if (table) detach(table);
    if (locks->hold) CloseHandle(locks->hold);
    *locks = (WindowsFileLocks){0};
}

uint64_t windows_file_locks_share(WindowsFileLocks *locks) {
    AcquireSRWLockExclusive(&setup);
    int error = ensure_description(locks);
    ReleaseSRWLockExclusive(&setup);
    return error ? 0 : locks->description;
}

void windows_file_locks_adopt(WindowsFileLocks *locks, uint64_t description) {
    *locks = (WindowsFileLocks){.description = description, .hold = hold_owner(description)};
}
