#include "host_dir.h"
#include "rootfs.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/fd_events.h"
#include "../core/namecodec.h"

#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal NT Native API declarations (resolved dynamically from ntdll.dll).
typedef LONG NTSTATUS;
typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} NT_UNICODE_STRING;

typedef struct {
    ULONG Length;
    HANDLE RootDirectory;
    NT_UNICODE_STRING *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} NT_OBJECT_ATTRIBUTES;

typedef struct {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} NT_IO_STATUS_BLOCK;

typedef NTSTATUS (NTAPI *PFN_NtCreateFile)(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess, NT_OBJECT_ATTRIBUTES *ObjectAttributes,
    NT_IO_STATUS_BLOCK *IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes,
    ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength);
typedef NTSTATUS (NTAPI *PFN_NtSetInformationFile)(
    HANDLE handle, NT_IO_STATUS_BLOCK *status, void *information, ULONG length, ULONG type);

enum {
    NT_OBJ_CASE_INSENSITIVE      = 0x00000040u,
    NT_FILE_OPEN                 = 1u,
    NT_FILE_CREATE               = 2u,
    NT_FILE_OPEN_IF              = 3u,
    NT_FILE_OVERWRITE_IF         = 5u,
    NT_FILE_DIRECTORY_FILE       = 0x00000001u,
    NT_FILE_SYNCHRONOUS_IO_NONALERT = 0x00000020u,
    NT_FILE_NON_DIRECTORY_FILE   = 0x00000040u,
    NT_FILE_OPEN_REPARSE_POINT   = 0x00200000u,
    NT_FILE_DELETE_ON_CLOSE      = 0x00001000u,
    NT_FILE_RENAME_INFORMATION   = 10u,
    NT_STATUS_OBJECT_NAME_NOT_FOUND = (NTSTATUS)0xC0000034L,
    NT_STATUS_OBJECT_PATH_NOT_FOUND = (NTSTATUS)0xC000003AL,
    NT_STATUS_OBJECT_NAME_COLLISION = (NTSTATUS)0xC0000035L,
    NT_STATUS_ACCESS_DENIED         = (NTSTATUS)0xC0000022L,
    NT_STATUS_FILE_IS_A_DIRECTORY   = (NTSTATUS)0xC00000BAL,
    NT_STATUS_NOT_A_DIRECTORY       = (NTSTATUS)0xC0000103L,
    NT_STATUS_DIRECTORY_NOT_EMPTY   = (NTSTATUS)0xC0000101L,
    NT_STATUS_INVALID_PARAMETER     = (NTSTATUS)0xC000000DL,
};

static PFN_NtCreateFile get_nt_create_file(void) {
    static PFN_NtCreateFile fn;
    if (!fn) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) fn = (PFN_NtCreateFile)(void *)GetProcAddress(ntdll, "NtCreateFile");
    }
    return fn;
}

static int ntstatus_to_linux_errno(NTSTATUS st) {
    if (st >= 0) return 0;
    switch (st) {
    case NT_STATUS_OBJECT_NAME_NOT_FOUND:
    case NT_STATUS_OBJECT_PATH_NOT_FOUND: return LINUX_ENOENT;
    case NT_STATUS_OBJECT_NAME_COLLISION: return LINUX_EEXIST;
    case NT_STATUS_ACCESS_DENIED:         return LINUX_EACCES;
    case NT_STATUS_FILE_IS_A_DIRECTORY:   return LINUX_EISDIR;
    case NT_STATUS_NOT_A_DIRECTORY:       return LINUX_ENOTDIR;
    case NT_STATUS_DIRECTORY_NOT_EMPTY:   return LINUX_ENOTEMPTY;
    case NT_STATUS_INVALID_PARAMETER:     return LINUX_EINVAL;
    default:                              return LINUX_EIO;
    }
}

static int utf8_to_utf16(const char *s, wchar_t *out, int cap) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap);
    return n > 0 ? n - 1 : -1;
}

static int match_mount(const WindowsHostMount *m, const char *abs_path, const char **rel) {
    if (!m->active) return 0;
    size_t plen = strlen(m->mount_prefix);
    if (plen == 1 && m->mount_prefix[0] == '/' && abs_path[0] == '/') {
        *rel = abs_path + 1;
        return 1;
    }
    if (strncmp(abs_path, m->mount_prefix, plen) != 0) return 0;
    if (abs_path[plen] == '\0') { *rel = ""; return 1; }
    if (abs_path[plen] == '/')  { *rel = abs_path + plen + 1; return 1; }
    return 0;
}

int windows_host_mount_contains(const WindowsHostMount *m, const char *path) {
    const char *relative;
    return match_mount(m, path, &relative);
}

static NTSTATUS nt_open_component_attributes(HANDLE parent, const wchar_t *name, int name_len,
                                  ACCESS_MASK access, ULONG disp, ULONG opts, ULONG attributes, HANDLE *out_h) {
    PFN_NtCreateFile fn = get_nt_create_file();
    if (!fn) return NT_STATUS_ACCESS_DENIED;
    NT_UNICODE_STRING ustr = {
        .Length = (USHORT)(name_len * sizeof(wchar_t)),
        .MaximumLength = (USHORT)((name_len + 1) * sizeof(wchar_t)),
        .Buffer = (PWSTR)name,
    };
    NT_OBJECT_ATTRIBUTES oa = {
        .Length = sizeof(oa),
        .RootDirectory = parent,
        .ObjectName = &ustr,
        .Attributes = NT_OBJ_CASE_INSENSITIVE,
    };
    NT_IO_STATUS_BLOCK iosb = {0};
    return fn(out_h, access, &oa, &iosb, NULL, attributes,
              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
              disp, opts | NT_FILE_OPEN_REPARSE_POINT | NT_FILE_SYNCHRONOUS_IO_NONALERT,
              NULL, 0);
}

static NTSTATUS nt_open_component(HANDLE parent, const wchar_t *name, int name_len,
                                  ACCESS_MASK access, ULONG disp, ULONG opts, HANDLE *out_h) {
    return nt_open_component_attributes(parent, name, name_len, access, disp, opts, FILE_ATTRIBUTE_NORMAL, out_h);
}

enum { GUEST_LINK_ATTRIBUTES = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM };
static const char guest_link_magic[] = "VMIALNK1";

static int guest_link_staging_name(wchar_t *name, size_t capacity) {
    static LONG sequence;
    // This raw name cannot be produced by namecodec and getdents skips it.
    return swprintf(name, capacity, L".vx~link-%lx-%llx-%lx",
                    (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64(),
                    (unsigned long)InterlockedIncrement(&sequence));
}

static int guest_link_attributes(DWORD attributes, int enabled) {
    return enabled && !(attributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (attributes & GUEST_LINK_ATTRIBUTES) == GUEST_LINK_ATTRIBUTES;
}

static int backing_attributes(HANDLE handle, DWORD *attributes) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info)) return -linux_errno_from_win32(GetLastError());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return -LINUX_ELOOP;
    *attributes = info.dwFileAttributes;
    return 0;
}

typedef struct {
    char *slot, *backing;
} HostDentry;

typedef struct {
    HostDentry *entries;
    size_t count;
    uint64_t next_hidden;
} HostDentries;

struct WindowsHostNamespace {
    HANDLE directory, mutex, section;
    volatile LONG *version;
    LONG loaded;
    HostDentries table;
};

static const wchar_t namespace_name[] = L".vx~namespace";
static const wchar_t namespace_snapshot[] = L"entries";

static void free_dentries(HostDentries *table) {
    for (size_t i = 0; i < table->count; ++i) {
        free(table->entries[i].slot);
        free(table->entries[i].backing);
    }
    free(table->entries);
    *table = (HostDentries){0};
}

static const char *dentry_lookup(const HostDentries *table, const char *slot, int reverse) {
    for (size_t i = 0; i < table->count; ++i) {
        const HostDentry *entry = &table->entries[i];
        if (!strcmp(reverse ? entry->backing : entry->slot, slot))
            return reverse ? entry->slot : entry->backing;
    }
    return slot;
}

static int set_dentry(HostDentries *table, const char *slot, const char *backing) {
    size_t i = 0;
    while (i < table->count && strcmp(table->entries[i].slot, slot)) ++i;
    if (!strcmp(slot, backing)) {
        if (i < table->count) {
            free(table->entries[i].slot);
            free(table->entries[i].backing);
            table->entries[i] = table->entries[--table->count];
        }
        return 0;
    }
    char *target = _strdup(backing);
    if (!target) return -LINUX_ENOMEM;
    if (i == table->count) {
        char *name = _strdup(slot);
        if (!name) { free(target); return -LINUX_ENOMEM; }
        HostDentry *entries = realloc(table->entries, (i + 1) * sizeof(*entries));
        if (!entries) { free(name); free(target); return -LINUX_ENOMEM; }
        table->entries = entries;
        entries[i] = (HostDentry){.slot = name};
        ++table->count;
    }
    free(table->entries[i].backing);
    table->entries[i].backing = target;
    return 0;
}

