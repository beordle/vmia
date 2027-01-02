#ifndef ELF_RUNTIME_CORE_KERNFS_H
#define ELF_RUNTIME_CORE_KERNFS_H

// The file systems the kernel itself provides, as KernelFsOps (core/fs/fs.h): procfs, devfs, sysfs,
// tmpfs and the default /etc files. Each instance is plain state that a process mounts into its
// KernelFiles; none of them touches the host file system.
//
// procfs, devfs, sysfs and the /etc defaults generate their contents from a path. Their
// directory nodes are paths inside the file system (handle 0 is the root, otherwise an owned
// string), so one set of node operations serves all of them. tmpfs keeps a tree of nodes in
// memory and its directory nodes are those nodes.

#include "core/fd/files.h"
#include "../guest.h"
#include "core/event/waiter.h"
#include "core/fd/serial.h"
#include "abi/cpu_model.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// ---- Building blocks for generated file systems ----------------------------------------------

enum { KERNEL_DT_CHR = 2, KERNEL_DT_DIR = 4, KERNEL_DT_REG = 8, KERNEL_DT_LNK = 10 };

// Writes one linux_dirent64 record; returns its length, or 0 when it does not fit in `cap`.
size_t kernel_dirent64(void *buffer, size_t cap, uint64_t ino, int64_t next_offset, uint8_t type,
                       const char *name);
// The d_type (KERNEL_DT_*) of a file whose st_mode is `mode`.
uint8_t kernel_dirent_type(uint32_t mode);

// How many CPUs the guest is shown (1 to 64): /proc/cpuinfo, /sys/devices/system/cpu/online and
// sched_getaffinity's mask agree on it.
int kernel_online_cpus(void);
// The memory the guest is shown (core/sys_misc.h).
enum { KERNEL_RAM_KB = 8 * 1024 * 1024 };

// The text of a generated file and where a reader is in it (core/fs/kernfs.c, "Generated text"):
// the process's (data, size, offset, flags) until a second process holds the open description, then
// the instance's tmpfs's (shared). For a generated file of a file system's own kind (procfs's
// fdinfo), whose ops call these.
typedef struct {
    char *data;
    size_t size;
    int64_t offset;
    unsigned flags;
    GuestFdResource shared;
    GuestFileDescription *wrapper;
} KernelGeneratedText;
int kernel_text_shared(const KernelGeneratedText *text);
int64_t kernel_text_read(KernelGeneratedText *text, void *buffer, size_t length);
int64_t kernel_text_pread(KernelGeneratedText *text, void *buffer, size_t length, int64_t offset);
int64_t kernel_text_lseek(KernelGeneratedText *text, int64_t offset, int whence);
unsigned kernel_text_flags(const KernelGeneratedText *text);
int kernel_text_set_flags(KernelGeneratedText *text, unsigned flags); // O_NONBLOCK only
// KernelFileOps.share's description; .description_created, .fork_prepare, .after_fork and .close.
int kernel_text_share(KernelGeneratedText *text, int create, KernelObjectId *id);
void kernel_text_created(KernelGeneratedText *text, GuestFileDescription *wrapper);
int kernel_text_fork_prepare(KernelGeneratedText *text, int32_t child, int undo);
int kernel_text_after_fork(KernelGeneratedText *text, int in_child);
void kernel_text_close(KernelGeneratedText *text);
// The text of shared description `id`, which this process of `instance` holds.
int kernel_text_adopt(KernelGeneratedText *text, struct Instance *instance, KernelObjectId id);
// An open directory that its file system opens again by its path (overlayfs, indexfs: one whose
// nodes are its process's), once a second process holds its description: the text names it (its
// path in the file system, what must still be there, and its status for a process that cannot find
// it there any more), and the instance's description of the text keeps its position (the text's
// offset) and status flags. The file system keeps the directory's flags but O_PATH in `text` from
// its open on, and its position as the text's offset, so that nothing moves when it is shared.
//
// KernelFileOps.share with `create` (a send, an exec's handoff): the text made of `path` and
// `name`, or, once it is shared, written again with them (where the directory is now, for the
// processes that open it from here on); `path` NULL keeps the text as it is (a holder that does
// not know where the directory is). Then the description, as kernel_text_share. Adopt: the text of
// shared description `id`, with *name and its path in `path`; -ESTALE when it is no such text.
typedef struct {
    uint64_t dev, ino;   // the directory's (an overlay: its bottom layer's), as it was opened
    uint32_t path_only;  // opened with O_PATH (KOPEN_PATH, or 0), which the text's flags do not hold
    KernelStat status;   // its fstat when the text was written (nlink 0: it was removed)
} KernelDirectoryName;
int kernel_text_share_directory(KernelGeneratedText *text, const char *path, const KernelDirectoryName *name,
                                int create, KernelObjectId *id);
