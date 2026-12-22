#include "fork.h"
#include "memory.h"
#include "window_memory.h"
#include "host/win32/errno_map.h"
#include "../../core/mm/mm.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

// The memory's parts: the reservations ({base, size} pairs), the regions (the stack first), one
// part per readable private region, in the regions' order, with what it holds, and one per private
// region the guest may not read (PROT_NONE), with what it holds all the same, as Linux's fork
// copies every private page. Each holds runs ({offset, size} and their bytes): of a readable
// region, its pages that are not all zero; of a hidden one, its committed runs. The rest reads as
// zero in the child, which commits the whole region. A readable region is committed whole when it
// is mapped (memory.c), and an ART heap or a thread's stack is gigabytes or megabytes of it the
// guest never wrote: copied byte for byte, each fork child had all of them in its working set, and
// zygote's children each its whole heap (refactor/43-android-devices.md). A shared region is a view the child maps again (host/win32/memory.h), not a copy. A region
// the guest keeps from its children (MADV_DONTFORK) is not in the child, and one it has them get
// zeroed (MADV_WIPEONFORK) is new memory there, with no contents part.
enum { RESERVATIONS = 0x10001, REGIONS = 0x10002, CONTENTS = 0x10003, HIDDEN = 0x10004 };

// A private region of the child: memory it reserves and commits itself.
static int private(GuestRegion region) { return region.size && !(region.permissions & GUEST_SHARED); }

// A region of the child whose contents are the parent's.
static int copied(GuestRegion region) {
    return private(region) && (region.permissions & (GUEST_READ | GUEST_WIPEONFORK)) == GUEST_READ;
}

// A region of the child whose contents are the parent's although the guest may not read them.
static int hidden(GuestRegion region) {
    return private(region) && !(region.permissions & (GUEST_READ | GUEST_WIPEONFORK));
}

static const char MAGIC[] = "ELFFORK3"; // the header holds its 8 characters, not the NUL

enum { FORK_UNSANDBOXED = 1 };

typedef struct {
    char magic[8];
    uint64_t count; // parts
    uint64_t flags; // FORK_UNSANDBOXED: the parent ran in no sandbox
} Header;

// Whether this process runs in no sandbox, which its snapshots record.
static int unsandboxed;

void windows_snapshot_set_unsandboxed(int value) { unsandboxed = value != 0; }

typedef struct {
    uint32_t tag;
    uint32_t reserved;
    uint64_t size;
} PartHeader;

typedef struct {
    uint32_t tag;
    const void *data;
    size_t size;
    void *owned; // freed with the snapshot
    int (*prepare)(void *out, const void *context, size_t size, uint32_t pid);
} Part;

struct WindowsSnapshot {
    Part *parts;
    size_t count, capacity;
    HANDLE *handles;
    size_t handle_count, handle_capacity;
    int has_streams; // windows_snapshot_streams: the child's standard handles are these
    HANDLE streams[3];
};

static size_t padded(size_t size) { return (size + 15) & ~(size_t)15; }

// ---- In the parent ------------------------------------------------------------------------------

WindowsSnapshot *windows_snapshot_new(void) { return calloc(1, sizeof(WindowsSnapshot)); }

void windows_snapshot_free(WindowsSnapshot *snapshot) {
    if (!snapshot) return;
    for (size_t index = 0; index < snapshot->count; ++index) free(snapshot->parts[index].owned);
    free(snapshot->parts);
    free(snapshot->handles);
    free(snapshot);
}

static int add_part(WindowsSnapshot *snapshot, uint32_t tag, const void *data, size_t size, void *owned) {
    if (snapshot->count == snapshot->capacity) {
        size_t capacity = snapshot->capacity ? snapshot->capacity * 2 : 32;
        Part *parts = realloc(snapshot->parts, capacity * sizeof(*parts));
        if (!parts) {
            free(owned);
            return -LINUX_ENOMEM;
        }
        snapshot->parts = parts;
        snapshot->capacity = capacity;
    }
    snapshot->parts[snapshot->count++] = (Part){.tag = tag, .data = data, .size = size, .owned = owned};
    return 0;
}