// Each key is an immediate child of a backing directory. Keys survive a
// directory exchange because neither its backing path nor its children move.
static int resolve_dentry(const HostDentries *table, const char *relative, char *out,
                          char *slot, int reverse) {
    const size_t capacity = KERNEL_VFS_PATH_MAX;
    if (!table->count || !*relative) {
        if (strlen(relative) >= capacity) return -LINUX_ENAMETOOLONG;
        strcpy(out, relative);
        if (slot) strcpy(slot, relative);
        return 0;
    }
    if (reverse) {
        char current[KERNEL_VFS_PATH_MAX];
        if (strlen(relative) >= capacity) return -LINUX_ENAMETOOLONG;
        strcpy(current, relative);
        size_t used = capacity - 1;
        out[used] = 0;
        for (size_t steps = 0; *current; ++steps) {
            if (steps >= capacity) return -LINUX_ELOOP;
            const char *key = dentry_lookup(table, current, 1);
            const char *slash = strrchr(key, '/');
            if (slash == key) return -LINUX_ENOENT;
            const char *name = slash ? slash + 1 : key;
            size_t length = strlen(name);
            if (length + (used != capacity - 1) > used) return -LINUX_ENAMETOOLONG;
            if (used != capacity - 1) out[--used] = '/';
            used -= length;
            memcpy(out + used, name, length);
            size_t parent = slash ? (size_t)(slash - key) : 0;
            memmove(current, key, parent);
            current[parent] = 0;
        }
        memmove(out, out + used, capacity - used);
        return 0;
    }
    char key[KERNEL_VFS_PATH_MAX];
    out[0] = 0;
    for (const char *component = relative; *component;) {
        const char *slash = strchr(component, '/');
        size_t length = slash ? (size_t)(slash - component) : strlen(component);
        size_t parent = strlen(out);
        if (parent + !!parent + length >= capacity) return -LINUX_ENAMETOOLONG;
        memcpy(key, out, parent);
        if (parent) key[parent++] = '/';
        memcpy(key + parent, component, length);
        key[parent + length] = 0;
        strcpy(out, dentry_lookup(table, key, 0));
        if (!slash) break;
        component = slash + 1;
    }
    if (slot) strcpy(slot, key);
    return 0;
}

typedef struct {
    char magic[8];
    uint64_t next_hidden;
} DentryHeader;

static int valid_dentry_path(const char *path) {
    if (*path == '/') ++path;
    do {
        size_t length = strcspn(path, "/");
        if (!length || length > 255 ||
            (path[0] == '.' && (length == 1 || (length == 2 && path[1] == '.')))) return 0;
        path += length;
    } while (*path++ == '/');
    return 1;
}

static int namespace_read(WindowsHostNamespace *names) {
    HostDentries table = {0};
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(names->directory, namespace_snapshot, 7, FILE_GENERIC_READ,
                                        NT_FILE_OPEN, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status < 0) {
        if (status != NT_STATUS_OBJECT_NAME_NOT_FOUND) return -ntstatus_to_linux_errno(status);
        file = INVALID_HANDLE_VALUE;
    }
    int error = 0;
    if (file != INVALID_HANDLE_VALUE) {
        DWORD attributes, got;
        LARGE_INTEGER length;
        DentryHeader header;
        error = backing_attributes(file, &attributes);
        if (!error && (!GetFileSizeEx(file, &length) || length.QuadPart < (LONGLONG)sizeof(header) ||
                       length.QuadPart > MAXDWORD)) error = -LINUX_EIO;
        if (!error && (!ReadFile(file, &header, sizeof(header), &got, NULL) || got != sizeof(header) ||
                       memcmp(header.magic, "VMDENT1", 8))) error = -LINUX_EIO;
        if (!error) {
            DWORD size = (DWORD)length.QuadPart - sizeof(header);
            char *data = size ? malloc(size) : NULL;
            if (size && !data) error = -LINUX_ENOMEM;
            else if (size && (!ReadFile(file, data, size, &got, NULL) || got != size)) error = -LINUX_EIO;
            table.next_hidden = header.next_hidden;
            for (size_t pos = 0; !error && pos < size;) {
                char *key = data + pos, *end = memchr(key, 0, size - pos);
                if (!end || end == key || end - key >= KERNEL_VFS_PATH_MAX) { error = -LINUX_EIO; break; }
                char *target = end + 1;
                end = memchr(target, 0, size - (target - data));
                if (!end || end == target || end - target >= KERNEL_VFS_PATH_MAX) { error = -LINUX_EIO; break; }
                if (!valid_dentry_path(key) || !valid_dentry_path(target) ||
                    dentry_lookup(&table, key, 0) != key || dentry_lookup(&table, target, 1) != target) {
                    error = -LINUX_EIO;
                    break;
                }
                error = set_dentry(&table, key, target);
                pos = (size_t)(end + 1 - data);
            }
            free(data);
        }
        CloseHandle(file);
    }
    if (error) free_dentries(&table);
    else {
        free_dentries(&names->table);
        names->table = table;
    }
    return error;
}

static int namespace_lock(WindowsHostNamespace *names) {
    DWORD state = WaitForSingleObject(names->mutex, INFINITE);
    return state == WAIT_OBJECT_0 || state == WAIT_ABANDONED ? 0 : -LINUX_EIO;
}

int windows_host_namespace_begin(WindowsHostMount *m, int writing) {
    WindowsHostNamespace *names = m->names;
    if (!names) return 0;
    LONG version = __atomic_load_n(names->version, __ATOMIC_ACQUIRE);
    if (!writing && names->loaded == version) return 0;
    int error = namespace_lock(names);
    if (error) return error;
    version = __atomic_load_n(names->version, __ATOMIC_RELAXED);
    if (version != names->loaded) {
        error = namespace_read(names);
        if (!error) {
            if (version & 1) version = InterlockedIncrement(names->version);
            names->loaded = version;
        }
    }
    if (!writing || error) ReleaseMutex(names->mutex);
    return error;
}

void windows_host_namespace_end(WindowsHostMount *m, int writing) {
    if (writing && m->names) ReleaseMutex(m->names->mutex);
}

static void namespace_close(WindowsHostNamespace *names) {
    if (!names) return;
    free_dentries(&names->table);
    if (names->version) UnmapViewOfFile((const void *)names->version);
    if (names->section) CloseHandle(names->section);
    if (names->mutex) CloseHandle(names->mutex);
    if (names->directory != INVALID_HANDLE_VALUE) CloseHandle(names->directory);
    free(names);
}

int windows_host_mount_enable_namespace(WindowsHostMount *m) {
    WindowsHostNamespace *names = calloc(1, sizeof(*names));
    if (!names) return -LINUX_ENOMEM;
    names->directory = INVALID_HANDLE_VALUE;
    names->loaded = -1;
    NTSTATUS status = nt_open_component(m->root_dir, namespace_name,
        (int)(sizeof(namespace_name) / sizeof(*namespace_name) - 1), FILE_GENERIC_READ | FILE_GENERIC_WRITE,
        NT_FILE_OPEN_IF, NT_FILE_DIRECTORY_FILE, &names->directory);
    BY_HANDLE_FILE_INFORMATION info;
    DWORD attributes;
    int error = status < 0 ? -ntstatus_to_linux_errno(status) : backing_attributes(names->directory, &attributes);
    if (!error && !GetFileInformationByHandle(names->directory, &info)) error = -LINUX_EIO;
    if (!error) {
        wchar_t name[112];
        int length = swprintf(name, 112, L"Local\\VMIA.dentries.%lx.%lx.%lx",
                              info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow);
        if (length < 0) error = -LINUX_EIO;
        if (!error) {
            names->mutex = CreateMutexW(NULL, FALSE, name);
            if (!names->mutex) error = -linux_errno_from_win32(GetLastError());
        }
        if (!error) {
            wcscat(name, L".version");
            names->section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(LONG), name);
            if (!names->section) error = -linux_errno_from_win32(GetLastError());
        }
        if (!error) {
            names->version = MapViewOfFile(names->section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(LONG));
            if (!names->version) error = -linux_errno_from_win32(GetLastError());
        }
    }
    if (!error) {
        m->names = names;
        error = windows_host_namespace_begin(m, 0);
    }
    if (error) {
        m->names = NULL;
        namespace_close(names);
    }
    return error;
}

// Walk parent directories relative to m->root_dir, encoding each component via namecodec.
static int walk_backing_parent(const WindowsHostMount *m, const char *rel,
                       HANDLE *out_dir, int *owns_dir, wchar_t leaf_w[512], int *leaf_wlen) {
    *out_dir = m->root_dir;
    *owns_dir = 0;
    if (!*rel) {
        leaf_w[0] = L'\0';
        *leaf_wlen = 0;
        return 0;
    }
    HANDLE cur = *rel == '/' && m->names ? m->names->directory : m->root_dir;
    int owned = 0;
    const char *p = *rel == '/' ? rel + 1 : rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        char encoded[512];
        int elen = namecodec_encode(p, clen, encoded, sizeof(encoded));
        if (elen < 0) { if (owned) CloseHandle(cur); return elen; }
        wchar_t wcomp[512];
        int wlen = utf8_to_utf16(encoded, wcomp, 512);
        if (wlen < 0) { if (owned) CloseHandle(cur); return -LINUX_EINVAL; }
        if (!slash) {
            memcpy(leaf_w, wcomp, (size_t)(wlen + 1) * sizeof(wchar_t));
            *leaf_wlen = wlen;
            *out_dir = cur;
            *owns_dir = owned;
            return 0;
        }
        HANDLE next = INVALID_HANDLE_VALUE;
        NTSTATUS st = nt_open_component(cur, wcomp, wlen, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                        NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &next);
        if (owned) CloseHandle(cur);
        if (st < 0) return -ntstatus_to_linux_errno(st);
        DWORD attributes;
        int error = backing_attributes(next, &attributes);
        if (error) { CloseHandle(next); return error; }
        cur = next;
        owned = 1;
        p = slash + 1;
    }
}

