// The state directory's files on Windows (core/instance/launch.h, refactor/31-cli.md section
// 6.1). Directories and downloads (refactor/34-fetch.md) are made here; writing an image's files
// is not there yet: the image is put at $VMIA_HOME\images\default\rootfs by hand, a rootfs pack
// (tools/pack_rootfs.py), until vmia compile embeds it.

#include "core/instance/launch.h"
#include "host/win32/worker_options.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

InstancePathKind instance_path_kind(const char *path) {
    wchar_t *wide = windows_wide_from_utf8(path);
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) return INSTANCE_PATH_NONE;
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? INSTANCE_PATH_DIRECTORY : INSTANCE_PATH_FILE;
}

// Windows keeps no mode: the guest's `/` is the standard user's without a record (nt.h).
int instance_make_guest_root(const char *path) { return instance_make_directory(path); }

int instance_make_directory(const char *path) {
    wchar_t *wide = windows_wide_from_utf8(path);
    int failed = !wide;
    // Each directory on the way, then the last; a drive or a share's name is there already.
    for (wchar_t *at = wide; !failed && at && *at; ++at) {
        if (*at != L'\\' && *at != L'/') continue;
        if (at == wide || at[-1] == L':' || at[-1] == L'\\' || at[-1] == L'/') continue;
        wchar_t kept = *at;
        *at = 0;
        failed = !CreateDirectoryW(wide, NULL) && GetLastError() != ERROR_ALREADY_EXISTS;
        *at = kept;
    }
    if (!failed) failed = !CreateDirectoryW(wide, NULL) && GetLastError() != ERROR_ALREADY_EXISTS;
    DWORD attributes = failed ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wide);
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        fprintf(stderr, "vmia: cannot make the directory %s\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}

struct InstanceFile {
    HANDLE handle;
    wchar_t *path, *partial;
};

static void file_free(InstanceFile *file) {
    free(file->path);
    free(file->partial);
    free(file);
}

InstanceFile *instance_file_begin(const char *path) {
    InstanceFile *file = calloc(1, sizeof(*file));
    char partial[4096];
    if (!file || snprintf(partial, sizeof(partial), "%s.partial-%lu", path, (unsigned long)GetCurrentProcessId()) >=
                     (int)sizeof(partial)) {
        fprintf(stderr, "vmia: cannot write %s\n", path);
        free(file);
        return NULL;
    }
    file->path = windows_wide_from_utf8(path);
    file->partial = windows_wide_from_utf8(partial);
    file->handle = file->partial ? CreateFileW(file->partial, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                                 : INVALID_HANDLE_VALUE;
    if (!file->path || file->handle == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "vmia: cannot write %s (error %lu)\n", partial, (unsigned long)GetLastError());
        file_free(file);
        return NULL;
    }
    return file;
}

int instance_file_write(InstanceFile *file, const void *data, size_t size) {
    const char *bytes = data;
    while (size) {
        DWORD written = 0, chunk = size > (1u << 30) ? (1u << 30) : (DWORD)size;
        if (!WriteFile(file->handle, bytes, chunk, &written, NULL) || !written) {
            fprintf(stderr, "vmia: cannot write a download (error %lu)\n", (unsigned long)GetLastError());
            return INSTANCE_FAILED;
        }
        bytes += written;
        size -= written;
    }
    return 0;
}

int instance_file_commit(InstanceFile *file) {
    int failed = !CloseHandle(file->handle) || !MoveFileExW(file->partial, file->path, MOVEFILE_REPLACE_EXISTING);
    if (failed) {
        fprintf(stderr, "vmia: cannot write a download (error %lu)\n", (unsigned long)GetLastError());
        DeleteFileW(file->partial);
    }
    file_free(file);
    return failed ? INSTANCE_FAILED : 0;
}

void instance_file_abort(InstanceFile *file) {
    if (!file) return;
    CloseHandle(file->handle);
    DeleteFileW(file->partial);
    file_free(file);
}

// Unpacks a tar archive directly into an ELFROOT3 rootfs pack (core/fs/imagefs.h) at `directory`
// ($VMIA_HOME\images\default\rootfs). This avoids NTFS symlink/permission/case-sensitivity limits
// and requires no Administrator or Developer Mode privileges on Windows; `vmia shell` and `vmia
// import` both mount the resulting pack as RUN_ROOT_PACK with an overlay.

typedef struct {
    char *path;     // normalized "/a/b"
    char *hardlink; // normalized "/target" for TAR_HARDLINK, else NULL
    uint64_t data_off;
    uint64_t data_len;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    size_t order; // insertion order, so later duplicate tar entries win
} PackEntry;

struct InstanceTree {
    char *target_path;
    wchar_t *data_path;
    HANDLE data_handle;
    uint64_t data_written;
    PackEntry *entries;
    size_t count, capacity;
    size_t active_index;
    int has_active;
};

static void tree_free(InstanceTree *tree) {
    if (!tree) return;
    if (tree->data_handle != INVALID_HANDLE_VALUE) CloseHandle(tree->data_handle);
    if (tree->data_path) {
        DeleteFileW(tree->data_path);
        free(tree->data_path);
    }
    for (size_t i = 0; i < tree->count; ++i) {
        free(tree->entries[i].path);
        free(tree->entries[i].hardlink);
    }
    free(tree->entries);
    free(tree->target_path);
    free(tree);
}

static char *make_abs_path(const char *rel) {
    if (!rel || !*rel) return NULL;
    while (*rel == '/') ++rel;
    if (!*rel) return NULL;
    size_t len = strlen(rel);
    char *out = malloc(len + 2);
    if (!out) return NULL;
    out[0] = '/';
    memcpy(out + 1, rel, len + 1);
    return out;
}

static int append_data(InstanceTree *tree, const void *data, size_t size) {
    const unsigned char *bytes = data;
    while (size) {
        DWORD written = 0, chunk = size > (1u << 30) ? (1u << 30) : (DWORD)size;
        if (!WriteFile(tree->data_handle, bytes, chunk, &written, NULL) || !written) {
            fprintf(stderr, "vmia: cannot write unpacked image data (error %lu)\n", (unsigned long)GetLastError());
            return INSTANCE_FAILED;
        }
        bytes += written;
        size -= written;
        tree->data_written += written;
    }
    return 0;
}

InstanceTree *instance_tree_begin(const char *directory) {
    InstanceTree *tree = calloc(1, sizeof(*tree));
    if (!tree) {
        fprintf(stderr, "vmia: out of memory unpacking image\n");
        return NULL;
    }
    tree->data_handle = INVALID_HANDLE_VALUE;
    tree->target_path = _strdup(directory);
    char tmp[4096];
    if (!tree->target_path ||
        snprintf(tmp, sizeof(tmp), "%s.data-%lu", directory, (unsigned long)GetCurrentProcessId()) >= (int)sizeof(tmp)) {
        fprintf(stderr, "vmia: image path is too long: %s\n", directory);
        tree_free(tree);
        return NULL;
    }
    tree->data_path = windows_wide_from_utf8(tmp);
    tree->data_handle = tree->data_path
                            ? CreateFileW(tree->data_path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                          FILE_ATTRIBUTE_TEMPORARY, NULL)
                            : INVALID_HANDLE_VALUE;
    if (tree->data_handle == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "vmia: cannot create staging file %s (error %lu)\n", tmp, (unsigned long)GetLastError());
        tree_free(tree);
        return NULL;
    }
    return tree;
}

