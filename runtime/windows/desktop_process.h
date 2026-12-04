#ifndef ELF_RUNTIME_WINDOWS_DESKTOP_PROCESS_H
#define ELF_RUNTIME_WINDOWS_DESKTOP_PROCESS_H

#include "memory.h"
#include "../core/proc.h"

typedef struct {
    uintptr_t address;
    size_t size;
    HANDLE section;
    uintptr_t view;
    uint64_t view_offset;
    size_t view_size;
    DWORD view_access;
} WindowsForkRange;

// Copy committed guest pages to anonymous shared memory between workers.
int windows_fork_memory_size(const GuestMemory *memory, size_t *size);
int windows_fork_memory_save(const GuestMemory *memory, unsigned char *data, size_t size);
int windows_fork_memory_restore(const unsigned char *data, size_t size, const WindowsForkRange *ranges, size_t count);
int windows_fork_reserve(WindowsForkRange range, const GuestRegion *regions, size_t count);
HANDLE windows_fork_mapping(size_t size);
int windows_fork_launch(HANDLE mapping, HANDLE ready, HANDLE *inherit, size_t count, PROCESS_INFORMATION *child);
void windows_desktop_resolv_conf(char *buffer, size_t capacity);

typedef struct {
    HANDLE mapping, mutex;
    struct WindowsDesktopTable *table;
} WindowsDesktopSession;

int windows_desktop_session_open(WindowsDesktopSession *session, HANDLE mapping, HANDLE mutex);
int windows_desktop_publish(WindowsDesktopSession *session, DWORD parent, const KernelProcIdentity *identity, unsigned threads);
void windows_desktop_reap(WindowsDesktopSession *session, DWORD pid, HANDLE process);
int windows_desktop_proc_task(WindowsDesktopSession *session, uint64_t boot, int32_t pid, KernelProcTask *task);
int windows_desktop_proc_summary(WindowsDesktopSession *session, KernelProcSummary *summary, int32_t **pids);

#endif
