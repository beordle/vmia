// A Windows directory as a guest file system (dir_fs.h).

#include "dir_fs.h"
#include "host_file.h"
#include "core/task/cred.h"
#include "nt.h"
#include "host/win32/errno_map.h"
#include "../../core/fs/namecodec.h"
#include "../../core/host_unnamed.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    // The longest host path describe reads, in UTF-16 units.
    HOST_PATH_MAX = 32768,
};

static int last_error(void) { return -linux_errno_from_win32(GetLastError()); }

// ---- Walking a path ---------------------------------------------------------------------------

// Where a walk ended: host name `leaf` in directory `parent`; an empty leaf is `parent` itself.
typedef struct {
    NtDirectory parent;
    int owned; // parent was opened by the walk
    wchar_t leaf[NT_NAME_MAX];
    size_t length;
} Walk;

static void walk_close(Walk *walk) {
    if (walk->owned) CloseHandle(walk->parent.handle);
    walk->owned = 0;
}

// Opens the directories of `path` below `dir` up to its last component, which it encodes. core/
// gives no "." or ".." components and no empty ones. Release the walk with walk_close whatever
// this returns.
static int walk_path(const WindowsDirFs *opaque, KernelFsNode dir, const char *path, NtNameUse use, Walk *walk) {
    *walk = (Walk){.parent = {(HANDLE)dir.handle, opaque->project}};
    while (*path) {
        size_t count = strcspn(path, "/");
        int length = nt_host_name(walk->parent, path, count, path[count] ? NT_EXISTING : use, walk->leaf);
        if (length < 0) return length;
        walk->length = (size_t)length;
        if (!path[count]) break;
        HANDLE next;
        NtStatus status = nt_open(walk->parent, walk->leaf, walk->length, FILE_TRAVERSE, 0, NT_FILE_OPEN,
                                  NT_FILE_DIRECTORY_FILE, &next);
        if (status < 0) return -nt_errno(status);
        walk_close(walk);
        *walk = (Walk){.parent = {next, opaque->project}, .owned = 1};
        path += count + 1;
    }
    return 0;
}

static int open_leaf(const Walk *walk, ACCESS_MASK access, ULONG attributes, ULONG disposition, ULONG options,
                     HANDLE *out) {
    NtStatus status = nt_open(walk->parent, walk->leaf, walk->length, access, attributes, disposition, options, out);
    return status < 0 ? -nt_errno(status) : 0;
}

// Opens what `path` below `dir` names, as it exists.
static int open_path(const WindowsDirFs *opaque, KernelFsNode dir, const char *path, ACCESS_MASK access, ULONG options, HANDLE *out) {
    Walk walk;
    int error = walk_path(opaque, dir, path, NT_EXISTING, &walk);
    if (!error) error = open_leaf(&walk, access, 0, NT_FILE_OPEN, options, out);
    walk_close(&walk);
    return error;
}

static int is_directory(HANDLE handle, int *directory) {
    DWORD attributes;
    int error = nt_attributes(handle, &attributes);
    *directory = !error && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    return error;
}

// ---- Names of open files ----------------------------------------------------------------------