static int walk_mapped_parent(const WindowsHostMount *m, const char *rel, HANDLE *out_dir,
                              int *owns_dir, wchar_t leaf[512], int *length) {
    char backing[KERNEL_VFS_PATH_MAX];
    int error = resolve_dentry(&m->names->table, rel, backing, NULL, 0);
    return error ? error : walk_backing_parent(m, backing, out_dir, owns_dir, leaf, length);
}

static int walk_parent(const WindowsHostMount *m, const char *rel, HANDLE *out_dir,
                       int *owns_dir, wchar_t leaf[512], int *length) {
    if (m->names && m->names->table.count) {
        if (strchr(rel, '/')) return walk_mapped_parent(m, rel, out_dir, owns_dir, leaf, length);
        rel = dentry_lookup(&m->names->table, rel, 0);
    }
    return walk_backing_parent(m, rel, out_dir, owns_dir, leaf, length);
}

int windows_host_namespace_path(WindowsHostMount *m, const char *path, char *out, int reverse) {
    const char *relative;
    if (!match_mount(m, path, &relative) || !m->names || !m->names->table.count)
        return 1;
    size_t prefix = strlen(m->mount_prefix);
    if (*relative && prefix > 1) ++prefix;
    char resolved[KERNEL_VFS_PATH_MAX];
    int error = resolve_dentry(&m->names->table, relative, resolved, NULL, reverse);
    if (error) return error;
    size_t size = strlen(resolved);
    if (size >= KERNEL_VFS_PATH_MAX - prefix) return -LINUX_ENAMETOOLONG;
    memcpy(out, path, prefix);
    memcpy(out + prefix, resolved, size + 1);
    return 0;
}

typedef struct {
    volatile LONG flags;
    char memfd_name[250];
    int guest_links;
} HostFileStatus;

typedef struct {
    HANDLE handle;
    HANDLE memfd_anchor;
    char *memfd_name;
    int is_dir;
    int guest_links;
    unsigned open_flags;
    HANDLE flags_section;
    HostFileStatus *shared_status;
    int64_t offset;
    FILE_ID_BOTH_DIR_INFO *dir_buffer;
    FILE_ID_BOTH_DIR_INFO *dir_entry;
    int restart_dir;
    char *path;
    WindowsHostMount *mount;
    size_t moved_entry;
    int directory_eof;
    GuestFdResource base_directory;
    int base_done;
} HostDirFile;

static int64_t hfile_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if ((open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (!len) return 0;
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD got = 0;
    if (!ReadFile(f->handle, buf, chunk, &got, NULL))
        return -linux_errno_from_win32(GetLastError());
    f->offset += got;
    return (int64_t)got;
}

static int64_t hfile_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if ((open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (!len) return 0;
    if (open_flags & KOPEN_APPEND) {
        LARGE_INTEGER zero = {0}, end = {0};
        if (SetFilePointerEx(f->handle, zero, &end, FILE_END)) f->offset = end.QuadPart;
    }
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD put = 0;
    if (!WriteFile(f->handle, buf, chunk, &put, NULL))
        return -linux_errno_from_win32(GetLastError());
    f->offset += put;
    return (int64_t)put;
}

static int64_t hfile_pread(void *obj, void *buf, size_t len, int64_t offset) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (f->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = offset};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD got = 0;
    BOOL ok = ReadFile(f->handle, buf, chunk, &got, NULL);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? (int64_t)got : -linux_errno_from_win32(err);
}

static int64_t hfile_pwrite(void *obj, const void *buf, size_t len, int64_t offset) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (f->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = offset};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD put = 0;
    BOOL ok = WriteFile(f->handle, buf, chunk, &put, NULL);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? (int64_t)put : -linux_errno_from_win32(err);
}

static int64_t hfile_lseek(void *obj, int64_t offset, int whence) {
    HostDirFile *f = obj;
    if (f->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (f->is_dir) {
        if (!offset && whence == 1) return f->offset;
        if (offset || whence) return -LINUX_EINVAL;
        f->offset = 0;
        f->dir_entry = NULL;
        f->restart_dir = 1;
        f->directory_eof = 0;
        f->moved_entry = 0;
        f->base_done = 0;
        if (f->base_directory.metadata) windows_rootfs_seek(f->base_directory, 0, 0);
        return 0;
    }
    if (whence < 0 || whence > 2) return -LINUX_EINVAL;
    DWORD method = whence == 0 ? FILE_BEGIN : whence == 1 ? FILE_CURRENT : FILE_END;
    LARGE_INTEGER dist = {.QuadPart = offset}, out = {0};
    if (!SetFilePointerEx(f->handle, dist, &out, method))
        return -linux_errno_from_win32(GetLastError());
    f->offset = out.QuadPart;
    return out.QuadPart;
}

static int hfile_ftruncate(void *obj, int64_t length) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    if (length < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = length};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    BOOL ok = SetEndOfFile(f->handle);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? 0 : -linux_errno_from_win32(err);
}

static KernelTimespec file_timespec(FILETIME value) {
    const int64_t epoch = INT64_C(11644473600);
    uint64_t ticks = ((uint64_t)value.dwHighDateTime << 32) | value.dwLowDateTime;
    return (KernelTimespec){(int64_t)(ticks / 10000000) - epoch, (int64_t)(ticks % 10000000) * 100};
}

static int fill_stat_from_handle(HANDLE h, int guest_links, KernelStat *out) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info))
        return -linux_errno_from_win32(GetLastError());
    memset(out, 0, sizeof(*out));
    out->ino = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    int is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out->mode = is_dir ? 0040755u : 0100644u;
    out->nlink = info.nNumberOfLinks ? info.nNumberOfLinks : 1;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->size = is_dir ? 0 : (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow);
    if (guest_link_attributes(info.dwFileAttributes, guest_links)) {
        out->mode = 0120777u;
        out->size = out->size >= (int64_t)sizeof(guest_link_magic) - 1 ?
                    out->size - (int64_t)(sizeof(guest_link_magic) - 1) : 0;
    }
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    out->atime = file_timespec(info.ftLastAccessTime);
    out->mtime = file_timespec(info.ftLastWriteTime);
    out->btime = file_timespec(info.ftCreationTime);
    out->has_btime = 1;
    return 0;
}

static int hfile_stat(void *obj, KernelStat *out) {
    HostDirFile *file = obj;
    int error = fill_stat_from_handle(file->handle, file->guest_links, out);
    if (!error && file->memfd_anchor) {
        out->mode = 0100777u;
        out->nlink = 0;
    }
    return error;
}

static const char *direct_child(const char *parent, const char *path) {
    size_t length = strlen(parent);
    if (length) {
        if (strncmp(parent, path, length) || path[length] != '/') return NULL;
        path += length + 1;
    }
    return *path && !strchr(path, '/') ? path : NULL;
}

static const char *project_child(const HostDentries *table, const char *parent, const char *name) {
    char child[KERNEL_VFS_PATH_MAX];
    int size = snprintf(child, sizeof(child), "%s%s%s", parent, *parent ? "/" : "", name);
    if (size < 0 || (size_t)size >= sizeof(child)) return NULL;
    const char *slot = dentry_lookup(table, child, 1);
    return slot == child ? name : direct_child(parent, slot);
}

static int stat_backing(const WindowsHostMount *m, const char *relative, KernelStat *out) {
    HANDLE parent, file = INVALID_HANDLE_VALUE;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_backing_parent(m, relative, &parent, &owned, leaf, &length);
    if (error) return error;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                        NT_FILE_OPEN, 0, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    error = fill_stat_from_handle(file, m->guest_links, out);
    CloseHandle(file);
    return error;
}

static size_t emit_host_dirent(HostDirFile *f, unsigned char *buffer, size_t capacity,
                              const char *name, size_t length, uint64_t inode, uint8_t type) {
    enum { DIRENT_HEADER = 19 };
    uint16_t size = (uint16_t)((DIRENT_HEADER + length + 1 + 7) & ~(size_t)7);
    if (size > capacity) return 0;
    int64_t next_offset = ++f->offset;
    memset(buffer, 0, size);
    memcpy(buffer, &inode, sizeof(inode));
    memcpy(buffer + 8, &next_offset, sizeof(next_offset));
    memcpy(buffer + 16, &size, sizeof(size));
    buffer[18] = type;
    memcpy(buffer + DIRENT_HEADER, name, length);
    return size;
}

static int64_t getdents_moved(HostDirFile *f, const char *parent, const HostDentries *table,
                             unsigned char *buffer, size_t capacity, size_t written) {
    while (f->moved_entry < table->count) {
        const HostDentry *entry = &table->entries[f->moved_entry];
        const char *name = direct_child(parent, entry->slot);
        if (name && !direct_child(parent, entry->backing) &&
            (!f->base_directory.metadata ||
             !windows_rootfs_directory_has(f->base_directory, name, strlen(name)))) {
            KernelStat stat;
            int error = stat_backing(f->mount, entry->backing, &stat);
            if (error && error != -LINUX_ENOENT) return written ? (int64_t)written : error;
            if (!error) {
                size_t size = emit_host_dirent(f, buffer + written, capacity - written, name, strlen(name),
                                               stat.ino, (uint8_t)(stat.mode >> 12));
                if (!size) return written ? (int64_t)written : -LINUX_EINVAL;
                written += size;
            }
        }
        ++f->moved_entry;
    }
    return (int64_t)written;
}

