#include "worker_options.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The section holds a Header and then NUL-terminated UTF-8 strings, in this order: the interpreter
// path, the replacement path, the trace setting, the mount's guest path, the mount's host path,
// the egress setting, the CPU baseline, the broker's pipe, the instruction policy, the snapshot's
// remapped mounts, the DNS rules, the user, argv, and the environment. A string that is absent (no
// trace, no mount, no egress setting, no CPU baseline, no broker, no instruction policy, no remap,
// no DNS rules, no user) is written empty, and the flags say which are present.
enum {
    OPTION_TRACE = 1,
    OPTION_STATS = 2,
    OPTION_MOUNT = 4,
    OPTION_MOUNT_READ_ONLY = 8,
    OPTION_EGRESS = 16,
    OPTION_CPU = 32,
    OPTION_ROOTFS_WRITABLE = 64,
    OPTION_BROKER = 128,
    OPTION_INSN_POLICY = 256,
    OPTION_REMAP = 512,
    OPTION_DNS = 1024,
    OPTION_USER = 2048,
    OPTION_ALLOW_SETUID = 4096,
    OPTION_MOUNT_IMMUTABLE = 8192,
    OPTION_UNSANDBOXED = 16384,
};
enum {
    HANDLE_PROGRAM, HANDLE_INTERPRETER, HANDLE_REPLACEMENT, HANDLE_ROOTFS, HANDLE_MOUNT, HANDLE_INSTANCE,
    HANDLE_SNAPSHOT, HANDLE_CONTROL, HANDLE_ROOTFS_UPPER, HANDLE_COUNT,
};
enum { FIXED_STRINGS = 12 };

static const char MAGIC[] = "VMIAWOP9"; // the header holds its 8 characters, not the NUL