int kernel_text_adopt_directory(KernelGeneratedText *text, struct Instance *instance, KernelObjectId id, char *path,
                                size_t cap, KernelDirectoryName *name);
// Where the description is: its position (the text's offset) and how many times any of its holders
// read it on from position 0 (`rewinds`), which a holder that lists the directory for itself compares
// with the count it listed at (Linux's overlayfs lists a directory again at position 0, for every
// holder of the struct file). Read together. An unshared text's count is 0: its process is its one
// reader.
typedef struct {
    int64_t position;
    uint64_t rewinds;
} KernelDirectoryMark;
int kernel_text_directory_mark(KernelGeneratedText *text, KernelDirectoryMark *out);
// The position becomes `next` if the mark is still *expected, at once for every holder of the
// description, as getdents moves it under Linux's f_pos_lock, and a move from position 0 counts one
// rewind more in the same step (expected->rewinds: the new count): 1; 0 with *expected the mark
// now, where another holder moved it or read on from 0 meanwhile (the caller reads again from
// there); or a negative errno. Of holders that read from 0 at once, one moves and the others read on
// after it, as under f_pos_lock: none undoes another's read.
int kernel_text_move(KernelGeneratedText *text, KernelDirectoryMark *expected, int64_t next);
// F_SETFL of such a directory, as Linux's setfl: O_APPEND, O_NONBLOCK and O_NOATIME change, the rest
// stays; O_DIRECT is EINVAL (a directory has no direct I/O).
int kernel_text_directory_set_flags(KernelGeneratedText *text, unsigned flags);
// F_GETFL's flags of a directory opened with `kflags`, as Linux's f_flags: the open's but those that
// acted at the open alone (O_CREAT, O_EXCL, O_NOCTTY, O_TRUNC, O_CLOEXEC), O_LARGEFILE as a 64-bit
// kernel forces it; with O_PATH, O_DIRECTORY and O_NOFOLLOW alone.
unsigned kernel_directory_status_flags(uint64_t kflags);
// Whether a directory may be opened with `kflags`, as Linux decides it (do_open, may_open,
// do_dentry_open): -EISDIR to write it, truncate it (O_TRUNC asks for write access, even with
// O_RDONLY) or create it, then -EINVAL for O_DIRECT, which no directory can do; 0 otherwise and for
// O_PATH, which takes none of these.
int kernel_directory_open_error(uint64_t kflags);
// KernelFileOps.share's identity of such a directory.
enum { KERNEL_SHARED_DIRECTORY = 1 };
// Snapshot: the file as a generated file (KERNEL_SNAPSHOT_FILE_GENERATED): its text, read as far as
// it is, which a restore gives back as such.
struct SnapshotWriter;
int kernel_text_snapshot(KernelGeneratedText *text, uint64_t ino, int64_t fs_magic, struct SnapshotWriter *out);

// A read-only file whose contents were generated at open, by file system `fs_ops` at `fs` (NULL for
// one no other process makes again). Takes `data` (malloc'd) in every case.
int kernel_blob_open(const KernelFsOps *fs_ops, const void *fs, char *data, size_t size, uint64_t ino,
                     int64_t fs_magic, uint64_t kflags, KernelOpened *out);
// What a generated file system answers for its files and directories that travel (KernelFsOps.owns
// and .adopt_description, core/fs/kernfs.c "Generated text"): whether `file` is one it made (at
// `fs`, or at any mount for a file system without state, NULL), and the file of shared description
// `id` whose identity is `identity` (KernelFileOps.share), for a process of `instance` that holds
// it; `fs` is then what its directories answer kernel_generated_node_of for.
int kernel_generated_owns(const KernelFsOps *fs_ops, const void *fs, const GuestFdResource *file);
// A blob opened for no file system (kernel_blob_open's fs_ops NULL) that a mount at `fs` of `fs_ops`
// serves (core/fs/filemount.h) becomes that mount's, so that it travels as its other files do. 1
// when `file` is such a blob, now the mount's; 0 for any other file. *fs_magic: its file system's.
int kernel_blob_claim(GuestFdResource *file, const KernelFsOps *fs_ops, const void *fs, int64_t *fs_magic);
// The path inside its file system a blob that kernel_blob_open just made was opened by ("" for the
// root of a file mount), which /proc/PID/fd names it by (kernel_blob_describe), as Linux's d_path
// names a file of /proc or /sys where the path is the one Linux's would be (not under /proc/net or
// /sys/class/net, which are directories here and symbolic links there: refactor/07-instance.md).
// Nothing for any other file; without memory the blob has none, and /proc/PID/fd names it as a
// file of no path.
void kernel_blob_name(KernelOpened *opened, const char *path);
// KernelFsOps.describe_file for a blob that file system `fs_ops` at `fs` (as kernel_generated_owns
// takes them) made and named: "/" and its path. -ENOENT for any other file, and for a blob of no
// path (one another process made, a restored one).
int kernel_blob_describe(const KernelFsOps *fs_ops, const void *fs, const GuestFdResource *file, char *out,
                         size_t cap);
