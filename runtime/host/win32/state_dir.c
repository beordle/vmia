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

// Writing an image's files into a directory is not there yet: Windows' --root takes a rootfs pack
// (tools/pack_rootfs.py) there, which vmia does not make yet.
InstanceTree *instance_tree_begin(const char *directory) {
    fprintf(stderr, "vmia: unpacking an image is not available on this host yet; put a rootfs pack at %s\n",
            directory);
    return NULL;
}

int instance_tree_add(InstanceTree *tree, const TarEntry *entry) {
    (void)tree, (void)entry;
    return INSTANCE_FAILED;
}

int instance_tree_write(InstanceTree *tree, const void *data, size_t size) {
    (void)tree, (void)data, (void)size;
    return INSTANCE_FAILED;
}

int instance_tree_end_file(InstanceTree *tree) {
    (void)tree;
    return INSTANCE_FAILED;
}

int instance_tree_commit(InstanceTree *tree) {
    (void)tree;
    return INSTANCE_FAILED;
}

void instance_tree_abort(InstanceTree *tree) { (void)tree; }