int windows_snapshot_add(WindowsSnapshot *snapshot, uint32_t tag, const void *data, size_t size) {
    if (tag >= 0x10000) return -LINUX_EINVAL;
    return add_part(snapshot, tag, data, size, NULL);
}

int windows_snapshot_add_prepared(WindowsSnapshot *snapshot, uint32_t tag, const void *context, size_t size,
                                  int (*prepare)(void *out, const void *context, size_t size, uint32_t pid)) {
    int error = windows_snapshot_add(snapshot, tag, context, size);
    if (!error) snapshot->parts[snapshot->count - 1].prepare = prepare;
    return error;
}

int windows_snapshot_inherit(WindowsSnapshot *snapshot, void *handle) {
    for (size_t index = 0; index < snapshot->handle_count; ++index)
        if (snapshot->handles[index] == handle) return 0;
    if (snapshot->handle_count == snapshot->handle_capacity) {
        size_t capacity = snapshot->handle_capacity ? snapshot->handle_capacity * 2 : 16;
        HANDLE *handles = realloc(snapshot->handles, capacity * sizeof(*handles));
        if (!handles) return -LINUX_ENOMEM;
        snapshot->handles = handles;
        snapshot->handle_capacity = capacity;
    }
    snapshot->handles[snapshot->handle_count++] = handle;
    return 0;
}

// Adds to `list` each reservation that [start, end) lies in and the list does not have yet.
static int add_reservations(const GuestMemory *memory, uint64_t (**list)[2], size_t *count, size_t *capacity,
                            uint64_t start, uint64_t end) {
    for (uint64_t at = start; at < end;) {
        uint64_t reservation[2];
        if (!windows_reservation_of(memory, at, reservation)) return -LINUX_EFAULT; // a guest page with no memory
        size_t known = 0;
        while (known < *count && (*list)[known][0] != reservation[0]) ++known;
        if (known == *count) {
            if (*count == *capacity) {
                size_t grown = *capacity ? *capacity * 2 : 16;
                uint64_t (*larger)[2] = realloc(*list, grown * sizeof(**list));
                if (!larger) return -LINUX_ENOMEM;
                *list = larger;
                *capacity = grown;
            }
            (*list)[(*count)++][0] = reservation[0];
            (*list)[*count - 1][1] = reservation[1];
        }
        at = reservation[0] + reservation[1];
    }
    return 0;
}

typedef int (*CommittedRun)(void *context, uint64_t offset, uint64_t size);

// Each committed run of [host, host + size), a range one piece on the host whose first byte is the
// guest range's byte `base`: `visit` with its offset in the guest range and its size.
static int each_committed_on_host(uintptr_t host, uint64_t size, uint64_t base, CommittedRun visit, void *context) {
    for (uintptr_t at = host; at < host + size;) {
        MEMORY_BASIC_INFORMATION run;
        if (!VirtualQuery((void *)at, &run, sizeof(run))) return -LINUX_EFAULT;
        uintptr_t end = (uintptr_t)run.BaseAddress + run.RegionSize;
        if (end > host + size) end = host + size;
        if (run.State == MEM_COMMIT) {
            int error = visit(context, base + (at - host), end - at);
            if (error) return error;
        }
        at = end;
    }
    return 0;
}

typedef struct {
    uint64_t start; // the guest range's
    CommittedRun visit;
    void *context;
} CommittedPieces;

static int committed_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    const CommittedPieces *pieces = context;
    return each_committed_on_host((uintptr_t)host, size, guest - pieces->start, pieces->visit, pieces->context);
}