static int64_t hfile_getdents(void *obj, void *buffer, size_t capacity) {
    enum { QUERY_SIZE = 16384, DT_DIR = 4, DT_REG = 8, DT_LNK = 10 };
    HostDirFile *f = obj;
    if (f->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (!f->is_dir) return -LINUX_ENOTDIR;
    if (f->base_directory.metadata && !f->base_done) {
        int64_t result = windows_rootfs_getdents(f->base_directory, buffer, capacity);
        if (result) {
            if (result > 0) f->offset = windows_rootfs_seek(f->base_directory, 0, 1);
            return result;
        }
        f->base_done = 1;
    }
    if (!f->dir_buffer) {
        f->dir_buffer = malloc(QUERY_SIZE);
        if (!f->dir_buffer) return -LINUX_ENOMEM;
    }
    const char *parent = NULL;
    const HostDentries *table = f->mount && f->mount->names ? &f->mount->names->table : NULL;
    if (table && (!table->count || !match_mount(f->mount, f->path, &parent))) table = NULL;
    size_t written = 0;
    while (written < capacity) {
        if (!f->dir_entry) {
            if (f->directory_eof) break;
            FILE_INFO_BY_HANDLE_CLASS info = f->restart_dir ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo;
            if (!GetFileInformationByHandleEx(f->handle, info, f->dir_buffer, QUERY_SIZE)) {
                DWORD error = GetLastError();
                if (error != ERROR_NO_MORE_FILES) return written ? (int64_t)written : -linux_errno_from_win32(error);
                f->directory_eof = 1;
                break;
            }
            f->restart_dir = 0;
            f->dir_entry = f->dir_buffer;
        }
        const FILE_ID_BOTH_DIR_INFO *entry = f->dir_entry;
        char host_name[1024], guest_name[1024];
        int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry->FileName,
                                      (int)(entry->FileNameLength / sizeof(wchar_t)), host_name,
                                      sizeof(host_name), NULL, NULL);
        const char staging_prefix[] = ".vx~link-";
        int staging = f->guest_links && size >= (int)sizeof(staging_prefix) - 1 &&
                      !memcmp(host_name, staging_prefix, sizeof(staging_prefix) - 1);
        const char metadata[] = ".vx~namespace";
        int reserved = f->mount && f->mount->names && size == (int)sizeof(metadata) - 1 &&
                       !memcmp(host_name, metadata, sizeof(metadata) - 1);
        int length = size > 0 && !staging && !reserved ?
            namecodec_decode(host_name, (size_t)size, guest_name, sizeof(guest_name)) : 0;
        const char *name = guest_name;
        if (table && length > 0 && strcmp(name, ".") && strcmp(name, "..")) {
            name = project_child(table, parent, name);
            length = name ? (int)strlen(name) : 0;
        }
        if (length > 0 && (!f->base_directory.metadata ||
            !windows_rootfs_directory_has(f->base_directory, name, (size_t)length))) {
            uint64_t ino = (uint64_t)entry->FileId.QuadPart;
            uint8_t type;
            if ((entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                guest_link_attributes(entry->FileAttributes, f->guest_links)) type = DT_LNK;
            else type = (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
            size_t record_size = emit_host_dirent(f, (unsigned char *)buffer + written, capacity - written,
                                                  name, (size_t)length, ino, type);
            if (!record_size) return written ? (int64_t)written : -LINUX_EINVAL;
            written += record_size;
        }
        f->dir_entry = entry->NextEntryOffset
            ? (FILE_ID_BOTH_DIR_INFO *)((unsigned char *)f->dir_entry + entry->NextEntryOffset) : NULL;
    }
    if (capacity && table && f->directory_eof)
        return getdents_moved(f, parent, table, buffer, capacity, written);
    return capacity ? (int64_t)written : -LINUX_EINVAL;
}

static int hfile_statfs(void *obj, KernelStatfs *out) {
    (void)obj;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_EXT4_SUPER_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 1048576;
    out->f_bfree = 524288;
    out->f_bavail = 524288;
    out->f_namelen = 255;
    return 0;
}

static uint32_t hfile_poll_mask(void *obj) {
    (void)obj;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int hfile_get_flags(void *obj) {
    HostDirFile *file = obj;
    return file->shared_status ? __atomic_load_n(&file->shared_status->flags, __ATOMIC_RELAXED) : (int)file->open_flags;
}
static int hfile_set_flags(void *obj, unsigned flags) {
    HostDirFile *f = obj;
    if (f->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    unsigned updated = (f->open_flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY)) |
                       (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    if (f->shared_status) __atomic_store_n(&f->shared_status->flags, (LONG)updated, __ATOMIC_RELAXED);
    else f->open_flags = updated;
    return 0;
}

static void hfile_close(void *obj) {
    HostDirFile *f = obj;
    CloseHandle(f->handle);
    if (f->shared_status) UnmapViewOfFile(f->shared_status);
    if (f->flags_section) CloseHandle(f->flags_section);
    if (f->memfd_anchor && f->memfd_anchor != f->handle) CloseHandle(f->memfd_anchor);
    free(f->memfd_name);
    free(f->dir_buffer);
    free(f->path);
    if (f->base_directory.close) f->base_directory.close(f->base_directory);
    free(f);
}

static const KernelFileOps host_dir_file_ops = {
    .read = hfile_read,
    .write = hfile_write,
    .pread = hfile_pread,
    .pwrite = hfile_pwrite,
    .lseek = hfile_lseek,
    .getdents = hfile_getdents,
    .ftruncate = hfile_ftruncate,
    .poll_mask = hfile_poll_mask,
    .get_flags = hfile_get_flags,
    .set_flags = hfile_set_flags,
    .stat = hfile_stat,
    .statfs = hfile_statfs,
    .close = hfile_close,
};

HANDLE windows_host_file_handle(GuestFdResource resource, unsigned *open_flags) {
    if (resource.ops != &host_dir_file_ops) return INVALID_HANDLE_VALUE;
    HostDirFile *file = resource.metadata;
    *open_flags = (unsigned)hfile_get_flags(file);
    return file->handle;
}

int windows_host_file_snapshot(GuestFdResource resource, unsigned char **bytes, size_t *size) {
    if (resource.ops != &host_dir_file_ops) return -LINUX_EBADF;
    HostDirFile *file = resource.metadata;
    unsigned flags = (unsigned)hfile_get_flags(file);
    if (flags & KOPEN_PATH) return -LINUX_EBADF;
    if (file->is_dir) return -LINUX_ENODEV;
    if (flags & KOPEN_WRONLY) return -LINUX_EACCES;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file->handle, &length)) return -linux_errno_from_win32(GetLastError());
    if (length.QuadPart <= 0 || (uint64_t)length.QuadPart > SIZE_MAX) return -LINUX_EINVAL;
    // A native section would pin the file while a package replaces it.
    size_t count = (size_t)length.QuadPart;
    unsigned char *copy = malloc(count);
    if (!copy) return -LINUX_ENOMEM;
    for (size_t offset = 0; offset < count;) {
        int64_t got = hfile_pread(file, copy + offset, count - offset, (int64_t)offset);
        if (got <= 0) {
            free(copy);
            return got < 0 ? (int)got : -LINUX_EIO;
        }
        offset += (size_t)got;
    }
    *bytes = copy;
    *size = count;
    return 0;
}

HANDLE windows_host_file_shared_flags(GuestFdResource resource) {
    return resource.ops == &host_dir_file_ops ? ((HostDirFile *)resource.metadata)->flags_section : NULL;
}

int windows_host_file_attach_flags(GuestFdResource resource, HANDLE section) {
    HostDirFile *file = resource.metadata;
    HostFileStatus *status = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*status));
    if (!status) {
        int error = -linux_errno_from_win32(GetLastError());
        CloseHandle(section);
        return error;
    }
    file->flags_section = section;
    file->shared_status = status;
    return 0;
}

int windows_host_file_share_flags(GuestFdResource resource, HANDLE *section) {
    if (resource.ops != &host_dir_file_ops) return -LINUX_EOPNOTSUPP;
    HostDirFile *file = resource.metadata;
    if (!file->flags_section) {
        HANDLE created = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                            sizeof(HostFileStatus), NULL);
        if (!created) return -linux_errno_from_win32(GetLastError());
        int error = windows_host_file_attach_flags(resource, created);
        if (error) return error;
        __atomic_store_n(&file->shared_status->flags, (LONG)file->open_flags, __ATOMIC_RELAXED);
        file->shared_status->guest_links = file->guest_links;
        if (file->memfd_name) strcpy(file->shared_status->memfd_name, file->memfd_name);
    }
    *section = file->flags_section;
    return 0;
}

const char *windows_host_directory_path(GuestFdResource resource) {
    if (resource.ops != &host_dir_file_ops) return NULL;
    return ((HostDirFile *)resource.metadata)->path;
}

int windows_host_set_directory_path(GuestFdResource resource, WindowsHostMount *m, const char *path,
                                     const char *logical, int merge_packed) {
    HostDirFile *file = resource.metadata;
    if (resource.ops != &host_dir_file_ops) return -LINUX_ENOTDIR;
    file->is_dir = 1;
    file->mount = m;
    file->path = _strdup(path);
    if (!file->path) return -LINUX_ENOMEM;
    if (!merge_packed) return 0;
    int error = windows_rootfs_open_resource(logical, KOPEN_DIRECTORY, &file->base_directory);
    return error == -LINUX_ENOENT || error == -LINUX_ENOTDIR ? 0 : error;
}

