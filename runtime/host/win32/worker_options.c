#include "worker_options.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The section holds a Header and then NUL-terminated UTF-8 strings, in this order: the working
// directory, the trace setting, the egress setting, the CPU baseline, the broker's pipe, the
// instruction policy, the snapshot's remapped mounts, the DNS rules and the user; then the mounts'
// guest paths, argv, the environment, the debugging switches (the guest window among them:
// --debug window, core/instance/window_setting.h) and the published ports. One of the first nine that is absent is written
// empty, and the flags say which are present.
enum {
    OPTION_CWD = 1,
    OPTION_TRACE = 2,
    OPTION_EGRESS = 4,
    OPTION_CPU = 8,
    OPTION_BROKER = 16,
    OPTION_INSN_POLICY = 32,
    OPTION_REMAP = 64,
    OPTION_DNS = 128,
    OPTION_USER = 256,
    OPTION_ROOTFS_WRITABLE = 512,
    OPTION_ALLOW_SETUID = 1024,
    OPTION_UNSANDBOXED = 2048,
};
enum { MOUNT_READ_ONLY = 1, MOUNT_IMMUTABLE = 2 };
enum { HANDLE_ROOTFS, HANDLE_ROOTFS_UPPER, HANDLE_INSTANCE, HANDLE_SNAPSHOT, HANDLE_CONTROL, HANDLE_READY, HANDLE_COUNT };
enum { FIXED_STRINGS = 9 };

static const char MAGIC[] = "VMIAWOPA"; // the header holds its 8 characters, not the NUL

