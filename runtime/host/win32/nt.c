// The NT native calls and conversions host/win32/host_file.c and host/win32/dir_fs.c share (nt.h).

#include "nt.h"
#include "core/host_unnamed.h"
#include "../../core/abi_wire.h"
#include "core/task/cred.h"
#include "host/win32/errno_map.h"
#include "core/fs/fs.h"
#include "core/fs/namecodec.h"
#include "core/fd/owner.h"

#include <string.h>
#include <stdlib.h>

typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} NtUnicodeString;

typedef struct {
    ULONG Length;
    HANDLE RootDirectory;
    NtUnicodeString *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} NtObjectAttributes;

typedef struct {
    union {
        NtStatus Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} NtIoStatusBlock;

typedef NtStatus(NTAPI *NtCreateFileCall)(HANDLE *, ACCESS_MASK, NtObjectAttributes *, NtIoStatusBlock *,
                                          LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef NtStatus(NTAPI *NtSetInformationFileCall)(HANDLE, NtIoStatusBlock *, PVOID, ULONG, ULONG);
typedef NtStatus(NTAPI *NtQueryVolumeInformationFileCall)(HANDLE, NtIoStatusBlock *, PVOID, ULONG, ULONG);
typedef ULONG(NTAPI *RtlNtStatusToDosErrorCall)(NtStatus);
typedef NtStatus(NTAPI *NtQueryEaFileCall)(HANDLE, NtIoStatusBlock *, PVOID, ULONG, BOOLEAN, PVOID, ULONG, PULONG,
                                           BOOLEAN);
typedef NtStatus(NTAPI *NtSetEaFileCall)(HANDLE, NtIoStatusBlock *, PVOID, ULONG);

static struct {
    NtCreateFileCall create;
    NtSetInformationFileCall set_information;
    NtQueryVolumeInformationFileCall query_volume;
    NtSetInformationFileCall query_information; // NtQueryInformationFile, the same arguments
    RtlNtStatusToDosErrorCall to_win32;
    NtQueryEaFileCall query_ea; // NULL on a host without them: no file records an owner
    NtSetEaFileCall set_ea;
} ntdll;

static BOOL CALLBACK resolve(INIT_ONCE *once, void *parameter, void **context) {
    (void)once, (void)parameter, (void)context;
    HMODULE module = GetModuleHandleW(L"ntdll.dll");
    if (!module) return FALSE;
    ntdll.create = (NtCreateFileCall)(void *)GetProcAddress(module, "NtCreateFile");
    ntdll.set_information = (NtSetInformationFileCall)(void *)GetProcAddress(module, "NtSetInformationFile");
    ntdll.query_volume =
        (NtQueryVolumeInformationFileCall)(void *)GetProcAddress(module, "NtQueryVolumeInformationFile");
    ntdll.query_information = (NtSetInformationFileCall)(void *)GetProcAddress(module, "NtQueryInformationFile");
    ntdll.to_win32 = (RtlNtStatusToDosErrorCall)(void *)GetProcAddress(module, "RtlNtStatusToDosError");
    ntdll.query_ea = (NtQueryEaFileCall)(void *)GetProcAddress(module, "NtQueryEaFile");
    ntdll.set_ea = (NtSetEaFileCall)(void *)GetProcAddress(module, "NtSetEaFile");
    return ntdll.create && ntdll.set_information && ntdll.query_volume && ntdll.to_win32;
}

enum {
    STATUS_NOT_IMPLEMENTED_ = (NtStatus)0xC0000002,
    STATUS_INVALID_INFO_CLASS_ = (NtStatus)0xC0000003,
    STATUS_INVALID_PARAMETER_ = (NtStatus)0xC000000D,
    STATUS_ACCESS_DENIED_ = (NtStatus)0xC0000022,
    STATUS_EAS_NOT_SUPPORTED_ = (NtStatus)0xC000004F,
    STATUS_OBJECT_NAME_INVALID_ = (NtStatus)0xC0000033,
    STATUS_OBJECT_NAME_NOT_FOUND_ = (NtStatus)0xC0000034,
    STATUS_OBJECT_NAME_COLLISION_ = (NtStatus)0xC0000035,
    STATUS_OBJECT_PATH_NOT_FOUND_ = (NtStatus)0xC000003A,
    STATUS_DELETE_PENDING_ = (NtStatus)0xC0000056,
    STATUS_FILE_IS_A_DIRECTORY_ = (NtStatus)0xC00000BA,
    STATUS_NOT_SUPPORTED_ = (NtStatus)0xC00000BB,
    STATUS_NOT_SAME_DEVICE_ = (NtStatus)0xC00000D4,
    STATUS_DIRECTORY_NOT_EMPTY_ = (NtStatus)0xC0000101,
    STATUS_NOT_A_DIRECTORY_ = (NtStatus)0xC0000103,
    STATUS_NAME_TOO_LONG_ = (NtStatus)0xC0000106,
    STATUS_UNAVAILABLE_ = (NtStatus)0xC0000001, // STATUS_UNSUCCESSFUL: ntdll could not be resolved
};

static int resolved(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&once, resolve, NULL, NULL);
}

static NtStatus open_with_ea(HANDLE root, const wchar_t *name, size_t length, ACCESS_MASK access, ULONG attributes,
                             ULONG disposition, ULONG options, void *ea, ULONG ea_size, ULONG object_flags, HANDLE *out) {
    if (!resolved()) return STATUS_UNAVAILABLE_;
    NtUnicodeString string = {(USHORT)(length * sizeof(wchar_t)), (USHORT)(length * sizeof(wchar_t)), (PWSTR)name};
    // Only a project spelling probe asks for a case-insensitive match.
    NtObjectAttributes object = {.Length = sizeof(object), .RootDirectory = root, .ObjectName = &string,
                                 .Attributes = object_flags};
    NtIoStatusBlock status;
    NtStatus result = ntdll.create(out, access | SYNCHRONIZE, &object, &status, NULL, attributes,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition,
                                   options | NT_FILE_SYNCHRONOUS_IO_NONALERT | NT_FILE_OPEN_REPARSE_POINT, ea, ea_size);
    // NTFS can check the requested file type before reporting a name collision.
    // For an exclusive create the existing name wins, even if it is a directory.
    if (disposition == NT_FILE_CREATE && result == STATUS_FILE_IS_A_DIRECTORY_)
        return STATUS_OBJECT_NAME_COLLISION_;
    return result;
}

NtStatus nt_open(HANDLE root, const wchar_t *name, size_t length, ACCESS_MASK access, ULONG attributes,
                 ULONG disposition, ULONG options, HANDLE *out) {
    return open_with_ea(root, name, length, access, attributes, disposition, options, NULL, 0, 0, out);
}

NtStatus nt_set_information(HANDLE handle, void *information, ULONG size, ULONG information_class) {
    if (!resolved()) return STATUS_UNAVAILABLE_;
    NtIoStatusBlock status;
    return ntdll.set_information(handle, &status, information, size, information_class);
}

NtStatus nt_rename(HANDLE handle, HANDLE root, const wchar_t *name, size_t length, int replace) {
    // FILE_RENAME_INFORMATION(_EX). The whole structure goes to the host, which may insist on its
    // declared size even for short names.
    enum { REPLACE_IF_EXISTS = 0x1, POSIX_SEMANTICS = 0x2, IGNORE_READONLY_ATTRIBUTE = 0x40 };
    struct {
        union {
            BOOLEAN replace; // FILE_RENAME_INFORMATION
            ULONG flags;     // FILE_RENAME_INFORMATION_EX
        };
        HANDLE root;
        ULONG size;
        wchar_t name[NT_NAME_MAX];
    } information = {.root = root, .size = (ULONG)(length * sizeof(wchar_t))};
    if (length >= NT_NAME_MAX) return STATUS_NAME_TOO_LONG_;
    memcpy(information.name, name, information.size);
    information.flags = replace ? REPLACE_IF_EXISTS | POSIX_SEMANTICS | IGNORE_READONLY_ATTRIBUTE : 0;
    NtStatus status = nt_set_information(handle, &information, sizeof(information), NT_FILE_RENAME_INFORMATION_EX);
    if (status < 0 && nt_unsupported(status)) {
        information.flags = 0;
        information.replace = replace != 0;
        status = nt_set_information(handle, &information, sizeof(information), NT_FILE_RENAME_INFORMATION);
    }
    return status;
}

NtStatus nt_link(HANDLE handle, HANDLE root, const wchar_t *name, size_t length) {
    // FILE_LINK_INFORMATION, whole, as nt_rename sends its structure.
    struct {
        ULONG flags;
        HANDLE root;
        ULONG size;
        wchar_t name[NT_NAME_MAX];
    } information = {.root = root, .size = (ULONG)(length * sizeof(wchar_t))};
    if (length >= NT_NAME_MAX) return STATUS_NAME_TOO_LONG_;
    memcpy(information.name, name, information.size);
    return nt_set_information(handle, &information, sizeof(information), NT_FILE_LINK_INFORMATION);
}

int nt_remove_name(HANDLE handle) {
    enum { DELETE_ = 0x1, POSIX_SEMANTICS = 0x2, IGNORE_READONLY_ATTRIBUTE = 0x10 };
    ULONG flags = DELETE_ | POSIX_SEMANTICS | IGNORE_READONLY_ATTRIBUTE;
    NtStatus status = nt_set_information(handle, &flags, sizeof(flags), NT_FILE_DISPOSITION_INFORMATION_EX);
    if (status < 0 && nt_unsupported(status)) {
        nt_set_mode(handle, 0200);
        BOOLEAN remove = TRUE;
        status = nt_set_information(handle, &remove, sizeof(remove), NT_FILE_DISPOSITION_INFORMATION);
    }
    return status < 0 ? -nt_errno(status) : 0;
}

int nt_unsupported(NtStatus status) {
    return status == STATUS_INVALID_INFO_CLASS_ || status == STATUS_NOT_IMPLEMENTED_ ||
           status == STATUS_INVALID_PARAMETER_ || status == STATUS_NOT_SUPPORTED_;
}

int nt_pipe_connected(HANDLE handle, int *connected) {
    if (!resolved() || !ntdll.query_information) return 0;
    enum { FILE_PIPE_LOCAL_INFORMATION = 24, FILE_PIPE_CONNECTED_STATE = 3 };
    struct {
        ULONG type, configuration, maximum_instances, current_instances;
        ULONG inbound_quota, read_data_available, outbound_quota, write_quota_available;
        ULONG state, end;
    } info;
    NtIoStatusBlock io;
    NtStatus status = ntdll.query_information(handle, &io, &info, sizeof(info), FILE_PIPE_LOCAL_INFORMATION);
    if (status == 0) {
        *connected = info.state == FILE_PIPE_CONNECTED_STATE;
        return 1;
    }
    DWORD error = ntdll.to_win32(status);
    if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA) {
        *connected = 0;
        return 1;
    }
    return 0;
}

