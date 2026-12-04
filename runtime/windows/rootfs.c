#include "rootfs.h"
#include "../bundle/windows_pack.h"
#include "../core/errno_map.h"
#ifdef VMIA_EMBED_ALPINE
#include "../bundle/payload.h"
#endif

#include <stdlib.h>
#include <string.h>

enum { PATH_LIMIT = 4096 };

typedef struct {
    uint64_t path, offset, length;
} Record;

typedef struct {
    unsigned char magic[8];
    uint64_t count, pool_end;
} Header;

typedef struct {
    WindowsRootFile file;
    uint64_t position;
    HANDLE position_section;
    volatile LONG64 *shared_position;
    size_t prefix_length, first_child;
    unsigned open_flags;
    char prefix[];
} RootOpenFile;

static struct {
    const unsigned char *mapping;
    const Record *records;
    size_t count;
    uint64_t link_flag;
    uint32_t link_names[WINDOWS_PATH_INDEX_WORDS];
} root;

static KernelWhiteouts whiteouts;

void windows_rootfs_set_whiteouts(KernelWhiteouts store) {
    whiteouts = store;
}

int windows_rootfs_hidden(const char *path) {
    return kernel_vfs_whiteout_hidden(&whiteouts, path);
}

int windows_rootfs_may_link(uint32_t hash) {
    return (root.link_names[(hash >> 5) % WINDOWS_PATH_INDEX_WORDS] >> (hash & 31)) & 1u;
}

static int init_pack(const unsigned char *view, size_t size) {
    if (size < sizeof(Header)) return -8;
    const Header *header = (const void *)view;
    int typed = !memcmp(header->magic, VM_WINDOWS_PACK_V2, 8);
    if ((!typed && memcmp(header->magic, VM_WINDOWS_PACK_V1, 8)) ||
        header->count > (size - sizeof(Header)) / sizeof(Record)) return -8;
    uint64_t link_flag = typed ? VM_WINDOWS_PACK_LINK : 0;
    memset(root.link_names, 0, sizeof(root.link_names));
    size_t strings = sizeof(Header) + (size_t)header->count * sizeof(Record);
    if (header->pool_end < strings || header->pool_end > size) return -8;
    const Record *records = (const void *)(view + sizeof(Header));
    const char *previous = NULL;
    for (size_t index = 0; index < header->count; ++index) {
        Record file = records[index];
        uint64_t length = file.length & ~link_flag;
        int link = (file.length & link_flag) != 0;
        if (file.path < strings || file.path >= header->pool_end ||
            file.offset < header->pool_end || file.offset > size || length > size - file.offset ||
            (link && (length < 2 || length > PATH_LIMIT || view[file.offset + length - 1] ||
                      memchr(view + file.offset, 0, (size_t)length - 1)))) return -8;
        const char *path = (const void *)(view + file.path);
        size_t room = (size_t)(header->pool_end - file.path);
        if (*path != '/' || !memchr(path, 0, room < PATH_LIMIT ? room : PATH_LIMIT) ||
            (previous && strcmp(previous, path) >= 0))
            return -8;
        if (link) {
            const char *name = strrchr(path, '/') + 1;
            if (!*name) return -8;
            uint32_t hash = windows_path_hash(name, strlen(name));
            root.link_names[(hash >> 5) % WINDOWS_PATH_INDEX_WORDS] |= UINT32_C(1) << (hash & 31);
        }
        previous = path;
    }
    root.link_flag = link_flag;
    root.mapping = view;
    root.records = records;
    root.count = (size_t)header->count;
    return 0;
}

int windows_rootfs_init(HANDLE input) {
    LARGE_INTEGER length;
    if (!GetFileSizeEx(input, &length) || length.QuadPart < (LONGLONG)sizeof(Header) ||
        (uint64_t)length.QuadPart > SIZE_MAX) return -8;
    HANDLE section = CreateFileMappingW(input, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!section) return -13;
    const unsigned char *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(section);
    if (!view) return -12;
    int error = init_pack(view, (size_t)length.QuadPart);
    if (error) UnmapViewOfFile(view);
    return error;
}

#ifdef VMIA_EMBED_ALPINE
#ifdef VMIA_LINKED_ROOTFS
extern const unsigned char vmia_rootfs_begin[], vmia_rootfs_end[];
#endif