// Before a rename replaces `target`, as Linux renames: a directory replaces only an empty
// directory, which goes first, and anything else only what is not a directory. Sets *same when
// both names are of one file, which Linux leaves as they are.
static int prepare_replace(const Walk *target, HANDLE source, int *same) {
    *same = 0;
    HANDLE existing;
    int error = open_leaf(target, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0, NT_FILE_OPEN, 0, &existing);
    if (error) return error == -LINUX_ENOENT ? 0 : error;
    BY_HANDLE_FILE_INFORMATION from, to;
    if (!GetFileInformationByHandle(source, &from) || !GetFileInformationByHandle(existing, &to)) {
        error = last_error();
    } else {
        int directory = (from.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        int replaced_directory = (to.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        *same = from.dwVolumeSerialNumber == to.dwVolumeSerialNumber && from.nFileIndexHigh == to.nFileIndexHigh &&
                from.nFileIndexLow == to.nFileIndexLow;
        if (*same) error = 0;
        else if (directory != replaced_directory) error = directory ? -LINUX_ENOTDIR : -LINUX_EISDIR;
        else if (directory) error = nt_remove_name(existing);
    }
    CloseHandle(existing);
    return error;
}

// ---- File system operations -------------------------------------------------------------------

// What open asks of the host for `kflags` and `mode`: rights, the disposition, options and the
// attributes of a file it makes.
typedef struct {
    ACCESS_MASK access, optional;
    ULONG disposition, options, attributes;
    int writes, truncate;
} OpenRequest;

static int open_request(uint64_t kflags, uint32_t mode, OpenRequest *out) {
    int create = (kflags & KOPEN_CREAT) != 0, wanted_directory = (kflags & KOPEN_DIRECTORY) != 0;
    if (create && wanted_directory) return -LINUX_EINVAL;
    uint64_t access_mode = kflags & KOPEN_ACCMODE;
    int path_only = (kflags & KOPEN_PATH) != 0;
    int reads = !path_only && access_mode != KOPEN_WRONLY, writes = !path_only && access_mode != KOPEN_RDONLY;
    *out = (OpenRequest){
        .access = FILE_READ_ATTRIBUTES | (reads ? FILE_GENERIC_READ : 0) | (writes ? FILE_GENERIC_WRITE : 0),
        // An open also asks for the right to change times, mode and owner through the file
        // (futimens, fchmod, fchown) and to read the owner (fstat), where the host grants them.
        .optional = (writes ? 0 : FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA) | (reads ? 0 : FILE_READ_EA),
        // O_TRUNC truncates after opening: the host's overwriting dispositions would replace the
        // attributes of an existing file with those of a new one.
        .disposition = !create ? NT_FILE_OPEN : kflags & KOPEN_EXCL ? NT_FILE_CREATE : NT_FILE_OPEN_IF,
        // A directory is opened for writing by no one (EISDIR), and only directories with O_DIRECTORY.
        .options = wanted_directory ? NT_FILE_DIRECTORY_FILE : create || writes ? NT_FILE_NON_DIRECTORY_FILE : 0,
        .attributes = mode & 0222 ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY,
        .writes = writes,
        .truncate = (kflags & KOPEN_TRUNC) && writes && !wanted_directory,
    };
    return 0;
}

// `name` in `parent` opened as `request` asks: with the optional rights where the host grants
// them. The NTSTATUS.
static NtStatus open_requested(NtDirectory parent, const wchar_t *name, size_t length, const OpenRequest *request,
                               HANDLE *out) {
    NtStatus status = nt_open(parent, name, length, request->access | request->optional, request->attributes,
                              request->disposition, request->options, out);
    if (status < 0 && nt_errno(status) == LINUX_EACCES)
        status = nt_open(parent, name, length, request->access, request->attributes, request->disposition,
                         request->options, out);
    return status;
}

// Link markers are for the guest path walker only. In particular, never let
// a fast O_TRUNC open change the target bytes before the walker sees them.
static int link_marker(HANDLE handle) {
    KernelOwner owner;
    return nt_owner_read(handle, &owner) && owner.type == KERNEL_S_IFLNK;
}

// The open file of `handle`, opened as `request` asks; takes `handle`.
static int open_file(WindowsDirFs *fs, HANDLE handle, uint64_t kflags, const OpenRequest *request,
                     KernelOpened *out) {
    int directory;
    int error = is_directory(handle, &directory);
    if (!error && directory && request->writes) error = -LINUX_EISDIR;
    if (!error && !directory && !(kflags & KOPEN_PATH) && link_marker(handle)) error = -LINUX_ELOOP;
    FILE_END_OF_FILE_INFO empty = {0};
    if (!error && request->truncate && !SetFileInformationByHandle(handle, FileEndOfFileInfo, &empty, sizeof(empty)))
        error = last_error();
    if (error) {
        CloseHandle(handle);
        return error;
    }
    error = windows_file_open(handle, kflags, fs->project ? WINDOWS_FILE_PROJECT : 0, fs, fs->block, &out->resource);
    if (!error) windows_file_set_hostfs(&out->resource, fs->hostfs);
    return error;
}

static int fs_open(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    *out = (KernelOpened){0};
    OpenRequest request;
    int error = open_request(kflags, mode, &request);
    if (error) return error;
    if (((WindowsDirFs *)opaque)->read_only) request.optional &= ~(FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA);
    Walk walk;
    HANDLE handle = NULL;
    error = walk_path(opaque, dir, path, kflags & KOPEN_CREAT ? NT_DESTINATION : NT_EXISTING, &walk);
    if (!error) {
        NtStatus status = open_requested(walk.parent, walk.leaf, walk.length, &request, &handle);
        if (status < 0) error = -nt_errno(status);
    }
    walk_close(&walk);
    return error ? error : open_file(opaque, handle, kflags, &request, out);
}

// ---- Whole paths (KernelFsOps.open_whole, stat_whole) -------------------------------------------
//
// NtCreateFile walks a path of several components relative to a directory handle in one call, but
// it follows a reparse point (a junction, a host symbolic link) in any component before the last,
// where walk_path opens each without following it. So what it opened must be, by the host's final
// path of it, the directory's final path and these components: otherwise the walk by component
// does it (KERNEL_FS_WALK), as it does for a name the codec changes (nt_host_name may find a name
// the host made under it), and for a directory on the way that is missing or not one (the host
// does not tell which). A marker needs the guest walk, including one before the last component.

enum { WHOLE_FINAL_MAX = 2048 }; // longer final paths go by component

// `path`'s components encoded and joined by '\\' into `out` (KERNEL_PATH_MAX units): its length,
// or -1 to walk by component.
static int whole_name(const char *path, wchar_t *out) {
    size_t used = 0;
    for (;;) {
        size_t count = strcspn(path, "/");
        char encoded[NT_NAME_MAX];
        int size = namecodec_encode(path, count, encoded, sizeof(encoded));
        if (size < 0 || (size_t)size != count || memcmp(encoded, path, count)) return -1;
        int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)count, out + used,
                                        (int)(KERNEL_PATH_MAX - 1 - used));
        if (units <= 0) return -1;
        used += (size_t)units;
        if (!path[count]) return (int)used;
        if (used + 1 >= KERNEL_PATH_MAX) return -1;
        out[used++] = L'\\';
        path += count + 1;
    }
}