int nt_path_not_found(NtStatus status) { return status == STATUS_OBJECT_PATH_NOT_FOUND_; }

int nt_errno(NtStatus status) {
    switch (status) {
    case STATUS_OBJECT_NAME_NOT_FOUND_:
    case STATUS_OBJECT_PATH_NOT_FOUND_:
    case STATUS_DELETE_PENDING_: return LINUX_ENOENT;
    case STATUS_OBJECT_NAME_INVALID_: return LINUX_EINVAL;
    case STATUS_OBJECT_NAME_COLLISION_: return LINUX_EEXIST;
    case STATUS_FILE_IS_A_DIRECTORY_: return LINUX_EISDIR;
    case STATUS_NOT_A_DIRECTORY_: return LINUX_ENOTDIR;
    case STATUS_DIRECTORY_NOT_EMPTY_: return LINUX_ENOTEMPTY;
    case STATUS_NOT_SAME_DEVICE_: return LINUX_EXDEV;
    case STATUS_NAME_TOO_LONG_: return LINUX_ENAMETOOLONG;
    }
    int error = resolved() ? linux_errno_from_win32(ntdll.to_win32(status)) : 0;
    return error ? error : LINUX_EIO;
}

// ---- Names ------------------------------------------------------------------------------------

int nt_encode_name(const char *name, size_t length, wchar_t out[NT_NAME_MAX]) {
    char encoded[NT_NAME_MAX];
    int size = namecodec_encode(name, length, encoded, sizeof(encoded));
    if (size < 0) return size;
    if (!size) return -LINUX_ENOENT;
    int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, encoded, size, out, NT_NAME_MAX - 1);
    if (units <= 0) return -LINUX_ENAMETOOLONG;
    out[units] = 0;
    return units;
}