int instance_tree_add(InstanceTree *tree, const TarEntry *entry) {
    tree->has_active = 0;
    if (entry->type == TAR_FIFO || entry->type == TAR_CHARACTER || entry->type == TAR_BLOCK) return 0;
    char *path = make_abs_path(entry->path);
    if (!path) return 0; // root "." entry

    if (tree->count == tree->capacity) {
        size_t next = tree->capacity ? tree->capacity * 2 : 256;
        PackEntry *grown = realloc(tree->entries, next * sizeof(*grown));
        if (!grown) {
            free(path);
            fprintf(stderr, "vmia: out of memory unpacking image\n");
            return INSTANCE_FAILED;
        }
        tree->entries = grown;
        tree->capacity = next;
    }

    // The pack's records keep the archive's owner, group and whole mode, set-user-ID and
    // set-group-ID included (imagefs; refactor/15-credentials.md, section 4).
    PackEntry item = {.path = path, .uid = entry->uid, .gid = entry->gid, .order = tree->count};
    if (entry->type == TAR_DIRECTORY) {
        item.mode = 0040000u | (entry->mode & 07777u);
    } else if (entry->type == TAR_FILE) {
        item.mode = 0100000u | (entry->mode & 07777u);
        item.data_off = tree->data_written;
        item.data_len = 0;
    } else if (entry->type == TAR_SYMLINK) {
        size_t link_len = entry->link ? strlen(entry->link) : 0;
        if (!link_len) {
            free(path);
            return 0;
        }
        item.mode = 0120000u | 0777u;
        item.data_off = tree->data_written;
        item.data_len = link_len;
        if (append_data(tree, entry->link, link_len)) {
            free(path);
            return INSTANCE_FAILED;
        }
    } else if (entry->type == TAR_HARDLINK) {
        item.hardlink = make_abs_path(entry->link);
        if (!item.hardlink) {
            free(path);
            return 0;
        }
        item.mode = 0100000u | (entry->mode & 07777u);
    } else {
        free(path);
        return 0;
    }

    tree->entries[tree->count] = item;
    if (entry->type == TAR_FILE) {
        tree->active_index = tree->count;
        tree->has_active = 1;
    }
    ++tree->count;
    return 0;
}