// Each committed run of the guest's [start, start + size) in `memory`: `visit` with its offset in the
// range and its size. In a guest window, piece by piece where the window lays the range out on the
// host (a chunked window's slots), each run in one piece.
static int each_committed(const GuestMemory *memory, uint64_t start, uint64_t size, CommittedRun visit, void *context) {
    if (!memory->window) return each_committed_on_host((uintptr_t)start, size, 0, visit, context);
    CommittedPieces pieces = {.start = start, .visit = visit, .context = context};
    return guest_window_each_piece(memory->window, start, size, committed_piece, &pieces);
}

static int count_run(void *context, uint64_t offset, uint64_t size) {
    (void)offset;
    *(uint64_t *)context += 2 * sizeof(uint64_t) + size;
    return 0;
}

// A hidden region's part: what it copies from, owned by the part.
typedef struct {
    const GuestMemory *memory;
    GuestRegion region;
} HiddenSource;

typedef struct {
    const HiddenSource *source;
    unsigned char *out;
    size_t left;
} HiddenCopy;

// A committed run of a region the guest may not read, readable for the copy (the parent's
// threads wait for the fork), then as it was.
static int copy_run(void *context, uint64_t offset, uint64_t size) {
    HiddenCopy *copy = context;
    if (copy->left < 2 * sizeof(uint64_t) + size) return -LINUX_EAGAIN; // it changed since it was counted
    uint64_t record[2] = {offset, size};
    memcpy(copy->out, record, sizeof(record));
    void *address = guest_memory_data(copy->source->memory, copy->source->region.start.value + offset);
    DWORD previous, ignored;
    if (!VirtualProtect(address, (size_t)size, PAGE_READONLY, &previous)) return -LINUX_EFAULT;
    memcpy(copy->out + sizeof(record), address, (size_t)size);
    VirtualProtect(address, (size_t)size, previous, &ignored);
    copy->out += sizeof(record) + size;
    copy->left -= sizeof(record) + size;
    return 0;
}

// A readable region's part: its bytes, the parent's own or a copy put together from a guest
// window's pieces after the source.
typedef struct {
    const unsigned char *data;
    uint64_t size;
} ContentsSource;

enum { RUN_PAGE = 4096 }; // the guest's page: a region is pages of it

static int zero_page(const unsigned char *page) {
    const uint64_t *word = (const uint64_t *)page;
    for (size_t index = 0; index < RUN_PAGE / sizeof(*word); ++index)
        if (word[index]) return 0;
    return 1;
}

// Each run of pages of `source` that are not all zero: `visit` with its offset and size.
static int each_written(const ContentsSource *source, CommittedRun visit, void *context) {
    for (uint64_t at = 0; at < source->size;) {
        if (zero_page(source->data + at)) {
            at += RUN_PAGE;
            continue;
        }
        uint64_t end = at + RUN_PAGE;
        while (end < source->size && !zero_page(source->data + end)) end += RUN_PAGE;
        int error = visit(context, at, end - at);
        if (error) return error;
        at = end;
    }
    return 0;
}

typedef struct {
    const ContentsSource *source;
    unsigned char *out;
    size_t left;
} ContentsCopy;

static int copy_written(void *context, uint64_t offset, uint64_t size) {
    ContentsCopy *copy = context;
    if (copy->left < 2 * sizeof(uint64_t) + size) return -LINUX_EAGAIN; // it changed since it was counted
    uint64_t record[2] = {offset, size};
    memcpy(copy->out, record, sizeof(record));
    memcpy(copy->out + sizeof(record), copy->source->data + offset, (size_t)size);
    copy->out += sizeof(record) + size;
    copy->left -= sizeof(record) + size;
    return 0;
}

static int prepare_contents(void *out, const void *context, size_t size, uint32_t pid) {
    (void)pid;
    ContentsCopy copy = {.source = context, .out = out, .left = size};
    int error = each_written(copy.source, copy_written, &copy);
    return error ? error : copy.left ? -LINUX_EAGAIN : 0;
}