// Whether `handle`, opened as `name` (`length` units) below `dir`, is where those names lead
// without a reparse point on the way.
static int opened_beneath(HANDLE dir, HANDLE handle, const wchar_t *name, size_t length) {
    wchar_t base[WHOLE_FINAL_MAX], opened[WHOLE_FINAL_MAX];
    DWORD base_length = GetFinalPathNameByHandleW(dir, base, WHOLE_FINAL_MAX, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    DWORD opened_length =
        GetFinalPathNameByHandleW(handle, opened, WHOLE_FINAL_MAX, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (!base_length || base_length >= WHOLE_FINAL_MAX || !opened_length || opened_length >= WHOLE_FINAL_MAX)
        return 0;
    if (base[base_length - 1] == L'\\') --base_length; // a volume's root
    return opened_length == base_length + 1 + length && !wcsncmp(opened, base, base_length) &&
           opened[base_length] == L'\\' && !wcsncmp(opened + base_length + 1, name, length);
}

// `path` below `dir` opened in one call (`open_requested` with `request`, or for a stat): 0 with
// *out, the answer (-ENOENT, -ENOTDIR, ...), or KERNEL_FS_WALK.
static int open_whole(KernelFsNode dir, const char *path, const OpenRequest *request, HANDLE *out) {
    wchar_t name[KERNEL_PATH_MAX];
    int length = whole_name(path, name);
    if (length < 0) return KERNEL_FS_WALK;
    HANDLE parent = (HANDLE)dir.handle;
    NtStatus status = open_requested((NtDirectory){.handle = parent}, name, (size_t)length, request, out);
    if (status < 0)
        return nt_path_not_found(status) || nt_errno(status) == LINUX_ENOTDIR ? KERNEL_FS_WALK : -nt_errno(status);
    if (!opened_beneath(parent, *out, name, (size_t)length) || link_marker(*out)) {
        CloseHandle(*out);
        return KERNEL_FS_WALK;
    }
    return 0;
}

static int fs_open_whole(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                         KernelFsLink *link) {
    (void)link;
    *out = (KernelOpened){0};
    if (((WindowsDirFs *)opaque)->project) return KERNEL_FS_WALK;
    OpenRequest request;
    HANDLE handle;
    int error = open_request(kflags, 0, &request);
    if (!error) error = open_whole(dir, path, &request, &handle);
    return error ? error : open_file(opaque, handle, kflags, &request, out);
}

static int fs_stat_whole(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                         KernelFsLink *link) {
    (void)nofollow, (void)link;
    if (((WindowsDirFs *)opaque)->project) return KERNEL_FS_WALK;
    // What fs_stat asks: the attributes, and the extended attributes that hold the mode and owner.
    OpenRequest request = {.access = FILE_READ_ATTRIBUTES, .optional = FILE_READ_EA, .disposition = NT_FILE_OPEN};
    HANDLE handle;
    int error = open_whole(dir, path, &request, &handle);
    if (error) return error;
    error = nt_stat(handle, FILE_TYPE_DISK, out);
    CloseHandle(handle);
    return error;
}

// open(O_TMPFILE): an unnamed file of the host's in the directory `path` names (core/host_unnamed.h).
static int fs_tmpfile(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    WindowsDirFs *fs = opaque;
    *out = (KernelOpened){0};
    // No reserved staging namespace on an explicit share. Match the broker's
    // O_TMPFILE result instead of exposing the private staging link.
    if (fs->project) return -LINUX_EOPNOTSUPP;
    HANDLE directory = NULL;
    int error = open_path(opaque, dir, path, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, NT_FILE_DIRECTORY_FILE, &directory);
    int64_t file;
    if (!error) error = host_unnamed_create((int64_t)(intptr_t)directory, kflags, mode, &file);
    if (directory) CloseHandle(directory);
    if (error) return error;
    return windows_file_open((HANDLE)(intptr_t)file, kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_DIRECTORY),
                             WINDOWS_FILE_TMPFILE, fs, fs->block, &out->resource);
}

// An open file of this file system gets a name (KernelFsOps.link_file, core/host_unnamed.h).
static int fs_link_file(void *opaque, const GuestFdResource *file, KernelFsNode to, const char *to_path) {
    if (windows_file_owner(file) != opaque) return -LINUX_EXDEV;
    Walk walk;
    int error = walk_path(opaque, to, to_path, NT_DESTINATION, &walk);
    if (!error && !walk.length) error = -LINUX_EEXIST;
    if (!error) {
        HANDLE handle = windows_file_handle(file);
        if (windows_file_tmpfile(file)) {
            error = nt_publish_link(handle, walk.parent.handle, walk.leaf, walk.length);
        } else {
            NtStatus status = nt_link(handle, walk.parent.handle, walk.leaf, walk.length);
            if (status < 0) error = -nt_errno(status);
        }
    }
    walk_close(&walk);
    return error;
}

static int fs_stat(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow;
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES | FILE_READ_EA, 0, &handle);
    if (error == -LINUX_EACCES) error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES, 0, &handle);
    if (error) return error;
    error = nt_stat(handle, FILE_TYPE_DISK, out);
    CloseHandle(handle);
    return error;
}