int instance_tree_write(InstanceTree *tree, const void *data, size_t size) {
    if (!tree->has_active || !size) return 0;
    if (append_data(tree, data, size)) return INSTANCE_FAILED;
    tree->entries[tree->active_index].data_len += size;
    return 0;
}

int instance_tree_end_file(InstanceTree *tree) {
    tree->has_active = 0;
    return 0;
}

static int compare_pack_entries(const void *a, const void *b) {
    const PackEntry *ea = a, *eb = b;
    int cmp = strcmp(ea->path, eb->path);
    if (cmp != 0) return cmp;
    return ea->order < eb->order ? -1 : (ea->order > eb->order ? 1 : 0);
}

static void put_le32(unsigned char *out, uint32_t v) {
    out[0] = (unsigned char)(v & 0xffu);
    out[1] = (unsigned char)((v >> 8) & 0xffu);
    out[2] = (unsigned char)((v >> 16) & 0xffu);
    out[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void put_le64(unsigned char *out, uint64_t v) {
    put_le32(out, (uint32_t)(v & 0xffffffffu));
    put_le32(out + 4, (uint32_t)(v >> 32));
}

int instance_tree_commit(InstanceTree *tree) {
    if (instance_path_kind(tree->target_path) != INSTANCE_PATH_NONE) {
        tree_free(tree);
        return 0;
    }
    if (tree->count > 1) qsort(tree->entries, tree->count, sizeof(*tree->entries), compare_pack_entries);

    // Deduplicate paths, keeping the last entry (highest order), as tar extraction does.
    size_t unique = 0;
    for (size_t i = 0; i < tree->count; ++i) {
        if (i + 1 < tree->count && strcmp(tree->entries[i].path, tree->entries[i + 1].path) == 0) {
            free(tree->entries[i].path);
            free(tree->entries[i].hardlink);
            continue;
        }
        tree->entries[unique++] = tree->entries[i];
    }
    tree->count = unique;

    // Resolve hardlinks against sorted unique entries (bsearch).
    for (size_t i = 0; i < tree->count; ++i) {
        if (!tree->entries[i].hardlink) continue;
        PackEntry key = {.path = tree->entries[i].hardlink};
        PackEntry *found = bsearch(&key, tree->entries, tree->count, sizeof(*tree->entries), compare_pack_entries);
        if (found) {
            tree->entries[i].data_off = found->data_off;
            tree->entries[i].data_len = found->data_len;
            tree->entries[i].mode = found->mode;
        }
        free(tree->entries[i].hardlink);
        tree->entries[i].hardlink = NULL;
    }

    uint64_t records_bytes = (uint64_t)tree->count * 40u;
    uint64_t pool_start = 24u + records_bytes;
    uint64_t pool_size = 0;
    for (size_t i = 0; i < tree->count; ++i) pool_size += (uint64_t)strlen(tree->entries[i].path) + 1u;
    uint64_t pool_end = pool_start + pool_size;

    InstanceFile *out = instance_file_begin(tree->target_path);
    if (!out) {
        tree_free(tree);
        return INSTANCE_FAILED;
    }

    unsigned char header[24];
    memcpy(header, "ELFROOT3", 8);
    put_le64(header + 8, (uint64_t)tree->count);
    put_le64(header + 16, pool_end);
    int failed = instance_file_write(out, header, sizeof(header));

    uint64_t path_cursor = pool_start;
    for (size_t i = 0; !failed && i < tree->count; ++i) {
        unsigned char rec[40];
        uint64_t off = tree->entries[i].data_len ? (pool_end + tree->entries[i].data_off) : pool_end;
        put_le64(rec + 0, path_cursor);
        put_le64(rec + 8, off);
        put_le64(rec + 16, tree->entries[i].data_len);
        put_le32(rec + 24, tree->entries[i].mode);
        put_le32(rec + 28, 0);
        put_le32(rec + 32, tree->entries[i].uid);
        put_le32(rec + 36, tree->entries[i].gid);
        failed = instance_file_write(out, rec, sizeof(rec));
        path_cursor += (uint64_t)strlen(tree->entries[i].path) + 1u;
    }
    for (size_t i = 0; !failed && i < tree->count; ++i)
        failed = instance_file_write(out, tree->entries[i].path, strlen(tree->entries[i].path) + 1u);

    if (!failed && tree->data_written > 0) {
        LARGE_INTEGER zero = {.QuadPart = 0};
        if (!SetFilePointerEx(tree->data_handle, zero, NULL, FILE_BEGIN)) {
            fprintf(stderr, "vmia: cannot rewind staging data (error %lu)\n", (unsigned long)GetLastError());
            failed = INSTANCE_FAILED;
        }
        unsigned char buf[65536];
        uint64_t remaining = tree->data_written;
        while (!failed && remaining > 0) {
            DWORD want = remaining > sizeof(buf) ? (DWORD)sizeof(buf) : (DWORD)remaining;
            DWORD got = 0;
            if (!ReadFile(tree->data_handle, buf, want, &got, NULL) || !got) {
                fprintf(stderr, "vmia: cannot read staging data (error %lu)\n", (unsigned long)GetLastError());
                failed = INSTANCE_FAILED;
                break;
            }
            failed = instance_file_write(out, buf, got);
            remaining -= got;
        }
    }

    int status = failed ? (instance_file_abort(out), INSTANCE_FAILED) : instance_file_commit(out);
    tree_free(tree);
    return status;
}

void instance_tree_abort(InstanceTree *tree) { tree_free(tree); }

int instance_list_dir(const char *directory, void (*each)(const char *name, void *context), void *context) {
    char pattern[4096];
    if (snprintf(pattern, sizeof(pattern), "%s\\*", directory) >= (int)sizeof(pattern)) return INSTANCE_FAILED;
    wchar_t *wide = windows_wide_from_utf8(pattern);
    if (!wide) return INSTANCE_FAILED;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wide, &fd);
    free(wide);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return 0;
        fprintf(stderr, "vmia: cannot read %s (error %lu)\n", directory, (unsigned long)err);
        return INSTANCE_FAILED;
    }
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char utf8[1024];
        int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, utf8, (int)sizeof(utf8), NULL, NULL);
        if (n > 0) each(utf8, context);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 0;
}

