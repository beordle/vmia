#include "core/host_preflight.h"
#include "snapshot_lazy.h"
#include "worker_options.h"

#include <stdlib.h>

static HANDLE open_local(const char *path, DWORD access, DWORD flags) {
    wchar_t *name = windows_wide_from_utf8(path);
    if (!name) return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, flags, NULL);
    free(name);
    if (file != INVALID_HANDLE_VALUE && GetFileType(file) != FILE_TYPE_DISK) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

int preflight_read_file(const char *path, int (*visit)(const SnapshotSource *, void *), void *context) {
    HANDLE file = open_local(path, GENERIC_READ, FILE_ATTRIBUTE_NORMAL);
    if (file == INVALID_HANDLE_VALUE) return -1;
    SnapshotSource source;
    Win32SnapshotFileSource backing;
    int rc = win32_snapshot_source_file_init(&source, &backing, file) ? -1 : visit(&source, context);
    CloseHandle(file);
    return rc;
}

int preflight_directory(const char *path, DirectoryCase *behavior) {
    HANDLE dir = open_local(path, FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, FILE_FLAG_BACKUP_SEMANTICS);
    if (dir == INVALID_HANDLE_VALUE) return -1;
    BY_HANDLE_FILE_INFORMATION info;
    int ok = GetFileInformationByHandle(dir, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    *behavior = CASE_UNKNOWN;
    DWORD flags = 0;
    // FileCaseSensitiveInfo and FILE_CS_FLAG_CASE_SENSITIVE_DIR on Windows 10 and newer.
    if (ok && GetFileInformationByHandleEx(dir, (FILE_INFO_BY_HANDLE_CLASS)23, &flags, sizeof(flags)))
        *behavior = (flags & 1) ? CASE_SENSITIVE : CASE_INSENSITIVE;
    CloseHandle(dir);
    return ok ? 0 : -1;
}
