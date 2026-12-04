#include "desktop_process.h"
#include "win_hal.h"
#include "../core/errno_map.h"
#include "../core/job_control.h"

#include <winsock2.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

void windows_desktop_resolv_conf(char *buffer, size_t capacity) {
    ULONG bytes = 0;
    if (GetNetworkParams(NULL, &bytes) != ERROR_BUFFER_OVERFLOW) return;
    FIXED_INFO *network = malloc(bytes);
    if (!network) return;
    if (GetNetworkParams(network, &bytes) == ERROR_SUCCESS) {
        size_t used = 0;
        for (IP_ADDR_STRING *server = &network->DnsServerList; server; server = server->Next) {
            const char *address = server->IpAddress.String;
            if (!*address || !strcmp(address, "0.0.0.0")) continue;
            int length = snprintf(buffer + used, capacity - used, "nameserver %s\n", address);
            if (length < 0 || (size_t)length >= capacity - used) { buffer[used] = 0; break; }
            used += (size_t)length;
        }
    }
    free(network);
}

typedef struct {
    uintptr_t address;
    size_t size;
    DWORD protection;
} SavedPages;

static int save_region(GuestRegion region, unsigned char *data, size_t capacity, size_t *used) {
    uintptr_t address = region.start.value;
    uintptr_t end = address + region.size;
    while (address < end) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery((void *)address, &info, sizeof(info)) || info.State == MEM_FREE) return -LINUX_EFAULT;
        uintptr_t limit = (uintptr_t)info.BaseAddress + info.RegionSize;
        if (limit > end) limit = end;
        size_t span = limit - address;
        if (info.State == MEM_COMMIT) {
            if (capacity - *used < sizeof(SavedPages) || span > capacity - *used - sizeof(SavedPages))
                return -LINUX_ENOMEM;
            if (data) {
                DWORD protection = info.Protect == PAGE_WRITECOPY ? PAGE_READWRITE : info.Protect;
                SavedPages pages = {address, span, protection};
                DWORD previous;
                int inaccessible = (info.Protect & (PAGE_NOACCESS | PAGE_EXECUTE | PAGE_GUARD)) != 0;
                if (inaccessible && !VirtualProtect((void *)address, span, PAGE_READONLY, &previous))
                    return -LINUX_EFAULT;
                memcpy(data + *used, &pages, sizeof(pages));
                memcpy(data + *used + sizeof(pages), (const void *)address, span);
                if (inaccessible && !VirtualProtect((void *)address, span, previous, &previous))
                    return -LINUX_EFAULT;
            }
            *used += sizeof(SavedPages) + span;
        }
        address = limit;
    }
    return 0;
}

static int save_memory(const GuestMemory *memory, unsigned char *data, size_t capacity, size_t *used) {
    *used = 0;
    int error = save_region(memory->stack, data, capacity, used);
    for (size_t i = 0; !error && i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        // Immutable archive mappings have no native section to share with the child.
        if (!(region.flags & GUEST_MAP_SHARED) || region.backing.device == GUEST_BACKING_ARCHIVE_DEVICE)
            error = save_region(region, data, capacity, used);
    }
    return error;
}

int windows_fork_memory_size(const GuestMemory *memory, size_t *size) {
    return save_memory(memory, NULL, SIZE_MAX, size);
}

int windows_fork_memory_save(const GuestMemory *memory, unsigned char *data, size_t size) {
    size_t used;
    int error = save_memory(memory, data, size, &used);
    return error ? error : used == size ? 0 : -LINUX_EIO;
}

int windows_fork_reserve(WindowsForkRange range, const GuestRegion *regions, size_t count) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    uintptr_t limit = (uintptr_t)info.lpMaximumApplicationAddress;
    if (!range.size || range.address > limit || range.size - 1 > limit - range.address ||
        range.address < (uintptr_t)info.lpMinimumApplicationAddress ||
        range.address % info.dwPageSize || range.size % info.dwPageSize)
        return -LINUX_EINVAL;
    void *address = (void *)range.address;
    if (range.section) {
        size_t mask = info.dwPageSize - 1;
        if (!range.view || range.view > range.address || range.view % info.dwAllocationGranularity ||
            !range.view_size || range.view_size > SIZE_MAX - mask ||
            range.view_offset % info.dwAllocationGranularity ||
            (range.view_access != FILE_MAP_READ && range.view_access != FILE_MAP_WRITE)) return -LINUX_EINVAL;
        size_t span = (range.view_size + mask) & ~mask;
        size_t offset = range.address - range.view;
        if (offset >= span || range.size > span - offset) return -LINUX_EINVAL;
        void *view = MapViewOfFileEx(range.section, range.view_access, (DWORD)(range.view_offset >> 32),
                                     (DWORD)range.view_offset, range.view_size, (void *)range.view);
        if (!view) return -linux_errno_from_win32(GetLastError());
        DWORD previous;
        if (!VirtualProtect(address, range.size, PAGE_NOACCESS, &previous)) return -LINUX_EIO;
        for (size_t i = 0; i < count; ++i) {
            GuestRegion region = regions[i];
            uint64_t offset = region.start.value - range.address;
            if (offset >= range.size || region.size > range.size - offset) continue;
            DWORD protection = (region.permissions & GUEST_WRITE) ? PAGE_READWRITE :
                               (region.permissions & GUEST_READ) ? PAGE_READONLY : PAGE_NOACCESS;
            if (protection != PAGE_NOACCESS &&
                !VirtualProtect((void *)(uintptr_t)region.start.value, region.size, protection, &previous))
                return -LINUX_EIO;
        }
        return 0;
    }
    if (range.address % info.dwAllocationGranularity) return -LINUX_EINVAL;
    return VirtualAlloc(address, range.size, MEM_RESERVE, PAGE_NOACCESS) == address ? 0 : -LINUX_ENOMEM;
}

