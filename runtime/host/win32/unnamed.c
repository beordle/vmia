// Unnamed host files on Windows (core/host_unnamed.h). Windows cannot name a file whose names are
// gone, so an unnamed file keeps a staging name in the directory itself until it is named: a hidden,
// temporary file opened to be deleted when its last handle closes, which the host does, in whichever
// process, crash or not. In private storage the name codec reserves a staging namespace
// (NAMECODEC_UNNAMED, core/fs/namecodec.h): no guest name encodes to it and it decodes to none, so no
// listing or lookup of the guest finds it.
//
// For a known staged handle, the name says what the file is: NAMECODEC_UNNAMED, then "l" for one that may be named
// (made without O_EXCL) or "x", then what makes it unique. A handle knows its path, so any process
// that has the file open, however it came by the handle, knows whether it is staged and whether it
// may be named. Named, it is a file as any other: its staging name goes (Linux's I_LINKABLE ends
// with the link), and the attributes that made it a staging file with it.

#include "core/host_unnamed.h"
#include "host/win32/errno_map.h"
#include "core/fs/namecodec.h"
#include "nt.h"

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum {
    NT_FILE_DELETE_ON_CLOSE = 0x00001000,
    FILE_DISPOSITION_ON_CLOSE_ = 0x8, // FILE_DISPOSITION_INFORMATION_EX: with no DELETE, keep the file
    PATH_UNITS = 32768,
    STAGING_PREFIX = sizeof(NAMECODEC_UNNAMED) - 1,
};

int host_unnamed_create(int64_t dir, uint64_t kflags, uint32_t mode, int64_t *file) {
    (void)mode; // a staging file must stay deletable: the mode is the guest's (core/fd/owner.h) to keep
    static volatile LONG made;
    ACCESS_MASK access = FILE_GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES |
                         ((kflags & KOPEN_ACCMODE) == KOPEN_RDWR ? FILE_GENERIC_READ : 0);
    for (int attempt = 0;; ++attempt) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        wchar_t name[STAGING_PREFIX + 1 + 24 + 1];
        int length = swprintf(name, sizeof(name) / sizeof(name[0]), L"%hs%c%08lx%08lx%08lx", NAMECODEC_UNNAMED,
                              kflags & KOPEN_EXCL ? L'x' : L'l', (unsigned long)GetCurrentProcessId(),
                              (unsigned long)InterlockedIncrement(&made), (unsigned long)now.LowPart);
        HANDLE handle;
        NtStatus status = nt_open((NtDirectory){.handle = (HANDLE)(intptr_t)dir}, name, (size_t)length, access,
                                  FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY, NT_FILE_CREATE,
                                  NT_FILE_NON_DIRECTORY_FILE | NT_FILE_DELETE_ON_CLOSE, &handle);
        if (status >= 0) {
            *file = (int64_t)(intptr_t)handle;
            return 0;
        }
        int error = -nt_errno(status);
        if (error != -LINUX_EEXIST || attempt == 8) return error == -LINUX_EINVAL ? -LINUX_EOPNOTSUPP : error;
    }
}

// The kind of staging name `file` has ('l' or 'x'), or 0 for another file.
static wchar_t staging_kind(HANDLE file) {
    wchar_t *path = malloc(PATH_UNITS * sizeof(wchar_t));
    if (!path) return 0;
    DWORD length = GetFinalPathNameByHandleW(file, path, PATH_UNITS, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    wchar_t kind = 0;
    if (length && length < PATH_UNITS) {
        const wchar_t *name = wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        char host[STAGING_PREFIX];
        size_t units = wcslen(name);
        for (size_t i = 0; i < STAGING_PREFIX && i < units; ++i) host[i] = (char)name[i];
        if (units > STAGING_PREFIX && namecodec_is_unnamed(host, STAGING_PREFIX)) kind = name[STAGING_PREFIX];
    }
    free(path);
    return kind;
}

int host_unnamed_link(int64_t file, int64_t dir, const char *name) {
    wchar_t host[NT_NAME_MAX];
    int length = nt_encode_name(name, strlen(name), host);
    if (length < 0) return length;
    return nt_publish_link((HANDLE)(intptr_t)file, (HANDLE)(intptr_t)dir, host, (size_t)length);
}

// Publish exactly the spelling selected by the mount's path walk.
int nt_publish_link(HANDLE handle, HANDLE dir, const wchar_t *host, size_t length) {
    wchar_t kind = staging_kind(handle);
    if (kind == L'x') return -LINUX_ENOENT; // O_EXCL: never named
    NtStatus status = nt_link(handle, dir, host, length);
    if (status < 0) return -nt_errno(status);
    if (!kind) return 0;
    // A file as any other now: neither hidden nor temporary, kept when its handles close, and
    // without its staging name.
    FILE_BASIC_INFO basic;
    if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) {
        basic.FileAttributes &= ~(DWORD)(FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY);
        if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic));
    }
    ULONG keep = FILE_DISPOSITION_ON_CLOSE_;
    nt_set_information(handle, &keep, sizeof(keep), NT_FILE_DISPOSITION_INFORMATION_EX);
    nt_remove_name(handle); // the name it was opened by: the staging name
    return 0;
}

int host_unnamed_staged(int64_t file) { return staging_kind((HANDLE)(intptr_t)file) != 0; }

void host_unnamed_release(int64_t file) {
    (void)file; // the host deletes it with its last handle
}
