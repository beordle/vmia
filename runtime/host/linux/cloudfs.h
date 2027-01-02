#ifndef ELF_RUNTIME_HOST_LINUX_CLOUDFS_H
#define ELF_RUNTIME_HOST_LINUX_CLOUDFS_H

// cloudfs on a Linux host (refactor/63-cloudfs.md): a directory of the guest whose contents are a session's,
// kept in a store outside the instance (core/fs/cloudfs/backend.h), with the working copy on this
// machine's disk.
//
// The working files are plain host files, served as those of any host directory (host/posix/dir_fs.h,
// host_file.h): reads, mappings and locks are the host's and cost nothing more. What is added is one
// lock per volume, under which every change is made: the change is logged, counted against the
// volume's limit, and then done. The broker's process reads what changed, under the same lock, and
// commits it: every INTERVAL, when much has changed, when a member asks (fsync), and at the end.
//
// So a version is what the files were at one moment between two changes, and
//   - fsync returns once a version with everything before it is committed, or fails;
//   - what no fsync covered survives the end of every process here, but at most the last interval
//     of it is lost with the machine;
//   - once another instance has opened the session, this one changes nothing more: every write,
//     change of a name and fsync is EIO. Reads go on.

#include "core/fs/hostfs.h"
#include "core/instance/control.h"
#include "core/instance/instance.h"
#include "core/util/debug_options.h"

#include <stdint.h>

typedef struct LinuxCloudfs LinuxCloudfs;

// Opens the session that host directory `store` keeps, and its working files, before the broker and the
// first process part (linux_broker_start), both of which have it then. `limit`: the bytes the
// files may take here, until linux_cloudfs_control changes it. `guest`, where the guest sees them, stays the caller's.
// `base`: the template (linux_cloudfs_template) that the session is to begin as, which then has no version yet; or NULL.
// While its servers are away this waits for them, as a volume that is open does; what would fail again fails at once:
// NULL with why in `message`, and in *taken_over whether it is that another instance has opened the session meanwhile.
LinuxCloudfs *linux_cloudfs_open(const char *store, const char *guest, uint64_t limit, const char *base, int *taken_over,
                                 char *message, size_t capacity);

// ---- In the instance's processes ----------------------------------------------------------------

// The host directory the volume's files are in: what the worker's sandbox and the broker let it reach.
const char *linux_cloudfs_directory(const LinuxCloudfs *volume);
// The file system and its operations, for core/fs/hostfs.h. `processes`: the instance's table, whose lock
// words the volume's is one of. 0 or a negative Linux errno.
int linux_cloudfs_mount(LinuxCloudfs *volume, KernelProcessTable *processes, const KernelBlockHooks *block);
void *linux_cloudfs_fs(LinuxCloudfs *volume); // a DirFs (host/posix/dir_fs.h)
const KernelHostfsLower *linux_cloudfs_lower(void);
// What /dev/vmia says of it and asks of it (core/instance/instance.h).
InstanceWorkspace linux_cloudfs_workspace(LinuxCloudfs *volume);

// Commits what the files are now, and keeps that in the object store as a template of its own: sessions may begin with it
// (linux_cloudfs_open), and this one goes on. From then on the volume's KernelFsOps.snapshot has its identity, in every
// process. Waits until the store has it. Called while the guest's threads are stopped, for the template to go with their
// memory. 0, or a negative Linux errno with why in `message`.
int linux_cloudfs_template(LinuxCloudfs *volume, char *message, size_t capacity);

// ---- In the broker's process --------------------------------------------------------------------
//
// Which opens the volumes before it has any other.

// Starts committing every volume that was opened, once the process has forked the first member. `end`, called
// from any thread, ends the instance: once another has opened one of its sessions.
void linux_cloudfs_start(KernelProcessTable *processes, void (*end)(void));

// Answers `line` when it is a command about volumes (core/instance/control.h), without waiting for what it starts:
// whether it was one. From any thread, also while linux_cloudfs_open opens a volume.
int linux_cloudfs_control(const ControlStream *stream, const char *line);

typedef enum {
    CLOUDFS_KEPT,       // everything
    CLOUDFS_LEFT_HERE,  // some of it is on this machine alone, for the next opening here
    CLOUDFS_TAKEN_OVER, // another instance has opened a session: what was not committed is lost
} CloudfsEnd;
// Once every member has ended: commits what is left, and says on standard error what it could not, and in `message`
// of which volume, or "".
CloudfsEnd linux_cloudfs_finish(char *message, size_t capacity);

extern const DebugOptionInfo linux_cloudfs_debug_options[];

#endif
