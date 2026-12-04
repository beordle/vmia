#include "tar.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { BLOCK = 512, TAR_PATH_MAX = 256 };

static int octal(const unsigned char *field, size_t length, uint64_t *out) {
    uint64_t value = 0;
    size_t i = 0;
    while (i < length && field[i] == ' ') ++i;
    while (i < length && field[i] >= '0' && field[i] <= '7') {
        if (value > UINT64_MAX / 8) return -1;
        value = value * 8 + field[i++] - '0';
    }
    while (i < length && (field[i] == 0 || field[i] == ' ')) ++i;
    if (i != length) return -1;
    *out = value;
    return 0;
}

static size_t field_length(const unsigned char *field, size_t length) {
    const unsigned char *end = memchr(field, 0, length);
    return end ? (size_t)(end - field) : length;
}

static char *copy_field(const void *source, size_t length) {
    char *copy = malloc(length + 1);
    if (copy) {
        memcpy(copy, source, length);
        copy[length] = 0;
    }
    return copy;
}

// Archive keys are relative to the guest root and have no trailing slash.
static int archive_path(char *path) {
    if (path[0] == '/') return -1;
    const char *part = path;
    char *out = path;
    while (*part) {
        const char *slash = strchr(part, '/');
        size_t count = slash ? (size_t)(slash - part) : strlen(part);
        if (count == 2 && !memcmp(part, "..", 2)) return -1;
        if (count && (count != 1 || *part != '.')) {
            if (out != path) *out++ = '/';
            memmove(out, part, count);
            out += count;
        }
        if (!slash) break;
        part = slash + 1;
    }
    *out = 0;
    return 0;
}

static int compare_entries(const void *a, const void *b) {
    return strcmp(((const VmTarEntry *)a)->path, ((const VmTarEntry *)b)->path);
}

const VmTarEntry *vmia_tar_find(const VmTar *tar, const char *path) {
    if (!tar->count) return NULL;
    VmTarEntry key = {.path = (char *)path};
    return bsearch(&key, tar->entries, tar->count, sizeof(*tar->entries), compare_entries);
}

static void resolve_path(char *path) {
    const char *part = path;
    char *out = path;
    while (*part) {
        size_t bytes = strcspn(part, "/");
        if (bytes == 2 && !memcmp(part, "..", 2)) {
            while (out > path && out[-1] != '/') --out;
            if (out > path) --out;
        } else if (bytes && (bytes != 1 || *part != '.')) {
            if (out > path) *out++ = '/';
            memmove(out, part, bytes);
            out += bytes;
        }
        part += bytes;
        while (*part == '/') ++part;
    }
    *out = 0;
}

int vmia_tar_link_path(char *path, size_t capacity, const char *target) {
    const char *slash = strrchr(path, '/');
    size_t prefix = slash && target[0] != '/' ? (size_t)(slash - path + 1) : 0;
    size_t length = strlen(target);
    if (capacity < 2 || prefix + length >= capacity) return -1;
    memmove(path + prefix, target, length + 1);
    resolve_path(path);
    length = strlen(path);
    if (length >= capacity - 1) return -1;
    memmove(path + 1, path, length + 1);
    path[0] = '/';
    return 0;
}

const VmTarEntry *vmia_tar_lookup(const VmTar *tar, const char *path, int nofollow) {
    char key[512];
    size_t length = strlen(path);
    if (length >= sizeof(key)) return NULL;
    memcpy(key, path, length + 1);
    resolve_path(key);
    for (int links = 0; links < 40; ++links) {
        const VmTarEntry *entry;
        char *sep = key;
        do {
            sep = strchr(sep, '/');
            if (sep) *sep = 0;
            entry = vmia_tar_find(tar, key);
            if (sep) *sep++ = '/';
            if (!entry) return NULL;
        } while (sep && entry->type == VM_TAR_DIR);
        if (entry->type != VM_TAR_SYMLINK || (!sep && nofollow)) return sep ? NULL : entry;
        const char *slash = strrchr(entry->path, '/');
        int parent = slash && entry->link[0] != '/' ? (int)(slash - entry->path + 1) : 0;
        char joined[sizeof(key)];
        int count = snprintf(joined, sizeof(joined), "%.*s%s%s%s", parent, entry->path, entry->link,
                             sep ? "/" : "", sep ? sep : "");
        if (count < 0 || (size_t)count >= sizeof(joined)) return NULL;
        memcpy(key, joined, (size_t)count + 1);
        resolve_path(key);
    }
    return NULL;
}

const VmTarEntry *vmia_tar_resolve(const VmTar *tar, const char *path) {
    return vmia_tar_lookup(tar, path, 0);
}

void vmia_tar_close(VmTar *tar) {
    for (size_t i = 0; i < tar->count; ++i) {
        free(tar->entries[i].path);
        free(tar->entries[i].link);
    }
    free(tar->entries);
    *tar = (VmTar){0};
}

static int append(VmTar *tar, size_t *capacity, const char *path, VmTarEntry entry) {
    if (tar->count == *capacity) {
        if (*capacity > SIZE_MAX / sizeof(entry) / 2) return -1;
        size_t next = *capacity ? *capacity * 2 : 256;
        VmTarEntry *entries = realloc(tar->entries, next * sizeof(entry));
        if (!entries) return -1;
        tar->entries = entries;
        *capacity = next;
    }
    entry.path = copy_field(path, strlen(path));
    if (!entry.path) return -1;
    tar->entries[tar->count++] = entry;
    return 0;
}