int windows_host_file_flock(GuestFdResource resource, unsigned flags) {
    if (resource.ops != &host_dir_file_ops) return 0;
    enum { LOCK_SH = 1, LOCK_EX = 2, LOCK_NB = 4, LOCK_UN = 8 };
    HANDLE handle = ((HostDirFile *)resource.metadata)->handle;
    OVERLAPPED offset = {0};
    if ((flags & ~LOCK_NB) == LOCK_UN) {
        if (UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &offset) || GetLastError() == ERROR_NOT_LOCKED) return 0;
    } else {
        if ((flags & ~LOCK_NB) != LOCK_SH && (flags & ~LOCK_NB) != LOCK_EX) return -LINUX_EINVAL;
        DWORD operation = (flags & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0;
        if (flags & LOCK_NB) operation |= LOCKFILE_FAIL_IMMEDIATELY;
        if (LockFileEx(handle, operation, 0, MAXDWORD, MAXDWORD, &offset)) return 0;
        if (GetLastError() == ERROR_LOCK_VIOLATION) return -LINUX_EAGAIN;
    }
    return -linux_errno_from_win32(GetLastError());
}

int windows_host_file_sync(GuestFdResource resource) {
    if (resource.ops != &host_dir_file_ops) return 0;
    HostDirFile *file = resource.metadata;
    if (file->is_dir || (file->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return 0;
    return FlushFileBuffers(file->handle) ? 0 : -linux_errno_from_win32(GetLastError());
}

int windows_host_file_guest_links(GuestFdResource resource) {
    return resource.ops == &host_dir_file_ops && ((HostDirFile *)resource.metadata)->guest_links;
}

int windows_host_file_import(HANDLE handle, unsigned open_flags, int guest_links, GuestFdResource *resource) {
    HostDirFile *file = calloc(1, sizeof(*file));
    if (!file) { CloseHandle(handle); return -LINUX_ENOMEM; }
    *file = (HostDirFile){.handle = handle, .is_dir = (open_flags & KOPEN_DIRECTORY) != 0,
                         .open_flags = open_flags, .guest_links = guest_links};
    *resource = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &host_dir_file_ops};
    return 0;
}

int windows_host_file_import_shared(HANDLE handle, HANDLE anchor, unsigned flags, HANDLE section,
                                    GuestFdResource *resource) {
    int error = windows_host_file_import(handle, flags, 0, resource);
    if (error) {
        if (anchor) CloseHandle(anchor);
        CloseHandle(section);
        return error;
    }
    HostDirFile *file = resource->metadata;
    file->memfd_anchor = anchor;
    error = windows_host_file_attach_flags(*resource, section);
    if (!error) file->guest_links = file->shared_status->guest_links;
    if (!error && anchor) {
        if (memchr(file->shared_status->memfd_name, 0, sizeof(file->shared_status->memfd_name)))
            file->memfd_name = _strdup(file->shared_status->memfd_name);
        if (!file->memfd_name) error = -LINUX_ENOMEM;
    }
    if (error) hfile_close(file);
    return error;
}

int windows_memfd_import(HANDLE handle, HANDLE anchor, unsigned flags, const char *name, GuestFdResource *resource) {
    int error = windows_host_file_import(handle, flags, 0, resource);
    if (error) {
        if (anchor != handle) CloseHandle(anchor);
        return error;
    }
    HostDirFile *file = resource->metadata;
    file->memfd_anchor = anchor;
    file->memfd_name = _strdup(name);
    if (!file->memfd_name) {
        hfile_close(file);
        return -LINUX_ENOMEM;
    }
    return 0;
}

int windows_is_memfd(GuestFdResource resource) {
    return resource.ops == &host_dir_file_ops && ((const HostDirFile *)resource.metadata)->memfd_anchor;
}

const char *windows_memfd_backing(GuestFdResource resource, HANDLE *anchor) {
    if (!windows_is_memfd(resource)) return NULL;
    const HostDirFile *file = resource.metadata;
    *anchor = file->memfd_anchor;
    return file->memfd_name;
}

int windows_memfd_describe(GuestFdResource resource, char *out, size_t capacity) {
    if (!windows_is_memfd(resource)) return -1;
    const HostDirFile *file = resource.metadata;
    snprintf(out, capacity, "/memfd:%s (deleted)", file->memfd_name);
    return 0;
}

static DWORD memfd_directory(wchar_t *path, DWORD capacity) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    DWORD container = 0, length;
    BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &length);
    CloseHandle(token);
    if (!ok) return 0;
    if (!container) return GetTempPathW(capacity, path);
    length = GetModuleFileNameW(NULL, path, capacity);
    if (!length || length >= capacity) return 0;
    wchar_t *separator = wcsrchr(path, L'\\');
    return separator ? (DWORD)(separator - path + 1) : 0;
}