int windows_rootfs_init_embedded(void) {
    wchar_t path[32767];
    DWORD length = GetModuleFileNameW(NULL, path, sizeof(path) / sizeof(*path));
    if (!length || length == sizeof(path) / sizeof(*path)) return -LINUX_EIO;
    HANDLE executable = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (executable == INVALID_HANDLE_VALUE) return -LINUX_EIO;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(executable, &size) || size.QuadPart <= 0 || (uint64_t)size.QuadPart > SIZE_MAX) {
        CloseHandle(executable);
        return -LINUX_EIO;
    }
    HANDLE section = CreateFileMappingW(executable, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(executable);
    if (!section) return -LINUX_EIO;
    const unsigned char *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(section);
    if (!view) return -LINUX_EIO;
    VmPayload payload;
    int found = vmia_payload_find(view, (size_t)size.QuadPart, &payload);
    if (found > 0 && payload.kind == VM_PAYLOAD_WINDOWS && payload.machine == VM_MACHINE_X86_64 &&
        !init_pack(payload.bytes, payload.size)) return 0;
    UnmapViewOfFile(view);
    if (found) return -LINUX_ENOEXEC;
#ifdef VMIA_LINKED_ROOTFS
    return init_pack(vmia_rootfs_begin, (uintptr_t)vmia_rootfs_end - (uintptr_t)vmia_rootfs_begin);
#else
    return -LINUX_ENOENT;
#endif
}
#endif

static int normalize(const char *source, char *out) {
    char *end = out;
    while (*source) {
        while (*source == '/') ++source;
        const char *part = source;
        while (*source && *source != '/') ++source;
        size_t length = (size_t)(source - part);
        if (!length || (length == 1 && *part == '.')) continue;
        if (length == 2 && part[0] == '.' && part[1] == '.') {
            while (end > out && *--end != '/') {}
            continue;
        }
        if (length + (size_t)(end - out) >= PATH_LIMIT - 1) return -36;
        *end++ = '/';
        memcpy(end, part, length);
        end += length;
    }
    if (end == out) *end++ = '/';
    *end = 0;
    return 0;
}

static const char *record_path(size_t index) {
    return (const void *)(root.mapping + root.records[index].path);
}

static size_t path_lower_bound(const char *path) {
    size_t low = 0, high = root.count;
    while (low < high) {
        size_t index = low + (high - low) / 2;
        if (strcmp(path, record_path(index)) <= 0) high = index;
        else low = index + 1;
    }
    return low;
}

static int lookup(char path[PATH_LIMIT], WindowsRootFile *file, size_t *first_child) {
    size_t index = path_lower_bound(path);
    if (index < root.count && !strcmp(path, record_path(index))) {
        Record record = root.records[index];
        if (record.length & root.link_flag)
            *file = (WindowsRootFile){.link = (const char *)root.mapping + record.offset,
                                      .size = (size_t)((record.length & ~root.link_flag) - 1),
                                      .file_offset = record.offset};
        else
            *file = (WindowsRootFile){.bytes = root.mapping + record.offset, .size = (size_t)record.length,
                                     .file_offset = record.offset};
        return 0;
    }
    size_t length = strlen(path);
    if (length == PATH_LIMIT - 1) return -2;
    if (length > 1) path[length++] = '/';
    path[length] = 0;
    index = path_lower_bound(path);
    if (index == root.count || strncmp(path, record_path(index), length)) return -2;
    *file = (WindowsRootFile){.file_offset = root.records[index].path, .directory = 1};
    if (first_child) *first_child = index + !strcmp(path, record_path(index));
    return 0;
}

static int visible_lookup(char path[PATH_LIMIT], WindowsRootFile *file, size_t *first_child) {
    int error = lookup(path, file, first_child);
    if (error || !whiteouts.access) return error;
    size_t length = strlen(path);
    int directory = length > 1 && path[length - 1] == '/';
    if (directory) path[length - 1] = 0;
    int hidden = windows_rootfs_hidden(path);
    if (directory) path[length - 1] = '/';
    return hidden > 0 ? -LINUX_ENOENT : hidden;
}

int windows_rootfs_lookup(const char *name, WindowsRootFile *file) {
    char path[PATH_LIMIT];
    int error = normalize(name, path);
    return error ? error : visible_lookup(path, file, NULL);
}

int windows_rootfs_is_file(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_ROOTFS;
}

const char *windows_rootfs_directory_path(GuestFdResource resource) {
    if (!windows_rootfs_is_file(resource)) return NULL;
    const RootOpenFile *object = resource.metadata;
    return object->file.directory ? object->prefix : NULL;
}

const char *windows_rootfs_resource_path(GuestFdResource resource) {
    if (!windows_rootfs_is_file(resource)) return NULL;
    return ((const RootOpenFile *)resource.metadata)->prefix;
}

static void close_root_file(GuestFdResource resource) {
    RootOpenFile *object = resource.metadata;
    if (object->shared_position) UnmapViewOfFile((const void *)object->shared_position);
    if (object->position_section) CloseHandle(object->position_section);
    free(object);
}