// Whether `root` has an entry named `name` exactly.
static int has_entry(HANDLE root, const wchar_t *name, size_t length) {
    HANDLE handle;
    if (nt_open(root, name, length, FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN, 0, &handle) < 0) return 0;
    CloseHandle(handle);
    return 1;
}

// A user project is shared with Windows tools. Only put a component through
// the reversible codec if it cannot be spelled literally or is already encoded.
static int project_literal(const char *name, size_t length, wchar_t *out) {
    if (!length || length > 255 || name[length - 1] == ' ' || name[length - 1] == '.') return 0;
    if (length >= 4 && (!_strnicmp(name, ".vx~", 4) || !_strnicmp(name, ".vc~", 4) ||
                        !_strnicmp(name, NAMECODEC_UNNAMED, 4))) return 0;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)name[i] < 32 || strchr("<>:\"/\\|?*", name[i])) return 0;
    size_t stem = 0;
    while (stem < length && name[stem] != '.') ++stem;
    while (stem && name[stem - 1] == ' ') --stem;
    if (namecodec_windows_device(name, stem) || (stem == 6 && !_strnicmp(name, "CONIN$", 6)) ||
        (stem == 7 && !_strnicmp(name, "CONOUT$", 7))) return 0;
    int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, (int)length, out, NT_NAME_MAX - 1);
    if (!units) return 0;
    if (units >= 4 && (!_wcsnicmp(out, L"COM", 3) || !_wcsnicmp(out, L"LPT", 3)) &&
        (out[3] == 0xb9 || out[3] == 0xb2 || out[3] == 0xb3) && stem == 5) return 0;
    out[units] = 0;
    return units;
}

