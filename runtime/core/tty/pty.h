#ifndef ELF_RUNTIME_CORE_TTY_PTY_H
#define ELF_RUNTIME_CORE_TTY_PTY_H

// The instance's pseudo-terminals (refactor/39-terminals.md): /dev/ptmx makes one, /dev/pts/N is
// its replica, the line discipline between the two is core/tty/line.h. They are the instance's
// as its pipes are (core/event/shared_pipe.h): every process of every worker sees the same one, in
// memory they all map (KernelInstanceShared.ptys), whichever host process opened it and however a
// descriptor of it travelled (fork, exec, SCM_RIGHTS). Job control on them (the foreground group,
// the session they control, SIGTTIN and SIGTTOU) is the process table's, by their id, the device
// number of /dev/pts/N (KernelFileOps.terminal, core/task/sys_process.h "Terminals"); the
// characters that are signals, the window size's SIGWINCH and the hangup of the master's last
// close are sent from here.
//
// Waits park (core/event/park.h): a read with nothing to read, a write with no room, VTIME, as
// any kernel file's, so they work on a host that cannot block (M:1).

#include "core/event/wake.h"
#include "core/fd/fd_table.h"
#include "core/instance/instance_limits.h"
#include "core/instance/slot_pool.h"
#include "core/tty/line.h"

#include <stdint.h>

#include "core/instance/instance_limits.h"

#ifndef HOST_PTYS
#define HOST_PTYS 64
#endif

enum {
    KERNEL_PTYS = HOST_PTYS, // pseudo-terminals at once in one instance: /dev/ptmx fails with ENOSPC beyond
    KERNEL_PTS_MAJOR = 136,
    KERNEL_PTMX_MAJOR = 5,
    KERNEL_PTMX_MINOR = 2,
    KERNEL_TTY_GID = 5, // devpts's gid=5,mode=620, as container runtimes mount it
};

// An open file description of a pseudo-terminal, by its object (core/instance/object.h).
typedef struct {
    KernelObjectId id; // {0} in a free entry
    uint16_t pty;      // the terminal's index + 1
    uint8_t master;
    uint8_t reserved;
    uint32_t flags; // KOPEN_*: the access mode and status flags
    GuestFileAsync async; // F_SETOWN, F_SETSIG and O_ASYNC (core/fd/fasync.h)
} KernelPtyEnd;

typedef struct {
    uint8_t used;
    uint8_t locked;        // TIOCSPTLCK: the replica does not open
    uint8_t packet;        // TIOCPKT: master reads prepend a 1-byte packet header (TIOCPKT_DATA = 0)
    uint8_t master_closed; // the master's last description is gone: the replica is hung up
    uint8_t replica_opened;
    uint32_t replicas; // open descriptions of the replica
    uint32_t asyncs;   // ends with O_ASYNC: signal-driven I/O to send
    uint32_t uid, gid; // the replica's owner, the opener of /dev/ptmx
    KernelWakePoint changed; // what both ends wait on
    KernelTtyLine line;
} KernelPty;

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is empty.
typedef struct {
    _Atomic uint32_t lock;
    KERNEL_SLOT_POOL_STORAGE(end_pool, KERNEL_PTY_ENDS);
    KernelPtyEnd ends[KERNEL_PTY_ENDS];
    KernelPty ptys[KERNEL_PTYS];
} KernelPtyArea;

struct Instance;
struct KernelTask;
struct KernelSnapshotFileKind;
struct KernelSnapshotRestore;

extern const struct KernelSnapshotFileKind kernel_pty_snapshot_kind;

// The terminal id of /dev/pts/N (its device number as Linux encodes it, new_encode_dev).
uint32_t kernel_pty_id(uint32_t number);
// Whether `id` is one of these terminals' ids, with its number in *number.
int kernel_pty_number(uint32_t id, uint32_t *number);

