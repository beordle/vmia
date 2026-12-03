#include "content_cache.h"
#include "nt.h"

#include <stdio.h>
#include <stdlib.h>

enum { FILE_DISPOSITION_DELETE_CLASS = NT_FILE_DISPOSITION_INFORMATION };

static HANDLE root = INVALID_HANDLE_VALUE;

// An ASCII name (a kind, an entry's) in UTF-16. Returns its length.
static size_t wide(const char *name, wchar_t *out, size_t capacity) {
    size_t length = 0;
    while (name[length] && length + 1 < capacity) {
        out[length] = (wchar_t)(unsigned char)name[length];
        ++length;
    }
    out[length] = 0;
    return length;
}

// The kind's directory, created when `create` asks for it; NULL when there is none.
static HANDLE kind_directory(const char *kind, int create) {
    wchar_t name[64];
    size_t length = wide(kind, name, sizeof(name) / sizeof(name[0]));
    HANDLE directory;
    NtStatus status = nt_open(root, name, length, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_TRAVERSE, 0,
                              create ? NT_FILE_OPEN_IF : NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &directory);
    return status < 0 ? NULL : directory;
}

typedef struct {
    HANDLE file, mapping;
    const void *view;
} Entry;

static int load(const char *kind, const unsigned char key[32], const void **data, size_t *size, void **handle) {
    HANDLE directory = kind_directory(kind, 0);
    if (!directory) return -1;
    char hex[65];
    wchar_t name[65];
    content_cache_name(key, hex);
    Entry entry = {0};
    NtStatus status = nt_open(directory, name, wide(hex, name, 65), GENERIC_READ, 0, NT_FILE_OPEN,
                              NT_FILE_NON_DIRECTORY_FILE, &entry.file);
    CloseHandle(directory);
    if (status < 0) return -1;
    LARGE_INTEGER length;
    Entry *copy = NULL;
    if (GetFileSizeEx(entry.file, &length) && length.QuadPart > 0 && length.QuadPart <= CONTENT_CACHE_MAX_ENTRY &&
        (entry.mapping = CreateFileMappingW(entry.file, NULL, PAGE_READONLY, 0, 0, NULL)) &&
        (entry.view = MapViewOfFile(entry.mapping, FILE_MAP_READ, 0, 0, 0)) && (copy = malloc(sizeof(*copy)))) {
        *copy = entry;
        *data = entry.view;
        *size = (size_t)length.QuadPart;
        *handle = copy;
        return 0;
    }
    if (entry.view) UnmapViewOfFile(entry.view);
    if (entry.mapping) CloseHandle(entry.mapping);
    CloseHandle(entry.file);
    return -1;
}

static void release(void *handle) {
    Entry *entry = handle;
    UnmapViewOfFile(entry->view);
    CloseHandle(entry->mapping);
    CloseHandle(entry->file);
    free(entry);
}

// A file of this store's own, "KEY.PID-N.tmp", written whole and then renamed over the entry. When
// the rename fails, as it does over an entry another worker has loaded where the host has no POSIX
// semantics for it, the entry there stays: it is as good as this one.
static void store(const char *kind, const unsigned char key[32], const void *data, size_t size) {
    static volatile LONG stores;
    HANDLE directory = kind_directory(kind, 1);
    if (!directory) return;
    char hex[65], temporary[128];
    content_cache_name(key, hex);
    snprintf(temporary, sizeof(temporary), "%s.%lu-%ld.tmp", hex, GetCurrentProcessId(), InterlockedIncrement(&stores));
    wchar_t name[128];
    HANDLE file;
    NtStatus status = nt_open(directory, name, wide(temporary, name, 128), GENERIC_WRITE | DELETE,
                              FILE_ATTRIBUTE_NORMAL, NT_FILE_CREATE, NT_FILE_NON_DIRECTORY_FILE, &file);
    if (status >= 0) {
        const unsigned char *bytes = data;
        size_t done = 0;
        DWORD written;
        while (done < size && WriteFile(file, bytes + done, size - done > 1u << 30 ? 1u << 30 : (DWORD)(size - done),
                                        &written, NULL) && written)
            done += written;
        size_t length = wide(hex, name, 65);
        if (done != size || nt_rename(file, directory, name, length, 1) < 0) {
            BOOLEAN remove = TRUE;
            nt_set_information(file, &remove, sizeof(remove), FILE_DISPOSITION_DELETE_CLASS);
        }
        CloseHandle(file);
    }
    CloseHandle(directory);
}

static const ContentCache cache = {.load = load, .release = release, .store = store};

const ContentCache *windows_content_cache(HANDLE directory) {
    if (directory == INVALID_HANDLE_VALUE || !directory) return NULL;
    root = directory;
    return &cache;
}