int kernel_generated_adopt(const KernelFsOps *fs_ops, const void *fs, struct Instance *instance, KernelObjectId id,
                           uint64_t identity, int64_t fs_magic, GuestFdResource *out);
// Its snapshot kind (core/snapshot/snapshot.h): the text as it was opened, read as far as it was.
extern const struct KernelSnapshotFileKind kernel_generated_snapshot_kind;

typedef struct KernelDirEntry {
    char name[256];
    uint64_t ino;
    uint8_t type; // KERNEL_DT_*
} KernelDirEntry;

// A directory of a generated file system, listing `entries` (malloc'd, taken in every case).
// `fs` and `path` (the directory's path inside fs, "" for its root) make it usable as a dirfd.
// `fs_ops` is the file system that makes it (NULL for one no other process makes again).
int kernel_listing_open(const KernelFsOps *fs_ops, const void *fs, const char *path, KernelDirEntry *entries,
                        size_t count, uint64_t ino, int64_t fs_magic, uint64_t kflags, KernelOpened *out);
void kernel_listing_tag(KernelOpened *opened, uintptr_t tag, uint32_t uid, uint32_t gid);
uintptr_t kernel_generated_node_tag(KernelFsNode node);
// What a directory stands for beyond its path, which its file system gives it at open and every
// process that shares the open description sees: procfs's /proc/PID, the allocation of the process
// it was opened on (KernelPidRecord.identity). 0 for none, and for a file that is no generated
// directory. Lookups below the directory do not see it (unlike kernel_listing_tag's).
void kernel_listing_subject(KernelOpened *opened, uint64_t subject);
uint64_t kernel_listing_subject_of(const GuestFdResource *file);
void kernel_generated_node_owner(KernelFsNode node, uint32_t *uid, uint32_t *gid);

// Node operations of generated file systems, and the path inside fs that (dir, path) names.
int kernel_generated_path(KernelFsNode dir, const char *path, char *out, size_t cap);
int kernel_generated_describe(void *fs, KernelFsNode node, char *out, size_t cap);
int kernel_generated_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap);
int kernel_generated_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out);
void kernel_generated_node_release(void *fs, KernelFsNode node);

// ---- procfs -----------------------------------------------------------------------------------

// What /proc shows about the process. Stage 2 takes these from KernelProcess.
typedef struct KernelProcFs {
    GuestMachine machine;
    const GuestMemory *memory;
    GuestFdTable *files;
    int64_t (*get_pid)(void);
    int64_t (*get_ppid)(void);
    // Optional live CPU accounting for the local process (tid 0) and its threads.
    // Returns 0 for a nonexistent thread or if the host cannot read its times.
    int (*local_cpu_times)(int32_t tid, uint64_t *user_ns, uint64_t *system_ns);
    // The mount table the process's files are opened from: readlink("/proc/self/fd/N") of a file
    // a mount's file system describes (KernelFsOps.describe_file). kernel_builtin_mount sets it.
    const struct KernelFiles *mounts;
    // The path an open host file has, for readlink("/proc/self/fd/N") of the files that neither
    // a mount (KernelFsOps.describe_file) nor the file itself (KernelFileOps.describe) names.
    // Only the macOS worker, whose files are not on the mount table yet, sets it; it goes away
    // when that worker's files are. Optional.
    int (*describe_host_fd)(GuestFdResource resource, char *out, size_t cap);
    // The instance whose loopback network /proc/net/tcp, tcp6, udp and udp6 list
    // (core/net/loopback.h); optional, without it they list nothing.
    struct Instance *instance;
    // The guest CPU's features as /proc/cpuinfo lists them (abi/cpu_model.h,
    // guest_cpu_features_text); NULL for a fixed list. Lives as long as the process.
    const char *cpu_features;
    // The model those features are of, for its vendor_id, family, model and stepping (x86-64);
    // NULL: GenuineIntel and no signature. Lives as long as the process.
    const GuestCpuModel *cpu;
    char exe_path[KERNEL_PATH_MAX];
    // The executable, open: what opening the magic link exe yields; optional.
    GuestFileDescription *exe_file;
    char cmdline[4096];
    size_t cmdline_len;
    // A proc file system mount(2) made (kernel_proc_fs_type): the process's own procfs, whose
    // fields it shows through, and that mount's options (KERNEL_PROC_*), as this process last saw its
    // record. NULL and unused in the process's own, whose options are its instance's
    // (Instance.proc_options): the /proc it starts with.
    struct KernelProcFs *process;
    _Atomic uint64_t mount_options;
} KernelProcFs;