// Ask Windows for the stored spelling. Some NTFS directories fold names
// even on an NT open without OBJ_CASE_INSENSITIVE. A differently cased file
// must never satisfy a guest lookup or be truncated by a second create.
static int literal_match(HANDLE root, const wchar_t *name, int units) {
    enum { CASE_INSENSITIVE = 0x40, LOCAL_UNITS = 512 };
    HANDLE handle;
    NtStatus status = open_with_ea(root, name, (size_t)units, FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN,
                                   0, NULL, 0, CASE_INSENSITIVE, &handle);
    if (status < 0) return nt_errno(status) == LINUX_ENOENT ? 0 : -nt_errno(status);
    wchar_t local[LOCAL_UNITS], *path = local;
    DWORD cap = LOCAL_UNITS;
    DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_NT;
    DWORD size = GetFinalPathNameByHandleW(handle, path, cap, flags);
    if (size >= cap) {
        cap = size + 1;
        path = malloc((size_t)cap * sizeof(*path));
        if (!path) {
            CloseHandle(handle);
            return -LINUX_ENOMEM;
        }
        size = GetFinalPathNameByHandleW(handle, path, cap, flags);
    }
    int result = -LINUX_EIO;
    if (size && size < cap) {
        const wchar_t *leaf = wcsrchr(path, L'\\');
        if (leaf) result = !wcscmp(leaf + 1, name) ? 1 : 2;
    }
    if (path != local) free(path);
    CloseHandle(handle);
    return result;
}

int nt_project_name(HANDLE root, const char *name, size_t length, wchar_t out[NT_NAME_MAX], int *collision) {
    if (collision) *collision = 0;
    if (!length || length > 255) return length ? -LINUX_ENAMETOOLONG : -LINUX_ENOENT;
    int units = project_literal(name, length, out);
    int match = units ? literal_match(root, out, units) : 0;
    if (match < 0) return match;
    if (match == 1) return units;

    // Look for old spellings even if the other half of a case collision
    // has since been removed. Neither a lookup nor a mount migrates a file.
    char bytes[NT_NAME_MAX];
    int size = namecodec_escape(name, length, bytes, sizeof(bytes));
    if (size < 0) return size;
    wchar_t escaped[NT_NAME_MAX];
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, size, escaped, NT_NAME_MAX - 1);
    if (!n) return -LINUX_ENAMETOOLONG;
    if (units && !has_entry(root, escaped, (size_t)n)) {
        if (!match) return units;
        if (collision) *collision = 1;
    }
    memcpy(out, escaped, (size_t)n * sizeof(*out));
    out[n] = 0;
    return n;
}