static int win32_remove_wide(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path, attr & ~FILE_ATTRIBUTE_READONLY);
        return (attr & FILE_ATTRIBUTE_DIRECTORY) ? (RemoveDirectoryW(path) ? 0 : -1) : (DeleteFileW(path) ? 0 : -1);
    }
    size_t len = wcslen(path);
    wchar_t *pattern = malloc((len + 3) * sizeof(wchar_t));
    if (!pattern) return -1;
    memcpy(pattern, path, len * sizeof(wchar_t));
    pattern[len] = L'\\';
    pattern[len + 1] = L'*';
    pattern[len + 2] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    free(pattern);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            size_t clen = wcslen(fd.cFileName);
            wchar_t *child = malloc((len + 1 + clen + 1) * sizeof(wchar_t));
            if (!child) { FindClose(h); return -1; }
            memcpy(child, path, len * sizeof(wchar_t));
            child[len] = L'\\';
            memcpy(child + len + 1, fd.cFileName, (clen + 1) * sizeof(wchar_t));
            int err = win32_remove_wide(child);
            free(child);
            if (err) { FindClose(h); return -1; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(path) ? 0 : -1;
}

int instance_remove_tree(const char *path) {
    wchar_t *wide = windows_wide_from_utf8(path);
    if (!wide) return INSTANCE_FAILED;
    int err = win32_remove_wide(wide);
    free(wide);
    if (err) {
        fprintf(stderr, "vmia: cannot remove %s\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}
