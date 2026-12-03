#include "host_dir.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/fd_events.h"
#include "../core/namecodec.h"

#include <stdlib.h>
#include <string.h>

// Minimal NT Native API declarations (resolved dynamically from ntdll.dll).
typedef LONG NTSTATUS;
typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} NT_UNICODE_STRING;

typedef struct {
    ULONG Length;
    HANDLE RootDirectory;
    NT_UNICODE_STRING *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} NT_OBJECT_ATTRIBUTES;

typedef struct {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} NT_IO_STATUS_BLOCK;

typedef NTSTATUS (NTAPI *PFN_NtCreateFile)(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess, NT_OBJECT_ATTRIBUTES *ObjectAttributes,
    NT_IO_STATUS_BLOCK *IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes,
    ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength);

enum {
    NT_OBJ_CASE_INSENSITIVE      = 0x00000040u,
    NT_FILE_OPEN                 = 1u,
    NT_FILE_CREATE               = 2u,
    NT_FILE_OPEN_IF              = 3u,
    NT_FILE_OVERWRITE_IF         = 5u,
    NT_FILE_DIRECTORY_FILE       = 0x00000001u,
    NT_FILE_SYNCHRONOUS_IO_NONALERT = 0x00000020u,
    NT_FILE_NON_DIRECTORY_FILE   = 0x00000040u,
    NT_FILE_OPEN_REPARSE_POINT   = 0x00200000u,
    NT_FILE_DELETE_ON_CLOSE      = 0x00001000u,
    NT_STATUS_OBJECT_NAME_NOT_FOUND = (NTSTATUS)0xC0000034L,
    NT_STATUS_OBJECT_PATH_NOT_FOUND = (NTSTATUS)0xC000003AL,
    NT_STATUS_OBJECT_NAME_COLLISION = (NTSTATUS)0xC0000035L,
    NT_STATUS_ACCESS_DENIED         = (NTSTATUS)0xC0000022L,
    NT_STATUS_FILE_IS_A_DIRECTORY   = (NTSTATUS)0xC00000BAL,
    NT_STATUS_NOT_A_DIRECTORY       = (NTSTATUS)0xC0000103L,
    NT_STATUS_DIRECTORY_NOT_EMPTY   = (NTSTATUS)0xC0000101L,
};

static PFN_NtCreateFile get_nt_create_file(void) {
    static PFN_NtCreateFile fn;
    if (!fn) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) fn = (PFN_NtCreateFile)(void *)GetProcAddress(ntdll, "NtCreateFile");
    }
    return fn;
}

static int ntstatus_to_linux_errno(NTSTATUS st) {
    if (st >= 0) return 0;
    switch (st) {
    case NT_STATUS_OBJECT_NAME_NOT_FOUND:
    case NT_STATUS_OBJECT_PATH_NOT_FOUND: return LINUX_ENOENT;
    case NT_STATUS_OBJECT_NAME_COLLISION: return LINUX_EEXIST;
    case NT_STATUS_ACCESS_DENIED:         return LINUX_EACCES;
    case NT_STATUS_FILE_IS_A_DIRECTORY:   return LINUX_EISDIR;
    case NT_STATUS_NOT_A_DIRECTORY:       return LINUX_ENOTDIR;
    case NT_STATUS_DIRECTORY_NOT_EMPTY:   return LINUX_ENOTEMPTY;
    default:                              return LINUX_EIO;
    }
}

static int utf8_to_utf16(const char *s, wchar_t *out, int cap) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap);
    return n > 0 ? n - 1 : -1;
}

static int match_mount(const WindowsHostMount *m, const char *abs_path, const char **rel) {
    if (!m->active) return 0;
    size_t plen = strlen(m->mount_prefix);
    if (strncmp(abs_path, m->mount_prefix, plen) != 0) return 0;
    if (abs_path[plen] == '\0') { *rel = ""; return 1; }
    if (abs_path[plen] == '/')  { *rel = abs_path + plen + 1; return 1; }
    return 0;
}

static NTSTATUS nt_open_component(HANDLE parent, const wchar_t *name, int name_len,
                                  ACCESS_MASK access, ULONG disp, ULONG opts, HANDLE *out_h) {
    PFN_NtCreateFile fn = get_nt_create_file();
    if (!fn) return NT_STATUS_ACCESS_DENIED;
    NT_UNICODE_STRING ustr = {
        .Length = (USHORT)(name_len * sizeof(wchar_t)),
        .MaximumLength = (USHORT)((name_len + 1) * sizeof(wchar_t)),
        .Buffer = (PWSTR)name,
    };
    NT_OBJECT_ATTRIBUTES oa = {
        .Length = sizeof(oa),
        .RootDirectory = parent,
        .ObjectName = &ustr,
        .Attributes = NT_OBJ_CASE_INSENSITIVE,
    };
    NT_IO_STATUS_BLOCK iosb = {0};
    return fn(out_h, access, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
              disp, opts | NT_FILE_OPEN_REPARSE_POINT | NT_FILE_SYNCHRONOUS_IO_NONALERT,
              NULL, 0);
}

