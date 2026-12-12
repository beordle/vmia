#include "worker_options.h"

#include "host/win32/errno_map.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The section holds a Header, then NUL-terminated UTF-8 strings: the broker's pipe when the flags
// say there is one, and the mounts' guest paths; then the process's start record
// (core/instance/worker_start.h), `record_size` bytes, which the start is decoded from.
enum {
    OPTION_BROKER = 1,
    OPTION_ROOTFS_WRITABLE = 2,
    OPTION_UNSANDBOXED = 4,
};
enum { MOUNT_READ_ONLY = 1, MOUNT_IMMUTABLE = 2, MOUNT_BROKERED = 4, MOUNT_PROJECT = 8 };
enum { HANDLE_ROOTFS, HANDLE_ROOTFS_UPPER, HANDLE_INSTANCE, HANDLE_SNAPSHOT, HANDLE_CONTROL, HANDLE_READY, HANDLE_COUNT };

static const char MAGIC[] = "VMIAWOPC"; // the header holds its 8 characters, not the NUL

typedef struct {
    char magic[8];
    uint64_t size; // bytes of the section in use, this header included
    uint64_t record_size;
    uint64_t handles[HANDLE_COUNT]; // handle values; 0 stands for INVALID_HANDLE_VALUE
    uint64_t mount_handles[WINDOWS_WORKER_MOUNTS];
    uint32_t mount_flags[WINDOWS_WORKER_MOUNTS];
    uint32_t flags;
    uint32_t mount_count;
    uint32_t snapshot_index;
    char pack_hash[65];
} Header;

char *windows_utf8_from_wide(const wchar_t *text) {
    int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, NULL, 0, NULL, NULL);
    if (!length) return NULL;
    char *result = malloc((size_t)length);
    if (result && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result, length, NULL, NULL)) {
        free(result);
        result = NULL;
    }
    return result;
}

wchar_t *windows_wide_from_utf8(const char *text) {
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (!length) return NULL;
    wchar_t *result = malloc((size_t)length * sizeof(*result));
    if (result && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result, length)) {
        free(result);
        result = NULL;
    }
    return result;
}

static uint64_t handle_value(HANDLE handle) {
    return handle == INVALID_HANDLE_VALUE ? 0 : (uint64_t)(uintptr_t)handle;
}

static HANDLE handle_from(uint64_t value) {
    return value ? (HANDLE)(uintptr_t)value : INVALID_HANDLE_VALUE;
}

static unsigned char *put_string(unsigned char *cursor, const char *text) {
    size_t length = strlen(text) + 1;
    memcpy(cursor, text, length);
    return cursor + length;
}

HANDLE windows_worker_options_write(const WindowsWorkerOptions *options, DWORD *error) {
    *error = ERROR_SUCCESS;
    if (options->mount_count > WINDOWS_WORKER_MOUNTS) {
        *error = ERROR_INVALID_PARAMETER;
        return NULL;
    }
    char *record = NULL;
    size_t record_size = 0;
    int encoded = worker_start_encode(&options->start, &record, &record_size);
    if (encoded) {
        *error = encoded == -LINUX_E2BIG ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY;
        return NULL;
    }
    uint64_t size = sizeof(Header) + record_size + (options->broker ? strlen(options->broker) + 1 : 0);
    for (size_t index = 0; index < options->mount_count; ++index) size += strlen(options->mounts[index].guest_path) + 1;
    HANDLE writable = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
    unsigned char *view = writable ? MapViewOfFile(writable, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    HANDLE readable = NULL;
    if (view) {
        Header header = {
            .size = size,
            .record_size = record_size,
            .handles = {
                handle_value(options->rootfs), handle_value(options->rootfs_upper), handle_value(options->instance),
                handle_value(options->snapshot), handle_value(options->control), handle_value(options->ready),
            },
            .flags = (options->broker ? OPTION_BROKER : 0) | (options->rootfs_writable ? OPTION_ROOTFS_WRITABLE : 0) |
                     (options->unsandboxed ? OPTION_UNSANDBOXED : 0),
            .mount_count = (uint32_t)options->mount_count,
            .snapshot_index = options->snapshot_index,
        };
        for (size_t index = 0; index < options->mount_count; ++index) {
            const WindowsWorkerMount *mount = &options->mounts[index];
            header.mount_handles[index] = handle_value(mount->root);
            header.mount_flags[index] = (mount->read_only ? MOUNT_READ_ONLY : 0) | (mount->immutable ? MOUNT_IMMUTABLE : 0) |
                                        (mount->brokered ? MOUNT_BROKERED : 0) | (mount->project ? MOUNT_PROJECT : 0);
        }
        memcpy(header.magic, MAGIC, sizeof(header.magic));
        memcpy(header.pack_hash, options->pack_hash, sizeof(header.pack_hash));
        memcpy(view, &header, sizeof(header));
        unsigned char *cursor = view + sizeof(header);
        if (options->broker) cursor = put_string(cursor, options->broker);
        for (size_t index = 0; index < options->mount_count; ++index)
            cursor = put_string(cursor, options->mounts[index].guest_path);
        memcpy(cursor, record, record_size);
        UnmapViewOfFile(view);
        HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, writable, self, &readable, FILE_MAP_READ, TRUE, 0)) readable = NULL;
    }
    if (!readable) *error = GetLastError();
    if (writable) CloseHandle(writable);
    free(record);
    return readable;
}