int windows_memfd_create(const char *name, uint64_t flags, GuestFdResource *resource) {
    enum { MEMFD_CLOEXEC = 1, MEMFD_ALLOW_SEALING = 2 };
    if (flags & ~(uint64_t)(MEMFD_CLOEXEC | MEMFD_ALLOW_SEALING)) return -LINUX_EINVAL;
    wchar_t path[MAX_PATH + 48];
    DWORD length = memfd_directory(path, MAX_PATH);
    if (!length || length >= MAX_PATH) return -LINUX_EACCES;
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint64_t id[2];
        if (BCryptGenRandom(NULL, (PUCHAR)id, sizeof(id), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return -LINUX_EIO;
        swprintf(path + length, 48, L"vmia-%016llx%016llx.tmp", (unsigned long long)id[0],
                 (unsigned long long)id[1]);
        handle = CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_NEW,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (handle != INVALID_HANDLE_VALUE) break;
        DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return -linux_errno_from_win32(error);
    }
    if (handle == INVALID_HANDLE_VALUE) return -LINUX_EEXIST;
    return windows_memfd_import(handle, handle, KOPEN_RDWR, name, resource);
}

int64_t windows_memfd_reopen(GuestFdTable *files, GuestFdResource resource, int dir_required, uint64_t flags) {
    if (!windows_is_memfd(resource)) return KERNEL_VFS_PASSTHROUGH;
    if (flags & KOPEN_NOFOLLOW) return -LINUX_ELOOP;
    if (dir_required || (flags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
    if ((flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    if (flags & (KOPEN_PATH | KOPEN_DIRECT | KOPEN_TMPFILE_BIT)) return -LINUX_EOPNOTSUPP;
    unsigned mode = flags & KOPEN_ACCMODE;
    if (mode == KOPEN_ACCMODE) return -LINUX_EINVAL;
    const HostDirFile *file = resource.metadata;
    HANDLE anchor = file->memfd_anchor;
    DWORD access = (mode != KOPEN_WRONLY ? GENERIC_READ : 0) | (mode != KOPEN_RDONLY ? GENERIC_WRITE : 0);
    HANDLE handle = ReOpenFile(anchor, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (handle == INVALID_HANDLE_VALUE) return -linux_errno_from_win32(GetLastError());
    HANDLE anchor_copy;
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, anchor, self, &anchor_copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        int error = -linux_errno_from_win32(GetLastError());
        CloseHandle(handle);
        return error;
    }
    GuestFdResource reopened;
    // The last reference to the original file object deletes the backing name.
    int error = windows_memfd_import(handle, anchor_copy, mode | (flags & (KOPEN_APPEND | KOPEN_NONBLOCK)),
                                     file->memfd_name, &reopened);
    if (error) return error;
    if (flags & KOPEN_TRUNC) {
        error = hfile_ftruncate(reopened.metadata, 0);
        if (error) { hfile_close(reopened.metadata); return error; }
    }
    return guest_fd_add(files, reopened, (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int windows_host_mount_init(WindowsHostMount *m, const char *prefix, const wchar_t *host_path, int read_only) {
    memset(m, 0, sizeof(*m));
    m->root_dir = INVALID_HANDLE_VALUE;
    size_t length = strlen(prefix);
    if (!length || length >= sizeof(m->mount_prefix)) return -1;
    HANDLE h = CreateFileW(host_path, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD attributes;
    if (backing_attributes(h, &attributes) || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        return -1;
    }
    memcpy(m->mount_prefix, prefix, length + 1);
    m->read_only = read_only;
    m->root_dir = h;
    m->active = 1;
    return 1;
}

int windows_host_mount_init_env(WindowsHostMount *m) {
    *m = (WindowsHostMount){.root_dir = INVALID_HANDLE_VALUE};
    wchar_t env[1024];
    DWORD len = GetEnvironmentVariableW(L"ELFRUN_MOUNT", env, 1024);
    if (!len || len >= 1024) return 0;
    wchar_t *eq = wcschr(env, L'=');
    if (!eq || eq == env || env[0] != L'/') return 0;
    *eq = L'\0';
    wchar_t *host_path = eq + 1;
    // Convert guest prefix to UTF-8
    char prefix[sizeof(m->mount_prefix)];
    int plen = WideCharToMultiByte(CP_UTF8, 0, env, -1, prefix, sizeof(prefix), NULL, NULL);
    if (plen <= 1) return 0;
    while (plen > 2 && prefix[plen - 2] == '/') prefix[--plen - 1] = '\0';
    // Optional ":ro" suffix
    size_t hlen = wcslen(host_path);
    int read_only = hlen > 3 && !wcscmp(host_path + hlen - 3, L":ro");
    if (read_only) host_path[hlen - 3] = L'\0';
    return windows_host_mount_init(m, prefix, host_path, read_only);
}

void windows_host_mount_close(WindowsHostMount *m) {
    namespace_close(m->names);
    m->names = NULL;
    if (m->root_dir != INVALID_HANDLE_VALUE) CloseHandle(m->root_dir);
    m->root_dir = INVALID_HANDLE_VALUE;
    m->active = 0;
}

int64_t windows_host_mount_open(WindowsHostMount *m, GuestFdTable *files, const char *abs_path,
                                int dir_req, uint64_t kflags, uint32_t mode) {
    (void)mode;
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    unsigned acc = (unsigned)(kflags & KOPEN_ACCMODE);
    if (m->read_only && (acc != KOPEN_RDONLY || (kflags & (KOPEN_CREAT | KOPEN_TRUNC))))
        return -LINUX_EROFS;
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;

    HANDLE h = INVALID_HANDLE_VALUE;
    int is_dir = 0;
    if (leaf_len == 0) {
        // Open a separate file description so directory scans have independent cursors.
        NTSTATUS st = nt_open_component(m->root_dir, L"", 0, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                        NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &h);
        if (st < 0) return -ntstatus_to_linux_errno(st);
        is_dir = 1;
    } else {
        ACCESS_MASK desired = SYNCHRONIZE | FILE_READ_ATTRIBUTES;
        if (acc == KOPEN_RDONLY || acc == KOPEN_RDWR) desired |= FILE_GENERIC_READ;
        if (acc == KOPEN_WRONLY || acc == KOPEN_RDWR || (kflags & KOPEN_TRUNC)) desired |= FILE_GENERIC_WRITE;
        ULONG disp = NT_FILE_OPEN;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) disp = NT_FILE_CREATE;
        else if (kflags & KOPEN_CREAT) disp = NT_FILE_OPEN_IF;
        ULONG opts = (dir_req || (kflags & KOPEN_DIRECTORY)) ? NT_FILE_DIRECTORY_FILE : 0;
        NTSTATUS st = nt_open_component(parent, leaf, leaf_len, desired, disp, opts, &h);
        if (owns_parent) CloseHandle(parent);
        if (st < 0) return -ntstatus_to_linux_errno(st);
        DWORD attributes;
        err = backing_attributes(h, &attributes);
        if (err) { CloseHandle(h); return err; }
        is_dir = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (guest_link_attributes(attributes, m->guest_links) && !(kflags & KOPEN_PATH)) {
            CloseHandle(h);
            return -LINUX_ELOOP;
        }
        if (!is_dir && (kflags & KOPEN_TRUNC) && !(kflags & KOPEN_PATH) && !SetEndOfFile(h)) {
            int error = -linux_errno_from_win32(GetLastError());
            CloseHandle(h);
            return error;
        }
    }
    if ((dir_req || (kflags & KOPEN_DIRECTORY)) && !is_dir) { CloseHandle(h); return -LINUX_ENOTDIR; }
    if (is_dir && acc != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) { CloseHandle(h); return -LINUX_EISDIR; }

    GuestFdResource resource;
    unsigned open_flags = (unsigned)(kflags & KOPEN_PATH ? kflags & KOPEN_PATH_STATUS :
        (kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND)) | (is_dir ? KOPEN_DIRECTORY : 0));
    int result = windows_host_file_import(h, open_flags, m->guest_links, &resource);
    if (result) return result;
    if (is_dir) {
        char backing[KERNEL_VFS_PATH_MAX];
        result = windows_host_namespace_path(m, abs_path, backing, 0);
        if (result >= 0)
            result = windows_host_set_directory_path(resource, m, result ? abs_path : backing,
                                                      abs_path, !strcmp(m->mount_prefix, "/"));
        if (result) { hfile_close(resource.metadata); return result; }
    }
    return guest_fd_add(files, resource, (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int64_t windows_host_mount_stat(WindowsHostMount *m, const char *abs_path, KernelStat *out) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (!*rel) return fill_stat_from_handle(m->root_dir, m->guest_links, out);
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                    NT_FILE_OPEN, 0, &h);
    if (owns_parent) CloseHandle(parent);
    if (st < 0) return -ntstatus_to_linux_errno(st);
    err = fill_stat_from_handle(h, m->guest_links, out);
    CloseHandle(h);
    return err;
}

int64_t windows_host_mount_mkdir(WindowsHostMount *m, const char *abs_path) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only) return -LINUX_EROFS;
    if (!*rel) return -LINUX_EEXIST;
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                    NT_FILE_CREATE, NT_FILE_DIRECTORY_FILE, &h);
    if (owns_parent) CloseHandle(parent);
    if (st < 0) return -ntstatus_to_linux_errno(st);
    CloseHandle(h);
    return 0;
}

int windows_host_mount_create_marker(WindowsHostMount *m, const char *path) {
    const char *relative;
    if (!match_mount(m, path, &relative)) return -LINUX_EINVAL;
    HANDLE parent, file = INVALID_HANDLE_VALUE;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_parent(m, relative, &parent, &owned, leaf, &length);
    if (error) return error;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_GENERIC_WRITE, NT_FILE_CREATE,
                                       NT_FILE_NON_DIRECTORY_FILE, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) {
        error = ntstatus_to_linux_errno(status);
        return error == LINUX_EEXIST ? 0 : -error;
    }
    CloseHandle(file);
    return 1;
}

int windows_host_mount_lock_markers(WindowsHostMount *m, HANDLE *lock) {
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(m->root_dir, L".lock", 5, FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                                       NT_FILE_OPEN_IF, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    OVERLAPPED offset = {0};
    if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset)) {
        int error = -linux_errno_from_win32(GetLastError());
        CloseHandle(file);
        return error;
    }
    *lock = file;
    return 0;
}

int windows_host_mount_marker_index(WindowsHostMount *m, const wchar_t *name, int fresh, volatile LONG **index) {
    HANDLE lock;
    int error = windows_host_mount_lock_markers(m, &lock);
    if (error) return error;
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(m->root_dir, name, (int)wcslen(name), FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                                       NT_FILE_OPEN_IF, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status < 0) {
        CloseHandle(lock);
        return -ntstatus_to_linux_errno(status);
    }
    const DWORD bytes = WINDOWS_WHITEOUT_WORDS * sizeof(LONG);
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size)) error = -linux_errno_from_win32(GetLastError());
    if (!error && size.QuadPart != bytes) {
        unsigned char initial[WINDOWS_WHITEOUT_WORDS * sizeof(LONG)];
        // An existing directory may already contain markers from a worker
        // without an index. In that case every lookup remains authoritative.
        memset(initial, fresh && !size.QuadPart ? 0 : 0xff, sizeof(initial));
        DWORD written;
        if (!WriteFile(file, initial, bytes, &written, NULL) || written != bytes || !SetEndOfFile(file))
            error = -LINUX_EIO;
    }
    if (!error) {
        HANDLE section = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, bytes, NULL);
        if (!section) error = -linux_errno_from_win32(GetLastError());
        else {
            *index = MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, bytes);
            if (!*index) error = -linux_errno_from_win32(GetLastError());
            CloseHandle(section);
        }
    }
    CloseHandle(file);
    CloseHandle(lock);
    return error;
}

static int rename_host_file(HANDLE file, HANDLE parent, const wchar_t *leaf, int length, BOOL replace);
static int64_t namespace_rmdir(WindowsHostMount *m, const char *relative);

static int mark_host_file_deleted(HANDLE file) {
    FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
    return SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) ?
        0 : -linux_errno_from_win32(GetLastError());
}

static int unlink_guest_link(HANDLE file, HANDLE parent, const wchar_t *leaf, int length) {
    DWORD flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
    if (SetFileInformationByHandle(file, FileDispositionInfoEx, &flags, sizeof(flags))) return 0;
    DWORD reason = GetLastError();
    if (reason != ERROR_NOT_SUPPORTED && reason != ERROR_INVALID_FUNCTION &&
        reason != ERROR_INVALID_PARAMETER && reason != ERROR_INVALID_LEVEL && reason != ERROR_CALL_NOT_IMPLEMENTED)
        return -linux_errno_from_win32(reason);

    // Retire the name on filesystems that delay deletion until the last handle closes.
    wchar_t hidden[96];
    int hidden_length = guest_link_staging_name(hidden, sizeof(hidden) / sizeof(*hidden));
    if (hidden_length < 0) return -LINUX_EIO;
    int error = rename_host_file(file, parent, hidden, hidden_length, FALSE);
    if (error) return error;
    error = mark_host_file_deleted(file);
    // Restore the name on a cleanup error, unless another creator has already reused it.
    if (error && !rename_host_file(file, parent, leaf, length, FALSE)) return error;
    return 0;
}

int64_t windows_host_mount_unlink(WindowsHostMount *m, const char *abs_path, int rmdir_only) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only) return -LINUX_EROFS;
    if (!*rel) return -LINUX_EBUSY;
    if (rmdir_only && m->names && m->names->table.count) {
        int64_t result = namespace_rmdir(m, rel);
        if (result != KERNEL_VFS_PASSTHROUGH) return result;
    }
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    int inspect_link = !rmdir_only && m->guest_links;
    ULONG opts = rmdir_only ? NT_FILE_DIRECTORY_FILE : NT_FILE_NON_DIRECTORY_FILE;
    if (!inspect_link) opts |= NT_FILE_DELETE_ON_CLOSE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len,
                                    DELETE | SYNCHRONIZE | (inspect_link ? FILE_READ_ATTRIBUTES : 0),
                                    NT_FILE_OPEN, opts, &h);
    if (st < 0) err = -ntstatus_to_linux_errno(st);
    else if (inspect_link) {
        DWORD attributes;
        err = backing_attributes(h, &attributes);
        if (!err) err = guest_link_attributes(attributes, 1) ? unlink_guest_link(h, parent, leaf, leaf_len) :
                                                                mark_host_file_deleted(h);
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (owns_parent) CloseHandle(parent);
    return err;
}