// Walk parent directories relative to m->root_dir, encoding each component via namecodec.
static int walk_parent(const WindowsHostMount *m, const char *rel,
                       HANDLE *out_dir, int *owns_dir, wchar_t leaf_w[512], int *leaf_wlen) {
    *out_dir = m->root_dir;
    *owns_dir = 0;
    if (!*rel) {
        leaf_w[0] = L'\0';
        *leaf_wlen = 0;
        return 0;
    }
    HANDLE cur = m->root_dir;
    int owned = 0;
    const char *p = rel;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        char encoded[512];
        int elen = namecodec_encode(p, clen, encoded, sizeof(encoded));
        if (elen < 0) { if (owned) CloseHandle(cur); return elen; }
        wchar_t wcomp[512];
        int wlen = utf8_to_utf16(encoded, wcomp, 512);
        if (wlen < 0) { if (owned) CloseHandle(cur); return -LINUX_EINVAL; }
        if (!slash) {
            memcpy(leaf_w, wcomp, (size_t)(wlen + 1) * sizeof(wchar_t));
            *leaf_wlen = wlen;
            *out_dir = cur;
            *owns_dir = owned;
            return 0;
        }
        HANDLE next = INVALID_HANDLE_VALUE;
        NTSTATUS st = nt_open_component(cur, wcomp, wlen, FILE_TRAVERSE | SYNCHRONIZE,
                                        NT_FILE_OPEN, NT_FILE_DIRECTORY_FILE, &next);
        if (owned) CloseHandle(cur);
        if (st < 0) return -ntstatus_to_linux_errno(st);
        cur = next;
        owned = 1;
        p = slash + 1;
    }
}

typedef struct {
    HANDLE handle;
    int is_dir;
    unsigned open_flags;
    int64_t offset;
} HostDirFile;

static int64_t hfile_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (!len) return 0;
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD got = 0;
    if (!ReadFile(f->handle, buf, chunk, &got, NULL))
        return -linux_errno_from_win32(GetLastError());
    f->offset += got;
    return (int64_t)got;
}

static int64_t hfile_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if ((f->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (!len) return 0;
    if (f->open_flags & KOPEN_APPEND) {
        LARGE_INTEGER zero = {0}, end = {0};
        if (SetFilePointerEx(f->handle, zero, &end, FILE_END)) f->offset = end.QuadPart;
    }
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD put = 0;
    if (!WriteFile(f->handle, buf, chunk, &put, NULL))
        return -linux_errno_from_win32(GetLastError());
    f->offset += put;
    return (int64_t)put;
}

static int64_t hfile_pread(void *obj, void *buf, size_t len, int64_t offset) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (offset < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = offset};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD got = 0;
    BOOL ok = ReadFile(f->handle, buf, chunk, &got, NULL);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? (int64_t)got : -linux_errno_from_win32(err);
}

static int64_t hfile_pwrite(void *obj, const void *buf, size_t len, int64_t offset) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (offset < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = offset};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    DWORD chunk = len > 0x7fffffff ? 0x7fffffff : (DWORD)len;
    DWORD put = 0;
    BOOL ok = WriteFile(f->handle, buf, chunk, &put, NULL);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? (int64_t)put : -linux_errno_from_win32(err);
}

static int64_t hfile_lseek(void *obj, int64_t offset, int whence) {
    HostDirFile *f = obj;
    if (whence < 0 || whence > 2) return -LINUX_EINVAL;
    DWORD method = whence == 0 ? FILE_BEGIN : whence == 1 ? FILE_CURRENT : FILE_END;
    LARGE_INTEGER dist = {.QuadPart = offset}, out = {0};
    if (!SetFilePointerEx(f->handle, dist, &out, method))
        return -linux_errno_from_win32(GetLastError());
    f->offset = out.QuadPart;
    return out.QuadPart;
}

