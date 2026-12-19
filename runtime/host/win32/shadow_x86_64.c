// The x86-64 Windows worker: the shadow engine (engine/shadow/x86_64.h) on Windows, as the engine of
// the Windows worker (host/win32/guest.h), which does everything else.
#include "guest.h"
#include "core/instance/launch.h"
#include "memory.h"
#include "window_memory.h"
#include "win_hal.h"
#include "abi/x86_64/context.h"
#include "host/win32/errno_map.h"
#include "../../engine/shadow/gdb_rsp.h"
#include "arch/x86_64/insn_isa.h"
#include "core/task/image.h"
#include "core/task/vdso.h"
#include "core/host_sync.h"
#include "core/task/clock.h"
#include "core/mm/mm.h"
#include "core/event/kernel_lock.h"
#include "snapshot_lazy.h"
#include "core/util/debug_options.h"
#include "engine/shadow/x86_64.h"

#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DISPATCH_STACK_BYTES = 1 << 16 };

// A guest thread's state in the engine, and the thread it is of.
struct WindowsEngineThread {
    _Alignas(16) X86ThreadState shadow;
    WindowsThread *owner;
};

// The engine of one guest address space, and the process it serves: the context of its X86ShadowHost.
// The engines of processes that ended are kept, closed, for the next process to take (space_open).
struct WindowsEngineSpace {
    X86ShadowSpace *shadow;
    KernelProcess *process; // NULL while closed
    int closing; // its process ended: no new pass uses it (use_engine)
    unsigned using; // passes of the diverter and fault handlers in it (space_close waits for them)
    int closed; // x86_shadow_close is done: space_open may hand it out
    struct WindowsEngineSpace *next;
};

static struct {
    // The engine's instruction policy (configure), which shows the guest the CPU and holds it to
    // its instruction set.
    X86InsnPolicy policy;
    // The engines this host process opened, in the order it did (the diverter and the exception
    // handler walk them; a new one goes at the end, which they read without the lock), and the lock
    // under which a closed one is handed out again.
    WindowsEngineSpace *engines;
    SRWLOCK engines_lock;
    // The instance the root shares translations in, and how (shared_banks).
    WindowsInstance *instance;
    WindowsGuestShare share;
} x86 = {.engines_lock = SRWLOCK_INIT};

// The kernel task whose system calls the engine may answer itself (X86ThreadState.task): none while
// every call is traced (windows_guest_syscall).
static KernelTask *engine_task(WindowsEngineThread *thread) {
    return windows_guest_tracing() ? NULL : &thread->owner->guest.task;
}

// The Win32 side of the shadow engine (engine/shadow/x86_64.h). The TEB is the thread block.
//
// A code bank is a section of the paging file mapped twice, never writable and executable at
// once: where the CPU runs it, its code read-execute and its cells read-write, and elsewhere,
// read-write and never executable, where the engine writes code (shadow_writable_code). The
// section is reserved only (SEC_RESERVE); the engine commits the parts it uses
// (shadow_commit_code), and only those count against the commit limit. A fork starts a new
// process with an engine of its own (host/win32/fork.c), so a bank is only ever this process's.
enum { MAX_CODE_BANKS = 1024 };

static struct {
    SRWLOCK lock;
    struct {
        unsigned char *exec, *write;
        size_t size;
    } list[MAX_CODE_BANKS];
    size_t count;
} code_banks = {.lock = SRWLOCK_INIT};

static void *shadow_allocate_code(uintptr_t address, size_t size) {
    // Code banks never go in the arena, which holds guest memory only (core/mm/mm.h): a bank there
    // would move what the layout puts after it, as on Linux, where they stay out of the guest's
    // window (host/linux/shadow_x86_64.c). Away from the guest's code, a translation reaches guest memory
    // through registers, not RIP-relative operands (arch/x86_64/shadow_emit.c), and its bank can go
    // anywhere.
    if (address && address + size > MM_ARENA && address < MM_ARENA_END) return NULL;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                        (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    if (!section) return NULL;
    unsigned char *exec = MapViewOfFileEx(section, FILE_MAP_WRITE | FILE_MAP_EXECUTE, 0, 0, size, (void *)address);
    unsigned char *write = exec ? MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, size, NULL) : NULL;
    CloseHandle(section); // the views keep it
    AcquireSRWLockExclusive(&code_banks.lock);
    // The slot of a released bank (size 0), or a new one.
    size_t index = 0;
    while (index < code_banks.count && code_banks.list[index].size) ++index;
    int listed = write && index < MAX_CODE_BANKS;
    if (listed) {
        code_banks.list[index].exec = exec;
        code_banks.list[index].write = write;
        __atomic_store_n(&code_banks.list[index].size, size, __ATOMIC_RELEASE);
        if (index == code_banks.count) __atomic_store_n(&code_banks.count, index + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&code_banks.lock);
    if (listed) return exec;
    if (write) UnmapViewOfFile(write);
    if (exec) UnmapViewOfFile(exec);
    return NULL;
}

// The bank holding `address`, by its index, or -1. The engine calls its host under its lock, so
// no bank comes or goes meanwhile.
static long code_bank_of(const void *address) {
    size_t count = __atomic_load_n(&code_banks.count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < count; ++i) {
        size_t size = __atomic_load_n(&code_banks.list[i].size, __ATOMIC_ACQUIRE); // 0: released
        if ((uintptr_t)address - (uintptr_t)code_banks.list[i].exec < size) return (long)i;
    }
    return -1;
}

static int shadow_commit_code(void *address, size_t size, int cells) {
    if (cells) return VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) == address ? 0 : -1;
    long index = code_bank_of(address);
    if (index < 0) return -1;
    unsigned char *write = code_banks.list[index].write + ((unsigned char *)address - code_banks.list[index].exec);
    return VirtualAlloc(address, size, MEM_COMMIT, PAGE_EXECUTE_READ) == address &&
                   VirtualAlloc(write, size, MEM_COMMIT, PAGE_READWRITE) == write
               ? 0
               : -1;
}

static unsigned char *shared_code(const void *address);

static unsigned char *shadow_writable_code(void *address, size_t size) {
    (void)size;
    unsigned char *shared_view = shared_code(address);
    if (shared_view) return shared_view;
    long index = code_bank_of(address);
    if (index < 0) ExitProcess(125);
    return code_banks.list[index].write + ((unsigned char *)address - code_banks.list[index].exec);
}

// A bank's slot stays, empty, for the next bank (shadow_allocate_code).
static void shadow_release_code(void *address, size_t size) {
    (void)size;
    long index = code_bank_of(address);
    if (index < 0) return;
    UnmapViewOfFile(code_banks.list[index].write);
    UnmapViewOfFile(address);
    __atomic_store_n(&code_banks.list[index].size, 0, __ATOMIC_RELEASE);
}


// ---- Shared banks (engine/shadow/x86_64.h, X86SharedBanks; refactor/27-shared-translations.md) ----
//
// The instance's processes share translations of code that is the same in all of them, in banks
// at the same address in each. Windows has no fork that copies them, so they are sections the
// instance's broker holds (Instance.hold_handle), which the instance's first worker makes
// (shared_create) and records, with their address, in the instance's memory (KernelCodeShare.host);
// every later worker, a fork child or an execve's new worker, fetches its own handles of them
// (Instance.fetch_handle) and maps them there as it starts its engine (shared_join), before it has
// any bank of its own. A worker that finds the address taken, or cannot map them, shares nothing
// and translates as before. Each bank, from its address:
//
// - its header: a section of the process's own, mapped twice as a bank of its own is (code_banks);
// - its code: a view of the instance's code section, read-execute, and the process's one writable
//   view of all of it elsewhere, where the engine writes code and links;
// - its cells: a copy-on-write view of the instance's template section, whose pages the engine
//   fills as it hands them out (shared_cells_template); reset_cells maps it anew.
//
// Both sections are reserved only (SEC_RESERVE); a page is committed once, by the process that
// hands it out (shared_prepare_code, shared_cells_template), and then every view sees it, as
// commit is the section's. The banks go at the end of the arena, where shadow_allocate_code puts
// a process's own banks for the code of the guest's libraries and interpreter, which the arena
// fills from its end: within reach of their code (a RIP-relative operand keeps its disp32) and of
// the process's own banks. The program image at MM_ARENA_PROGRAMS is out of reach of any bank, as
// on Linux: the arena holds guest memory only.