static int prepare_hidden(void *out, const void *context, size_t size, uint32_t pid) {
    (void)pid;
    const HiddenSource *source = context;
    HiddenCopy copy = {.source = source, .out = out, .left = size};
    int error = each_committed(source->memory, source->region.start.value, source->region.size, copy_run, &copy);
    return error ? error : copy.left ? -LINUX_EAGAIN : 0;
}

int windows_snapshot_add_memory(WindowsSnapshot *snapshot, const GuestMemory *memory) {
    size_t count = memory->region_count + 1;
    GuestRegion *regions = malloc(count * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    regions[0] = memory->stack;
    if (regions[0].permissions & GUEST_DONTFORK) regions[0].size = 0; // a child without a stack
    count = 1;
    for (size_t index = 0; index < memory->region_count; ++index)
        if (!(guest_region_at(memory, index)->permissions & GUEST_DONTFORK)) regions[count++] = *guest_region_at(memory, index);
    // The child receives the guest device, inode and offset, never a parent pointer.
    for (size_t i = 0; i < count; ++i) regions[i].mapping.file = NULL;
    // A region may span several reservations (host/win32/memory.h).
    uint64_t (*reservations)[2] = NULL;
    size_t reserved = 0, capacity = 0;
    for (size_t index = 0; index < count; ++index) {
        if (!private(regions[index])) continue;
        int error = add_reservations(memory, &reservations, &reserved, &capacity, regions[index].start.value,
                                     regions[index].start.value + regions[index].size);
        if (error) {
            free(regions);
            free(reservations);
            return error;
        }
    }
    int error = add_part(snapshot, RESERVATIONS, reservations, reserved * sizeof(*reservations), reservations);
    if (!error) error = add_part(snapshot, REGIONS, regions, count * sizeof(*regions), regions);
    else free(regions);
    // A region's contents where the host has them: in a guest window, in pieces the region may span
    // (a chunked window's), which a copy puts together. The parts follow the regions' order, which
    // the child reads them in.
    const GuestWindow *window = memory->window;
    for (size_t index = 0; !error && index < count; ++index) {
        uint64_t start = regions[index].start.value, size = regions[index].size;
        if (copied(regions[index])) {
            if (size % RUN_PAGE) {
                error = -LINUX_EINVAL;
                break;
            }
            int whole = !window || guest_window_piece(window, start, size) == size;
            ContentsSource *source = malloc(sizeof(*source) + (whole ? 0 : (size_t)size));
            if (!source) return -LINUX_ENOMEM;
            *source = (ContentsSource){.data = whole ? guest_memory_data(memory, start) : (unsigned char *)(source + 1),
                                       .size = size};
            if (!whole && guest_copy_in(memory, start, (unsigned char *)(source + 1), (size_t)size)) {
                free(source);
                return -LINUX_ENOMEM;
            }
            uint64_t written = 0;
            error = each_written(source, count_run, &written);
            if (!error && written > SIZE_MAX) error = -LINUX_ENOMEM;
            if (error) {
                free(source);
                break;
            }
            error = add_part(snapshot, CONTENTS, source, (size_t)written, source);
            if (!error) snapshot->parts[snapshot->count - 1].prepare = prepare_contents;
        } else if (hidden(regions[index])) {
            // Pages the guest may not read, which the parent's host still has: their committed runs,
            // in a guest window piece by piece where the window has them.
            uint64_t hidden_size = 0;
            error = each_committed(memory, start, size, count_run, &hidden_size);
            if (!error && hidden_size > SIZE_MAX) error = -LINUX_ENOMEM;
            HiddenSource *source = error ? NULL : malloc(sizeof(*source));
            if (!error && !source) error = -LINUX_ENOMEM;
            if (error) break;
            *source = (HiddenSource){.memory = memory, .region = regions[index]};
            error = add_part(snapshot, HIDDEN, source, (size_t)hidden_size, source);
            if (!error) snapshot->parts[snapshot->count - 1].prepare = prepare_hidden;
        }
    }
    return error;
}

static int64_t linux_error(DWORD error) {
    return error == ERROR_NOT_ENOUGH_MEMORY || error == ERROR_COMMITMENT_LIMIT ? -LINUX_ENOMEM : -LINUX_EAGAIN;
}

// Writes the parts into a new inheritable section. NULL on failure, with the error in *error.
static HANDLE write_section(const WindowsSnapshot *snapshot, unsigned char **mapped, int *error) {
    uint64_t total = sizeof(Header);
    for (size_t index = 0; index < snapshot->count; ++index)
        total += sizeof(PartHeader) + padded(snapshot->parts[index].size);
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
                                        (DWORD)(total >> 32), (DWORD)total, NULL);
    if (!section) {
        *error = (int)linux_error(GetLastError());
        return NULL;
    }
    unsigned char *view = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0);
    if (!view) {
        *error = (int)linux_error(GetLastError());
        CloseHandle(section);
        return NULL;
    }
    Header header = {.count = snapshot->count, .flags = unsandboxed ? FORK_UNSANDBOXED : 0};
    memcpy(header.magic, MAGIC, sizeof(header.magic));
    memcpy(view, &header, sizeof(header));
    unsigned char *cursor = view + sizeof(header);
    for (size_t index = 0; index < snapshot->count; ++index) {
        const Part *part = &snapshot->parts[index];
        PartHeader written = {.tag = part->tag, .size = part->size};
        memcpy(cursor, &written, sizeof(written));
        if (part->size && !part->prepare) memcpy(cursor + sizeof(written), part->data, part->size);
        cursor += sizeof(written) + padded(part->size);
    }
    *mapped = view;
    return section;
}

