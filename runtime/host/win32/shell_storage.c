#include "shell_storage.h"

#include <aclapi.h>
#include <stdio.h>
#include <string.h>

// A directory handle alone does not authorize NtCreateFile on a child. Keep the same
// capability across launches, including launches through a different spelling of the path.
static DWORD capability(const BY_HANDLE_FILE_INFORMATION *info, WindowsShellStorage *storage) {
    wchar_t name[96];
    swprintf(name, sizeof(name) / sizeof(*name), L"vmia.storage.%08lx.%08lx%08lx.%08lx%08lx",
             info->dwVolumeSerialNumber, info->nFileIndexHigh, info->nFileIndexLow,
             info->ftCreationTime.dwHighDateTime, info->ftCreationTime.dwLowDateTime);
    typedef BOOL (WINAPI *Derive)(LPCWSTR, PSID **, DWORD *, PSID **, DWORD *);
    FARPROC address = GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "DeriveCapabilitySidsFromName");
    if (!address) return ERROR_PROC_NOT_FOUND;
    Derive derive;
    memcpy(&derive, &address, sizeof(derive));
    PSID *groups = NULL, *sids = NULL;
    DWORD group_count = 0, count = 0;
    if (!derive(name, &groups, &group_count, &sids, &count)) return GetLastError();
    DWORD error = count != 1 ? ERROR_INVALID_SID :
                  CopySid(sizeof(storage->sid), storage->sid, sids[0]) ? ERROR_SUCCESS : GetLastError();
    for (DWORD i = 0; i < group_count; ++i) LocalFree(groups[i]);
    for (DWORD i = 0; i < count; ++i) LocalFree(sids[i]);
    LocalFree(groups);
    LocalFree(sids);
    return error;
}

static DWORD grant(HANDLE handle, PACL current, PSID sid) {
    if (!current) return ERROR_INVALID_ACL;
    for (DWORD i = 0; i < current->AceCount; ++i) {
        void *entry;
        if (!GetAce(current, i, &entry)) return GetLastError();
        ACCESS_ALLOWED_ACE *ace = entry;
        if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && EqualSid(&ace->SidStart, sid)) return ERROR_SUCCESS;
    }
    // Never extend access to pre-existing contents. Empty directories from an incomplete
    // first launch can be initialized in exactly the same way as freshly created ones.
    DWORD64 buffer[2048];
    FILE_INFO_BY_HANDLE_CLASS kind = FileIdBothDirectoryRestartInfo;
    while (GetFileInformationByHandleEx(handle, kind, buffer, sizeof(buffer))) {
        FILE_ID_BOTH_DIR_INFO *entry = (void *)buffer;
        for (;;) {
            if (!((entry->FileNameLength == sizeof(WCHAR) && entry->FileName[0] == L'.') ||
                  (entry->FileNameLength == 2 * sizeof(WCHAR) && entry->FileName[0] == L'.' &&
                   entry->FileName[1] == L'.'))) return ERROR_DIR_NOT_EMPTY;
            if (!entry->NextEntryOffset) break;
            entry = (void *)((BYTE *)entry + entry->NextEntryOffset);
        }
        kind = FileIdBothDirectoryInfo;
    }
    DWORD error = GetLastError();
    if (error != ERROR_NO_MORE_FILES && error != ERROR_FILE_NOT_FOUND) return error;
    EXPLICIT_ACCESSW access = {
        .grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | FILE_DELETE_CHILD | DELETE,
        .grfAccessMode = GRANT_ACCESS,
        .grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT,
    };
    BuildTrusteeWithSidW(&access.Trustee, sid);
    PACL updated = NULL;
    error = SetEntriesInAclW(1, &access, current, &updated);
    if (!error) {
        error = SetSecurityInfo(handle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, updated, NULL);
        if (error) fprintf(stderr, "vmia: set storage permissions (0x%lx)\n", error);
    }
    LocalFree(updated);
    return error;
}

DWORD windows_shell_storage(HANDLE directory, WindowsShellStorage *storage) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(directory, &info)) return GetLastError();
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return ERROR_BAD_PATHNAME;
    DWORD error = capability(&info, storage);
    if (error) {
        fprintf(stderr, "vmia: derive shell capability (0x%lx)\n", error);
        return error;
    }
    // Only the launcher can change the DACL. This handle is never inherited.
    HANDLE handle = ReOpenFile(directory, READ_CONTROL | WRITE_DAC | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_FLAG_BACKUP_SEMANTICS);
    if (handle == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        fprintf(stderr, "vmia: open storage permissions (0x%lx)\n", error);
        return error;
    }
    PSECURITY_DESCRIPTOR descriptor = NULL;
    PACL acl = NULL;
    error = GetSecurityInfo(handle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &acl, NULL, &descriptor);
    if (error) fprintf(stderr, "vmia: read storage permissions (0x%lx)\n", error);
    else error = grant(handle, acl, storage->sid);
    LocalFree(descriptor);
    CloseHandle(handle);
    return error;
}