typedef struct {
    char magic[8];
    uint64_t size; // bytes of the section in use, this header included
    uint64_t handles[HANDLE_COUNT]; // handle values; 0 stands for INVALID_HANDLE_VALUE
    uint64_t mount_handles[WINDOWS_WORKER_MOUNTS];
    uint32_t mount_flags[WINDOWS_WORKER_MOUNTS];
    uint32_t flags;
    uint32_t mount_count;
    uint32_t argc;
    uint32_t envc;
    uint32_t debugc;
    uint32_t publishc;
    uint32_t snapshot_index;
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

// Calls `visit` with every string of the section's layout, in order. Absent strings are "".
static int each_string(const WindowsWorkerOptions *options, int (*visit)(void *, const char *), void *context) {
    const char *fixed[FIXED_STRINGS] = {
        options->cwd, options->trace, options->egress, options->cpu, options->broker,
        options->insn_policy, options->remap, options->dns, options->user,
    };
    for (size_t index = 0; index < FIXED_STRINGS; ++index)
        if (!visit(context, fixed[index] ? fixed[index] : "")) return 0;
    for (size_t index = 0; index < options->mount_count; ++index)
        if (!visit(context, options->mounts[index].guest_path)) return 0;
    for (size_t index = 0; index < options->argc; ++index)
        if (!visit(context, options->argv[index])) return 0;
    for (size_t index = 0; index < options->envc; ++index)
        if (!visit(context, options->environment[index])) return 0;
    for (size_t index = 0; index < options->debugc; ++index)
        if (!visit(context, options->debug[index])) return 0;
    for (size_t index = 0; index < options->publishc; ++index)
        if (!visit(context, options->publish[index])) return 0;
    return 1;
}

typedef struct {
    unsigned char *cursor; // NULL while only measuring
    uint64_t size;
} Writer;

static int write_string(void *context, const char *text) {
    Writer *writer = context;
    size_t length = strlen(text) + 1;
    if (writer->cursor) {
        memcpy(writer->cursor, text, length);
        writer->cursor += length;
    }
    writer->size += length;
    return 1;
}

HANDLE windows_worker_options_write(const WindowsWorkerOptions *options, DWORD *error) {
    *error = ERROR_SUCCESS;
    if (options->argc > UINT32_MAX || options->envc > UINT32_MAX || options->debugc > UINT32_MAX ||
        options->publishc > UINT32_MAX ||
        options->mount_count > WINDOWS_WORKER_MOUNTS) {
        *error = ERROR_INVALID_PARAMETER;
        return NULL;
    }
    Writer writer = {.size = sizeof(Header)};
    each_string(options, write_string, &writer);
    HANDLE writable = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                         (DWORD)(writer.size >> 32), (DWORD)writer.size, NULL);
    unsigned char *view = writable ? MapViewOfFile(writable, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    HANDLE readable = NULL;
    if (view) {
        Header header = {
            .size = writer.size,
            .handles = {
                handle_value(options->rootfs), handle_value(options->rootfs_upper), handle_value(options->instance),
                handle_value(options->snapshot), handle_value(options->control), handle_value(options->ready),
            },
            .flags = (options->cwd ? OPTION_CWD : 0) | (options->trace ? OPTION_TRACE : 0) |
                     (options->egress ? OPTION_EGRESS : 0) | (options->cpu ? OPTION_CPU : 0) |
                     (options->broker ? OPTION_BROKER : 0) | (options->insn_policy ? OPTION_INSN_POLICY : 0) |
                     (options->remap ? OPTION_REMAP : 0) | (options->dns ? OPTION_DNS : 0) |
                     (options->user ? OPTION_USER : 0) | (options->rootfs_writable ? OPTION_ROOTFS_WRITABLE : 0) |
                     (options->allow_setuid ? OPTION_ALLOW_SETUID : 0) |
                     (options->unsandboxed ? OPTION_UNSANDBOXED : 0),
            .mount_count = (uint32_t)options->mount_count,
            .argc = (uint32_t)options->argc,
            .envc = (uint32_t)options->envc,
            .debugc = (uint32_t)options->debugc,
            .publishc = (uint32_t)options->publishc,
            .snapshot_index = options->snapshot_index,
        };
        for (size_t index = 0; index < options->mount_count; ++index) {
            const WindowsWorkerMount *mount = &options->mounts[index];
            header.mount_handles[index] = handle_value(mount->root);
            header.mount_flags[index] = (mount->read_only ? MOUNT_READ_ONLY : 0) | (mount->immutable ? MOUNT_IMMUTABLE : 0);
        }
        memcpy(header.magic, MAGIC, sizeof(header.magic));
        memcpy(view, &header, sizeof(header));
        writer = (Writer){.cursor = view + sizeof(header), .size = sizeof(header)};
        each_string(options, write_string, &writer);
        UnmapViewOfFile(view);
        HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, writable, self, &readable, FILE_MAP_READ, TRUE, 0)) readable = NULL;
    }
    if (!readable) *error = GetLastError();
    if (writable) CloseHandle(writable);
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
        header.mount_count > WINDOWS_WORKER_MOUNTS)
        return ERROR_INVALID_DATA;
    const char *strings = (const char *)view + sizeof(header);
    const char *end = (const char *)view + header.size;
    size_t text_bytes = (size_t)(end - strings);
    // Every string takes at least its NUL, so the counts are bounded by the section's size.
    uint64_t listed = (uint64_t)header.argc + header.envc + header.debugc + header.publishc;
    if (listed > text_bytes) return ERROR_INVALID_DATA;
    size_t count = FIXED_STRINGS + header.mount_count + (size_t)listed;

    // One allocation: the tables of argv, the environment, the switches and the ports, then the strings.
    size_t tables = ((size_t)listed + 4) * sizeof(char *);
    unsigned char *storage = malloc(tables + text_bytes);
    if (!storage) return ERROR_NOT_ENOUGH_MEMORY;
    char **argv = (char **)storage;
    char **environment = argv + header.argc + 1;
    char **debug = environment + header.envc + 1;
    char **publish = debug + header.debugc + 1;
    char *text = (char *)storage + tables;
    memcpy(text, strings, text_bytes);
    const char *cursor = text, *text_end = text + text_bytes;
    const char *fixed[FIXED_STRINGS], *mount_paths[WINDOWS_WORKER_MOUNTS];
    for (size_t index = 0; index < count; ++index) {
        const char *string = next_string(&cursor, text_end);
        if (!string) {
            free(storage);
            return ERROR_INVALID_DATA;
        }
        size_t at = index;
        if (at < FIXED_STRINGS) fixed[at] = string;
        else if ((at -= FIXED_STRINGS) < header.mount_count) mount_paths[at] = string;
        else if ((at -= header.mount_count) < header.argc) argv[at] = (char *)string;
        else if ((at -= header.argc) < header.envc) environment[at] = (char *)string;
        else if ((at -= header.envc) < header.debugc) debug[at] = (char *)string;
        else publish[at - header.debugc] = (char *)string;
    }
    argv[header.argc] = NULL;
    environment[header.envc] = NULL;
    debug[header.debugc] = NULL;
    publish[header.publishc] = NULL;
    *options = (WindowsWorkerOptions){
        .rootfs = handle_from(header.handles[HANDLE_ROOTFS]),
        .rootfs_writable = (header.flags & OPTION_ROOTFS_WRITABLE) != 0,
        .rootfs_upper = handle_from(header.handles[HANDLE_ROOTFS_UPPER]),
        .mount_count = header.mount_count,
        .argc = header.argc,
        .argv = argv,
        .envc = header.envc,
        .environment = environment,
        .cwd = header.flags & OPTION_CWD ? fixed[0] : NULL,
        .trace = header.flags & OPTION_TRACE ? fixed[1] : NULL,
        .egress = header.flags & OPTION_EGRESS ? fixed[2] : NULL,
        .cpu = header.flags & OPTION_CPU ? fixed[3] : NULL,
        .instance = handle_from(header.handles[HANDLE_INSTANCE]),
        .broker = header.flags & OPTION_BROKER ? fixed[4] : NULL,
        .insn_policy = header.flags & OPTION_INSN_POLICY ? fixed[5] : NULL,
        .remap = header.flags & OPTION_REMAP ? fixed[6] : NULL,
        .dns = header.flags & OPTION_DNS ? fixed[7] : NULL,
        .user = header.flags & OPTION_USER ? fixed[8] : NULL,
        .allow_setuid = (header.flags & OPTION_ALLOW_SETUID) != 0,
        .debugc = header.debugc,
        .debug = debug,
        .publishc = header.publishc,
        .publish = publish,
        .snapshot = handle_from(header.handles[HANDLE_SNAPSHOT]),
        .snapshot_index = header.snapshot_index,
        .control = handle_from(header.handles[HANDLE_CONTROL]),
        .unsandboxed = (header.flags & OPTION_UNSANDBOXED) != 0,
        .ready = handle_from(header.handles[HANDLE_READY]),
    };
    for (size_t index = 0; index < header.mount_count; ++index)
        options->mounts[index] = (WindowsWorkerMount){
            .guest_path = mount_paths[index],
            .root = handle_from(header.mount_handles[index]),
            .read_only = (header.mount_flags[index] & MOUNT_READ_ONLY) != 0,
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
    // read_view's allocation starts with argv's table.
    free(options->argv);
    options->argv = options->environment = options->debug = options->publish = NULL;
    options->argc = options->envc = options->debugc = options->publishc = 0;
}

void windows_worker_ready(HANDLE ready) {
    static LONG said;
    if (ready == INVALID_HANDLE_VALUE || InterlockedExchange(&said, 1)) return;
    static const char byte = 1;
    DWORD written;
    WriteFile(ready, &byte, 1, &written, NULL);
    CloseHandle(ready);
}