HANDLE windows_host_mount_read_file(WindowsHostMount *m, const char *path, int *error) {
    const char *relative;
    *error = -LINUX_ENOENT;
    if (!match_mount(m, path, &relative)) return INVALID_HANDLE_VALUE;
    if (!*relative) { *error = -LINUX_EISDIR; return INVALID_HANDLE_VALUE; }
    HANDLE parent;
    int owned, length;
    wchar_t leaf[512];
    *error = walk_parent(m, relative, &parent, &owned, leaf, &length);
    if (*error) return INVALID_HANDLE_VALUE;
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_GENERIC_READ, NT_FILE_OPEN,
                                        NT_FILE_NON_DIRECTORY_FILE, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) { *error = -ntstatus_to_linux_errno(status); return INVALID_HANDLE_VALUE; }
    DWORD attributes;
    *error = backing_attributes(file, &attributes);
    if (*error) { CloseHandle(file); return INVALID_HANDLE_VALUE; }
    return file;
}

static int rename_host_file(HANDLE file, HANDLE parent, const wchar_t *leaf, int length, BOOL replace) {
    int error = 0;
    size_t size = offsetof(FILE_RENAME_INFO, FileName) + (size_t)length * sizeof(wchar_t);
    FILE_RENAME_INFO *info = calloc(1, size);
    if (!info) error = -LINUX_ENOMEM;
    else {
        info->ReplaceIfExists = replace;
        info->RootDirectory = parent;
        info->FileNameLength = (DWORD)length * sizeof(wchar_t);
        memcpy(info->FileName, leaf, info->FileNameLength);
        PFN_NtSetInformationFile set_information =
            (PFN_NtSetInformationFile)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile");
        NT_IO_STATUS_BLOCK io = {0};
        error = set_information ? -ntstatus_to_linux_errno(
            set_information(file, &io, info, (ULONG)size, NT_FILE_RENAME_INFORMATION)) : -LINUX_ENOSYS;
        free(info);
    }
    return error;
}

static int write_dentry_data(HANDLE file, const void *data, DWORD length) {
    DWORD written;
    return WriteFile(file, data, length, &written, NULL) && written == length ? 0 : -LINUX_EIO;
}

#ifdef ELF_RUNTIME_ENGINE_TEST
static void interrupt_namespace_commit(const WindowsHostNamespace *names, const wchar_t *marker) {
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(names->directory, marker, (int)wcslen(marker),
                                        FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                        NT_FILE_OPEN, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status >= 0) {
        CloseHandle(file);
        TerminateProcess(GetCurrentProcess(), 77);
    }
}
#endif

// Writers hold the per-mount mutex. The atomic replacement of the manifest
// is the only commit point. Paths and their backing files are untouched.
static int namespace_commit(WindowsHostNamespace *names, HostDentries *table) {
    wchar_t temporary[96];
    int length = guest_link_staging_name(temporary, sizeof(temporary) / sizeof(*temporary));
    if (length < 0) return -LINUX_EIO;
    HANDLE file = INVALID_HANDLE_VALUE;
    NTSTATUS status = nt_open_component(names->directory, temporary, length, DELETE | FILE_GENERIC_WRITE,
                                        NT_FILE_CREATE, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    DentryHeader header = {.magic = "VMDENT1", .next_hidden = table->next_hidden};
    int error = write_dentry_data(file, &header, sizeof(header));
    for (size_t i = 0; !error && i < table->count; ++i) {
        HostDentry *entry = &table->entries[i];
        error = write_dentry_data(file, entry->slot, (DWORD)strlen(entry->slot) + 1);
        if (!error) error = write_dentry_data(file, entry->backing, (DWORD)strlen(entry->backing) + 1);
    }
    if (!error && !FlushFileBuffers(file)) error = -linux_errno_from_win32(GetLastError());
    if (!error) {
        // An odd sequence makes other workers reopen the on-disk manifest
        // after the mutex is released or abandoned by a terminated writer.
        InterlockedIncrement(names->version);
#ifdef ELF_RUNTIME_ENGINE_TEST
        interrupt_namespace_commit(names, L"test-stop-before");
#endif
        error = rename_host_file(file, names->directory, namespace_snapshot, 7, TRUE);
        if (!error) {
#ifdef ELF_RUNTIME_ENGINE_TEST
            interrupt_namespace_commit(names, L"test-stop-after");
#endif
            free_dentries(&names->table);
            names->table = *table;
            *table = (HostDentries){0};
        }
        names->loaded = InterlockedIncrement(names->version);
    }
    if (error) (void)mark_host_file_deleted(file);
    CloseHandle(file);
    return error;
}

static int copy_dentries(HostDentries *out, const HostDentries *in) {
    out->next_hidden = in->next_hidden;
    for (size_t i = 0; i < in->count; ++i) {
        int error = set_dentry(out, in->entries[i].slot, in->entries[i].backing);
        if (error) return error;
    }
    return 0;
}

static int is_descendant(const char *path, const char *parent) {
    size_t length = strlen(parent);
    return !strncmp(path, parent, length) && path[length] == '/';
}

static int namespace_references_children(const HostDentries *table, const char *parent) {
    for (size_t i = 0; i < table->count; ++i)
        if (is_descendant(table->entries[i].slot, parent) || is_descendant(table->entries[i].backing, parent))
            return 1;
    return 0;
}

static int namespace_directory_empty(WindowsHostMount *m, const char *path) {
    HANDLE parent, handle = INVALID_HANDLE_VALUE;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_backing_parent(m, path, &parent, &owned, leaf, &length);
    if (error) return error;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_GENERIC_READ,
                                        NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &handle);
    if (owned) CloseHandle(parent);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    char absolute[KERNEL_VFS_PATH_MAX];
    int size = snprintf(absolute, sizeof(absolute), "%s%s%s", m->mount_prefix,
                        strcmp(m->mount_prefix, "/") ? "/" : "", path);
    if (size < 0 || (size_t)size >= sizeof(absolute)) {
        CloseHandle(handle);
        return -LINUX_ENAMETOOLONG;
    }
    HostDirFile dir = {.handle = handle, .is_dir = 1, .guest_links = m->guest_links,
                        .mount = m, .path = absolute};
    unsigned char data[1024];
    while (!error) {
        int64_t size = hfile_getdents(&dir, data, sizeof(data));
        if (size <= 0) { error = (int)size; break; }
        for (size_t pos = 0; pos < (size_t)size;) {
            const char *name = (const char *)data + pos + 19;
            if (strcmp(name, ".") && strcmp(name, "..")) { error = -LINUX_ENOTEMPTY; break; }
            uint16_t length;
            memcpy(&length, data + pos + 16, sizeof(length));
            pos += length;
        }
    }
    free(dir.dir_buffer);
    CloseHandle(handle);
    return error;
}

static int detach_name(HostDentries *table, const char *slot, const char *backing) {
    // Reserve an empty backing slot for reuse of the logical name. The old
    // directory may still physically contain entries exported to other names.
    if (table->next_hidden == UINT64_MAX) return -LINUX_ENOSPC;
    char hidden[32];
    snprintf(hidden, sizeof(hidden), "/%llu", (unsigned long long)++table->next_hidden);
    int error = set_dentry(table, slot, hidden);
    return error ? error : set_dentry(table, hidden, backing);
}

static int64_t namespace_rmdir(WindowsHostMount *m, const char *relative) {
    WindowsHostNamespace *names = m->names;
    char path[KERNEL_VFS_PATH_MAX], slot[KERNEL_VFS_PATH_MAX];
    int error = resolve_dentry(&names->table, relative, path, slot, 0);
    if (error) return error;
    if (!namespace_references_children(&names->table, path)) return KERNEL_VFS_PASSTHROUGH;
    error = namespace_directory_empty(m, path);
    HostDentries next = {0};
    if (!error) error = copy_dentries(&next, &names->table);
    if (!error) error = detach_name(&next, slot, path);
    if (!error) error = namespace_commit(names, &next);
    free_dentries(&next);
    return error;
}

static int64_t namespace_rename(WindowsHostMount *m, const char *old_rel, const char *new_rel,
                                 KernelRename request) {
    WindowsHostNamespace *names = m->names;
    char from[KERNEL_VFS_PATH_MAX], to[KERNEL_VFS_PATH_MAX];
    char old_slot[KERNEL_VFS_PATH_MAX], new_slot[KERNEL_VFS_PATH_MAX];
    int error = resolve_dentry(&names->table, old_rel, from, old_slot, 0);
    if (!error) error = resolve_dentry(&names->table, new_rel, to, new_slot, 0);
    KernelStat source, target = {0};
    if (!error) error = stat_backing(m, from, &source);
    if (!error) {
        error = stat_backing(m, to, &target);
        if (error == -LINUX_ENOENT) error = 0;
    }
    if (!error) error = kernel_vfs_check_rename(request, source.mode, target.mode);
    if (error) return error;
    if (target.mode && source.dev == target.dev && source.ino == target.ino) return 0;
    int exchange = request.flags == KERNEL_RENAME_EXCHANGE;
    int source_directory = (source.mode & 0170000) == 0040000;
    int target_directory = (target.mode & 0170000) == 0040000;
    if ((source_directory && is_descendant(new_rel, old_rel)) ||
        (exchange && target_directory && is_descendant(old_rel, new_rel))) return -LINUX_EINVAL;
    if (!exchange) {
        if (!source_directory && !target_directory) return KERNEL_VFS_PASSTHROUGH;
        if (target.mode && source_directory != target_directory)
            return source_directory ? -LINUX_ENOTDIR : -LINUX_EISDIR;
        // A missing final name is permitted, a missing destination parent is not.
        HANDLE parent;
        int owned, length;
        wchar_t leaf[512];
        error = walk_backing_parent(m, to, &parent, &owned, leaf, &length);
        if (error) return error;
        if (owned) CloseHandle(parent);
        if (target_directory && (error = namespace_directory_empty(m, to))) return error;
    }

    HostDentries next = {0};
    error = copy_dentries(&next, &names->table);
    if (!error) error = !exchange && target_directory ? detach_name(&next, old_slot, to)
                                                     : set_dentry(&next, old_slot, to);
    if (!error) error = set_dentry(&next, new_slot, from);
    if (!error) error = namespace_commit(names, &next);
    free_dentries(&next);
    return error;
}