// A procfs's options, one word (refactor/15-credentials.md, section 30): hidepid= in the low
// byte (Linux's enum proc_hidepid), KERNEL_PROC_GID when gid= is set, and the gid (canonical) in
// the high 32 bits.
enum {
    KERNEL_PROC_HIDEPID_OFF = 0,
    KERNEL_PROC_HIDEPID_NO_ACCESS = 1,
    KERNEL_PROC_HIDEPID_INVISIBLE = 2,
    KERNEL_PROC_HIDEPID_NOT_PTRACEABLE = 4,
    KERNEL_PROC_HIDEPID_MASK = 0xff,
    KERNEL_PROC_GID = 0x100,
};
// Parses mount(2)'s options string for proc onto *options (what it does not name stays, as a
// remount keeps it): hidepid=0|1|2|4|off|noaccess|invisible|ptraceable and gid=N (the caller's id).
// 0, or -LINUX_EINVAL for another option or value.
int kernel_proc_options_parse(const char *data, uint64_t *options);
// The ",gid=N,hidepid=NAME" /proc/mounts shows after the mount's flags ("" for none).
void kernel_proc_options_text(uint64_t options, char *out, size_t cap);
// The options of procfs `fs`, a mount's or the process's own.
uint64_t kernel_procfs_options(const KernelProcFs *fs);
// The process's own procfs of `fs`, which may be a mount(2)'s.
static inline KernelProcFs *kernel_procfs_process(const KernelProcFs *fs) {
    return fs->process ? fs->process : (KernelProcFs *)fs;
}
// mount -o remount of a procfs: `mount` is the mount, `flags` KERNEL_MOUNT_*, `data` its options.
int kernel_procfs_remount(struct Instance *instance, KernelFiles *files, const KernelMount *mount, const char *data,
                          unsigned flags);
// mount -t proc (core/fs/sys_mount.c).
struct KernelFsType;
extern const struct KernelFsType kernel_proc_fs_type;
// The files of /proc/PID that come from the process's own address space and file state, which
// Linux reads through its mm and fs_struct: maps, environ, auxv, and the targets of the cwd and root
// links (as the mount namespace sees them, with their NUL). The process itself renders its own;
// another's its relay renders (KERNEL_REMOTE_PROC_FILE, core/task/remote.h), with the address
// space and the file state held as they are (KSYS_LOCK_MM_READ and KSYS_LOCK_PATH).
// fdinfo/N comes the same way, its descriptor number the request's argument (Linux's
// proc_fdinfo_access_allowed asks ptrace's READ_FSCREDS of it as of the others).
typedef enum {
    KERNEL_PROC_PRIVATE_MAPS = 1, KERNEL_PROC_PRIVATE_ENVIRON, KERNEL_PROC_PRIVATE_AUXV,
    KERNEL_PROC_PRIVATE_CWD, KERNEL_PROC_PRIVATE_ROOT, KERNEL_PROC_PRIVATE_FDINFO,
} KernelProcPrivate;
// A request: the file in its low 8 bits, an argument above them (fdinfo's descriptor).
enum { KERNEL_PROC_PRIVATE_KIND = 0xff, KERNEL_PROC_PRIVATE_ARGUMENT_SHIFT = 8 };
static inline uint32_t kernel_proc_private_request(KernelProcPrivate what, uint32_t argument) {
    return (uint32_t)what | argument << KERNEL_PROC_PRIVATE_ARGUMENT_SHIFT;
}
// `process`'s file: 0 with *data (malloc'd) and *length, or a negative errno.
struct KernelProcess;
int kernel_procfs_private(const struct KernelProcess *process, uint32_t request, char **data, size_t *length);

extern const KernelFsOps kernel_procfs_ops;
extern const struct KernelSnapshotFileKind kernel_proc_fdinfo_snapshot_kind;

void kernel_procfs_init(KernelProcFs *fs, GuestMachine machine, const GuestMemory *memory, GuestFdTable *files,
                        int64_t (*get_pid)(void), int64_t (*get_ppid)(void));