static int parse_entry(const unsigned char *header, uint64_t length, VmTarEntry *entry, char *path) {
    size_t prefix = header[262] == 0 ? field_length(header + 345, 155) : 0;
    size_t name = field_length(header, 100);
    if (prefix) {
        memcpy(path, header + 345, prefix);
        path[prefix++] = '/';
    }
    memcpy(path + prefix, header, name);
    path[prefix + name] = 0;
    if (archive_path(path)) return -1;

    uint64_t mode, uid, gid, mtime;
    if (octal(header + 100, 8, &mode) || octal(header + 108, 8, &uid) ||
        octal(header + 116, 8, &gid) || octal(header + 136, 12, &mtime) ||
        mode > 07777 || uid > UINT32_MAX || gid > UINT32_MAX || mtime > INT64_MAX) return -1;
    *entry = (VmTarEntry){.mode = (uint32_t)mode, .uid = (uint32_t)uid, .gid = (uint32_t)gid,
                          .mtime = mtime, .size = (size_t)length, .data = header + BLOCK};
    switch (header[156]) {
    case 0: case '0': entry->type = VM_TAR_FILE; return *path ? 0 : -1;
    case '5': entry->type = VM_TAR_DIR; return length ? -1 : 0;
    case '1': case '2':
        if (!*path || length) return -1;
        entry->type = header[156] == '1' ? VM_TAR_HARDLINK : VM_TAR_SYMLINK;
        entry->link = copy_field(header + 157, field_length(header + 157, 100));
        if (!entry->link || !*entry->link ||
            (entry->type == VM_TAR_HARDLINK && archive_path(entry->link))) {
            free(entry->link);
            return -1;
        }
        return 0;
    default: return -1;
    }
}

static int index_entries(VmTar *tar) {
    qsort(tar->entries, tar->count, sizeof(*tar->entries), compare_entries);
    if (tar->entries[0].path[0] || tar->entries[0].type != VM_TAR_DIR) return -1;
    for (size_t i = tar->count; i-- > 1;) {
        VmTarEntry *entry = &tar->entries[i];
        if (!strcmp(entry->path, tar->entries[i - 1].path)) return -1;
        char parent_path[TAR_PATH_MAX + 1];
        const char *slash = strrchr(entry->path, '/');
        size_t length = slash ? (size_t)(slash - entry->path) : 0;
        memcpy(parent_path, entry->path, length);
        parent_path[length] = 0;
        const VmTarEntry *parent = vmia_tar_find(tar, parent_path);
        if (!parent || parent->type != VM_TAR_DIR) return -1;
        entry->parent = (size_t)(parent - tar->entries);
        entry->next = parent->first_child;
        tar->entries[entry->parent].first_child = i;
        if (entry->type == VM_TAR_HARDLINK) {
            const VmTarEntry *source = vmia_tar_find(tar, entry->link);
            for (int links = 0; source && source->type == VM_TAR_HARDLINK && links < 40; ++links)
                source = vmia_tar_find(tar, source->link);
            if (!source || source->type != VM_TAR_FILE) return -1;
            entry->type = VM_TAR_FILE;
            entry->data = source->data;
            entry->size = source->size;
        }
    }
    return 0;
}

int vmia_tar_open(const unsigned char *data, size_t size, const char *resolver, VmTar *tar) {
    size_t offset = 0, capacity = 0;
    unsigned char zero[BLOCK] = {0};
    int have_root = 0, have_resolver = 0;
    *tar = (VmTar){0};
    while (size - offset >= 2 * BLOCK) {
        const unsigned char *header = data + offset;
        if (!memcmp(header, zero, BLOCK)) {
            if (memcmp(header + BLOCK, zero, BLOCK)) break;
            if (!have_root && append(tar, &capacity, "", (VmTarEntry){.type = VM_TAR_DIR, .mode = 0755})) break;
            if (resolver && !have_resolver &&
                append(tar, &capacity, "etc/resolv.conf", (VmTarEntry){
                    .type = VM_TAR_FILE, .mode = 0644, .data = (const unsigned char *)resolver,
                    .size = strlen(resolver),
                })) break;
            if (!index_entries(tar)) return 0;
            break;
        }
        uint64_t length, checksum, actual = 0;
        if (memcmp(header + 257, "ustar", 5) || octal(header + 124, 12, &length) ||
            octal(header + 148, 8, &checksum) || length > size - offset - BLOCK ||
            length > SIZE_MAX - (BLOCK - 1)) break;
        for (size_t i = 0; i < BLOCK; ++i) actual += i >= 148 && i < 156 ? 32 : header[i];
        if (actual != checksum) break;
        char path[TAR_PATH_MAX + 1];
        VmTarEntry entry;
        if (parse_entry(header, length, &entry, path)) break;
        if (append(tar, &capacity, path, entry)) { free(entry.link); break; }
        have_root |= !*path;
        have_resolver |= !strcmp(path, "etc/resolv.conf");
        offset += BLOCK;
        size_t padded = ((size_t)length + BLOCK - 1) & ~(size_t)(BLOCK - 1);
        if (padded > size - offset) break;
        offset += padded;
    }
    vmia_tar_close(tar);
    return -1;
}