static int hfile_ftruncate(void *obj, int64_t length) {
    HostDirFile *f = obj;
    if (f->is_dir) return -LINUX_EISDIR;
    if (length < 0) return -LINUX_EINVAL;
    LARGE_INTEGER saved = {0}, pos = {.QuadPart = length};
    if (!SetFilePointerEx(f->handle, (LARGE_INTEGER){0}, &saved, FILE_CURRENT))
        return -linux_errno_from_win32(GetLastError());
    if (!SetFilePointerEx(f->handle, pos, NULL, FILE_BEGIN))
        return -linux_errno_from_win32(GetLastError());
    BOOL ok = SetEndOfFile(f->handle);
    DWORD err = ok ? 0 : GetLastError();
    SetFilePointerEx(f->handle, saved, NULL, FILE_BEGIN);
    return ok ? 0 : -linux_errno_from_win32(err);
}

static int fill_stat_from_handle(HANDLE h, KernelStat *out) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info))
        return -linux_errno_from_win32(GetLastError());
    memset(out, 0, sizeof(*out));
    out->ino = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    int is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    out->mode = is_dir ? 0040755u : 0100644u;
    out->nlink = info.nNumberOfLinks ? info.nNumberOfLinks : 1;
    out->uid = GUEST_DEFAULT_UID;
    out->gid = GUEST_DEFAULT_GID;
    out->size = is_dir ? 0 : (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow);
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    return 0;
}

static int hfile_stat(void *obj, KernelStat *out) {
    return fill_stat_from_handle(((HostDirFile *)obj)->handle, out);
}

static int hfile_statfs(void *obj, KernelStatfs *out) {
    (void)obj;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_EXT4_SUPER_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 1048576;
    out->f_bfree = 524288;
    out->f_bavail = 524288;
    out->f_namelen = 255;
    return 0;
}

static uint32_t hfile_poll_mask(void *obj) {
    (void)obj;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int hfile_get_flags(void *obj) { return (int)((HostDirFile *)obj)->open_flags; }
static int hfile_set_flags(void *obj, unsigned flags) {
    HostDirFile *f = obj;
    f->open_flags = (f->open_flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY)) |
                    (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static void hfile_close(void *obj) {
    HostDirFile *f = obj;
    CloseHandle(f->handle);
    free(f);
}

static const KernelFileOps host_dir_file_ops = {
    .read = hfile_read,
    .write = hfile_write,
    .pread = hfile_pread,
    .pwrite = hfile_pwrite,
    .lseek = hfile_lseek,
    .ftruncate = hfile_ftruncate,
    .poll_mask = hfile_poll_mask,
    .get_flags = hfile_get_flags,
    .set_flags = hfile_set_flags,
    .stat = hfile_stat,
    .statfs = hfile_statfs,
    .close = hfile_close,
};

int windows_host_mount_init_env(WindowsHostMount *m) {
    memset(m, 0, sizeof(*m));
    m->root_dir = INVALID_HANDLE_VALUE;
    wchar_t env[1024];
    DWORD len = GetEnvironmentVariableW(L"ELFRUN_MOUNT", env, 1024);
    if (!len || len >= 1024) return 0;
    wchar_t *eq = wcschr(env, L'=');
    if (!eq || eq == env || env[0] != L'/') return 0;
    *eq = L'\0';
    wchar_t *host_path = eq + 1;
    // Convert guest prefix to UTF-8
    int plen = WideCharToMultiByte(CP_UTF8, 0, env, -1, m->mount_prefix, sizeof(m->mount_prefix), NULL, NULL);
    if (plen <= 1) return 0;
    while (plen > 2 && m->mount_prefix[plen - 2] == '/') m->mount_prefix[--plen - 1] = '\0';
    // Optional ":ro" suffix
    size_t hlen = wcslen(host_path);
    if (hlen > 3 && !wcscmp(host_path + hlen - 3, L":ro")) {
        host_path[hlen - 3] = L'\0';
        m->read_only = 1;
    }
    HANDLE h = CreateFileW(host_path, FILE_LIST_DIRECTORY | FILE_TRAVERSE | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    m->root_dir = h;
    m->active = 1;
    return 1;
}

void windows_host_mount_close(WindowsHostMount *m) {
    if (m->root_dir != INVALID_HANDLE_VALUE) CloseHandle(m->root_dir);
    m->root_dir = INVALID_HANDLE_VALUE;
    m->active = 0;
}

int64_t windows_host_mount_open(WindowsHostMount *m, GuestFdTable *files, const char *abs_path,
                                int dir_req, uint64_t kflags, uint32_t mode) {
    (void)mode;
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    unsigned acc = (unsigned)(kflags & KOPEN_ACCMODE);
    if (m->read_only && (acc != KOPEN_RDONLY || (kflags & (KOPEN_CREAT | KOPEN_TRUNC))))
        return -LINUX_EROFS;
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;

    HANDLE h = INVALID_HANDLE_VALUE;
    int is_dir = 0;
    if (leaf_len == 0) {
        if (!DuplicateHandle(GetCurrentProcess(), m->root_dir, GetCurrentProcess(), &h,
                             0, FALSE, DUPLICATE_SAME_ACCESS)) {
            if (owns_parent) CloseHandle(parent);
            return -LINUX_EIO;
        }
        is_dir = 1;
    } else {
        ACCESS_MASK desired = SYNCHRONIZE | FILE_READ_ATTRIBUTES;
        if (acc == KOPEN_RDONLY || acc == KOPEN_RDWR) desired |= FILE_GENERIC_READ;
        if (acc == KOPEN_WRONLY || acc == KOPEN_RDWR) desired |= FILE_GENERIC_WRITE;
        ULONG disp = NT_FILE_OPEN;
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) disp = NT_FILE_CREATE;
        else if ((kflags & (KOPEN_CREAT | KOPEN_TRUNC)) == (KOPEN_CREAT | KOPEN_TRUNC)) disp = NT_FILE_OVERWRITE_IF;
        else if (kflags & KOPEN_CREAT) disp = NT_FILE_OPEN_IF;
        ULONG opts = (dir_req || (kflags & KOPEN_DIRECTORY)) ? NT_FILE_DIRECTORY_FILE : 0;
        NTSTATUS st = nt_open_component(parent, leaf, leaf_len, desired, disp, opts, &h);
        if (owns_parent) CloseHandle(parent);
        if (st < 0) return -ntstatus_to_linux_errno(st);
        BY_HANDLE_FILE_INFORMATION bi;
        if (GetFileInformationByHandle(h, &bi))
            is_dir = (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!is_dir && (kflags & KOPEN_TRUNC) && disp == NT_FILE_OPEN) {
            SetEndOfFile(h);
        }
    }
    if ((dir_req || (kflags & KOPEN_DIRECTORY)) && !is_dir) { CloseHandle(h); return -LINUX_ENOTDIR; }
    if (is_dir && acc != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) { CloseHandle(h); return -LINUX_EISDIR; }

    HostDirFile *hf = calloc(1, sizeof(*hf));
    if (!hf) { CloseHandle(h); return -LINUX_ENOMEM; }
    *hf = (HostDirFile){
        .handle = h,
        .is_dir = is_dir,
        .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_PATH)) |
                      (is_dir ? KOPEN_DIRECTORY : 0),
    };
    return guest_fd_add(files,
                        (GuestFdResource){.metadata = hf, .kind = GUEST_FILE_KERNEL, .ops = &host_dir_file_ops},
                        (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
}

int64_t windows_host_mount_stat(WindowsHostMount *m, const char *abs_path, KernelStat *out) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (!*rel) return fill_stat_from_handle(m->root_dir, out);
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                    NT_FILE_OPEN, 0, &h);
    if (owns_parent) CloseHandle(parent);
    if (st < 0) return -ntstatus_to_linux_errno(st);
    err = fill_stat_from_handle(h, out);
    CloseHandle(h);
    return err;
}