// Fewer banks than Linux's: Windows charges a copy-on-write view's commit for all of it as it is
// mapped (each page may become the process's own), X86_SHARED_CELL_BYTES a bank in each process
// that shares. SHARED_PLACES: where shared_create tries, every bank's size from the arena's end.
enum { SHARED_BANKS = 4, SHARED_PLACES = 64, SHARED_READY = 1 };

// What the instance's first worker records in KernelCodeShare.host, under its lock word.
typedef struct {
    uint64_t state; // SHARED_READY once the rest is set
    uint64_t base, count, token;
    int64_t code, cells; // the broker's holds of the code section and of the cells' template
} SharedRecord;
_Static_assert(sizeof(SharedRecord) <= sizeof(((KernelCodeShare *)0)->host), "the host's record of the banks");

typedef struct {
    unsigned char *base; // NULL: the process shares nothing
    size_t count;
    // The code's section only while the views are made (shared_map); the template's for good
    // (shared_reset_cells maps its views anew).
    HANDLE code_section, cells_section;
    unsigned char *code, *cells; // the writable views of the code and of the template
    unsigned char cells_gone[SHARED_BANKS]; // shared_reset_cells
    KernelCodeShare *area;
    X86SharedBanks banks;
} SharedBanks;

static SharedBanks shared;

// The writable view of shared code at `address`, NULL when it is not a shared bank's code.
static unsigned char *shared_code(const void *address) {
    size_t offset = (uintptr_t)address - (uintptr_t)shared.base;
    if (!shared.base || offset >= shared.count * X86_SHARED_BANK_BYTES) return NULL;
    size_t in_bank = offset % X86_SHARED_BANK_BYTES;
    return in_bank >= X86_SHARED_HEADER_BYTES && in_bank < X86_SHARED_CODE_END ? shared.code + offset : NULL;
}

static unsigned char *shared_cells_template(uintptr_t address, size_t size) {
    unsigned char *at = shared.cells + (address - (uintptr_t)shared.base);
    return VirtualAlloc(at, size, MEM_COMMIT, PAGE_READWRITE) == at ? at : NULL;
}

static int shared_prepare_code(uintptr_t address, size_t size) {
    unsigned char *write = shared.code + (address - (uintptr_t)shared.base);
    return VirtualAlloc(write, size, MEM_COMMIT, PAGE_READWRITE) == write &&
                   VirtualAlloc((void *)address, size, MEM_COMMIT, PAGE_EXECUTE_READ) == (void *)address
               ? 0
               : -1;
}

// Maps [at, at + size) of `section` from `offset` with `protection` (`access` without placeholders)
// at `at`, which is a placeholder of its own (with them) or free. 0, or -1.
static int shared_view(HANDLE section, unsigned char *at, uint64_t offset, size_t size, DWORD protection, DWORD access) {
    const WindowsPlaceholders *api = windows_placeholders();
    void *mapped = api ? api->map(section, GetCurrentProcess(), at, offset, size, MEM_REPLACE_PLACEHOLDER, protection,
                                  NULL, 0)
                       : MapViewOfFileEx(section, access, (DWORD)(offset >> 32), (DWORD)offset, size, at);
    if (mapped == at) return 0;
    if (mapped) UnmapViewOfFile(mapped);
    return -1;
}

// The cells of a shared bank, its template's again: its copy-on-write view mapped anew, which
// drops the pages the process wrote. A view of the same elsewhere first takes the commit the new
// one needs (a copy-on-write view is charged in full as it is mapped): without it, the old view
// stays. The new one may still not come (without placeholders another thread may have taken the
// address meanwhile, or the commit went to another process): the bank then has no cells, which
// the engine touches no more, and is never reset again (shared.cells_gone).
static int shared_reset_cells(uintptr_t address, size_t size) {
    const WindowsPlaceholders *api = windows_placeholders();
    unsigned char *at = (unsigned char *)address;
    uint64_t offset = address - (uintptr_t)shared.base;
    size_t bank = (size_t)(offset / X86_SHARED_BANK_BYTES);
    if (shared.cells_gone[bank]) return -1;
    void *trial = MapViewOfFileEx(shared.cells_section, FILE_MAP_COPY, (DWORD)(offset >> 32), (DWORD)offset, size, NULL);
    if (!trial) return -1;
    UnmapViewOfFile(trial);
    if (api) api->unmap(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER);
    else UnmapViewOfFile(at);
    if (!shared_view(shared.cells_section, at, offset, size, PAGE_WRITECOPY, FILE_MAP_COPY)) return 0;
    shared.cells_gone[bank] = 1;
    return -1;
}

// Which pages a process wrote is not asked of the host here: the engine reads them all.
static int shared_written_cells(uintptr_t address, size_t pages, unsigned char *written) {
    (void)address, (void)pages, (void)written;
    return -1;
}

static void shared_lock(void) { kernel_ptable_lock_word(&x86.instance->local.processes, &shared.area->lock); }
static int shared_try_lock(void) { return kernel_ptable_try_lock_word(&x86.instance->local.processes, &shared.area->lock); }
static void shared_unlock(void) { kernel_ptable_unlock_word(&shared.area->lock); }

// Lists a shared bank's header, a section of the process's own of X86_SHARED_HEADER_BYTES mapped at
// `at`, as a bank of the process's own (code_banks), which the engine commits and writes as one.
// Its slot of the list stays taken while the process lives, as a bank's does: the banks are never
// unmapped once the engine has them (shared_unmap empties the slots of banks that never got there).
static int shared_header(unsigned char *at) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE, 0,
                                        X86_SHARED_HEADER_BYTES, NULL);
    if (!section) return -1;
    int error = shared_view(section, at, 0, X86_SHARED_HEADER_BYTES, PAGE_EXECUTE_READWRITE,
                            FILE_MAP_WRITE | FILE_MAP_EXECUTE);
    unsigned char *write = error ? NULL : MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, X86_SHARED_HEADER_BYTES, NULL);
    CloseHandle(section); // the views keep it
    AcquireSRWLockExclusive(&code_banks.lock);
    size_t index = code_banks.count;
    int listed = write && index < MAX_CODE_BANKS;
    if (listed) {
        code_banks.list[index].exec = at;
        code_banks.list[index].write = write;
        __atomic_store_n(&code_banks.list[index].size, (size_t)X86_SHARED_HEADER_BYTES, __ATOMIC_RELEASE);
        __atomic_store_n(&code_banks.count, index + 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&code_banks.lock);
    if (listed) return 0;
    if (write) UnmapViewOfFile(write);
    if (!error) UnmapViewOfFile(at);
    return -1;
}

// Gives back what shared_map mapped of the banks at `base` and the address space under them.
static void shared_unmap(unsigned char *base, size_t size) {
    const WindowsPlaceholders *api = windows_placeholders();
    MEMORY_BASIC_INFORMATION run;
    for (unsigned char *at = base; at < base + size; at += run.RegionSize) {
        if (!VirtualQuery(at, &run, sizeof(run))) break;
        if (run.Type == MEM_MAPPED) {
            // A header's: off the list of the process's banks (it is the last ones added).
            for (size_t i = 0; i < code_banks.count; ++i)
                if (code_banks.list[i].exec == at && code_banks.list[i].size) {
                    UnmapViewOfFile(code_banks.list[i].write);
                    __atomic_store_n(&code_banks.list[i].size, 0, __ATOMIC_RELEASE);
                }
            if (api) api->unmap(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER);
            else UnmapViewOfFile(at);
        }
    }
    if (api)
        for (unsigned char *at = base; at < base + size; at += run.RegionSize) {
            if (!VirtualQuery(at, &run, sizeof(run))) break;
            if (run.State == MEM_RESERVE) VirtualFree(at, 0, MEM_RELEASE);
        }
}