int nt_host_name(HANDLE root, const char *name, size_t length, wchar_t out[NT_NAME_MAX]) {
    int units = nt_encode_name(name, length, out);
    if (units < 0) return units;
    // A name the codec keeps as it is, or one that has its encoded entry: as before.
    char encoded[NT_NAME_MAX];
    int size = namecodec_encode(name, length, encoded, sizeof(encoded));
    if ((size_t)size == length && !memcmp(encoded, name, length)) return units;
    if (has_entry(root, out, (size_t)units)) return units;
    // The name as it is, which only names a host entry when it has no separator the host takes for
    // one (the guest's names have no '/') and is valid UTF-8.
    // A colon is a guest filename byte (e.g. Git probes HEAD:file), never
    // a Windows stream selector. Both it and backslash stay encoded.
    if (memchr(name, '\\', length) || memchr(name, ':', length)) return units;
    wchar_t plain[NT_NAME_MAX];
    int plain_units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, (int)length, plain, NT_NAME_MAX - 1);
    if (plain_units <= 0 || !has_entry(root, plain, (size_t)plain_units)) return units;
    memcpy(out, plain, (size_t)plain_units * sizeof(wchar_t));
    out[plain_units] = 0;
    return plain_units;
}

int nt_decode_name(const wchar_t *name, size_t length, char out[256]) {
    char host[NT_NAME_MAX * 3];
    int size = length ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, (int)length, host, sizeof(host),
                                            NULL, NULL)
                      : 0;
    if (size <= 0) return -LINUX_EINVAL;
    return namecodec_decode(host, (size_t)size, out, 256);
}

// ---- Attributes -------------------------------------------------------------------------------

static int last_error(void) { return -linux_errno_from_win32(GetLastError()); }

int nt_attributes(HANDLE handle, DWORD *attributes) {
    FILE_BASIC_INFO basic;
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) return last_error();
    *attributes = basic.FileAttributes;
    return 0;
}

enum { UNIX_EPOCH_TICKS = 116444736000000000LL, TICKS_PER_SECOND = 10000000 };

static KernelTimespec unix_time(LARGE_INTEGER ticks) {
    int64_t since = ticks.QuadPart - UNIX_EPOCH_TICKS;
    int64_t seconds = since / TICKS_PER_SECOND, rest = since % TICKS_PER_SECOND;
    if (rest < 0) rest += TICKS_PER_SECOND, --seconds;
    return (KernelTimespec){seconds, rest * 100};
}

static LARGE_INTEGER host_time(KernelTimespec time) {
    return (LARGE_INTEGER){.QuadPart = time.sec * TICKS_PER_SECOND + time.nsec / 100 + UNIX_EPOCH_TICKS};
}

// ---- Owners -------------------------------------------------------------------------------------
//
// A file's guest owner, group and mode are its VMIA.OWNER extended attribute (core/fd/owner.h), with
// the full mode, since the host keeps none. FILE_FULL_EA_INFORMATION and FILE_GET_EA_INFORMATION:
enum { EA_NAME_LENGTH = sizeof(KERNEL_OWNER_EA) - 1, EA_HEADER = 8 };

int nt_owner_read(HANDLE handle, KernelOwner *out) {
    if (!resolved() || !ntdll.query_ea) return 0;
    _Alignas(8) unsigned char get[8 + sizeof(KERNEL_OWNER_EA)] = {0};
    get[4] = EA_NAME_LENGTH;
    memcpy(get + 5, KERNEL_OWNER_EA, sizeof(KERNEL_OWNER_EA));
    _Alignas(8) unsigned char full[EA_HEADER + sizeof(KERNEL_OWNER_EA) + KERNEL_OWNER_MAX + 8] = {0};
    NtIoStatusBlock io;
    NtStatus status = ntdll.query_ea(handle, &io, full, sizeof(full), TRUE, get, sizeof(get), NULL, TRUE);
    if (status < 0) return 0;
    // An absent attribute comes back with no value.
    size_t name_length = full[5], value_length = (size_t)full[6] | (size_t)full[7] << 8;
    if (name_length != EA_NAME_LENGTH || value_length < KERNEL_OWNER_SIZE || value_length > KERNEL_OWNER_MAX) return 0;
    return !kernel_owner_decode(full + EA_HEADER + name_length + 1, value_length, out);
}

