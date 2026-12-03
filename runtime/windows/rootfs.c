#include "rootfs.h"
#include "../core/errno_map.h"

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
    size_t prefix_length, first_child;
    char prefix[];
} RootOpenFile;

static struct {
    const unsigned char *mapping;
    const Record *records;
    size_t count;
} root;

int windows_rootfs_init(HANDLE input) {
    LARGE_INTEGER length;
    if (!GetFileSizeEx(input, &length) || length.QuadPart < (LONGLONG)sizeof(Header)) return -8;
    HANDLE section = CreateFileMappingW(input, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!section) return -13;
    const unsigned char *view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(section);
    if (!view) return -12;
    size_t size = (size_t)length.QuadPart;
    const Header *header = (const void *)view;
    if (memcmp(header->magic, "ELFROOT1", 8) || header->count > (size - sizeof(Header)) / sizeof(Record))
        goto invalid;
    size_t strings = sizeof(Header) + (size_t)header->count * sizeof(Record);
    if (header->pool_end < strings || header->pool_end > size) goto invalid;
    const Record *records = (const void *)(view + sizeof(Header));
    const char *previous = NULL;
    for (size_t index = 0; index < header->count; ++index) {
        Record file = records[index];
        if (file.path < strings || file.path >= header->pool_end ||
            file.offset < header->pool_end || file.offset > size || file.length > size - file.offset)
            goto invalid;
        const char *path = (const void *)(view + file.path);
        size_t room = (size_t)(header->pool_end - file.path);
        if (*path != '/' || !memchr(path, 0, room < PATH_LIMIT ? room : PATH_LIMIT) ||
            (previous && strcmp(previous, path) >= 0))
            goto invalid;
        previous = path;
    }
    root.mapping = view;
    root.records = records;
    root.count = (size_t)header->count;
    return 0;
invalid:
    UnmapViewOfFile(view);
    return -8;
}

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
    if (first_child) *first_child = index;
    return 0;
}

int windows_rootfs_lookup(const char *name, WindowsRootFile *file) {
    char path[PATH_LIMIT];
    int error = normalize(name, path);
    return error ? error : lookup(path, file, NULL);
}

int windows_rootfs_is_file(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_ROOTFS;
}

static void close_root_file(GuestFdResource resource) {
    free(resource.metadata);
}

int windows_rootfs_open(GuestFdTable *table, const char *name, uint64_t flags) {
    if (flags & (KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_TRUNC | KOPEN_APPEND)) return -LINUX_EROFS;
    char path[PATH_LIMIT];
    WindowsRootFile file;
    size_t first_child = 0;
    int error = normalize(name, path);
    if (!error) error = lookup(path, &file, &first_child);
    if (error) return error;
    if ((flags & KOPEN_DIRECTORY) && !file.directory) return -LINUX_ENOTDIR;
    size_t prefix_length = file.directory ? strlen(path) : 0;
    RootOpenFile *object = malloc(sizeof(*object) + prefix_length + 1);
    if (!object) return -LINUX_ENOMEM;
    *object = (RootOpenFile){.file = file, .prefix_length = prefix_length,
                            .first_child = first_child};
    if (file.directory) memcpy(object->prefix, path, prefix_length + 1);
    return guest_fd_add(table, (GuestFdResource){
                            .metadata = object, .kind = GUEST_FILE_ROOTFS, .close = close_root_file},
                        (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

WindowsRootFile windows_rootfs_file(GuestFdResource resource) {
    return ((RootOpenFile *)resource.metadata)->file;
}

int64_t windows_rootfs_read(GuestFdResource resource, void *output, size_t size) {
    RootOpenFile *object = resource.metadata;
    if (object->file.directory) return -LINUX_EISDIR;
    size_t available = object->position < object->file.size ? object->file.size - object->position : 0;
    if (size > available) size = available;
    if (size) memcpy(output, object->file.bytes + object->position, size);
    object->position += size;
    return (int64_t)size;
}

int64_t windows_rootfs_pread(GuestFdResource resource, void *output, size_t size, uint64_t offset) {
    RootOpenFile *object = resource.metadata;
    if (object->file.directory) return -LINUX_EISDIR;
    size_t available = offset < object->file.size ? (size_t)(object->file.size - offset) : 0;
    if (size > available) size = available;
    if (size) memcpy(output, object->file.bytes + offset, size);
    return (int64_t)size;
}

int64_t windows_rootfs_seek(GuestFdResource resource, int64_t offset, unsigned whence) {
    RootOpenFile *object = resource.metadata;
    if (whence > 2 || (object->file.directory && whence == 2)) return -22;
    int64_t base = whence == 1 ? object->position : whence == 2 ? object->file.size : 0;
    int64_t position;
    if (__builtin_add_overflow(base, offset, &position) || position < 0) return -22;
    object->position = position;
    return position;
}

int64_t windows_rootfs_getdents(GuestFdResource resource, void *output, size_t capacity) {
    enum { DIRENT_HEADER = 19, DT_DIRECTORY = 4, DT_REGULAR = 8 };
    RootOpenFile *object = resource.metadata;
    if (!object->file.directory) return -20;
    size_t written = 0;
    for (;;) {
        uint64_t next = object->position + 1, inode = object->file.file_offset;
        const char *name = object->position ? ".." : ".";
        size_t length = (size_t)next;
        unsigned char type = DT_DIRECTORY;
        if (object->position >= 2) {
            uint64_t delta = object->position - 2;
            if (delta >= root.count - object->first_child) break;
            size_t index = object->first_child + (size_t)delta;
            const char *path = record_path(index);
            if (strncmp(path, object->prefix, object->prefix_length)) break;
            name = path + object->prefix_length;
            const char *slash = strchr(name, '/');
            length = slash ? (size_t)(slash - name) : strlen(name);
            inode = slash ? root.records[index].path : root.records[index].offset;
            type = slash ? DT_DIRECTORY : DT_REGULAR;
            if (slash) {
                size_t subtree_length = object->prefix_length + length + 1;
                while (++index < root.count && !strncmp(path, record_path(index), subtree_length)) {}
                next = index - object->first_child + 2;
            }
        }
        uint16_t size = (uint16_t)((DIRENT_HEADER + length + 1 + 7) & ~(size_t)7);
        if (size > capacity - written) return written ? (int64_t)written : -22;
        unsigned char *record = (unsigned char *)output + written;
        memset(record, 0, size);
        memcpy(record, &inode, sizeof(inode));
        memcpy(record + 8, &next, sizeof(next));
        memcpy(record + 16, &size, sizeof(size));
        record[18] = type;
        memcpy(record + DIRENT_HEADER, name, length);
        object->position = next;
        written += size;
    }
    return (int64_t)written;
}
