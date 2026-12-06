#ifndef ELF_RUNTIME_CORE_HOST_UNNAMED_H
#define ELF_RUNTIME_CORE_HOST_UNNAMED_H

// Unnamed host files: what open(O_TMPFILE) makes in a directory of a host file system
// (KernelFsOps.tmpfile of host/posix/dir_fs.c and host/win32/dir_fs.c), a regular file no name
// leads to, which a later linkat may name (KernelFsOps.link_file) as long as it was made without
// O_EXCL (Linux's I_LINKABLE), and which goes with the last reference to its open description.
//
// Only Linux can name a file that has no name left. Elsewhere such a file keeps a staging name on
// the directory's volume until it is named (the staging name goes then: Linux's I_LINKABLE ends
// with the link) or its last reference goes, where the guest never sees it, and its link count and
// its magic link show what Linux shows:
//   Linux    O_TMPFILE, the host's own: nothing staged.
//   Windows  a hidden, temporary file in the directory itself, whose host name is in the
//            namespace the name codec keeps for it (core/fs/namecodec.h: no guest name encodes
//            to it, and it decodes to none, so no listing or lookup of the guest finds it), opened
//            to be deleted when its last handle closes: the host removes it then, even after a
//            crash.
//   macOS    a file in the host's temporary items of the directory's volume (the user's
//            temporary directory, or the volume's .TemporaryItems), which the host clears in its
//            own time after a crash; the description's last reference removes it
//            (host_unnamed_release), which the instance knows by the description's holders: the
//            file's description is the instance's (KernelFileOps.description), and fork, exec and
//            SCM_RIGHTS carry it.
//
// Every host section of sources.txt that has a directory file system provides these functions.
// A handle is the host's (a file descriptor, or a HANDLE); `name` is a guest name component.
// Each returns 0 or a negative Linux errno.

#include <stdint.h>

// A new unnamed regular file in directory `dir`, open with `kflags`' access and status flags
// (KOPEN_EXCL: it never gets a name) and permissions `mode`: *file. -LINUX_EOPNOTSUPP where the
// directory's volume cannot have one.
int host_unnamed_create(int64_t dir, uint64_t kflags, uint32_t mode, int64_t *file);
// The open file `file` gets the name `name` in directory `dir`: an unnamed file (-LINUX_ENOENT
// when it was made with O_EXCL), or any other the host can link by what it has open
// (-LINUX_ENOENT for one whose names are all gone).
int host_unnamed_link(int64_t file, int64_t dir, const char *name);
// 1 when `file` keeps a staging name, which its host link count counts and the guest's does not;
// 0 for any other file.
int host_unnamed_staged(int64_t file);
// The last reference to `file`'s open description goes, in whichever process: its staging name goes
// too, where the host does not remove it by itself. Nothing for any other file.
void host_unnamed_release(int64_t file);

#endif