static int prepare_parts(const WindowsSnapshot *snapshot, unsigned char *view, uint32_t pid) {
    unsigned char *cursor = view + sizeof(Header);
    for (size_t index = 0; index < snapshot->count; ++index) {
        const Part *part = &snapshot->parts[index];
        cursor += sizeof(PartHeader);
        if (part->prepare) {
            int error = part->prepare(cursor, part->data, part->size, pid);
            if (error) return error;
        }
        cursor += padded(part->size);
    }
    return 0;
}

int windows_snapshot_streams(WindowsSnapshot *snapshot, void *const streams[3]) {
    for (int index = 0; index < 3; ++index) {
        snapshot->streams[index] = streams[index];
        int error = streams[index] ? windows_snapshot_inherit(snapshot, streams[index]) : 0;
        if (error) return error;
    }
    snapshot->has_streams = 1;
    return 0;
}

int windows_snapshot_spawn(WindowsSnapshot *snapshot, void **process, void **thread, int32_t *pid) {
    int error = 0;
    unsigned char *mapped;
    HANDLE section = write_section(snapshot, &mapped, &error);
    if (!section) return error;
    error = windows_snapshot_inherit(snapshot, section);
    // Not static: vmia exec's spawns come from the control thread, beside the guest's forks.
    wchar_t program[MAX_PATH * 4];
    wchar_t command[MAX_PATH * 4 + 64];
    DWORD length = GetModuleFileNameW(NULL, program, MAX_PATH * 4);
    if (!error && (!length || length == MAX_PATH * 4)) error = -LINUX_ENOENT;
    if (!error) swprintf(command, MAX_PATH * 4 + 64, L"\"%ls\" --fork %llx", program,
                         (unsigned long long)(uintptr_t)section);
    SIZE_T attributes_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attributes_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = error ? NULL : malloc(attributes_size);
    if (!error && !attributes) error = -LINUX_ENOMEM;
    if (!error && (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size) ||
                   !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, snapshot->handles,
                                              snapshot->handle_count * sizeof(HANDLE), NULL, NULL)))
        error = -LINUX_EAGAIN;
    PROCESS_INFORMATION started = {0};
    if (!error) {
        STARTUPINFOEXW startup = {.StartupInfo = {.cb = sizeof(startup)}, .lpAttributeList = attributes};
        if (snapshot->has_streams) {
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = snapshot->streams[0];
            startup.StartupInfo.hStdOutput = snapshot->streams[1];
            startup.StartupInfo.hStdError = snapshot->streams[2];
        }
        fflush(NULL); // the worker's own output, not written twice
        if (!CreateProcessW(program, command, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED, NULL,
                            NULL, &startup.StartupInfo, &started))
            error = (int)linux_error(GetLastError());
        DeleteProcThreadAttributeList(attributes);
    }
    free(attributes);
    if (!error) error = prepare_parts(snapshot, mapped, started.dwProcessId);
    UnmapViewOfFile(mapped);
    CloseHandle(section);
    if (error) {
        if (started.hProcess) {
            TerminateProcess(started.hProcess, 125);
            CloseHandle(started.hThread);
            CloseHandle(started.hProcess);
        }
        return error;
    }
    *thread = started.hThread;
    *process = started.hProcess;
    *pid = (int32_t)started.dwProcessId;
    return 0;
}