static uint64_t root_position(const RootOpenFile *object) {
    return object->shared_position ? (uint64_t)InterlockedCompareExchange64(object->shared_position, 0, 0)
                                   : object->position;
}

static int advance_root_position(RootOpenFile *object, uint64_t from, uint64_t to) {
    if (object->shared_position)
        return (uint64_t)InterlockedCompareExchange64(object->shared_position, (LONG64)to, (LONG64)from) == from;
    object->position = to;
    return 1;
}

int windows_rootfs_inherit_position(GuestFdResource resource, HANDLE *inherited) {
    RootOpenFile *object = resource.metadata;
    *inherited = NULL;
    if (object->open_flags & KOPEN_PATH) return 0;
    if (!object->position_section) {
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(LONG64), NULL);
        if (!section) return -linux_errno_from_win32(GetLastError());
        volatile LONG64 *position = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*position));
        if (!position) {
            int error = linux_errno_from_win32(GetLastError());
            CloseHandle(section);
            return -error;
        }
        *position = (LONG64)object->position;
        object->position_section = section;
        object->shared_position = position;
    }
    HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, object->position_section, self, inherited, 0, TRUE, DUPLICATE_SAME_ACCESS)
           ? 0 : -linux_errno_from_win32(GetLastError());
}

static int open_rootfs_resource(const char *name, int dir_required, uint64_t flags, int restore,
                                GuestFdResource *resource) {
    if (flags & (KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_TRUNC | KOPEN_APPEND)) return -LINUX_EROFS;
    char path[PATH_LIMIT];
    WindowsRootFile file;
    size_t first_child = 0;
    int error = normalize(name, path);
    if (!error) error = restore ? lookup(path, &file, &first_child) : visible_lookup(path, &file, &first_child);
    if (error) return error;
    if ((dir_required || (flags & KOPEN_DIRECTORY)) && !file.directory) return -LINUX_ENOTDIR;
    if (file.link && !(flags & KOPEN_PATH)) return -LINUX_ELOOP;
    size_t prefix_length = strlen(path);
    RootOpenFile *object = malloc(sizeof(*object) + prefix_length + 1);
    if (!object) return -LINUX_ENOMEM;
    unsigned status = (unsigned)(flags & KOPEN_PATH ? flags & KOPEN_PATH_STATUS :
                                                       file.directory ? KOPEN_DIRECTORY : 0);
    *object = (RootOpenFile){.file = file, .prefix_length = prefix_length, .open_flags = status,
                            .first_child = first_child};
    memcpy(object->prefix, path, prefix_length + 1);
    *resource = (GuestFdResource){.metadata = object, .kind = GUEST_FILE_ROOTFS, .close = close_root_file};
    return 0;
}

int windows_rootfs_open_resource(const char *name, uint64_t flags, GuestFdResource *resource) {
    return open_rootfs_resource(name, 0, flags, 0, resource);
}

int windows_rootfs_restore_resource(const char *name, uint64_t flags, HANDLE position, GuestFdResource *resource) {
    // An inherited description still identifies the archived entry after a whiteout.
    int error = open_rootfs_resource(name, 0, flags, 1, resource);
    if (error) {
        if (position) CloseHandle(position);
        return error;
    }
    RootOpenFile *object = resource->metadata;
    object->position_section = position;
    if ((flags & KOPEN_PATH) ? position != NULL : position == NULL) error = -LINUX_EINVAL;
    if (!error && position) {
        object->shared_position = MapViewOfFile(position, FILE_MAP_WRITE, 0, 0, sizeof(LONG64));
        if (!object->shared_position) error = -linux_errno_from_win32(GetLastError());
    }
    if (error) close_root_file(*resource);
    return error;
}