// One step of a walk (KernelFsOps.lookup): `name` opened relative to the directory's handle, as
// NtCreateFile takes it, and kept open when it is a directory the walk goes on in.
static int fs_lookup(void *opaque, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    NtDirectory parent = {(HANDLE)dir.handle, ((WindowsDirFs *)opaque)->project};
    HANDLE handle;
    wchar_t leaf[NT_NAME_MAX];
    int length = nt_host_name(parent, name, strlen(name), NT_EXISTING, leaf);
    if (length < 0) return length;
    NtStatus status = nt_open(parent, leaf, (size_t)length, FILE_READ_ATTRIBUTES | FILE_READ_EA, 0, NT_FILE_OPEN, 0,
                              &handle);
    if (status < 0 && nt_errno(status) == LINUX_EACCES)
        status = nt_open(parent, leaf, (size_t)length, FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN, 0, &handle);
    if (status < 0) return -nt_errno(status);
    int error = nt_stat(handle, FILE_TYPE_DISK, out);
    CloseHandle(handle);
    if (error || !child || (out->mode & 0170000) != 0040000) return error;
    // The node a walk goes on from, opened as walk_path opens the directories it passes through.
    status = nt_open(parent, leaf, (size_t)length, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN,
                     NT_FILE_DIRECTORY_FILE, &handle);
    if (status < 0) return -nt_errno(status);
    *child = (KernelFsNode){.handle = (uintptr_t)handle};
    return 0;
}

// What core/ may keep of the directory's names (core/fs/dcache.h): what the worker set.
static int fs_cache_policy(void *opaque) { return ((const WindowsDirFs *)opaque)->cache; }

// For KERNEL_FS_CACHE_REVALIDATE: entry `name` of `dir` is still the file `cached` describes,
// unchanged, when it has the same volume, file id (FileId) and change time (ChangeTime, which the
// host moves for a rename and for a change of attributes or of the extended attributes that hold
// the mode and owner), and is still a directory or not. One open and two queries.
static int fs_revalidate(void *opaque, KernelFsNode dir, const char *name, const KernelStat *cached) {
    if (((WindowsDirFs *)opaque)->project) return 0;
    wchar_t leaf[NT_NAME_MAX];
    NtDirectory parent = {.handle = (HANDLE)dir.handle};
    int length = nt_host_name(parent, name, strlen(name), NT_EXISTING, leaf);
    HANDLE handle;
    if (length < 0 ||
        nt_open(parent, leaf, (size_t)length, FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN, 0, &handle) < 0)
        return 0;
    KernelStat now;
    int error = nt_stat_identity(handle, &now);
    CloseHandle(handle);
    return !error && now.dev == cached->dev && now.ino == cached->ino && now.ctime.sec == cached->ctime.sec &&
           now.ctime.nsec == cached->ctime.nsec &&
           ((now.mode & 0170000) == 0040000) == ((cached->mode & 0170000) == 0040000);
}