// Sets (or with NULL removes) the attribute. 0, -EPERM where the host cannot keep it, or another
// negative Linux errno.
static int owner_write(HANDLE handle, const KernelOwner *owner) {
    if (!resolved() || !ntdll.set_ea) return -LINUX_EPERM;
    _Alignas(8) unsigned char full[EA_HEADER + sizeof(KERNEL_OWNER_EA) + KERNEL_OWNER_MAX] = {0};
    full[5] = EA_NAME_LENGTH;
    memcpy(full + EA_HEADER, KERNEL_OWNER_EA, sizeof(KERNEL_OWNER_EA));
    size_t length = owner ? kernel_owner_encode(owner, full + EA_HEADER + sizeof(KERNEL_OWNER_EA)) : 0;
    full[6] = (unsigned char)length;
    NtIoStatusBlock io;
    NtStatus status = ntdll.set_ea(handle, &io, full, (ULONG)(EA_HEADER + sizeof(KERNEL_OWNER_EA) + length));
    if (status >= 0) return 0;
    // No attributes on this file system (FAT, a network share), or none at all (Wine).
    if (status == STATUS_EAS_NOT_SUPPORTED_ || status == STATUS_ACCESS_DENIED_ || nt_unsupported(status))
        return -LINUX_EPERM;
    return -nt_errno(status);
}

int nt_owner_write(HANDLE handle, const KernelOwner *owner) { return owner_write(handle, owner); }

NtStatus nt_create_with_owner(HANDLE root, const wchar_t *name, size_t length, ACCESS_MASK access, ULONG attributes,
                              ULONG options, const KernelOwner *owner, HANDLE *out) {
    // FILE_FULL_EA_INFORMATION of VMIA.OWNER, as owner_write sets it.
    _Alignas(8) unsigned char full[EA_HEADER + sizeof(KERNEL_OWNER_EA) + KERNEL_OWNER_MAX] = {0};
    full[5] = EA_NAME_LENGTH;
    memcpy(full + EA_HEADER, KERNEL_OWNER_EA, sizeof(KERNEL_OWNER_EA));
    size_t value = kernel_owner_encode(owner, full + EA_HEADER + sizeof(KERNEL_OWNER_EA));
    full[6] = (unsigned char)value;
    NtStatus status = open_with_ea(root, name, length, access, attributes, NT_FILE_CREATE, options, full,
                                   (ULONG)(EA_HEADER + sizeof(KERNEL_OWNER_EA) + value), 0, out);
    // A volume without extended attributes (FAT, a network share): nt_unsupported says so.
    return status == STATUS_EAS_NOT_SUPPORTED_ ? STATUS_NOT_SUPPORTED_ : status;
}

int nt_owner_read_at(HANDLE dir, const char *name, KernelOwner *out) {
    if (!*name) return nt_owner_read(dir, out);
    wchar_t leaf[NT_NAME_MAX];
    int length = nt_host_name(dir, name, strlen(name), leaf);
    if (length < 0) return length;
    HANDLE handle;
    NtStatus status = nt_open(dir, leaf, (size_t)length, FILE_READ_EA, 0, NT_FILE_OPEN, 0, &handle);
    if (status < 0) return -nt_errno(status);
    int has = nt_owner_read(handle, out);
    CloseHandle(handle);
    return has;
}

int nt_set_owner(HANDLE handle, uint32_t uid, uint32_t gid, uint32_t mode) {
    KernelOwner record, current;
    int has_current = nt_owner_read(handle, &current);
    kernel_owner_update(has_current ? &current : NULL, uid, gid, mode, 1, &record);
    int error = owner_write(handle, &record);
    // Where the host keeps no attribute, the standard user's file without special bits is what
    // the host shows anyway, but for its exact permission bits.
    if (error == -LINUX_EPERM && !kernel_owner_update(has_current ? &current : NULL, uid, gid, mode, 0, &record))
        error = 0;
    return error;
}

int nt_chmod(HANDLE handle, uint32_t mode) {
    int error = nt_set_mode(handle, mode);
    if (error) return error;
    KernelOwner owner;
    const KernelIdentity *standard = kernel_identity();
    if (!nt_owner_read(handle, &owner)) owner = (KernelOwner){.uid = standard->uid, .gid = standard->gid};
    return nt_set_owner(handle, owner.uid, owner.gid, mode & 07777);
}

static int read_owner(void *handle, KernelOwner *out) { return nt_owner_read(handle, out); }

// What nt_stat needs of a disk file.
typedef struct {
    LARGE_INTEGER id, created, accessed, written, changed, allocated, end;
    ULONG attributes, links, serial;
} NtFileStat;