int windows_rootfs_open(GuestFdTable *table, const char *name, int dir_required, uint64_t flags) {
    GuestFdResource resource;
    int error = open_rootfs_resource(name, dir_required, flags, 0, &resource);
    if (error) return error;
    return guest_fd_add(table, resource, (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int windows_rootfs_directory_has(GuestFdResource resource, const char *name, size_t length) {
    const RootOpenFile *object = resource.metadata;
    if ((length == 1 && name[0] == '.') || (length == 2 && !memcmp(name, "..", 2))) return 1;
    char path[PATH_LIMIT];
    if (object->prefix_length + length >= sizeof(path)) return 0;
    memcpy(path, object->prefix, object->prefix_length);
    memcpy(path + object->prefix_length, name, length);
    path[object->prefix_length + length] = 0;
    WindowsRootFile child;
    return visible_lookup(path, &child, NULL) == 0;
}

WindowsRootFile windows_rootfs_file(GuestFdResource resource) {
    return ((RootOpenFile *)resource.metadata)->file;
}

unsigned windows_rootfs_get_flags(GuestFdResource resource) {
    return ((RootOpenFile *)resource.metadata)->open_flags;
}

int64_t windows_rootfs_readlink(GuestFdResource resource, char *target, size_t capacity) {
    WindowsRootFile file = windows_rootfs_file(resource);
    if (!file.link) return -LINUX_ENOENT;
    size_t length = file.size < capacity ? file.size : capacity;
    memcpy(target, file.link, length);
    return (int64_t)length;
}

int64_t windows_rootfs_read(GuestFdResource resource, void *output, size_t size) {
    RootOpenFile *object = resource.metadata;
    if (object->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (object->file.directory) return -LINUX_EISDIR;
    for (;;) {
        uint64_t position = root_position(object);
        size_t available = position < object->file.size ? object->file.size - position : 0;
        size_t count = size < available ? size : available;
        if (!count) return 0;
        if (!advance_root_position(object, position, position + count)) continue;
        memcpy(output, object->file.bytes + position, count);
        return (int64_t)count;
    }
}

int64_t windows_rootfs_pread(GuestFdResource resource, void *output, size_t size, uint64_t offset) {
    RootOpenFile *object = resource.metadata;
    if (object->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (object->file.directory) return -LINUX_EISDIR;
    size_t available = offset < object->file.size ? (size_t)(object->file.size - offset) : 0;
    if (size > available) size = available;
    if (size) memcpy(output, object->file.bytes + offset, size);
    return (int64_t)size;
}

int64_t windows_rootfs_seek(GuestFdResource resource, int64_t offset, unsigned whence) {
    RootOpenFile *object = resource.metadata;
    if (object->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (whence > 2 || (object->file.directory && whence == 2)) return -22;
    for (;;) {
        uint64_t previous = root_position(object);
        int64_t base = whence == 1 ? previous : whence == 2 ? object->file.size : 0;
        int64_t position;
        if (__builtin_add_overflow(base, offset, &position) || position < 0) return -22;
        if (advance_root_position(object, previous, (uint64_t)position)) return position;
    }
}

int64_t windows_rootfs_getdents(GuestFdResource resource, void *output, size_t capacity) {
    enum { DIRENT_HEADER = 19, DT_DIRECTORY = 4, DT_REGULAR = 8, DT_LINK = 10 };
    RootOpenFile *object = resource.metadata;
    if (object->open_flags & KOPEN_PATH) return -LINUX_EBADF;
    if (!object->file.directory) return -20;
    size_t written = 0;
    for (;;) {
        uint64_t position = root_position(object);
        uint64_t next = position + 1, inode = object->file.file_offset;
        const char *name = position ? ".." : ".";
        size_t length = (size_t)next;
        unsigned char type = DT_DIRECTORY;
        if (position >= 2) {
            uint64_t delta = position - 2;
            if (delta >= root.count - object->first_child) break;
            size_t index = object->first_child + (size_t)delta;
            const char *path = record_path(index);
            if (strncmp(path, object->prefix, object->prefix_length)) break;
            name = path + object->prefix_length;
            const char *slash = strchr(name, '/');
            length = slash ? (size_t)(slash - name) : strlen(name);
            inode = slash ? root.records[index].path : root.records[index].offset;
            type = slash ? DT_DIRECTORY : root.records[index].length & root.link_flag ? DT_LINK : DT_REGULAR;
            if (slash) {
                size_t subtree_length = object->prefix_length + length + 1;
                while (++index < root.count && !strncmp(path, record_path(index), subtree_length)) {}
                next = index - object->first_child + 2;
            }
            if (whiteouts.access) {
                char child[PATH_LIMIT];
                memcpy(child, path, object->prefix_length + length);
                child[object->prefix_length + length] = 0;
                int hidden = kernel_vfs_whiteout(&whiteouts, child, KERNEL_WHITEOUT_PROBE);
                if (hidden < 0) return written ? (int64_t)written : hidden;
                if (hidden) {
                    advance_root_position(object, position, next);
                    continue;
                }
            }
        }
        uint16_t size = (uint16_t)((DIRENT_HEADER + length + 1 + 7) & ~(size_t)7);
        if (size > capacity - written) return written ? (int64_t)written : -22;
        if (!advance_root_position(object, position, next)) continue;
        unsigned char *record = (unsigned char *)output + written;
        memset(record, 0, size);
        memcpy(record, &inode, sizeof(inode));
        memcpy(record + 8, &next, sizeof(next));
        memcpy(record + 16, &size, sizeof(size));
        record[18] = type;
        memcpy(record + DIRENT_HEADER, name, length);
        written += size;
    }
    return (int64_t)written;
}