// Opens /dev/ptmx: a new pseudo-terminal, its replica locked until TIOCSPTLCK, owned by the
// caller's filesystem ids. 0, -ENOSPC (KERNEL_PTYS of them), or -ENFILE.
int kernel_pty_open_master(struct Instance *instance, uint64_t kflags, GuestFdResource *out);
// Opens /dev/pts/N: -ENOENT when there is none, -EIO while it is locked.
int kernel_pty_open_replica(struct Instance *instance, uint32_t number, uint64_t kflags, GuestFdResource *out);
// TIOCGPTPEER on the master `master`: its replica opened with `kflags` and added to `table`, which
// a session leader without a controlling terminal takes as one unless O_NOCTTY. The descriptor.
int kernel_pty_open_peer(const GuestFdResource *master, uint64_t kflags, GuestFdTable *table);
// Whether `resource` is one of these terminals' files (1 the replica, 2 the master), else 0.
int kernel_pty_file(const GuestFdResource *resource);
// This process's file of shared description `id` (KERNEL_REMADE_BY_PTY, core/fd/shared_status.h).
int kernel_pty_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);
// The descriptions that are gone (the last holder closed them, or its process ended) let go of
// their terminals: a master's hangs its replica up (SIGHUP and SIGCONT to the session leader that
// it controls, end of file and EIO to its readers and writers), a replica's last tells its master.
void kernel_pty_reap(struct Instance *instance);

// The console of a host that has no terminal of its own to give the guest (RunSpec.tty on the
// WebAssembly host; refactor/39-terminals.md, section 4): a new pseudo-terminal of `cols` x `rows`
// (0: 80 x 24) whose replica is descriptors 0, 1 and 2 of `table` and the controlling terminal of
// the session `task` leads (the instance's first process), its process group in the foreground.
// The master, nonblocking, goes to *master, the host's reference: what the host writes to it is
// typed, what it reads is the screen, and its release hangs the session up. 0 or a negative errno.
int kernel_pty_console(struct KernelTask *task, GuestFdTable *table, unsigned cols, unsigned rows,
                       GuestFileDescription **master);
// If guest fd 0, 1, or 2 of `table` refers to a restored pseudo-terminal replica with no live master
// in `instance`, creates and returns a new nonblocking master end in *master so the host bridge can
// re-attach to the restored console. Sets *master = NULL and returns 0 when no such replica exists.
int kernel_pty_attach_console(struct Instance *instance, GuestFdTable *table, GuestFileDescription **master);
// TIOCSWINSZ on a master: the new window size, and SIGWINCH to the foreground group when it changed.
int kernel_pty_resize(const GuestFdResource *master, unsigned cols, unsigned rows);

// A terminal attached to a restored console (kernel_pty_attach_console's master): its window's size
// (`cols` x `rows`; 0: the size it was saved with), and SIGWINCH to the foreground group whether the
// size changed or not. The new terminal's screen is empty, and the programs on it draw it again when
// told of their window, as a terminal that attaches to a running session tells them (dtach and
// abduco send SIGWINCH on attach; on Linux, TIOCSIG on the master): a shell redraws its prompt and
// the line being edited, a full-screen program its screen (refactor/39-terminals.md, section 6.5).
// 0, -ENOTTY when `master` is no master, -EINVAL for a size beyond a winsize's.
int kernel_pty_console_attached(const GuestFdResource *master, unsigned cols, unsigned rows);

// devpts, in devfs (core/fs/devfs.c): the numbers of the terminals there are, into `numbers` (at
// most `capacity`): how many there are; their stat; the path a file of theirs has below /dev.
size_t kernel_pty_list(struct Instance *instance, uint32_t *numbers, size_t capacity);
int kernel_pty_stat(struct Instance *instance, uint32_t number, KernelStat *out);
void kernel_ptmx_stat(KernelStat *out);
int kernel_pty_describe(const GuestFdResource *resource, char *out, size_t cap);

// Snapshot support (core/snapshot/snapshot.h, KERNEL_SNAPSHOT_FILE_PTY).
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_pty_snapshot_kind;

#endif