// In two native calls where the host has FileStatInformation (Windows 10 1709 and later): the
// file's, and its volume's serial number; otherwise as Win32 tells them (FileBasicInfo,
// FileStandardInfo and GetFileInformationByHandle: four native calls).
static int query_stat(HANDLE handle, NtFileStat *out) {
    enum { FILE_STAT_INFORMATION = 68, FILE_FS_VOLUME_INFORMATION = 1 };
    static volatile LONG missing; // no FileStatInformation here
    if (!missing && resolved() && ntdll.query_information) {
        struct {
            LARGE_INTEGER id, created, accessed, written, changed, allocated, end;
            ULONG attributes, reparse_tag, links;
            ACCESS_MASK access;
        } stat;
        struct {
            LARGE_INTEGER created;
            ULONG serial, label_length;
            BOOLEAN objects;
            WCHAR label[MAX_PATH + 1];
        } volume;
        NtIoStatusBlock io;
        NtStatus status = ntdll.query_information(handle, &io, &stat, sizeof(stat), FILE_STAT_INFORMATION);
        if (status == STATUS_INVALID_INFO_CLASS_ || status == STATUS_NOT_IMPLEMENTED_ ||
            status == STATUS_INVALID_PARAMETER_ || status == STATUS_NOT_SUPPORTED_) {
            InterlockedExchange(&missing, 1);
        } else {
            if (status < 0) return -nt_errno(status);
            // A file without a volume to ask is on serial number 0 (what wine's standard streams
            // redirected to a host file are: the volume query fails on them).
            if (ntdll.query_volume(handle, &io, &volume, sizeof(volume), FILE_FS_VOLUME_INFORMATION) < 0)
                volume.serial = 0;
            *out = (NtFileStat){.id = stat.id, .created = stat.created, .accessed = stat.accessed,
                                .written = stat.written, .changed = stat.changed, .allocated = stat.allocated,
                                .end = stat.end, .attributes = stat.attributes, .links = stat.links,
                                .serial = volume.serial};
            return 0;
        }
    }
    FILE_BASIC_INFO basic;
    FILE_STANDARD_INFO standard;
    BY_HANDLE_FILE_INFORMATION identity;
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)))
        return last_error();
    // GetFileInformationByHandle asks the volume too: a file without one (as above) has the file
    // index and serial number 0.
    if (!GetFileInformationByHandle(handle, &identity)) identity = (BY_HANDLE_FILE_INFORMATION){0};
    *out = (NtFileStat){
        .id.QuadPart = (LONGLONG)((uint64_t)identity.nFileIndexHigh << 32 | identity.nFileIndexLow),
        .created = basic.CreationTime, .accessed = basic.LastAccessTime, .written = basic.LastWriteTime,
        .changed = basic.ChangeTime, .allocated = standard.AllocationSize, .end = standard.EndOfFile,
        .attributes = basic.FileAttributes, .links = standard.NumberOfLinks, .serial = identity.dwVolumeSerialNumber,
    };
    return 0;
}