typedef struct {
    char magic[8];
    uint64_t size; // bytes of the section in use, this header included
    uint64_t handles[HANDLE_COUNT]; // handle values; 0 stands for INVALID_HANDLE_VALUE
    uint32_t flags;
    uint32_t argc;
    uint32_t envc;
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
static int each_string(const WindowsWorkerOptions *options, const char *mount_host_path,
                       int (*visit)(void *, const char *), void *context) {
    const char *fixed[FIXED_STRINGS] = {
        options->interpreter_path ? options->interpreter_path : "",
        options->replacement_path ? options->replacement_path : "",
        options->trace ? options->trace : "",
        options->mount.guest_path ? options->mount.guest_path : "",
        mount_host_path ? mount_host_path : "",
        options->egress ? options->egress : "",
        options->cpu ? options->cpu : "",
        options->broker ? options->broker : "",
        options->insn_policy ? options->insn_policy : "",
        options->remap ? options->remap : "",
        options->dns ? options->dns : "",
        options->user ? options->user : "",
    };
    for (size_t index = 0; index < FIXED_STRINGS; ++index)
        if (!visit(context, fixed[index])) return 0;
    for (size_t index = 0; index < options->argc; ++index)
        if (!visit(context, options->argv[index])) return 0;
    for (size_t index = 0; index < options->envc; ++index)
        if (!visit(context, options->environment[index])) return 0;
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
    if (options->argc > UINT32_MAX || options->envc > UINT32_MAX) {
        *error = ERROR_INVALID_PARAMETER;
        return NULL;
    }
    char *host_path = NULL;
    if (options->mount.guest_path && !(host_path = windows_utf8_from_wide(options->mount.host_path))) {
        *error = ERROR_NO_UNICODE_TRANSLATION;
        return NULL;
    }
    Writer writer = {.size = sizeof(Header)};
    each_string(options, host_path, write_string, &writer);
    HANDLE writable = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                         (DWORD)(writer.size >> 32), (DWORD)writer.size, NULL);
    unsigned char *view = writable ? MapViewOfFile(writable, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    HANDLE readable = NULL;
    if (view) {
        Header header = {
            .size = writer.size,
            .handles = {
                handle_value(options->program), handle_value(options->interpreter),
                handle_value(options->replacement), handle_value(options->rootfs),
                options->mount.guest_path ? handle_value(options->mount.root) : 0,
                handle_value(options->instance),
                handle_value(options->snapshot), handle_value(options->control),
                handle_value(options->rootfs_upper),
            },
            .flags = (options->trace ? OPTION_TRACE : 0) | (options->stats ? OPTION_STATS : 0) |
                     (options->egress ? OPTION_EGRESS : 0) |
                     (options->rootfs_writable ? OPTION_ROOTFS_WRITABLE : 0) |
                     (options->mount.guest_path ? OPTION_MOUNT : 0) |
                     (options->mount.guest_path && options->mount.read_only ? OPTION_MOUNT_READ_ONLY : 0) |
                     (options->mount.guest_path && options->mount.immutable ? OPTION_MOUNT_IMMUTABLE : 0) |
                     (options->cpu ? OPTION_CPU : 0) | (options->broker ? OPTION_BROKER : 0) |
                     (options->insn_policy ? OPTION_INSN_POLICY : 0) |
                     (options->remap ? OPTION_REMAP : 0) | (options->dns ? OPTION_DNS : 0) |
                     (options->user ? OPTION_USER : 0) | (options->allow_setuid ? OPTION_ALLOW_SETUID : 0) |
                     (options->unsandboxed ? OPTION_UNSANDBOXED : 0),
            .argc = (uint32_t)options->argc,
            .envc = (uint32_t)options->envc,
            .snapshot_index = options->snapshot_index,
        };
        memcpy(header.magic, MAGIC, sizeof(header.magic));
        memcpy(view, &header, sizeof(header));
        writer = (Writer){.cursor = view + sizeof(header), .size = sizeof(header)};
        each_string(options, host_path, write_string, &writer);
        UnmapViewOfFile(view);
        HANDLE self = GetCurrentProcess();
        if (!DuplicateHandle(self, writable, self, &readable, FILE_MAP_READ, TRUE, 0)) readable = NULL;
    }
    if (!readable) *error = GetLastError();
    if (writable) CloseHandle(writable);
    free(host_path);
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
    if (memcmp(header.magic, MAGIC, sizeof(header.magic)) || header.size < sizeof(header) || header.size > mapped)
        return ERROR_INVALID_DATA;
    const char *strings = (const char *)view + sizeof(header);
    const char *end = (const char *)view + header.size;
    size_t text_bytes = (size_t)(end - strings);
    // Every string takes at least its NUL, so the counts are bounded by the section's size.
    size_t count = FIXED_STRINGS + (size_t)header.argc + header.envc;
    if ((uint64_t)header.argc + header.envc > text_bytes) return ERROR_INVALID_DATA;

    // One allocation: argv's table, the environment's table, the strings, and the host path in
    // UTF-16 (at most one UTF-16 unit for each byte of UTF-8).
    size_t tables = ((size_t)header.argc + 1 + header.envc + 1) * sizeof(char *);
    size_t wide_offset = (tables + text_bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t) * sizeof(wchar_t);
    unsigned char *storage = malloc(wide_offset + (text_bytes + 1) * sizeof(wchar_t));
    if (!storage) return ERROR_NOT_ENOUGH_MEMORY;
    char **argv = (char **)storage;
    char **environment = argv + header.argc + 1;
    char *text = (char *)storage + tables;
    memcpy(text, strings, text_bytes);
    const char *cursor = text, *text_end = text + text_bytes;
    const char *fixed[FIXED_STRINGS];
    for (size_t index = 0; index < count; ++index) {
        const char *string = next_string(&cursor, text_end);
        if (!string) {
            free(storage);
            return ERROR_INVALID_DATA;
        }
        if (index < FIXED_STRINGS) fixed[index] = string;
        else if (index < FIXED_STRINGS + header.argc) argv[index - FIXED_STRINGS] = (char *)string;
        else environment[index - FIXED_STRINGS - header.argc] = (char *)string;
    }
    argv[header.argc] = NULL;
    environment[header.envc] = NULL;
    wchar_t *host_path = (wchar_t *)(storage + wide_offset);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, fixed[4], -1, host_path, (int)text_bytes + 1)) {
        free(storage);
        return ERROR_INVALID_DATA;
    }
    int mount = (header.flags & OPTION_MOUNT) != 0;
    *options = (WindowsWorkerOptions){
        .program = handle_from(header.handles[HANDLE_PROGRAM]),
        .interpreter = handle_from(header.handles[HANDLE_INTERPRETER]),
        .interpreter_path = fixed[0],
        .replacement = handle_from(header.handles[HANDLE_REPLACEMENT]),
        .replacement_path = fixed[1],
        .rootfs = handle_from(header.handles[HANDLE_ROOTFS]),
        .rootfs_writable = (header.flags & OPTION_ROOTFS_WRITABLE) != 0,
        .rootfs_upper = handle_from(header.handles[HANDLE_ROOTFS_UPPER]),
        .argc = header.argc,
        .argv = argv,
        .envc = header.envc,
        .environment = environment,
        .mount = {
            .guest_path = mount ? fixed[3] : NULL,
            .host_path = host_path,
            .root = mount ? handle_from(header.handles[HANDLE_MOUNT]) : INVALID_HANDLE_VALUE,
            .read_only = mount && (header.flags & OPTION_MOUNT_READ_ONLY),
            .immutable = mount && (header.flags & OPTION_MOUNT_IMMUTABLE),
        },
        .trace = header.flags & OPTION_TRACE ? fixed[2] : NULL,
        .egress = header.flags & OPTION_EGRESS ? fixed[5] : NULL,
        .stats = (header.flags & OPTION_STATS) != 0,
        .cpu = header.flags & OPTION_CPU ? fixed[6] : NULL,
        .dns = header.flags & OPTION_DNS ? fixed[10] : NULL,
        .instance = handle_from(header.handles[HANDLE_INSTANCE]),
        .broker = header.flags & OPTION_BROKER ? fixed[7] : NULL,
        .insn_policy = header.flags & OPTION_INSN_POLICY ? fixed[8] : NULL,
        .user = header.flags & OPTION_USER ? fixed[11] : NULL,
        .allow_setuid = (header.flags & OPTION_ALLOW_SETUID) != 0,
        .snapshot = handle_from(header.handles[HANDLE_SNAPSHOT]),
        .snapshot_index = header.snapshot_index,
        .remap = header.flags & OPTION_REMAP ? fixed[9] : NULL,
        .control = handle_from(header.handles[HANDLE_CONTROL]),
        .unsandboxed = (header.flags & OPTION_UNSANDBOXED) != 0,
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
    options->argv = options->environment = NULL;
    options->argc = options->envc = 0;
}