static int fs_statfs(void *opaque, KernelFsNode dir, const char *path, KernelStatfs *out) {
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES, 0, &handle);
    if (error) return error;
    error = nt_statfs(handle, out);
    CloseHandle(handle);
    return error;
}

// Keep Linux targets verbatim in a regular NTFS file. The existing unnamed
// file path publishes the completed data and VMIA.OWNER record together.
static int fs_symlink(void *opaque, const char *target, KernelFsNode dir, const char *path,
                      const KernelNewOwner *owner) {
    Walk walk;
    int error = walk_path(opaque, dir, path, NT_DESTINATION, &walk);
    if (!error && !walk.length) error = -LINUX_EEXIST;
    int64_t staged;
    if (!error) error = host_unnamed_create((int64_t)(intptr_t)walk.parent.handle, KOPEN_WRONLY, 0777, &staged);
    if (!error) {
        HANDLE handle = (HANDLE)(intptr_t)staged;
        const KernelIdentity *standard = kernel_identity();
        KernelOwner record = {.uid = owner ? owner->uid : standard->uid, .gid = owner ? owner->gid : standard->gid,
                              .mode = 0777, .flags = KERNEL_OWNER_FULL_MODE, .type = KERNEL_S_IFLNK};
        DWORD length = (DWORD)strlen(target), written;
        if (!WriteFile(handle, target, length, &written, NULL)) error = last_error();
        else if (written != length) error = -LINUX_EIO;
        if (!error) error = nt_owner_write(handle, &record);
        if (!error) error = nt_publish_link(handle, walk.parent.handle, walk.leaf, walk.length);
        CloseHandle(handle);
    }
    walk_close(&walk);
    return error;
}

static int64_t fs_readlink(void *opaque, KernelFsNode dir, const char *path, char *out, size_t cap) {
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_GENERIC_READ, 0, &handle);
    if (error) return error;
    DWORD count = 0;
    if (!link_marker(handle)) error = -LINUX_EINVAL;
    else if (!ReadFile(handle, out, cap < KERNEL_PATH_MAX ? (DWORD)cap : KERNEL_PATH_MAX, &count, NULL))
        error = last_error();
    CloseHandle(handle);
    return error ? (int64_t)error : (int64_t)count;
}

// The host has no mode bits for a directory; `mode` is not kept.
static int fs_mkdir(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    (void)mode;
    Walk walk;
    HANDLE handle;
    int error = walk_path(opaque, dir, path, NT_DESTINATION, &walk);
    if (!error && !walk.length) error = -LINUX_EEXIST;
    if (!error) error = open_leaf(&walk, FILE_LIST_DIRECTORY, FILE_ATTRIBUTE_NORMAL, NT_FILE_CREATE, NT_FILE_DIRECTORY_FILE,
                                  &handle);
    if (!error) CloseHandle(handle);
    walk_close(&walk);
    return error;
}

static int fs_unlink(void *opaque, KernelFsNode dir, const char *path, int remove_directory) {
    Walk walk;
    HANDLE handle;
    int error = walk_path(opaque, dir, path, NT_EXISTING, &walk);
    if (!error && !walk.length) error = -LINUX_EBUSY;
    // The host answers ENOTDIR for rmdir of a file and EISDIR for unlink of a directory.
    if (!error)
        error = open_leaf(&walk, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0, NT_FILE_OPEN,
                          remove_directory ? NT_FILE_DIRECTORY_FILE : NT_FILE_NON_DIRECTORY_FILE, &handle);
    walk_close(&walk);
    if (error) return error;
    error = nt_remove_name(handle);
    CloseHandle(handle);
    return error;
}

// A folding directory may resolve the destination to the source. Allow the NT
// rename to update the stored spelling, leaving unrelated hard links alone.
static int case_rename(const Walk *source, const Walk *target) {
    if (!source->parent.project || !wcscmp(source->leaf, target->leaf) ||
        CompareStringOrdinal(source->leaf, -1, target->leaf, -1, TRUE) != CSTR_EQUAL) return 0;
    if (source->parent.handle == target->parent.handle) return 1;
    BY_HANDLE_FILE_INFORMATION a, b;
    return GetFileInformationByHandle(source->parent.handle, &a) &&
           GetFileInformationByHandle(target->parent.handle, &b) &&
           a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
           a.nFileIndexLow == b.nFileIndexLow;
}