int nt_stat(HANDLE handle, DWORD type, KernelStat *out) {
    const KernelIdentity *standard_user = kernel_identity();
    *out = (KernelStat){.nlink = 1, .uid = standard_user->uid, .gid = standard_user->gid, .blksize = 4096};
    if (type != FILE_TYPE_DISK) {
        out->mode = type == FILE_TYPE_PIPE ? 0010600 : type == FILE_TYPE_CHAR ? 0020620 : 0600;
        return 0;
    }
    NtFileStat stat;
    int error = query_stat(handle, &stat);
    if (error) return error;
    int directory = (stat.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out->mode = directory ? 0040755 : stat.attributes & FILE_ATTRIBUTE_READONLY ? 0100555 : 0100755;
    out->dev = stat.serial;
    // The serial number as a Linux device number: makedev's split into major and minor.
    out->dev_major = stat.serial >> 8 & 0xfff;
    out->dev_minor = (stat.serial & 0xff) | (stat.serial >> 12 & ~0xffu);
    out->ino = (uint64_t)stat.id.QuadPart;
    out->nlink = stat.links ? stat.links : 1;
    // An unnamed file's staging name (core/host_unnamed.h) is no link the guest has: a hidden file
    // until it is named, and one with another name too after, while a host without POSIX deletes
    // keeps the staging name until the file's last handle closes.
    if (!directory && ((stat.attributes & FILE_ATTRIBUTE_HIDDEN) || stat.links > 1) &&
        host_unnamed_staged((int64_t)(intptr_t)handle))
        --out->nlink;
    out->size = directory ? 4096 : stat.end.QuadPart;
    out->blocks = (directory ? 4096 : stat.allocated.QuadPart) / 512;
    out->atime = unix_time(stat.accessed);
    out->mtime = unix_time(stat.written);
    out->ctime = unix_time(stat.changed.QuadPart ? stat.changed : stat.written);
    out->btime = unix_time(stat.created);
    out->has_btime = 1;
    // The owner record through core's cache (core/fd/owner.h), by the file's identity and ChangeTime,
    // which NtSetEaFile moves; a file system without a change time (FAT) is read every time.
    kernel_owner_resolve(out, stat.changed.QuadPart != 0, read_owner, handle);
    return 0;
}

int nt_stat_identity(HANDLE handle, KernelStat *out) {
    NtFileStat stat;
    int error = query_stat(handle, &stat);
    if (error) return error;
    *out = (KernelStat){
        .mode = stat.attributes & FILE_ATTRIBUTE_DIRECTORY ? 0040000 : 0100000,
        .dev = stat.serial,
        .ino = (uint64_t)stat.id.QuadPart,
        .ctime = unix_time(stat.changed.QuadPart ? stat.changed : stat.written),
    };
    return 0;
}

int nt_statfs(HANDLE handle, KernelStatfs *out) {
    enum { FILE_FS_SIZE_INFORMATION = 3, FILE_FS_FULL_SIZE_INFORMATION = 7 };
    struct {
        LARGE_INTEGER total, caller_available, available;
        ULONG sectors_per_unit, bytes_per_sector;
    } full;
    struct {
        LARGE_INTEGER total, available;
        ULONG sectors_per_unit, bytes_per_sector;
    } size;
    if (!resolved()) return -LINUX_ENOSYS;
    NtIoStatusBlock io;
    NtStatus status = ntdll.query_volume(handle, &io, &full, sizeof(full), FILE_FS_FULL_SIZE_INFORMATION);
    if (status < 0) {
        // Hosts without the full form answer the older one, whose free space is the caller's.
        status = ntdll.query_volume(handle, &io, &size, sizeof(size), FILE_FS_SIZE_INFORMATION);
        if (status < 0) return -nt_errno(status);
        full.total = size.total;
        full.caller_available = full.available = size.available;
        full.sectors_per_unit = size.sectors_per_unit;
        full.bytes_per_sector = size.bytes_per_sector;
    }
    BY_HANDLE_FILE_INFORMATION identity;
    DWORD serial = GetFileInformationByHandle(handle, &identity) ? identity.dwVolumeSerialNumber : 0;
    int64_t unit = (int64_t)full.sectors_per_unit * full.bytes_per_sector;
    *out = (KernelStatfs){
        .f_type = LINUX_EXT4_SUPER_MAGIC, // what programs expect of an ordinary disk file system
        .f_bsize = unit,
        .f_frsize = unit,
        .f_blocks = (uint64_t)full.total.QuadPart,
        .f_bfree = (uint64_t)full.available.QuadPart,
        .f_bavail = (uint64_t)full.caller_available.QuadPart,
        .f_fsid = {(int32_t)serial, 0},
        .f_namelen = 255,
    };
    return 0;
}

int nt_set_mode(HANDLE handle, uint32_t mode) {
    FILE_BASIC_INFO basic;
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) return last_error();
    if (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    DWORD attributes = mode & 0222 ? basic.FileAttributes & ~(DWORD)FILE_ATTRIBUTE_READONLY
                                   : basic.FileAttributes | FILE_ATTRIBUTE_READONLY;
    if (attributes == basic.FileAttributes) return 0;
    // Zero times and attributes are left as they are.
    FILE_BASIC_INFO change = {.FileAttributes = attributes ? attributes : FILE_ATTRIBUTE_NORMAL};
    return SetFileInformationByHandle(handle, FileBasicInfo, &change, sizeof(change)) ? 0 : last_error();
}

int nt_set_times(HANDLE handle, const KernelTimespec times[2]) {
    FILE_BASIC_INFO change = {0}; // zero members are left as they are
    if (times[0].nsec != KERNEL_UTIME_OMIT) change.LastAccessTime = host_time(times[0]);
    if (times[1].nsec != KERNEL_UTIME_OMIT) change.LastWriteTime = host_time(times[1]);
    return SetFileInformationByHandle(handle, FileBasicInfo, &change, sizeof(change)) ? 0 : last_error();
}