static int64_t read_link_handle(HANDLE file, int guest_links, char *out, size_t cap) {
    DWORD attributes;
    int error = backing_attributes(file, &attributes);
    if (error) return error;
    if (!guest_link_attributes(attributes, guest_links)) return -LINUX_EINVAL;
    char contents[KERNEL_VFS_PATH_MAX + sizeof(guest_link_magic)];
    DWORD count = 0;
    OVERLAPPED offset = {0};
    if (!ReadFile(file, contents, sizeof(contents), &count, &offset))
        return -linux_errno_from_win32(GetLastError());
    enum { MAGIC_SIZE = sizeof(guest_link_magic) - 1 };
    if (count <= MAGIC_SIZE || count == sizeof(contents) ||
        memcmp(contents, guest_link_magic, MAGIC_SIZE) ||
        memchr(contents + MAGIC_SIZE, 0, count - MAGIC_SIZE)) return -LINUX_EIO;
    size_t target_size = count - MAGIC_SIZE;
    if (target_size > cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, contents + MAGIC_SIZE, target_size);
    return (int64_t)target_size;
}

int64_t windows_host_file_readlink(GuestFdResource resource, char *out, size_t cap) {
    if (!windows_host_file_guest_links(resource)) return -LINUX_ENOENT;
    HostDirFile *file = resource.metadata;
    if (!(file->open_flags & KOPEN_PATH)) return -LINUX_ENOENT;
    int64_t result = read_link_handle(file->handle, file->guest_links, out, cap);
    return result == -LINUX_EINVAL ? -LINUX_ENOENT : result;
}

int64_t windows_host_mount_readlink(WindowsHostMount *m, const char *path, char *out, size_t cap) {
    const char *relative;
    if (!match_mount(m, path, &relative)) return KERNEL_VFS_PASSTHROUGH;
    if (!m->guest_links || !*relative) return -LINUX_EINVAL;
    HANDLE parent, file = INVALID_HANDLE_VALUE;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_parent(m, relative, &parent, &owned, leaf, &length);
    if (error) return error;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_GENERIC_READ, NT_FILE_OPEN, 0, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    int64_t result = read_link_handle(file, m->guest_links, out, cap);
    CloseHandle(file);
    return result;
}
int64_t windows_host_mount_symlink(WindowsHostMount *m, const char *path, const char *target) {
    const char *relative;
    if (!match_mount(m, path, &relative)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only || !m->guest_links) return -LINUX_EROFS;
    if (!*relative) return -LINUX_EEXIST;
    size_t length = strlen(target);
    if (!length) return -LINUX_ENOENT;
    if (length >= KERNEL_VFS_PATH_MAX) return -LINUX_ENAMETOOLONG;
    HANDLE parent, file = INVALID_HANDLE_VALUE;
    int owned, leaf_size;
    wchar_t leaf[512];
    int error = walk_parent(m, relative, &parent, &owned, leaf, &leaf_size);
    if (error) return error;
    wchar_t temporary[96];
    int temporary_size = guest_link_staging_name(temporary, sizeof(temporary) / sizeof(*temporary));
    if (temporary_size < 0) {
        if (owned) CloseHandle(parent);
        return -LINUX_EIO;
    }
    NTSTATUS status = nt_open_component_attributes(parent, temporary, temporary_size,
                              DELETE | FILE_GENERIC_WRITE, NT_FILE_CREATE, NT_FILE_NON_DIRECTORY_FILE,
                              GUEST_LINK_ATTRIBUTES, &file);
    if (status < 0) error = -ntstatus_to_linux_errno(status);
    else {
        enum { MAGIC_SIZE = sizeof(guest_link_magic) - 1 };
        char contents[MAGIC_SIZE + KERNEL_VFS_PATH_MAX];
        memcpy(contents, guest_link_magic, MAGIC_SIZE);
        memcpy(contents + MAGIC_SIZE, target, length);
        DWORD written;
        if (!WriteFile(file, contents, (DWORD)(MAGIC_SIZE + length), &written, NULL) ||
            written != MAGIC_SIZE + length) error = -LINUX_EIO;
        if (!error) error = rename_host_file(file, parent, leaf, leaf_size, FALSE);
        if (error) {
            FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
            SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
        }
        CloseHandle(file);
    }
    if (owned) CloseHandle(parent);
    return error;
}

int64_t windows_host_mount_rename(WindowsHostMount *m, const char *old_path, const char *new_path,
                                  KernelRename request) {
    const char *old_rel, *new_rel;
    if (!match_mount(m, old_path, &old_rel) || !match_mount(m, new_path, &new_rel)) return -LINUX_EXDEV;
    if (m->read_only) return -LINUX_EROFS;
    if (!*old_rel || !*new_rel) return -LINUX_EBUSY;
    if (request.flags == KERNEL_RENAME_EXCHANGE && !m->names) return -LINUX_EOPNOTSUPP;
    if (m->names && (m->names->table.count || request.flags == KERNEL_RENAME_EXCHANGE)) {
        int64_t result = namespace_rename(m, old_rel, new_rel, request);
        if (result != KERNEL_VFS_PASSTHROUGH) return result;
    }
    HANDLE parent;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_parent(m, old_rel, &parent, &owned, leaf, &length);
    if (error) return error;
    HANDLE file = INVALID_HANDLE_VALUE;
    int directory_required = request.source_directory || request.target_directory;
    ACCESS_MASK access = DELETE | SYNCHRONIZE | (directory_required ? FILE_READ_ATTRIBUTES : 0);
    NTSTATUS status = nt_open_component(parent, leaf, length, access, NT_FILE_OPEN, 0, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    BOOL replace = !(request.flags & KERNEL_RENAME_NOREPLACE);
    if (!replace && !strcmp(old_rel, new_rel)) error = -LINUX_EEXIST;
    if (!error && directory_required) {
        KernelStat source, target = {0};
        error = fill_stat_from_handle(file, m->guest_links, &source);
        if (!error) {
            error = (int)windows_host_mount_stat(m, new_path, &target);
            if (error == -LINUX_ENOENT) error = 0;
        }
        if (!error) error = kernel_vfs_check_rename(request, source.mode, target.mode);
    }
    if (!error) error = walk_parent(m, new_rel, &parent, &owned, leaf, &length);
    if (!error) {
        error = rename_host_file(file, parent, leaf, length, replace);
        if (owned) CloseHandle(parent);
    }
    CloseHandle(file);
    return error;
}

static int file_time(const KernelTimespec *time, FILETIME now, FILETIME *value) {
    const int64_t epoch = INT64_C(11644473600);
    if (time->nsec == 1073741823) { *value = now; return 0; } // UTIME_NOW
    if (time->sec < -epoch || time->sec > INT64_MAX / 10000000 - epoch ||
        time->nsec < 0 || time->nsec >= 1000000000) return -LINUX_EINVAL;
    uint64_t ticks = (uint64_t)(time->sec + epoch) * 10000000 + (uint64_t)time->nsec / 100;
    *value = (FILETIME){(DWORD)ticks, (DWORD)(ticks >> 32)};
    return 0;
}

int64_t windows_host_mount_set_times(WindowsHostMount *m, const char *path, const KernelTimespec times[2]) {
    const char *relative;
    if (!match_mount(m, path, &relative)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only) return -LINUX_EROFS;
    FILETIME now, values[2];
    FILETIME *set[2] = {NULL, NULL};
    GetSystemTimeAsFileTime(&now);
    for (int i = 0; i < 2; ++i) {
        if (times && times[i].nsec == 1073741822) continue; // UTIME_OMIT
        values[i] = now;
        int error = times ? file_time(&times[i], now, &values[i]) : 0;
        if (error) return error;
        set[i] = &values[i];
    }
    HANDLE parent;
    int owned, length;
    wchar_t leaf[512];
    int error = walk_parent(m, relative, &parent, &owned, leaf, &length);
    if (error) return error;
    HANDLE file;
    NTSTATUS status = nt_open_component(parent, leaf, length, FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                        NT_FILE_OPEN, 0, &file);
    if (owned) CloseHandle(parent);
    if (status < 0) return -ntstatus_to_linux_errno(status);
    DWORD attributes;
    error = backing_attributes(file, &attributes);
    if (!error && !SetFileTime(file, NULL, set[0], set[1])) error = -linux_errno_from_win32(GetLastError());
    CloseHandle(file);
    return error;
}