// ---- In the child -------------------------------------------------------------------------------

int windows_snapshot_unsandboxed(void *section) {
    const unsigned char *base = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    if (!base) return -1;
    MEMORY_BASIC_INFORMATION info;
    Header header;
    int result = -1;
    if (VirtualQuery(base, &info, sizeof(info)) && info.RegionSize >= sizeof(header)) {
        memcpy(&header, base, sizeof(header));
        if (!memcmp(header.magic, MAGIC, sizeof(header.magic))) result = (header.flags & FORK_UNSANDBOXED) != 0;
    }
    UnmapViewOfFile(base);
    return result;
}

int windows_snapshot_open(void *section, WindowsSnapshotView *view) {
    *view = (WindowsSnapshotView){0};
    const unsigned char *base = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(section);
    if (!base) return -1;
    MEMORY_BASIC_INFORMATION info;
    Header header;
    memcpy(&header, base, sizeof(header));
    if (!VirtualQuery(base, &info, sizeof(info)) || memcmp(header.magic, MAGIC, sizeof(header.magic))) {
        UnmapViewOfFile(base);
        return -1;
    }
    *view = (WindowsSnapshotView){base, info.RegionSize};
    return 0;
}

void windows_snapshot_close(WindowsSnapshotView *view) {
    if (view->base) UnmapViewOfFile(view->base);
    *view = (WindowsSnapshotView){0};
}

// The part after `cursor` (NULL: the first) with `tag`, or NULL.
static const unsigned char *next_part(const WindowsSnapshotView *view, const unsigned char *cursor, uint32_t tag,
                                      size_t *size) {
    Header header;
    memcpy(&header, view->base, sizeof(header));
    const unsigned char *part = view->base + sizeof(header);
    const unsigned char *end = view->base + view->size;
    for (uint64_t index = 0; index < header.count && part + sizeof(PartHeader) <= end; ++index) {
        PartHeader written;
        memcpy(&written, part, sizeof(written));
        const unsigned char *data = part + sizeof(written);
        if (written.size > (size_t)(end - data)) return NULL;
        part = data + padded((size_t)written.size);
        if (written.tag != tag || (cursor && data <= cursor)) continue;
        *size = (size_t)written.size;
        return data;
    }
    return NULL;
}

const void *windows_snapshot_find(const WindowsSnapshotView *view, uint32_t tag, size_t *size) {
    return next_part(view, NULL, tag, size);
}