int64_t windows_host_mount_mkdir(WindowsHostMount *m, const char *abs_path) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only) return -LINUX_EROFS;
    if (!*rel) return -LINUX_EEXIST;
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                    NT_FILE_CREATE, NT_FILE_DIRECTORY_FILE, &h);
    if (owns_parent) CloseHandle(parent);
    if (st < 0) return -ntstatus_to_linux_errno(st);
    CloseHandle(h);
    return 0;
}

int64_t windows_host_mount_unlink(WindowsHostMount *m, const char *abs_path, int rmdir_only) {
    const char *rel = NULL;
    if (!match_mount(m, abs_path, &rel)) return KERNEL_VFS_PASSTHROUGH;
    if (m->read_only) return -LINUX_EROFS;
    if (!*rel) return -LINUX_EBUSY;
    HANDLE parent = INVALID_HANDLE_VALUE;
    int owns_parent = 0;
    wchar_t leaf[512];
    int leaf_len = 0;
    int err = walk_parent(m, rel, &parent, &owns_parent, leaf, &leaf_len);
    if (err) return err;
    HANDLE h = INVALID_HANDLE_VALUE;
    ULONG opts = (rmdir_only ? NT_FILE_DIRECTORY_FILE : NT_FILE_NON_DIRECTORY_FILE) | NT_FILE_DELETE_ON_CLOSE;
    NTSTATUS st = nt_open_component(parent, leaf, leaf_len, DELETE | SYNCHRONIZE,
                                    NT_FILE_OPEN, opts, &h);
    if (owns_parent) CloseHandle(parent);
    if (st < 0) return -ntstatus_to_linux_errno(st);
    CloseHandle(h);
    return 0;
}