// A directory replacing an empty one removes it first, so that rename is not atomic then.
static int fs_rename(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     unsigned flags) {
    if (flags & KERNEL_RENAME_EXCHANGE) return -LINUX_EINVAL;
    int replace = !(flags & KERNEL_RENAME_NOREPLACE), same = 0;
    Walk source, target;
    HANDLE handle = NULL;
    int error = walk_path(opaque, from, from_path, NT_EXISTING, &source);
    int target_error = walk_path(opaque, to, to_path, NT_DESTINATION, &target);
    if (!error) error = target_error;
    if (!error && (!source.length || !target.length)) error = -LINUX_EBUSY;
    if (!error) error = open_leaf(&source, DELETE | FILE_READ_ATTRIBUTES, 0, NT_FILE_OPEN, 0, &handle);
    if (!error && replace) error = prepare_replace(&target, handle, &same);
    if (!error && (!same || case_rename(&source, &target))) {
        NtStatus status = nt_rename(handle, target.parent.handle, target.leaf, target.length, replace);
        if (status < 0) error = -nt_errno(status);
    }
    if (handle) CloseHandle(handle);
    walk_close(&target);
    walk_close(&source);
    return error;
}

// The guest walker resolves a followed link before calling us.
static int fs_link(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                   int follow) {
    (void)follow;
    Walk source, target;
    HANDLE handle = NULL;
    int error = walk_path(opaque, from, from_path, NT_EXISTING, &source);
    int target_error = walk_path(opaque, to, to_path, NT_DESTINATION, &target);
    if (!error) error = target_error;
    if (!error && !source.length) error = -LINUX_EPERM;
    if (!error && !target.length) error = -LINUX_EEXIST;
    if (!error) error = open_leaf(&source, FILE_WRITE_ATTRIBUTES, 0, NT_FILE_OPEN, NT_FILE_NON_DIRECTORY_FILE, &handle);
    if (error == -LINUX_EISDIR) error = -LINUX_EPERM; // Linux links no directory
    if (!error) {
        NtStatus status = nt_link(handle, target.parent.handle, target.leaf, target.length);
        if (status < 0) error = -nt_errno(status);
    }
    if (handle) CloseHandle(handle);
    walk_close(&target);
    walk_close(&source);
    return error;
}

static int fs_chmod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, 0,
                          &handle);
    if (error) return error;
    error = nt_chmod(handle, mode);
    CloseHandle(handle);
    return error;
}

static int fs_chown(void *opaque, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                    int nofollow) {
    (void)nofollow;
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA, 0, &handle);
    if (error) return error;
    error = nt_set_owner(handle, uid, gid, mode);
    CloseHandle(handle);
    return error;
}

static int fs_utimens(void *opaque, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow) {
    (void)nofollow;
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0, &handle);
    if (error) return error;
    error = nt_set_times(handle, times);
    CloseHandle(handle);
    return error;
}