int windows_fork_memory_restore(const unsigned char *data, size_t size, const WindowsForkRange *ranges, size_t count) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    while (size) {
        SavedPages pages;
        if (size < sizeof(pages)) return -LINUX_EINVAL;
        memcpy(&pages, data, sizeof(pages));
        data += sizeof(pages);
        size -= sizeof(pages);
        if (!pages.size || pages.size > size || pages.address % info.dwPageSize ||
            pages.size % info.dwPageSize) return -LINUX_EINVAL;
        size_t i = 0;
        for (; i < count; ++i) {
            size_t offset = pages.address - ranges[i].address;
            if (!ranges[i].section && offset < ranges[i].size && pages.size <= ranges[i].size - offset) break;
        }
        if (i == count) return -LINUX_EINVAL;
        void *address = (void *)pages.address;
        if (VirtualAlloc(address, pages.size, MEM_COMMIT, PAGE_READWRITE) != address)
            return -LINUX_ENOMEM;
        memcpy(address, data, pages.size);
        DWORD previous;
        if (!VirtualProtect(address, pages.size, pages.protection, &previous)) return -LINUX_EIO;
        data += pages.size;
        size -= pages.size;
    }
    return 0;
}

HANDLE windows_fork_mapping(size_t size) {
    SECURITY_ATTRIBUTES attributes = {.nLength = sizeof(attributes), .bInheritHandle = TRUE};
    return CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE,
                              (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
}

int windows_fork_launch(HANDLE mapping, HANDLE ready, HANDLE *inherit, size_t count, PROCESS_INFORMATION *child) {
    enum { PATH_LIMIT = 32767 };
    wchar_t path[PATH_LIMIT];
    DWORD length = GetModuleFileNameW(NULL, path, PATH_LIMIT);
    if (!length || length == PATH_LIMIT) return -LINUX_EIO;
    wchar_t command[PATH_LIMIT];
    int used = swprintf(command, PATH_LIMIT, L"\"%ls\" --desktop-fork %llx %llx", path,
                        (unsigned long long)(uintptr_t)mapping, (unsigned long long)(uintptr_t)ready);
    if (used < 0 || used >= PATH_LIMIT) return -LINUX_E2BIG;
    STARTUPINFOEXW startup = {.StartupInfo.cb = sizeof(startup)};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    startup.lpAttributeList = malloc(bytes);
    if (!startup.lpAttributeList) return -LINUX_ENOMEM;
    BOOL initialized = InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes);
    BOOL ok = initialized && UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                        inherit, count * sizeof(*inherit), NULL, NULL);
    if (ok) ok = CreateProcessW(path, command, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                               NULL, NULL, &startup.StartupInfo, child);
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    if (!ok) return -LINUX_EAGAIN;
    return 0;
}

enum { DESKTOP_PROCESS_LIMIT = 256 };

typedef struct {
    DWORD pid, parent;
    uint64_t start_epoch_ns;
    unsigned threads;
    KernelProcIdentity identity;
} WindowsDesktopProcess;

struct WindowsDesktopTable {
    DWORD leader;
    uint64_t user_ns, system_ns, load_sample_ns;
    double load[3];
    WindowsDesktopProcess processes[DESKTOP_PROCESS_LIMIT];
};

int windows_desktop_session_open(WindowsDesktopSession *session, HANDLE mapping, HANDLE mutex) {
    int created = !mapping;
    if (created) {
        SECURITY_ATTRIBUTES attrs = {.nLength = sizeof(attrs), .bInheritHandle = TRUE};
        mapping = windows_fork_mapping(sizeof(struct WindowsDesktopTable));
        mutex = mapping ? CreateMutexW(&attrs, FALSE, NULL) : NULL;
    }
    struct WindowsDesktopTable *table = mapping && mutex ? MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(*table)) : NULL;
    if (!table) {
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
        return -LINUX_EIO;
    }
    if (created) table->leader = GetCurrentProcessId();
    *session = (WindowsDesktopSession){mapping, mutex, table};
    return 0;
}