// Maps the banks the sections hold at `base` (shared.code_section, shared.cells_section), with the
// writable views: 0, or -1 with nothing left mapped (the address is taken, or the host has no
// memory for the views).
static int shared_map(unsigned char *base, size_t count) {
    const WindowsPlaceholders *api = windows_placeholders();
    size_t size = count * X86_SHARED_BANK_BYTES;
    if (api) {
        if (!api->reserve(NULL, base, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0)) return -1;
    } else {
        MEMORY_BASIC_INFORMATION run;
        if (!VirtualQuery(base, &run, sizeof(run)) || run.State != MEM_FREE ||
            (uintptr_t)run.BaseAddress + run.RegionSize < (uintptr_t)base + size)
            return -1;
    }
    int error = 0;
    for (size_t i = 0; i < count && !error; ++i) {
        unsigned char *bank = base + i * X86_SHARED_BANK_BYTES;
        size_t offset = i * X86_SHARED_BANK_BYTES, cells = X86_SHARED_BANK_BYTES - X86_SHARED_CELL_BYTES;
        // Each part of the bank a placeholder of its own: header, code, the gap (which stays one), cells.
        if (api)
            error = !VirtualFree(bank, X86_SHARED_HEADER_BYTES, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    !VirtualFree(bank + X86_SHARED_HEADER_BYTES, X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    !VirtualFree(bank + X86_SHARED_CODE_END, cells - X86_SHARED_CODE_END,
                                 MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
                    (i + 1 < count &&
                     !VirtualFree(bank + cells, X86_SHARED_CELL_BYTES, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
        if (!error) error = shared_header(bank);
        if (!error)
            error = shared_view(shared.code_section, bank + X86_SHARED_HEADER_BYTES, offset + X86_SHARED_HEADER_BYTES,
                                X86_SHARED_CODE_END - X86_SHARED_HEADER_BYTES, PAGE_EXECUTE_READ,
                                FILE_MAP_READ | FILE_MAP_EXECUTE);
        if (!error)
            error = shared_view(shared.cells_section, bank + cells, offset + cells, X86_SHARED_CELL_BYTES, PAGE_WRITECOPY,
                                FILE_MAP_COPY);
    }
    shared.code = error ? NULL : MapViewOfFileEx(shared.code_section, FILE_MAP_WRITE, 0, 0, size, NULL);
    shared.cells = shared.code ? MapViewOfFileEx(shared.cells_section, FILE_MAP_WRITE, 0, 0, size, NULL) : NULL;
    if (shared.cells) {
        shared.base = base;
        shared.count = count;
        return 0;
    }
    if (shared.code) UnmapViewOfFile(shared.code);
    shared.code = NULL;
    shared_unmap(base, size);
    return -1;
}

// The index of the instance's translations (KernelCodeShareArea), which the instance's memory holds
// reserved (host/win32/broker.c): committed, in the process's view of it, by each process that
// shares, as pipe buffers are (Instance.commit_reserved). Committing pages another process committed
// keeps what they hold.
static int shared_commit_index(void) {
    KernelCodeShareArea *index = &x86.instance->local.shared->code_share_area;
    return VirtualAlloc(index, sizeof(*index), MEM_COMMIT, PAGE_READWRITE) != NULL; // from the page it starts on
}

// The instance's first worker: makes the banks' sections, maps them at the first free place from
// the arena's end, and records them for the instance's later workers, whose broker holds them.
// --debug shadow-no-share: none, and no process of the instance shares.
static void shared_create(void) {
    Instance *instance = &x86.instance->local.instance;
    KernelCodeShare *area = &x86.instance->local.shared->code_share;
    if (debug_option("shadow-no-share") || !instance->hold_handle) return;
    if (!shared_commit_index()) return;
    size_t size = SHARED_BANKS * (size_t)X86_SHARED_BANK_BYTES;
    shared.code_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                             (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    shared.cells_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE,
                                              (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    SharedRecord record = {.count = SHARED_BANKS};
    int error = !shared.code_section || !shared.cells_section || host_random_bytes(&record.token, sizeof(record.token));
    for (size_t place = 0; !error && place < SHARED_PLACES && !shared.base; ++place)
        shared_map((unsigned char *)(uintptr_t)(MM_ARENA_END + place * X86_SHARED_BANK_BYTES), SHARED_BANKS);
    if (!error && shared.base) {
        error = instance->hold_handle(instance, (int64_t)(uintptr_t)shared.code_section, &record.code);
        if (!error && (error = instance->hold_handle(instance, (int64_t)(uintptr_t)shared.cells_section, &record.cells)))
            instance->release_handle(instance, record.code);
        record.base = (uint64_t)(uintptr_t)shared.base;
        record.state = SHARED_READY;
    }
    if (error || !shared.base) {
        if (shared.base) {
            UnmapViewOfFile(shared.code);
            UnmapViewOfFile(shared.cells);
            shared_unmap(shared.base, size);
        }
        if (shared.code_section) CloseHandle(shared.code_section);
        if (shared.cells_section) CloseHandle(shared.cells_section);
        shared = (SharedBanks){0};
        return;
    }
    kernel_ptable_lock_word(&x86.instance->local.processes, &area->lock);
    memcpy(area->host, &record, sizeof(record));
    kernel_ptable_unlock_word(&area->lock);
    CloseHandle(shared.code_section); // the views and the broker's hold keep it
    shared.code_section = NULL;
    shared.area = area;
}

// A later worker of the instance (a fork child, an execve's new worker): maps the banks the first
// one recorded, where it did, with handles of its own from the broker.
static void shared_join(void) {
    Instance *instance = &x86.instance->local.instance;
    KernelCodeShare *area = &x86.instance->local.shared->code_share;
    SharedRecord record;
    kernel_ptable_lock_word(&x86.instance->local.processes, &area->lock);
    memcpy(&record, area->host, sizeof(record));
    kernel_ptable_unlock_word(&area->lock);
    int64_t code, cells;
    if (!instance->fetch_handle || record.state != SHARED_READY || record.count > SHARED_BANKS ||
        !shared_commit_index() || instance->fetch_handle(instance, record.code, 0, &code))
        return;
    if (instance->fetch_handle(instance, record.cells, 0, &cells)) {
        CloseHandle((HANDLE)(uintptr_t)code);
        return;
    }
    shared.code_section = (HANDLE)(uintptr_t)code;
    shared.cells_section = (HANDLE)(uintptr_t)cells;
    int error = shared_map((unsigned char *)(uintptr_t)record.base, (size_t)record.count);
    CloseHandle(shared.code_section); // the views keep it
    shared.code_section = NULL;
    if (error) {
        CloseHandle(shared.cells_section);
        shared.cells_section = NULL;
        return;
    }
    shared.area = area;
}

// The banks for the engine (start_engine): made by the instance's first worker, joined by its later
// ones. NULL for a process that does not share: a restored one (x86.share is none), whose memory
// may need their address, or where they could not be mapped.
static int shared_image_identity(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent) {
    KernelImageKey key;
    if (kernel_image_identity(&x86.instance->local.instance, slot, generation, &key, persistent)) return -1;
    const uint64_t words[7] = {key.dev, key.ino, key.size, (uint64_t)key.mtime_sec, (uint64_t)key.mtime_nsec,
                               (uint64_t)key.ctime_sec, (uint64_t)key.ctime_nsec};
    memcpy(identity, words, sizeof(words));
    return 0;
}

static const X86SharedBanks *shared_banks(void) {
    if (x86.share == WINDOWS_GUEST_SHARE_CREATE) shared_create();
    else if (x86.share == WINDOWS_GUEST_SHARE_JOIN) shared_join();
    if (!shared.base) return NULL;
    SharedRecord record;
    memcpy(&record, shared.area->host, sizeof(record));
    shared.banks = (X86SharedBanks){
        .base = (uintptr_t)shared.base, .count = shared.count, .token = record.token,
        .area = x86.instance->local.shared->code_share_area.bytes,
        .area_bytes = sizeof(x86.instance->local.shared->code_share_area.bytes),
        .lock = shared_lock, .try_lock = shared_try_lock, .unlock = shared_unlock,
        .cells_template = shared_cells_template, .reset_cells = shared_reset_cells,
        .prepare_code = shared_prepare_code, .written_cells = shared_written_cells,
        .image_identity = shared_image_identity,
    };
    return &shared.banks;
}

static void *shadow_allocate_tables(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

// Decommitted and committed again, the pages are zero when first touched.
static void shadow_clear_tables(void *address, size_t size) {
    if (!VirtualFree(address, size, MEM_DECOMMIT) || VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != address)
        ExitProcess(125);
}

// The process an engine serves (X86ShadowHost.context), while one runs in it.
static KernelProcess *engine_process(void *context) { return ((WindowsEngineSpace *)context)->process; }

static int shadow_protect_page(void *context, uint64_t page, int writable) {
    DWORD old;
    return VirtualProtect(guest_memory_data(engine_process(context)->memory, page), 4096,
                          writable ? PAGE_READWRITE : PAGE_READONLY, &old) ? 0 : -1;
}

// ---- A guest window (host/win32/window_memory.h, --debug window) ------------------------------------
//
// GS is the TEB, which Windows' own code needs, and no API sets an FS base: translated code of a
// linear window finds its base in TLS slots of the TEB instead (X86ShadowHost.window_slot), which
// every thread that runs guest code sets first, to the base of the window of the process it runs for
// (window_thread). Two variants (arch/x86_64/window.h, --debug window-variant): the code loads the
// base from its slot for each access (X86_WINDOW_SLOT), or keeps it in r15 and the guest's r15 in
// the next slot (X86_WINDOW_REG, the default). refactor/22-single-process.md, section 16, has the
// measurements behind them. Every guest process of the host process has a window of its own, of the
// same setting.

// The first of the window's slots (arch/x86_64/shadow_abi.h, X86_WINDOW_WORD_*): X86_WINDOW_WORDS next
// to each other, the base and the words translated code keeps borrowed registers in (and for the reg
// variant the guest's r15).
static DWORD window_tls = TLS_OUT_OF_INDEXES;
static int window_reg;

// `count` TLS slots of the TEB's own 64 (TlsSlots, at 0x1480; the expansion slots are not at a fixed
// place) next to each other, the first in window_tls. TlsAlloc hands out the lowest free slot: those
// it hands out past the ones others took are next to each other.
static const char *take_window_slots(unsigned count) {
    DWORD taken[64];
    unsigned n = 0;
    while (n < 64) {
        DWORD index = TlsAlloc();
        if (index == TLS_OUT_OF_INDEXES) break;
        taken[n++] = index;
        if (index >= 64) break;
        unsigned run = 1;
        while (run < count && run < n && taken[n - 1 - run] + run == index) ++run;
        if (run == count) {
            window_tls = taken[n - count];
            for (unsigned i = 0; i + count < n; ++i) TlsFree(taken[i]);
            return NULL;
        }
    }
    for (unsigned i = 0; i < n; ++i) TlsFree(taken[i]);
    return "no TLS slots of the TEB for the guest window";
}

// X86ShadowHost.window_slot: the slots' place in the TEB.
static int32_t window_slot(void) {
    return window_tls != TLS_OUT_OF_INDEXES ? (int32_t)(0x1480 + 8 * window_tls) : 0;
}

// The calling thread holds the base of `self`'s window in its slot before it runs guest code
// (`state` its thread state, whose window_words the engine reads borrowed registers from), and in
// the reg variant its guest r15 in the next slot.
static void window_thread(const KernelProcess *process, X86ThreadState *state) {
    const GuestWindow *window = process->memory->window;
    if (!window) return;
    TlsSetValue(window_tls, (void *)window->base);
    state->window_words = (uint64_t *)(void *)((unsigned char *)NtCurrentTeb() + window_slot());
}

// The engine translates guest code under the address space's lock, read side: the lock the
// dispatcher holds for writing while a system call changes the address space. A thread inside a
// system call whose class keeps the address space as it is (KERNEL_HELD_MEMORY, which `files`
// stands in for) takes nothing: a read lock of `mm` after `files` would be out of order. Whether
// it holds one does not change between a lock and its unlock.
static int shadow_holds_memory(void) {
    const KernelTask *task = kernel_current;
    return task && (task->locks_held & KERNEL_HELD_MEMORY);
}

// How many times the calling thread holds the read side of `mm` through the engine, which its
// KernelTask does not record: a fault while it does (the engine reading guest code it translates)
// takes it no more (touch_page), as a second read lock may wait for a writer that waits for the
// first.
static _Thread_local unsigned engine_holds_memory;

static void shadow_lock_memory(void *context) {
    if (shadow_holds_memory()) return;
    kernel_rwlock_read_lock(&engine_process(context)->locks.mm);
    ++engine_holds_memory;
}

static void shadow_unlock_memory(void *context) {
    if (shadow_holds_memory()) return;
    --engine_holds_memory;
    kernel_rwlock_read_unlock(&engine_process(context)->locks.mm);
}

// X86ShadowHost.try_lock_memory, for the diverter: the read side, if no thread holds or awaits the
// write side.
static int shadow_try_lock_memory(void *context) {
    if (shadow_holds_memory()) return 1;
    if (!TryAcquireSRWLockShared(&engine_process(context)->locks.mm)) return 0;
    ++engine_holds_memory;
    return 1;
}

// The engine cannot go on: the host process ends, whichever of its guest processes it was in, as on
// Linux (host/linux/shadow_x86_64.c).
static _Noreturn void shadow_fault(void *context, uint64_t guest_rip, X86ShadowFault fault) {
    (void)context, (void)guest_rip;
    // The exit statuses of the signals Linux would kill the process with.
    windows_guest_crash(fault == X86_SHADOW_FAULT_INTERNAL ? 125 : fault == X86_SHADOW_FAULT_ILLEGAL ? 132 : 139);
}

// ---- Faults, traps and kicks of guest threads --------------------------------------------------
//
// What Linux's host signals do on the Linux worker (host/linux/shadow_x86_64.c), a vectored exception handler
// does here. A write to a watched code page makes it writable again (x86_shadow_write_fault).
// An exception of translated code is the guest's, which the worker translates into the processor's exception
// (exception_of) for the engine to make the guest's signal of (x86_shadow_catch_exception). The
// engine then stops the thread at a safe point on its dispatch stack, where shadow_safe_point
// delivers the signal, as on Linux.
//
// Windows dispatches an exception on the stack the thread runs on, the guest's, below its RSP,
// where the worker has no say. Wine leaves the 128 bytes of the guest's red zone alone there
// (smoke.c's fault-redzone checks); Windows itself is not verified to, since its ABI has no red
// zone. The signal frame the kernel then builds for the guest's handler leaves it alone as Linux
// does (abi/x86_64). Nor can dispatch use another stack when that one is gone, so a guest that
// overflows its stack cannot take SIGSEGV on its alternate signal stack.
//
// Kicks use a flag checked on return from the dispatcher, and at the entries of blocks of code that
// changes. A thread in other translated code is diverted there (x86_shadow_divert_threads): the
// diverter, a host thread of its own, pauses it and has the engine unlink the block it is in.
// Single-step exceptions, Linux's way (x86_shadow_steer), would put a host frame below RSP even
// when a signal can be taken without a fault. That frame can overwrite a neighboring Go goroutine
// stack.

enum { RFLAGS_TF = 0x100 };

// The integer registers of a Windows CONTEXT (CONTEXT_CONTROL | CONTEXT_INTEGER), and back.
static void host_registers(GuestContext *regs, const CONTEXT *context) {
    *regs = (GuestContext){
        .r8 = context->R8, .r9 = context->R9, .r10 = context->R10, .r11 = context->R11,
        .r12 = context->R12, .r13 = context->R13, .r14 = context->R14, .r15 = context->R15,
        .rdi = context->Rdi, .rsi = context->Rsi, .rbp = context->Rbp, .rbx = context->Rbx,
        .rdx = context->Rdx, .rax = context->Rax, .rcx = context->Rcx, .rsp = context->Rsp,
        .rip = context->Rip, .rflags = context->EFlags,
    };
}

static void set_host_registers(CONTEXT *context, const GuestContext *regs) {
    context->R8 = regs->r8, context->R9 = regs->r9, context->R10 = regs->r10, context->R11 = regs->r11;
    context->R12 = regs->r12, context->R13 = regs->r13, context->R14 = regs->r14, context->R15 = regs->r15;
    context->Rdi = regs->rdi, context->Rsi = regs->rsi, context->Rbp = regs->rbp, context->Rbx = regs->rbx;
    context->Rdx = regs->rdx, context->Rax = regs->rax, context->Rcx = regs->rcx, context->Rsp = regs->rsp;
    context->Rip = regs->rip;
    context->EFlags = (DWORD)regs->rflags;
}

// The processor's exception a Windows exception record reports, and the PC the processor
// reports it at in *pc: the instruction's, or past it for a trap. 0 when it is none of the
// guest's.
static int exception_of(const EXCEPTION_RECORD *record, const CONTEXT *context, X86Exception *exception,
                        uint64_t *pc) {
    enum { FLOAT_INVALID = 0x01, FLOAT_DENORMAL = 0x02, FLOAT_DIVIDE = 0x04, FLOAT_OVERFLOW = 0x08,
           FLOAT_UNDERFLOW = 0x10, FLOAT_PRECISION = 0x20 };
    const ULONG_PTR *information = record->ExceptionInformation;
    *exception = (X86Exception){0};
    *pc = context->Rip;
    switch (record->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
        if (record->NumberParameters < 2) return 0;
        // A general-protection fault (a non-canonical address, a privileged instruction) is an
        // access violation at address ~0.
        if (information[1] == ~(ULONG_PTR)0) {
            exception->kind = X86_EXCEPTION_GENERAL_PROTECTION;
            return 1;
        }
        // information[0]: 0 a read, 1 a write, 8 an instruction fetch (DEP).
        *exception = (X86Exception){.kind = X86_EXCEPTION_PAGE_FAULT, .address = information[1],
                                    .unbacked = record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR,
                                    .write = information[0] == 1, .fetch = information[0] == 8};
        return 1;
    case EXCEPTION_PRIV_INSTRUCTION: exception->kind = X86_EXCEPTION_GENERAL_PROTECTION; return 1;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW: exception->kind = X86_EXCEPTION_DIVIDE; return 1;
    case EXCEPTION_ILLEGAL_INSTRUCTION: exception->kind = X86_EXCEPTION_INVALID_OPCODE; return 1;
    case EXCEPTION_DATATYPE_MISALIGNMENT: exception->kind = X86_EXCEPTION_ALIGNMENT; return 1;
    case EXCEPTION_BREAKPOINT:
        // The processor reports #BP past the instruction; Windows (and wine) one byte back from
        // there, which is INT3 itself.
        *pc = (uintptr_t)record->ExceptionAddress + 1;
        exception->kind = X86_EXCEPTION_BREAKPOINT;
        return 1;
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_STACK_CHECK: exception->fp_exceptions = FLOAT_INVALID; break;
    case EXCEPTION_FLT_DENORMAL_OPERAND: exception->fp_exceptions = FLOAT_DENORMAL; break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: exception->fp_exceptions = FLOAT_DIVIDE; break;
    case EXCEPTION_FLT_OVERFLOW: exception->fp_exceptions = FLOAT_OVERFLOW; break;
    case EXCEPTION_FLT_UNDERFLOW: exception->fp_exceptions = FLOAT_UNDERFLOW; break;
    case EXCEPTION_FLT_INEXACT_RESULT: exception->fp_exceptions = FLOAT_PRECISION; break;
    case STATUS_FLOAT_MULTIPLE_FAULTS:
    case STATUS_FLOAT_MULTIPLE_TRAPS: // SSE: the unmasked exceptions MXCSR has raised
        exception->fp_exceptions = context->MxCsr & ~(context->MxCsr >> 7) & 0x3f;
        break;
    default: return 0;
    }
    exception->kind = X86_EXCEPTION_FLOATING_POINT;
    return 1;
}

// A write to host address `written` faulted: when it is to a code page that the engine of the guest
// memory holding it watches, the engine makes it writable again (1). A guest thread writes its own
// process's memory; another thread (of the host's, which runs no guest code) any process's, whose
// engine stays open meanwhile (the list's lock, as divert_all).
static int write_watched(const WindowsEngineSpace *engine, uintptr_t written) {
    const KernelProcess *process = engine->process;
    const GuestWindow *window = process ? process->memory->window : NULL;
    if (!process || (window && !guest_window_holds(window, written))) return 0;
    return x86_shadow_write_fault(engine->shadow, NULL, window ? guest_window_guest(window, written) : written, NULL,
                                  NULL);
}

static int use_engine(WindowsEngineSpace *engine);
static void let_go_engine(WindowsEngineSpace *engine);

static int watched_write(const WindowsThread *thread, uintptr_t written) {
    if (thread) return write_watched(windows_guest_space(thread->guest.task.process), written);
    int watched = 0;
    for (WindowsEngineSpace *engine = __atomic_load_n(&x86.engines, __ATOMIC_ACQUIRE); engine && !watched;
         engine = __atomic_load_n(&engine->next, __ATOMIC_ACQUIRE)) {
        if (!use_engine(engine)) continue;
        watched = write_watched(engine, written);
        let_go_engine(engine);
    }
    return watched;
}

// Another thread can fill the same page between the hardware fault and
// this request. Retry only if the host now permits this exact access. In
// particular, a write to a read-only page must still reach the watch handler.
static int lazy_access(const GuestMemory *memory, uintptr_t address, ULONG_PTR operation) {
    SnapshotLazy *lazy = memory->lazy;
    if (!lazy || operation > 1) return 0;
    const GuestWindow *window = memory->window;
    if (window && !guest_window_holds(window, address)) return 0;
    uint64_t guest = window ? guest_window_guest(window, address) : address;
    int result = win32_snapshot_lazy_fault(lazy->host, guest);
    if (result) return result == 1;
    if (!snapshot_lazy_chunk_ready(lazy, guest)) return 0;
    MEMORY_BASIC_INFORMATION page;
    if (!VirtualQuery((void *)address, &page, sizeof(page)) || page.State != MEM_COMMIT) return 0;
    DWORD access = page.Protect;
    if (access == PAGE_READWRITE || access == PAGE_EXECUTE_READWRITE) return 1;
    return !operation && (access == PAGE_READONLY || access == PAGE_EXECUTE_READ);
}

// An access violation of guest thread `thread` on a page of a mapping of a tmpfs file that the
// file's section only reserves: core holds it (1, the access goes again) or the access is SIGBUS
// (-1); 0 for any other (windows_memory_touch). Guest code faults so, and a system call's copy to
// or from guest memory, and the engine reading code to translate.
static int touch_page(const WindowsThread *thread, const EXCEPTION_RECORD *record) {
    KernelProcess *process = thread->guest.task.process;
    ULONG_PTR operation = record->ExceptionInformation[0];
    unsigned access = operation == 1 ? GUEST_WRITE : operation == 8 ? GUEST_EXEC : GUEST_READ;
    int take = !shadow_holds_memory() && !engine_holds_memory;
    if (take) kernel_rwlock_read_lock(&process->locks.mm);
    int touched = windows_memory_touch(process->instance, process->memory,
                                       (uintptr_t)record->ExceptionInformation[1], access);
    if (take) kernel_rwlock_read_unlock(&process->locks.mm);
    return touched;
}

static LONG WINAPI shadow_exception(EXCEPTION_POINTERS *pointers) {
    const EXCEPTION_RECORD *record = pointers->ExceptionRecord;
    CONTEXT *context = pointers->ContextRecord;
    WindowsThread *thread = windows_guest_active();
    GuestContext regs;
    // An AMD CPU's x87 pointers, which the saved context may lack, for a guest of AMD's
    // (x86_resume_x87_pointers). Compiled only: not run on Windows on an AMD CPU.
    if (thread && (context->ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT)
        x86_resume_x87_pointers(&thread->engine->shadow, &context->FltSave);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
        thread && thread->guest.task.process && thread->guest.task.process->memory &&
        lazy_access(thread->guest.task.process->memory, (uintptr_t)record->ExceptionInformation[1],
                    record->ExceptionInformation[0]))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
        record->ExceptionInformation[0] == 1 && watched_write(thread, (uintptr_t)record->ExceptionInformation[1]))
        return EXCEPTION_CONTINUE_EXECUTION;
    if (!thread) return EXCEPTION_CONTINUE_SEARCH;
    int touched = record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2 &&
                  thread->guest.task.process && thread->guest.task.process->memory &&
                  windows_view_reserved((uintptr_t)record->ExceptionInformation[1])
                ? touch_page(thread, record) : 0;
    if (touched > 0) return EXCEPTION_CONTINUE_EXECUTION;
    X86ThreadState *state = &thread->engine->shadow;
    host_registers(&regs, context);
    if (record->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        // The guest cannot single-step translated instructions with the hardware trap flag.
        context->EFlags &= ~(DWORD)RFLAGS_TF;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    X86Exception exception;
    uint64_t pc;
    if (!exception_of(record, context, &exception, &pc)) return EXCEPTION_CONTINUE_SEARCH;
    // A page of the file that it cannot hold: SIGBUS, as Linux's (a system call's copy there is not
    // translated code, and ends the worker below, where Linux's returns EFAULT).
    if (touched < 0) exception.unbacked = 1;
    regs.rip = pc;
    if (!x86_shadow_catch_exception(state, &regs, &exception)) return EXCEPTION_CONTINUE_SEARCH;
    set_host_registers(context, &regs);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// The diverter (above): woken by each kick, it diverts the threads asked to stop, in every engine of
// the host process, until none is left to, and sleeps again.
static HANDLE diverter_wake;

// An engine that is open, which stays so until let go of (close_engine waits): the engine's host
// calls reach its process (engine_process) meanwhile. 0 for a closed one.
static int use_engine(WindowsEngineSpace *engine) {
    AcquireSRWLockShared(&x86.engines_lock);
    int open = engine->process && !engine->closing;
    if (open) __atomic_add_fetch(&engine->using, 1, __ATOMIC_ACQ_REL);
    ReleaseSRWLockShared(&x86.engines_lock);
    return open;
}

static void let_go_engine(WindowsEngineSpace *engine) { __atomic_sub_fetch(&engine->using, 1, __ATOMIC_ACQ_REL); }

// Each engine in turn, which a pass may wait in for its threads (pause_unlocked): no lock is held
// across it, or the threads it waits for could wait on it.
static int divert_all(void) {
    int left = 0;
    for (WindowsEngineSpace *engine = __atomic_load_n(&x86.engines, __ATOMIC_ACQUIRE); engine;
         engine = __atomic_load_n(&engine->next, __ATOMIC_ACQUIRE)) {
        if (!use_engine(engine)) continue;
        left |= x86_shadow_divert_threads(engine->shadow);
        let_go_engine(engine);
    }
    return left;
}

static DWORD WINAPI divert_threads(void *unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(diverter_wake, INFINITE);
        // A thread left to run a little is paused again soon: it is between two blocks, or in
        // code whose blocks poll, for a few instructions as a rule.
        for (unsigned round = 0; divert_all(); ++round)
            if (round < 64) SwitchToThread();
            else Sleep(1);
    }
    return 0;
}

static WindowsThread *thread_of_state(X86ThreadState *state) {
    return ((WindowsEngineThread *)((char *)state - offsetof(WindowsEngineThread, shadow)))->owner;
}

// X86ShadowHost.pause_thread: GetThreadContext returns once the thread is stopped.
static uintptr_t shadow_pause_thread(X86ThreadState *state) {
    HANDLE host = thread_of_state(state)->host;
    if (!host || SuspendThread(host) == (DWORD)-1) return 0;
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL};
    if (!GetThreadContext(host, &context)) {
        ResumeThread(host);
        return 0;
    }
    return (uintptr_t)context.Rip;
}

static void shadow_resume_thread(X86ThreadState *state) { ResumeThread(thread_of_state(state)->host); }

// X86ShadowHost.paused_registers and set_paused_registers, of a thread shadow_pause_thread stopped.
static int shadow_paused_registers(X86ThreadState *state, GuestContext *regs) {
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
    if (!GetThreadContext(thread_of_state(state)->host, &context)) return -1;
    host_registers(regs, &context);
    return 0;
}

static int shadow_set_paused_registers(X86ThreadState *state, const GuestContext *regs) {
    _Alignas(16) CONTEXT context = {.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER};
    HANDLE host = thread_of_state(state)->host;
    if (!GetThreadContext(host, &context)) return -1;
    set_host_registers(&context, regs);
    return SetThreadContext(host, &context) ? 0 : -1;
}

// WindowsGuestEngine.kick: a safe point requested without a host exception.
static void kick_thread(WindowsThread *thread) {
    x86_shadow_request_safe_point(&thread->engine->shadow);
    SetEvent(diverter_wake);
}

// X86ShadowHost.kick: the engine only kicks threads it lists, which have not ended yet.
static void shadow_kick(X86ThreadState *state) {
    WindowsThread *thread = thread_of_state(state);
    if (thread != windows_guest_active()) kick_thread(thread);
}

// The vDSO's clocks (core/task/vdso.h) read what the guest's RDTSC reads under the policy: the host's
// TSC where it is invariant (Windows then keeps QueryPerformanceCounter on it, the same on every
// CPU), or the emulated counter.
static void setup_vdso_clock(void) {
    GuestVdsoCounter counter = x86_shadow_vdso_counter(&x86.policy, NULL, 1);
    guest_vdso_clock_setup(&counter);
}

// ---- The engine of the Windows worker (host/win32/guest.h) -------------------------------------

// WindowsGuestEngine.window_check: the engine has the linear window's variants only.
static const char *window_check(const GuestWindow *window) {
    return guest_window_chunked(window) ? "a chunked guest window has no x86-64 variant on Windows yet" : NULL;
}

// WindowsGuestEngine.window_start: --debug window-variant, and the TLS slots of its base.
static const char *window_start(void) {
    const char *variant = debug_option("window-variant");
    if (variant && strcmp(variant, "slot") && strcmp(variant, "reg")) return "--debug window-variant is not slot or reg";
    window_reg = !variant || !strcmp(variant, "reg");
    const char *failure = take_window_slots(X86_WINDOW_WORDS);
    if (failure) return failure;
    // The reg variant's threads keep their guest r15 in its slot, which the dispatcher finds so.
    if (window_reg) x86_window_reg_slot = (int32_t)(0x1480 + 8 * window_tls);
    return NULL;
}

// X86ShadowHost.safe_point: the worker's (windows_guest_safe_point), with the guest's registers of
// `state`, and the signal of its instruction's fault.
// Mirror: engine/shadow/aarch64.h:aarch64_shadow_safe_point
static void shadow_safe_point(X86ThreadState *state, const X86ShadowSignal *signal) {
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    KernelGuestFault fault;
    if (signal) {
        x86_shadow_fault_context(&regs, signal);
        fault = (KernelGuestFault){.signal = signal->signal, .code = signal->code, .address = signal->address,
                                    .precise = signal->precise};
    }
    windows_guest_safe_point(thread_of_state(state), &regs, signal ? &fault : NULL);
    x86_shadow_load_context(state, &regs);
}

// The engine translated a system call instruction, `next_rip` past it.
uintptr_t x86_shadow_host_syscall(X86ThreadState *state, uint64_t next_rip) {
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    GuestSyscall call = {
        .number = regs.rax,
        .args = {regs.rdi, regs.rsi, regs.rdx, regs.r10, regs.r8, regs.r9},
        .regs = &regs,
    };
    windows_guest_syscall(thread_of_state(state), &call, next_rip - 2);
    x86_shadow_load_context(state, &regs);
    return x86_shadow_continue(state);
}

// WindowsGuestEngine.space_open: one a process that ended closed (x86_shadow_rebind), or a new one,
// which the root's is, with the instance's shared banks (shared_banks; a view of them for the others
// is not there yet, refactor/22-single-process.md, section 16).
static WindowsEngineSpace *space_open(KernelProcess *process, WindowsInstance *instance, WindowsGuestShare share,
                                      const char **why) {
    GuestMemory *memory = process->memory;
    const GuestWindow *window = memory->window;
    AcquireSRWLockExclusive(&x86.engines_lock);
    WindowsEngineSpace *engine = x86.engines;
    while (engine && !engine->closed) engine = engine->next;
    // A closed engine nothing uses any more (space_close waits for that before x86_shadow_close).
    if (engine) {
        x86_shadow_rebind(engine->shadow, memory, window ? window : &(GuestWindow){0});
        engine->process = process;
        engine->closing = engine->closed = 0;
    }
    ReleaseSRWLockExclusive(&x86.engines_lock);
    if (engine) return engine;
    if (!(engine = calloc(1, sizeof(*engine)))) return NULL;
    engine->process = process;
    x86.instance = instance;
    x86.share = share;
    const X86ShadowHost shadow_host = {
        .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
        .memory = memory,
        .allocate_code = shadow_allocate_code,
        .release_code = shadow_release_code,
        .allocate_tables = shadow_allocate_tables,
        .clear_tables = shadow_clear_tables,
        .commit_code = shadow_commit_code,
        .writable_code = shadow_writable_code,
        .context = engine, // the process whose memory it is (engine_process)
        .protect_page = shadow_protect_page,
        .lock_memory = shadow_lock_memory,
        .unlock_memory = shadow_unlock_memory,
        .try_lock_memory = shadow_try_lock_memory,
        .fault = shadow_fault,
        .safe_point = shadow_safe_point,
        .kick = shadow_kick,
        .pause_thread = shadow_pause_thread,
        .resume_thread = shadow_resume_thread,
        .paused_registers = shadow_paused_registers,
        .set_paused_registers = shadow_set_paused_registers,
        // Windows dispatches exceptions on the thread's stack (Wine below the red zone).
        .frames_on_stack = 1,
        .poll_safe_points = 1, // in blocks of code that changes (the rest is diverted)
        // A guest window's (window_start): its code, the RSP of its threads, its faults.
        .window = window ? *window : (GuestWindow){0},
        .window_slot = window_slot(),
        .window_reg = window_reg,
        .policy = x86.policy,
        .insn = {.random = host_random_bytes},
        .trace = windows_guest_tracing(),
        .shared = share != WINDOWS_GUEST_SHARE_NONE ? shared_banks() : NULL,
    };
    if (!(engine->shadow = x86_shadow_init_why(&shadow_host, why))) {
        free(engine);
        return NULL;
    }
    AcquireSRWLockExclusive(&x86.engines_lock);
    WindowsEngineSpace **link = &x86.engines;
    while (*link) link = &(*link)->next;
    __atomic_store_n(link, engine, __ATOMIC_RELEASE); // the diverter walks the list without the lock
    ReleaseSRWLockExclusive(&x86.engines_lock);
    return engine;
}

// WindowsGuestEngine.space_close: the engine drops what it made of its process (x86_shadow_close),
// for the next process to take, once no pass of the diverter works in it any more (use_engine). It
// has no threads left, which a pass might wait for.
static void space_close(WindowsEngineSpace *engine) {
    AcquireSRWLockExclusive(&x86.engines_lock);
    engine->closing = 1;
    ReleaseSRWLockExclusive(&x86.engines_lock);
    while (__atomic_load_n(&engine->using, __ATOMIC_ACQUIRE)) SwitchToThread();
    x86_shadow_close(engine->shadow);
    AcquireSRWLockExclusive(&x86.engines_lock);
    engine->process = NULL;
    engine->closed = 1;
    ReleaseSRWLockExclusive(&x86.engines_lock);
}

// WindowsGuestEngine.start: what every engine of the host process has, the diverter and the
// exception handler.
static const char *start(WindowsEngineSpace *first) {
    (void)first;
    diverter_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE diverter = diverter_wake ? CreateThread(NULL, 64 * 1024, divert_threads, NULL, 0, NULL) : NULL;
    if (!diverter) return "cannot start the thread that diverts guest threads";
    CloseHandle(diverter);
    if (!AddVectoredExceptionHandler(1, shadow_exception)) return "cannot register the guest exception handler";
    return NULL;
}

static void space_exec(WindowsEngineSpace *engine) { x86_shadow_reset_all(engine->shadow); }

// A library the loader mapped is an image (host/win32/image.c, map_library), whose code the
// instance's processes share.
static void mapped_image(WindowsEngineSpace *engine, uint64_t address, uint64_t size) {
    x86_shadow_mapped_images(engine->shadow, address, size);
}

static void print_stats(WindowsEngineSpace *engine) { x86_shadow_print_stats(engine->shadow); }

static WindowsEngineThread *thread_new(WindowsThread *owner) {
    WindowsEngineThread *thread = calloc(1, sizeof(*thread));
    if (thread) thread->owner = owner;
    return thread;
}

static void thread_free(WindowsEngineThread *thread) { free(thread); }

static void thread_entry(WindowsEngineSpace *engine, WindowsEngineThread *thread, GuestAddress entry, GuestAddress sp) {
    X86ThreadState *state = &thread->shadow;
    x86_shadow_thread_init(engine->shadow, state, state->dispatch_sp, entry.value, sp.value);
    state->task = engine_task(thread);
}

static void first_safe_point(WindowsEngineThread *thread) { x86_shadow_request_safe_point(&thread->shadow); }

static void thread_context(WindowsEngineThread *thread, GuestContext *regs) {
    x86_shadow_save_context(regs, &thread->shadow);
}

// The dispatch stack is the child's own, set when it starts (run).
static int thread_clone(WindowsEngineSpace *engine, WindowsEngineThread *child, WindowsEngineThread *parent,
                        const GuestContext *regs, uint64_t stack) {
    (void)engine, (void)regs;
    x86_shadow_thread_clone(&child->shadow, &parent->shadow, NULL, stack);
    return 0;
}

// A thread of a snapshot takes its registers once the engine knows the CPU's vector state.
static int thread_restore(WindowsEngineSpace *engine, WindowsEngineThread *thread,
                          const KernelSnapshotRestoredThread *record) {
    if (x86_shadow_thread_restore(engine->shadow, &thread->shadow, NULL, record->regs, record->regs_size,
                                  thread->shadow.fs_base))
        return -1;
    thread->shadow.gs_base = record->gs_base;
    return 0;
}

static uint64_t thread_tls(const WindowsEngineThread *thread) { return thread->shadow.fs_base; }
static void set_thread_tls(WindowsEngineThread *thread, uint64_t tls) { thread->shadow.fs_base = tls; }

static void thread_snapshot(const WindowsEngineThread *thread, KernelSnapshotThread *out) {
    out->tls = thread->shadow.fs_base;
    out->gs_base = thread->shadow.gs_base;
}

// WindowsGuestEngine.run: from the thread's state, with the dispatch stack on this frame, which
// never returns.
__attribute__((noreturn)) static void run(WindowsEngineThread *thread) {
    _Alignas(16) unsigned char dispatch_stack[DISPATCH_STACK_BYTES];
    X86ThreadState *state = &thread->shadow;
    state->dispatch_sp = (void *)(((uintptr_t)(dispatch_stack + sizeof(dispatch_stack)) & ~(uintptr_t)15) - 16);
    window_thread(thread->owner->guest.task.process, state);
    state->task = engine_task(thread);
    uintptr_t shadow_pc = x86_shadow_continue(state);
    x86_64_shadow_enter_asm(state, shadow_pc);
    ExitProcess(125);
}

static void thread_exit(WindowsEngineThread *thread) {
    x86_shadow_thread_exit(&thread->shadow); // the engine lists it no more
    free(thread);
}

// A fork child's thread (ForkThread's engine record): its registers, the XSAVE area they point at,
// its FS base and its GS base (arch_prctl ARCH_SET_GS), which a fork child keeps, as on Linux.
enum { FORK_XSAVE_BYTES = 4096 };

typedef struct {
    GuestContext regs; // its xsave points nowhere: the area follows
    _Alignas(64) unsigned char xsave[FORK_XSAVE_BYTES];
    uint64_t fs_base, gs_base;
} ForkRegisters;

static int fork_thread_save(const WindowsEngineThread *parent, const GuestContext *regs, uint64_t stack, uint64_t tls,
                            void *out) {
    if (regs->xsave_size > FORK_XSAVE_BYTES) return -LINUX_ENOSYS;
    static ForkRegisters record; // aligned; the forking thread writes it under KSYS_LOCK_ALL
    record = (ForkRegisters){.regs = *regs, .fs_base = tls, .gs_base = parent->shadow.gs_base};
    guest_abi_x86_64.syscall_return(&record.regs, 0);
    if (stack) guest_abi_x86_64.set_stack_pointer(&record.regs, stack);
    if (regs->xsave) memcpy(record.xsave, regs->xsave, regs->xsave_size);
    record.regs.xsave = NULL;
    memcpy(out, &record, sizeof(record));
    return 0;
}

static int fork_thread_load(WindowsEngineSpace *engine, WindowsEngineThread *thread, const void *in) {
    static ForkRegisters copy; // aligned; only the fork child's first thread reads it, once
    memcpy(&copy, in, sizeof(copy));
    const ForkRegisters *record = &copy;
    GuestContext regs = record->regs;
    regs.xsave = (unsigned char *)record->xsave;
    thread_entry(engine, thread, (GuestAddress){regs.rip}, (GuestAddress){regs.rsp});
    x86_shadow_load_context(&thread->shadow, &regs);
    memcpy(x86_xsave_area(&thread->shadow), record->xsave, X86_XSAVE_BYTES);
    thread->shadow.fs_base = record->fs_base;
    thread->shadow.gs_base = record->gs_base;
    return 0;
}

// The child's engine starts from what its parent's shares (x86_shadow_fork_space).
static void space_fork(WindowsEngineSpace *child, WindowsEngineSpace *parent) {
    x86_shadow_fork_space(child->shadow, parent->shadow);
}

static void thread_fork(WindowsEngineSpace *engine, WindowsEngineThread *child, WindowsEngineThread *parent,
                        uint64_t stack, uint64_t tls) {
    x86_shadow_thread_fork(&child->shadow, &parent->shadow, engine->shadow, stack);
    child->shadow.fs_base = tls;
}

static int64_t arch_prctl(WindowsEngineThread *thread, uint64_t code, uint64_t address) {
    return x86_shadow_arch_prctl(&thread->shadow, code, address);
}

static void thread_bases(WindowsEngineThread *thread, int set, uint64_t bases[2]) {
    x86_shadow_thread_bases(&thread->shadow, set, bases);
}

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then issues
// exit(0) without touching it.
static int call_exits_thread(const GuestMemory *memory, const GuestSyscall *call, int64_t result) {
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
    if (call->number != 11 || result) return 0;
    const GuestContext *regs = call->regs;
    size_t mask = memory->page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    return regs->rsp - call->args[0] < size &&
           guest_memory_prefix(memory, (GuestAddress){regs->rip}, sizeof(tail), GUEST_READ | GUEST_EXEC) == sizeof(tail) &&
           !memcmp(guest_memory_data(memory, regs->rip), tail, sizeof(tail));
}

// The engine's settings, from the worker's options (--insn-policy, --cpu), as every x86-64 worker
// of the shadow engine reads them (x86_shadow_configure): its instruction policy, and the CPU the
// guest is shown (abi/cpu_model.h), which CPUID, XGETBV and the auxiliary vector show. A named
// baseline is also the guest's instruction set, which the engine holds it to
// (arch/x86_64/insn_isa.h).
static const char *configure(const char *insn_policy, const char *cpu, GuestCpuModel *out) {
    return x86_shadow_configure(insn_policy, cpu, &x86.policy, out);
}

static void save_settings(void *out) { memcpy(out, &x86.policy, sizeof(x86.policy)); }
static void load_settings(const void *in) { memcpy(&x86.policy, in, sizeof(x86.policy)); }
static const GuestIsaPolicy *engine_isa(void) { return &x86.policy.isa; }
static void set_cpu(const GuestCpuModel *cpu, const GuestIsaPolicy *isa) {
    x86_insn_policy_set_cpu(&x86.policy, cpu, isa);
}

const WindowsGuestEngine windows_guest_engine_x86_64 = {
    .name = "x86-64", .machine = GUEST_X86_64, .abi = &guest_abi_x86_64,
    .syscall = linux_x86_64_syscall, .vdso_trap = GUEST_VDSO_X86_SYSCALL,
    .vdso_clock = setup_vdso_clock,
    .configure = configure, .settings_bytes = sizeof(X86InsnPolicy), .save_settings = save_settings,
    .load_settings = load_settings, .translator = &x86_isa_translator, .isa = engine_isa, .set_cpu = set_cpu,
    .window_check = window_check, .window_start = window_start,
    .space_open = space_open, .space_close = space_close, .start = start, .space_exec = space_exec,
    .mapped_image = mapped_image, .print_stats = print_stats,
    .thread_new = thread_new, .thread_free = thread_free, .thread_entry = thread_entry, .thread_clone = thread_clone,
    .thread_context = thread_context, .first_safe_point = first_safe_point,
    .thread_restore = thread_restore, .tls = thread_tls, .set_tls = set_thread_tls,
    .thread_snapshot = thread_snapshot, .run = run, .thread_exit = thread_exit, .kick = kick_thread,
    .fork_thread_bytes = sizeof(ForkRegisters), .fork_thread_save = fork_thread_save,
    .fork_thread_load = fork_thread_load, .space_fork = space_fork, .thread_fork = thread_fork,
    .arch_prctl = arch_prctl, .thread_bases = thread_bases, .call_exits_thread = call_exits_thread,
};

// The debugging switches (core/util/debug_options.h): the engine's, the host's, the guest window's
// (core/instance/window_setting.h) and this worker's.
static const DebugOptionInfo worker_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-trace", NULL, "report what the engine translates"},
    {"shadow-no-share", NULL, "the instance's processes share no translations"},
    {"window-variant", "slot|reg", "with a guest window: how translated code finds its base"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {
    x86_shadow_debug_options, gdb_rsp_debug_options, windows_memory_debug_options, window_debug_options,
    worker_debug_options, NULL,
};
static const char *const sandboxes[] = {"appcontainer", "none", NULL};
const RunHost instance_host = {
    .platform = "linux/amd64", .sandboxes = sandboxes,
    .empty_root = true, .pack_root = true, .detach = true, .gui = true, .audio = true, .serial = true, .names = true,
    .exec = true, .snapshot = true, .publish = true, .gpu = true,
};