// The host's normalized NT path of an open handle; its length, or a negative errno.
static int final_path(HANDLE handle, wchar_t *out) {
    DWORD length = GetFinalPathNameByHandleW(handle, out, HOST_PATH_MAX, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (!length) return last_error();
    return length < HOST_PATH_MAX ? (int)length : -LINUX_ENAMETOOLONG;
}

// The guest path of an open handle: the part of its host path below the root, decoded.
static int describe_handle(const WindowsDirFs *fs, HANDLE handle, char *out, size_t cap) {
    wchar_t *root = malloc(2 * HOST_PATH_MAX * sizeof(wchar_t)), *path = root + HOST_PATH_MAX;
    if (!root) return -LINUX_ENOMEM;
    int root_length = final_path(fs->root, root), length = final_path(handle, path);
    int error = root_length < 0 ? root_length : length < 0 ? length : 0;
    if (!error && root_length && root[root_length - 1] == L'\\') --root_length; // a volume's root
    if (!error && (length < root_length || wcsncmp(path, root, (size_t)root_length) ||
                   (path[root_length] && path[root_length] != L'\\')))
        error = -LINUX_ENOENT; // moved out of the root
    size_t used = 0;
    for (const wchar_t *cursor = path + root_length; !error && *cursor;) {
        if (!*++cursor) break; // the separator; a volume's root ends with one ("Z:\")
        size_t count = wcscspn(cursor, L"\\");
        char name[256];
        int size = nt_decode_name(fs->project, cursor, count, name);
        if (size == -LINUX_ENOENT && !cursor[count]) {
            // An unnamed file's staging name (core/host_unnamed.h): Linux's "#INO (deleted)".
            KernelStat identity;
            size = nt_stat_identity(handle, &identity) ? -LINUX_ENOENT
                                                       : snprintf(name, sizeof(name), "#%llu (deleted)",
                                                                  (unsigned long long)identity.ino);
        }
        if (size < 0) error = -LINUX_ENOENT; // no guest name
        else if (used + 1 + (size_t)size + 1 > cap) error = -LINUX_ENAMETOOLONG;
        else {
            out[used++] = '/';
            memcpy(out + used, name, (size_t)size);
            used += (size_t)size;
        }
        cursor += count;
    }
    free(root);
    if (error) return error;
    if (!used) {
        if (cap < 2) return -LINUX_ENAMETOOLONG;
        out[used++] = '/';
    }
    out[used] = 0;
    return 0;
}

static int fs_describe(void *opaque, KernelFsNode node, char *out, size_t cap) {
    return describe_handle(opaque, (HANDLE)node.handle, out, cap);
}

// The host knows where the file is now, so a rename shows; a file moved out of the root has no
// path inside the file system.
static int fs_describe_file(void *opaque, const GuestFdResource *file, char *out, size_t cap) {
    if (windows_file_owner(file) != opaque && !windows_file_inherited_disk(file)) return -LINUX_ENOENT;
    return describe_handle(opaque, windows_file_handle(file), out, cap);
}

// A directory of this file system that `file` has open, whether it was opened with O_DIRECTORY or
// not, as a POSIX host's fstat says (host/posix/dir_fs.c).
static int fs_node_of(void *opaque, const GuestFdResource *file, KernelFsNode *out) {
    if (windows_file_owner(file) != opaque) return -LINUX_ENOTDIR;
    int directory;
    int error = is_directory(windows_file_handle(file), &directory);
    if (error) return error;
    if (!directory) return -LINUX_ENOTDIR;
    HANDLE process = GetCurrentProcess(), copy;
    if (!DuplicateHandle(process, windows_file_handle(file), process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return last_error();
    *out = (KernelFsNode){.handle = (uintptr_t)copy};
    return 0;
}

// Which files are this file system's, and one again from a handle another process sent of one
// (SCM_RIGHTS: kernel_files_mount_key, kernel_files_adopt): so that a directory sent so is a
// directory here too, which openat and fchdir use, as on a POSIX host.
static int fs_owns(void *opaque, const GuestFdResource *file) { return windows_file_owner(file) == opaque; }

static int fs_adopt(void *opaque, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    WindowsDirFs *fs = opaque;
    int error = windows_file_open((HANDLE)(intptr_t)handle, kflags, fs->project ? WINDOWS_FILE_PROJECT : 0,
                                  fs, fs->block, out);
    if (!error) windows_file_set_hostfs(out, fs->hostfs);
    return error;
}

static void fs_node_release(void *opaque, KernelFsNode node) {
    if ((HANDLE)node.handle != ((WindowsDirFs *)opaque)->root) CloseHandle((HANDLE)node.handle);
}

// A host directory, as on a POSIX host (host/posix/dir_fs.c): the restoring worker binds whichever
// directory it is given there, of either host, so the snapshot names this one only to say where
// it came from.
static int fs_snapshot(void *opaque, KernelFsSnapshot *out) {
    const WindowsDirFs *fs = opaque;
    strcpy(out->kind, "dir");
    out->rebind = 1;
    wchar_t *path = malloc(HOST_PATH_MAX * sizeof(wchar_t));
    DWORD length = path ? GetFinalPathNameByHandleW(fs->root, path, HOST_PATH_MAX, FILE_NAME_NORMALIZED) : 0;
    if (length && length < HOST_PATH_MAX &&
        !WideCharToMultiByte(CP_UTF8, 0, path, -1, out->identity, (int)sizeof(out->identity), NULL, NULL))
        out->identity[0] = 0;
    free(path);
    return 0;
}

const KernelFsOps windows_dir_fs_ops = {
    .open_whole = fs_open_whole,
    .stat_whole = fs_stat_whole,
    .concurrent = 1,
    .open = fs_open,
    .stat = fs_stat,
    .lookup = fs_lookup,
    .cache_policy = fs_cache_policy,
    .revalidate = fs_revalidate,
    .statfs = fs_statfs,
    .readlink = fs_readlink,
    .symlink = fs_symlink,
    .mkdir = fs_mkdir,
    .unlink = fs_unlink,
    .rename = fs_rename,
    .link = fs_link,
    .tmpfile = fs_tmpfile,
    .link_file = fs_link_file,
    .chmod = fs_chmod,
    .chown = fs_chown,
    .utimens = fs_utimens,
    .describe = fs_describe,
    .describe_file = fs_describe_file,
    .node_of = fs_node_of,
    .node_release = fs_node_release,
    .owns = fs_owns,
    .adopt = fs_adopt,
    .snapshot = fs_snapshot,
};

// ---- What hostfs needs (core/fs/hostfs.h) ------------------------------------------------------

static int record_read(void *opaque, KernelFsNode dir, const char *path, KernelOwner *out) {
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_EA, 0, &handle);
    if (error) return error;
    int has = nt_owner_read(handle, out);
    CloseHandle(handle);
    return has;
}

static int record_write(void *opaque, KernelFsNode dir, const char *path, const KernelOwner *record) {
    HANDLE handle;
    int error = open_path(opaque, dir, path, FILE_READ_EA | FILE_WRITE_EA, 0, &handle);
    if (error) return error;
    error = nt_owner_write(handle, record);
    CloseHandle(handle);
    return error;
}

// Every file of a Windows directory is a plain file or a directory: one whose record has a type is
// a marker.
static uint32_t record_marker(void *opaque, const GuestFdResource *file, KernelStat *status) {
    HANDLE handle = windows_file_owner(file) == opaque ? windows_file_handle(file) : NULL;
    if (!handle || nt_stat(handle, FILE_TYPE_DISK, status)) return 0;
    uint32_t type = status->mode & KERNEL_S_IFMT;
    return type == KERNEL_S_IFIFO || type == KERNEL_S_IFSOCK ? type : 0;
}

// A file or directory made with its record in one NtCreateFile (its EA buffer): nothing to stage.
static int record_create(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t kflags,
                         const KernelOwner *record, KernelOpened *out, int stage) {
    (void)stage;
    WindowsDirFs *fs = opaque;
    int directory = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    if (out) *out = (KernelOpened){0};
    OpenRequest request;
    int error = directory ? 0 : open_request(kflags | KOPEN_CREAT | KOPEN_EXCL, mode, &request);
    Walk walk;
    HANDLE handle = NULL;
    if (!error) error = walk_path(opaque, dir, path, NT_DESTINATION, &walk);
    else walk = (Walk){0};
    if (!error && !walk.length) error = -LINUX_EEXIST;
    if (!error) {
        NtStatus status;
        if (directory) {
            status = nt_create_with_owner(walk.parent, walk.leaf, walk.length, FILE_LIST_DIRECTORY, FILE_ATTRIBUTE_NORMAL,
                                          NT_FILE_DIRECTORY_FILE, record, &handle);
        } else {
            status = nt_create_with_owner(walk.parent, walk.leaf, walk.length, request.access | request.optional,
                                          request.attributes, request.options, record, &handle);
            if (status < 0 && nt_errno(status) == LINUX_EACCES)
                status = nt_create_with_owner(walk.parent, walk.leaf, walk.length, request.access, request.attributes,
                                              request.options, record, &handle);
        }
        // A volume without extended attributes cannot make it with its record.
        if (status < 0) error = nt_unsupported(status) ? -LINUX_EOPNOTSUPP : -nt_errno(status);
    }
    walk_close(&walk);
    if (error) return error;
    if (directory || !out) {
        CloseHandle(handle);
        return 0;
    }
    return open_file(fs, handle, kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), &request, out);
}

static void record_attach(void *opaque, KernelHostfs *hostfs) { ((WindowsDirFs *)opaque)->hostfs = hostfs; }

const KernelHostfsLower windows_dir_fs_hostfs = {
    .ops = &windows_dir_fs_ops,
    .attach = record_attach,
    .read_record = record_read,
    .write_record = record_write,
    .marker = record_marker,
    .create = record_create,
    .full_mode = 1,
};

int windows_dir_fs_init(WindowsDirFs *fs, const wchar_t *host_path, const KernelBlockHooks *block) {
    HANDLE root = CreateFileW(host_path, WINDOWS_DIR_FS_ROOT_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (root == INVALID_HANDLE_VALUE) {
        *fs = (WindowsDirFs){.block = block};
        return last_error();
    }
    return windows_dir_fs_adopt(fs, root, block);
}

int windows_dir_fs_adopt(WindowsDirFs *fs, void *root, const KernelBlockHooks *block) {
    *fs = (WindowsDirFs){.block = block};
    int directory;
    int error = is_directory(root, &directory);
    if (!error && !directory) error = -LINUX_ENOTDIR;
    if (error) {
        CloseHandle(root);
        return error;
    }
    fs->root = root;
    return 0;
}

void windows_dir_fs_destroy(WindowsDirFs *fs) {
    if (fs->root) CloseHandle(fs->root);
    fs->root = NULL;
}

KernelFsNode windows_dir_fs_root(const WindowsDirFs *fs) { return (KernelFsNode){.handle = (uintptr_t)fs->root}; }