static int lock_session(WindowsDesktopSession *session) {
    DWORD result = WaitForSingleObject(session->mutex, INFINITE);
    return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

static WindowsDesktopProcess *desktop_process(WindowsDesktopSession *session, DWORD pid) {
    for (size_t i = 0; i < DESKTOP_PROCESS_LIMIT; ++i)
        if (session->table->processes[i].pid == pid) return &session->table->processes[i];
    return NULL;
}

static int sample_desktop_process(const WindowsDesktopProcess *entry, KernelProcSample *sample) {
    DWORD self = GetCurrentProcessId();
    HANDLE process = entry->pid == self ? GetCurrentProcess() :
        OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, entry->pid);
    if (!process) return -LINUX_ESRCH;
    int error = windows_sample_process(process, sample);
    if (entry->pid != self) CloseHandle(process);
    if (error || sample->start_epoch_ns != entry->start_epoch_ns) return -LINUX_ESRCH;
    sample->threads = entry->threads;
    if (entry->pid != self && sample->state == 'R') sample->state = 'S';
    return 0;
}

int windows_desktop_publish(WindowsDesktopSession *session, DWORD parent, const KernelProcIdentity *identity, unsigned threads) {
    DWORD pid = GetCurrentProcessId();
    if (!lock_session(session)) return -LINUX_EIO;
    WindowsDesktopProcess *entry = desktop_process(session, pid);
    if (!entry) {
        entry = desktop_process(session, 0);
        KernelProcSample sample;
        if (entry && !windows_sample_current_process(&sample)) {
            entry->start_epoch_ns = sample.start_epoch_ns;
            entry->parent = parent ? parent : 1;
            entry->pid = pid;
        } else entry = NULL;
    }
    if (entry) {
        entry->identity = *identity;
        entry->threads = threads;
    }
    ReleaseMutex(session->mutex);
    return entry ? 0 : -LINUX_EAGAIN;
}

void windows_desktop_reap(WindowsDesktopSession *session, DWORD pid, HANDLE process) {
    if (!lock_session(session)) return;
    WindowsDesktopProcess *entry = desktop_process(session, pid);
    if (entry) {
        KernelProcSample sample;
        if (!windows_sample_process(process, &sample) && sample.start_epoch_ns == entry->start_epoch_ns) {
            session->table->user_ns += sample.user_ns;
            session->table->system_ns += sample.system_ns;
        }
        entry->pid = 0;
    }
    for (size_t i = 0; i < DESKTOP_PROCESS_LIMIT; ++i)
        if (session->table->processes[i].parent == pid) session->table->processes[i].parent = 1;
    ReleaseMutex(session->mutex);
}

int windows_desktop_proc_task(WindowsDesktopSession *session, uint64_t boot, int32_t pid, KernelProcTask *task) {
    if (!lock_session(session)) return -LINUX_EIO;
    WindowsDesktopProcess *entry = desktop_process(session, (DWORD)pid);
    int error = entry ? sample_desktop_process(entry, &task->sample) : -LINUX_ESRCH;
    if (!error) {
        task->pid = pid;
        task->parent = (int32_t)entry->parent;
        task->group = task->session = (int32_t)session->table->leader;
        task->foreground = -1;
        task->start_ns = entry->start_epoch_ns > boot ? entry->start_epoch_ns - boot : 0;
        task->identity = entry->identity;
    }
    ReleaseMutex(session->mutex);
    return error;
}

int windows_desktop_proc_summary(WindowsDesktopSession *session, KernelProcSummary *summary, int32_t **pids) {
    if (!lock_session(session)) return -LINUX_EIO;
    if (pids) {
        *pids = calloc(DESKTOP_PROCESS_LIMIT, sizeof(**pids));
        if (!*pids) { ReleaseMutex(session->mutex); return -LINUX_ENOMEM; }
    }
    struct WindowsDesktopTable *table = session->table;
    summary->user_ns = table->user_ns;
    summary->system_ns = table->system_ns;
    for (size_t i = 0; i < DESKTOP_PROCESS_LIMIT; ++i) {
        const WindowsDesktopProcess *entry = &table->processes[i];
        KernelProcSample sample;
        if (!entry->pid || sample_desktop_process(entry, &sample)) continue;
        if (pids) (*pids)[summary->processes] = (int32_t)entry->pid;
        ++summary->processes;
        summary->running += sample.state == 'R';
        summary->user_ns += sample.user_ns;
        summary->system_ns += sample.system_ns;
        summary->resident_bytes += sample.resident_bytes;
    }
    guest_proc_update_load(table->load, &table->load_sample_ns, summary);
    ReleaseMutex(session->mutex);
    return 0;
}