int windows_snapshot_restore_memory(const WindowsSnapshotView *view, GuestMemory *memory,
                                    unsigned long (*protection)(unsigned permissions)) {
    size_t reservations_size, regions_size;
    const unsigned char *reservations = next_part(view, NULL, RESERVATIONS, &reservations_size);
    const unsigned char *regions = next_part(view, NULL, REGIONS, &regions_size);
    if (!reservations || !regions || regions_size < sizeof(GuestRegion)) return -1;
    for (size_t index = 0; index < reservations_size / (2 * sizeof(uint64_t)); ++index) {
        uint64_t reservation[2];
        memcpy(reservation, reservations + index * sizeof(reservation), sizeof(reservation));
        if (windows_reserve_at(memory, reservation[0], reservation[1])) return -1;
    }
    size_t count = regions_size / sizeof(GuestRegion);
    GuestRegion *copy = malloc(count * sizeof(*copy));
    if (!copy) return -1;
    memcpy(copy, regions, count * sizeof(*copy));
    const unsigned char *contents = NULL, *runs = NULL;
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = copy[index];
        if (hidden(region)) {
            // Its committed runs again, with what they held, and no access, as in the parent.
            size_t size;
            runs = next_part(view, runs, HIDDEN, &size);
            if (!runs) {
                free(copy);
                return -1;
            }
            for (size_t at = 0; at + 2 * sizeof(uint64_t) <= size;) {
                uint64_t record[2];
                memcpy(record, runs + at, sizeof(record));
                at += sizeof(record);
                if (record[0] > region.size || record[1] > region.size - record[0] || record[1] > size - at ||
                    windows_commit(memory, region.start.value + record[0], record[1], PAGE_READWRITE)) {
                    free(copy);
                    return -1;
                }
                guest_memory_write(memory, region.start.value + record[0], runs + at, (size_t)record[1]);
                at += (size_t)record[1];
                if (windows_commit(memory, region.start.value + record[0], record[1], protection(region.permissions))) {
                    free(copy);
                    return -1;
                }
            }
            continue;
        }
        if (!private(region) || !(region.permissions & GUEST_READ)) continue;
        if (!copied(region)) { // MADV_WIPEONFORK: new memory, which reads as zero
            if (windows_commit(memory, region.start.value, (size_t)region.size, protection(region.permissions))) {
                free(copy);
                return -1;
            }
            continue;
        }
        size_t size = (size_t)region.size, written;
        contents = next_part(view, contents, CONTENTS, &written);
        if (!contents || windows_commit(memory, region.start.value, size, PAGE_READWRITE)) {
            free(copy);
            return -1;
        }
        // Its pages that are not all zero; the others are, committed fresh.
        for (size_t at = 0; at + 2 * sizeof(uint64_t) <= written;) {
            uint64_t record[2];
            memcpy(record, contents + at, sizeof(record));
            at += sizeof(record);
            if (record[0] > size || record[1] > size - record[0] || record[1] > written - at) {
                free(copy);
                return -1;
            }
            windows_copy_to_guest(memory, region.start.value + record[0], contents + at, record[1]);
            at += (size_t)record[1];
        }
        DWORD native = protection(region.permissions);
        // Guest code is the engines' to translate: in a guest window nothing runs from its pages.
        if ((native != PAGE_READWRITE && windows_commit(memory, region.start.value, size, native)) ||
            ((region.permissions & GUEST_EXEC) && !memory->window &&
             !FlushInstructionCache(GetCurrentProcess(), (void *)(uintptr_t)region.start.value, size))) {
            free(copy);
            return -1;
        }
    }
    memory->stack = copy[0];
    memory->region_count = count - 1;
    memory->regions_indexed = 0;
    memory->regions = malloc((count - 1 ? count - 1 : 1) * sizeof(GuestRegion));
    if (!memory->regions) {
        free(copy);
        return -1;
    }
    memcpy(memory->regions, copy + 1, (count - 1) * sizeof(GuestRegion));
    free(copy);
    mm_forked(memory); // the parent's regions, which a fork child has unlocked
    return 0;
}