void kernel_procfs_set_process(KernelProcFs *fs, const char *exe_path, size_t argc, char *const argv[]);
// Takes a reference to `file`, the executable as it is open, and gives up the previous one.
void kernel_procfs_set_executable(KernelProcFs *fs, GuestFileDescription *file);
// The process or thread whose directory /proc/ID `file` is open on (not /proc/PID/task/TID, as
// Linux's pidfd_send_signal takes only the first): its id, canonical, and in *identity the
// allocation of that id it was opened on (KernelPidRecord.identity), so that an id used again
// is not the one it names. 0 for any other file.
int32_t kernel_procfs_process_directory(const GuestFdResource *file, uint64_t *identity);

// ---- devfs ------------------------------------------------------------------------------------

// The host's terminals an instance's /dev/pts names at most: its three standard streams'.
enum { KERNEL_DEVFS_GIVEN_TERMINALS = 3 };

typedef struct {
    GuestFdTable *files;
    struct KernelTmpFs *storage;
    KernelSerialDevices serial;
    int64_t (*write_console)(const void *buffer, size_t length);
    // /dev/tty: opens terminal `terminal` (a device number, KernelFileOps.terminal), the caller's
    // controlling terminal in the process table, with `kflags` (O_NOCTTY added): 0, or -ENXIO when
    // the host cannot reach it. NULL leaves /dev/tty to the file system below (the host's).
    int (*open_terminal)(uint32_t terminal, uint64_t kflags, KernelOpened *out);
    // devpts (KERNEL_BUILTIN_PTS): ptmx, pts/ and pts/N are the instance's pseudo-terminals
    // (core/tty/pty.h). A pts/N that is none of them is left to the file system below only when it
    // is a terminal the instance was given (kernel_devfs_give_terminal): the guest names its own
    // terminal, and does not see the host's others, which come and go with what else runs there.
    int pseudo_terminals;
    uint32_t given_terminals[KERNEL_DEVFS_GIVEN_TERMINALS]; // pts numbers below
    unsigned given_terminal_count;
} KernelDevFs;

// The file below /dev/pts that `file`, a standard stream the instance starts with, is, when it
// is a pseudo-terminal of the host's: the guest reaches that name (KernelDevFs.pseudo_terminals).
// Nothing for any other file.
void kernel_devfs_give_terminal(KernelDevFs *fs, const GuestFdResource *file);

// The files of /dev came from a snapshot, before any program of it runs: /dev/sysgenid, if a program
// has looked for it, reads one more than when the snapshot was taken.
int kernel_devfs_restored(KernelDevFs *fs);

extern const KernelFsOps kernel_devfs_ops;

// Opens the character device `major`:`minor` as a device node of another file system names it
// (Linux's chrdev_open): the memory devices of devfs (1:3 null, 1:5 zero, 1:7 full, 1:8 random,
// 1:9 urandom). -LINUX_ENXIO for a number no driver here has, as Linux for one nobody registered.
int kernel_chrdev_open(uint32_t major, uint32_t minor, uint64_t kflags, KernelOpened *out);

// ---- sysfs and the default /etc files ---------------------------------------------------------

// Neither has state: mount them with a NULL instance.
extern const KernelFsOps kernel_sysfs_ops;
extern const KernelFsOps kernel_tracefs_ops;
// mount -t tracefs (core/fs/trace.h).
extern const struct KernelFsType kernel_tracefs_type;
// tracefs's file at `path` (its path in tracefs) where tracefs is directory `base` of the generated
// file system `fs_ops` at `fs` (debugfs's "tracing", core/fs/power.c): its directories are listings
// of that file system at `base`/`path`, and its ring files say they were opened there.
int kernel_tracefs_open_below(const KernelFsOps *fs_ops, const void *fs, const char *base, const char *path,
                              uint64_t flags, KernelOpened *out);
// resolv.conf and hosts, for a root file system that lacks them (KernelMount.fallback).
// The default /etc files that make up the guest's network identity (core/net/identity.h): their
// names, NULL-terminated, and the open of one of them as the source of a file mount
// (core/fs/filemount.h), whose `source` is the name.
extern const char *const kernel_etc_identity_files[];
int kernel_etc_identity_open(void *source, uint64_t kflags, GuestFdResource *out);
int kernel_etc_identity_snapshot(void *source, KernelFsSnapshot *out);
extern const KernelFsOps kernel_etc_defaults_ops;

// ---- tmpfs ------------------------------------------------------------------------------------

// core/fs/tmpfs.h.
#include "tmpfs.h"

#endif
