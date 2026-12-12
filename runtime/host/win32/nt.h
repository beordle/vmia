#ifndef ELF_RUNTIME_WINDOWS_NT_H
#define ELF_RUNTIME_WINDOWS_NT_H

// What host/win32/host_file.c and host/win32/dir_fs.c share: the few NT native calls the Win32 API does
// not offer (opening and renaming relative to a directory handle), resolved once from ntdll; the
// translation of NTSTATUS to Linux errnos; guest names as host names (core/fs/namecodec.h in UTF-16);
// and the attributes of an open handle as Linux reports them.

#include "core/fd/owner.h"
#include "../../core/types.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef LONG NtStatus;

enum {
    // NtCreateFile dispositions and options.
    NT_FILE_OPEN = 1,
    NT_FILE_CREATE = 2,
    NT_FILE_OPEN_IF = 3,
    NT_FILE_DIRECTORY_FILE = 0x00000001,
    NT_FILE_SYNCHRONOUS_IO_NONALERT = 0x00000020,
    NT_FILE_NON_DIRECTORY_FILE = 0x00000040,
    NT_FILE_OPEN_REPARSE_POINT = 0x00200000,
    // NtSetInformationFile classes (FILE_INFORMATION_CLASS).
    NT_FILE_RENAME_INFORMATION = 10,
    NT_FILE_LINK_INFORMATION = 11,
    NT_FILE_DISPOSITION_INFORMATION = 13,
    NT_FILE_DISPOSITION_INFORMATION_EX = 64,
    NT_FILE_RENAME_INFORMATION_EX = 65,
    // The longest name a component can have, in UTF-16 units, with its terminator.
    NT_NAME_MAX = 512,
};

// Opens `name` (`length` UTF-16 units, not terminated; 0 opens `root` itself again) relative to
// directory handle `root`, case-sensitively, sharing read, write and delete, synchronously and
// without following a reparse point in the last component; `options` adds NT_FILE_* options.
// `attributes` are those of a file it creates. Returns the NTSTATUS.
NtStatus nt_open(HANDLE root, const wchar_t *name, size_t length, ACCESS_MASK access, ULONG attributes,
                 ULONG disposition, ULONG options, HANDLE *out);

// NtSetInformationFile: for the classes that take a directory handle and a name relative to it,
// which SetFileInformationByHandle does not pass through on every host.
NtStatus nt_set_information(HANDLE handle, void *information, ULONG size, ULONG information_class);

// Gives the file open as `handle` (with DELETE access) the name `name` (`length` UTF-16 units)
// in directory `root`: with `replace`, over a file there, atomically, with POSIX semantics where
// the host has them (an open file may be replaced) and without them elsewhere (Wine, older
// Windows). Returns the NTSTATUS.
NtStatus nt_rename(HANDLE handle, HANDLE root, const wchar_t *name, size_t length, int replace);

// Gives the file open as `handle` one more name, `name` (`length` UTF-16 units) in directory
// `root`, a hard link (FILE_LINK_INFORMATION). Returns the NTSTATUS.
NtStatus nt_link(HANDLE handle, HANDLE root, const wchar_t *name, size_t length);

// Removes the name of the file open as `handle` (with DELETE access). With POSIX semantics the
// name goes at once, while the file stays open elsewhere, and a read-only file goes as Linux lets
// it; a host without them removes the name when the last handle closes, and a read-only file
// loses its attribute first (which needs FILE_WRITE_ATTRIBUTES). 0 or a negative Linux errno.
int nt_remove_name(HANDLE handle);

// Whether a failed NtSetInformationFile means the host lacks that information class (an older
// Windows, or Wine), so that the caller falls back to an older one.
int nt_unsupported(NtStatus status);

// Link and finish an unnamed file using an already resolved component.
int nt_publish_link(HANDLE handle, HANDLE dir, const wchar_t *host, size_t length);

// A failed NTSTATUS as a positive Linux errno.
int nt_errno(NtStatus status);
// Whether a failed open of a path of several components found a component before the last
// missing or not a directory (STATUS_OBJECT_PATH_NOT_FOUND), which the host does not tell apart.
int nt_path_not_found(NtStatus status);

// Guest file name component `name` (`length` bytes) as the UTF-16 host name it is stored under.
// Returns its length in units (`out` is terminated), or a negative Linux errno.
int nt_encode_name(const char *name, size_t length, wchar_t out[NT_NAME_MAX]);