// The next NUL-terminated string at *cursor, before `end`; NULL when there is none.
static const char *next_string(const char **cursor, const char *end) {
    const char *start = *cursor;
    const char *nul = start < end ? memchr(start, 0, (size_t)(end - start)) : NULL;
    if (!nul) return NULL;
    *cursor = nul + 1;
    return start;
}

static DWORD read_view(const unsigned char *view, SIZE_T mapped, WindowsWorkerOptions *options) {
    Header header;
    if (mapped < sizeof(header)) return ERROR_INVALID_DATA;
    memcpy(&header, view, sizeof(header));
    if (memcmp(header.magic, MAGIC, sizeof(header.magic)) || header.size < sizeof(header) || header.size > mapped ||
        header.mount_count > WINDOWS_WORKER_MOUNTS || header.record_size > header.size - sizeof(header))
        return ERROR_INVALID_DATA;
    size_t text_bytes = (size_t)(header.size - sizeof(header));
    char *text = malloc(text_bytes ? text_bytes : 1);
    if (!text) return ERROR_NOT_ENOUGH_MEMORY;
    memcpy(text, view + sizeof(header), text_bytes);
    const char *cursor = text, *strings_end = text + text_bytes - header.record_size;
    const char *broker = NULL, *mount_paths[WINDOWS_WORKER_MOUNTS];
    int bad = (header.flags & OPTION_BROKER) && !(broker = next_string(&cursor, strings_end));
    for (size_t index = 0; !bad && index < header.mount_count; ++index)
        bad = !(mount_paths[index] = next_string(&cursor, strings_end));
    if (bad || cursor != strings_end) {
        free(text);
        return ERROR_INVALID_DATA;
    }
    WorkerStart start;
    int decoded = worker_start_decode(strings_end, (size_t)header.record_size, &start);
    if (decoded) {
        free(text);
        return decoded == -LINUX_ENOMEM ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_DATA;
    }
    *options = (WindowsWorkerOptions){
        .rootfs = handle_from(header.handles[HANDLE_ROOTFS]),
        .rootfs_writable = (header.flags & OPTION_ROOTFS_WRITABLE) != 0,
        .rootfs_upper = handle_from(header.handles[HANDLE_ROOTFS_UPPER]),
        .mount_count = header.mount_count,
        .start = start,
        .instance = handle_from(header.handles[HANDLE_INSTANCE]),
        .broker = broker,
        .snapshot = handle_from(header.handles[HANDLE_SNAPSHOT]),
        .snapshot_index = header.snapshot_index,
        .control = handle_from(header.handles[HANDLE_CONTROL]),
        .unsandboxed = (header.flags & OPTION_UNSANDBOXED) != 0,
        .ready = handle_from(header.handles[HANDLE_READY]),
        .storage = text,
    };
    if (start.pinned_pack && start.restore) {
        memcpy(options->pack_hash, header.pack_hash, 64);
        if (strspn(options->pack_hash, "0123456789abcdef") != 64) {
            windows_worker_options_free(options);
            return ERROR_INVALID_DATA;
        }
    }
    for (size_t index = 0; index < header.mount_count; ++index)
        options->mounts[index] = (WindowsWorkerMount){
            .guest_path = mount_paths[index],
            .root = handle_from(header.mount_handles[index]),
            .read_only = (header.mount_flags[index] & MOUNT_READ_ONLY) != 0,
            .project = (header.mount_flags[index] & MOUNT_PROJECT) != 0,
            .brokered = (header.mount_flags[index] & MOUNT_BROKERED) != 0,
            .immutable = (header.mount_flags[index] & MOUNT_IMMUTABLE) != 0,
        };
    return ERROR_SUCCESS;
}

DWORD windows_worker_options_read(HANDLE section, WindowsWorkerOptions *options) {
    const unsigned char *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    DWORD error = view ? ERROR_SUCCESS : GetLastError();
    MEMORY_BASIC_INFORMATION region;
    if (view && !VirtualQuery(view, &region, sizeof(region))) error = GetLastError();
    if (!error) error = read_view(view, region.RegionSize, options);
    if (view) UnmapViewOfFile(view);
    CloseHandle(section);
    return error;
}

void windows_worker_options_free(WindowsWorkerOptions *options) {
    worker_start_free(&options->start);
    free(options->storage);
    options->storage = NULL;
}

void windows_worker_ready(HANDLE ready) {
    static LONG said;
    if (ready == INVALID_HANDLE_VALUE || InterlockedExchange(&said, 1)) return;
    static const char byte = 1;
    DWORD written;
    WriteFile(ready, &byte, 1, &written, NULL);
    CloseHandle(ready);
}