// Explicit project mounts prefer literal names. A collision means that the
// spelling is taken only by another case variant, with no existing escape.
int nt_project_name(HANDLE root, const char *name, size_t length, wchar_t out[NT_NAME_MAX], int *collision);

// The host name guest name `name` (`length` bytes) is found under in directory `root`, in `out`
// as nt_encode_name gives it: its encoded name, unless that differs from the name itself, no
// entry has it, and an entry has the name as it is: a file the host or another program made (a
// "Documents" Windows made, which no guest encoding names). A name to be created is encoded. The
// one place that decides which of the two a name is; nt_decode_name lists both as the guest name.
// Returns the length in units, or a negative Linux errno.
int nt_host_name(HANDLE root, const char *name, size_t length, wchar_t out[NT_NAME_MAX]);

// The guest name of host name `name` (`length` UTF-16 units), terminated, at most 255 bytes.
// Returns its length, or a negative Linux errno for a name the guest cannot see.
int nt_decode_name(const wchar_t *name, size_t length, char out[256]);

// FILE_ATTRIBUTE_* of an open handle. 0 or a negative Linux errno.
int nt_attributes(HANDLE handle, DWORD *attributes);

// Whether the host could query the connection state of this named pipe. On success
// writes 1 for a connected peer or 0 for a disconnected or closing peer.
int nt_pipe_connected(HANDLE handle, int *connected);

// stat(2) of an open handle of `type` (GetFileType): a disk file or directory with its real times,
// sizes, index and volume; a pipe or a character device with only its type. A file belongs to the
// owner its attribute records (nt_owner_read), else to the standard user (--user), with the mode
// the host's attributes give.
int nt_stat(HANDLE handle, DWORD type, KernelStat *out);
// What tells a disk file from another and from itself changed: its volume (dev), file id (ino),
// change time (ctime) and whether it is a directory (mode's type), as nt_stat gives them, without
// the rest (the owner nt_stat reads from extended attributes). 0 or a negative Linux errno.
int nt_stat_identity(HANDLE handle, KernelStat *out);

// statfs(2) of the volume an open disk handle is on.
int nt_statfs(HANDLE handle, KernelStatfs *out);

// chmod: a file without any write bit in `mode` is read-only on the host. Directories keep their
// attributes. Needs FILE_READ_ATTRIBUTES and FILE_WRITE_ATTRIBUTES.
int nt_set_mode(HANDLE handle, uint32_t mode);

// The owner attribute of an open handle (FILE_READ_EA): 1 with *out, or 0 when it has none or the
// host cannot say.
int nt_owner_read(HANDLE handle, KernelOwner *out);
// The attribute itself (core/fs/hostfs.h): written as it is (NULL removes it), FILE_WRITE_EA. 0, or
// -EPERM where the host keeps none.
int nt_owner_write(HANDLE handle, const KernelOwner *owner);
// Makes `name` (NT_FILE_CREATE: STATUS_OBJECT_NAME_COLLISION when it exists) with the attribute
// `owner` in the same call (NtCreateFile's EA buffer): the file never has its name without it.
NtStatus nt_create_with_owner(HANDLE root, const wchar_t *name, size_t length, ACCESS_MASK access, ULONG attributes,
                              ULONG options, const KernelOwner *owner, HANDLE *out);
// nt_owner_read of entry `name` (a guest name, NUL-terminated) of directory `dir`, or of `dir` for "".
int nt_owner_read_at(HANDLE dir, const char *name, KernelOwner *out);
// chown: records `uid`, `gid` and permission bits `mode` (07777) in the attribute (FILE_WRITE_EA).
// -EPERM where the host keeps no attribute and the owner is not the standard user's.
int nt_set_owner(HANDLE handle, uint32_t uid, uint32_t gid, uint32_t mode);
// chmod: nt_set_mode, and the mode in the attribute (FILE_READ_EA, FILE_WRITE_EA,
// FILE_READ_ATTRIBUTES and FILE_WRITE_ATTRIBUTES).
int nt_chmod(HANDLE handle, uint32_t mode);
// utimens: the access and modification times; one whose nsec is KERNEL_UTIME_OMIT stays.
int nt_set_times(HANDLE handle, const KernelTimespec times[2]);

#endif
