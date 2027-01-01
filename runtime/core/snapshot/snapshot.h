#ifndef ELF_RUNTIME_CORE_SNAPSHOT_H
#define ELF_RUNTIME_CORE_SNAPSHOT_H

// Snapshots of a guest process or session (refactor/11-snapshot.md).
//
// A snapshot is a stream that depends on no host: no host pointer, handle or path is in it, every
// number is little-endian, and the guest's registers are in the guest architecture's own layout
// (GuestAbi.context_encode). It holds the guest's CPU model, its memory, its threads stopped at
// safe points, its process state, its open files and its mounts; never the engine's translations,
// which the next host makes again as the guest runs. A process restores where every one
// of its mappings can go back to its address, which core/mm/mm.h's layout makes true on every host.
//
// core/ drives both directions; a worker gives it the process with its threads stopped
// (KernelSnapshotSave) or the empty process to fill (KernelSnapshotRestore), and does only what
// needs the host: reading which pages were never touched, mapping memory (MmSpace), creating the
// threads with their registers, and the open files that are host objects (host kinds).
//
// ---- The stream ----------------------------------------------------------------------------------
//
// "VMIASNAP", u32 format (SNAPSHOT_FORMAT), u32 0; then sections, each u32 type, u32 flags, u64
// length and `length` bytes of payload; then a section of type SNAPSHOT_END. A reader skips a
// section whose type it does not know, unless its flags say SNAPSHOT_REQUIRED: then it refuses
// the snapshot. A record may grow at its end: a reader reads the fields it knows and ignores the
// rest of the payload. So a newer writer adds sections and fields without changing the format
// number, which changes only when an older reader would misread the stream. A section with
// SNAPSHOT_PACKED in its flags is stored compressed (snapshot_unpack); its memory is one section
// of its own (SNAPSHOT_POOL, core/snapshot/pool.h).
//
// Versions. A newer build restores what every older one of the same format wrote
// (refactor/11-snapshot.md, "兼容"). Every section is written field by field, never as a struct's memory, and has a version in the
// top 16 bits of its flags (SNAPSHOT_VERSION): 0 is the form each section had before sections had
// versions. A section's version changes when its fields change other than by growing at the end;
// the reader keeps reading every older version and makes it into what this build holds, with
// defaults for what the older form lacks, and refuses a newer one. Records inside a section that
// can grow on their own are nested records (snapshot_open_record), and an open file's record has
// a version of its own beside its kind id (KERNEL_SNAPSHOT_KIND).

#include "abi/isa_policy.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/session_coord.h"
#include "core/fd/files.h"
#include "core/mm/mm.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdint.h>

struct KernelEpollRegistry;
struct KernelProcFs;
typedef struct GuestContext GuestContext;

enum { SNAPSHOT_FORMAT = 3 };

// Section types. Recorded: never renumber them.
enum {
    SNAPSHOT_END = 0,
    SNAPSHOT_HEADER = 1,        // the guest's machine, page size and CPU model
    SNAPSHOT_CLOCK = 2,         // the guest's monotonic time when it was taken (core/task/clock.h)
    SNAPSHOT_REGION = 3,        // one mapping: start, size, permissions
    // The contents of a run of pages, which are restored before the guest runs: what its threads are at
    // work with, and what it may not touch. The other pages are SNAPSHOT_COLD_PAGES', and what is in neither is zero.
    SNAPSHOT_PAGES = 4,
    SNAPSHOT_PROCESS = 5,       // dispositions, shared pending signals, cwd, umask, brk, comm, exe
    SNAPSHOT_PROCESS_TABLE = 6, // the instance's process table (core/snapshot/snapshot_process_table.h)
    SNAPSHOT_MOUNT = 7,         // a mount, by its kind and identity
    SNAPSHOT_FILE = 8,          // an open file description
    SNAPSHOT_DESCRIPTOR = 9,    // a descriptor: its number, its description, its flags
    SNAPSHOT_THREAD = 10,       // a thread: registers, signal mask, pending signals, TLS
    SNAPSHOT_DNS_MAP = 11,      // the instance's fake-ip names (core/net/dns_map.h): pools, then names
    SNAPSHOT_TMPFS = 12,        // a tmpfs mount's files (core/fs/tmpfs.h), by the mount's name
    SNAPSHOT_CAMERA = 13,       // an empty instance camera slot and its last generation
    SNAPSHOT_SESSION = 14,      // session member and object counts
    SNAPSHOT_SESSION_OBJECT = 15,
    SNAPSHOT_SESSION_MEMBER = 16,
    SNAPSHOT_FILE_REFERENCE = 17,
    SNAPSHOT_TMPFS_REFERENCE = 18,
    // 19 is SNAPSHOT_OBJECT_PIPE, a session object.
    SNAPSHOT_FILE_LOCK = 20, // the advisory locks an open file description's section before it holds
    // 21, 22 and 27 were of format 2.
    // Incremental snapshot: another snapshot, whose pool this one refers to (u32 id, string url, string etag,
    // u64 offset and size of the pool's payload in it).
    SNAPSHOT_BASE_REF = 23,
    // Incremental snapshot: pages not loaded since, by where they are in a SNAPSHOT_BASE_REF's pool (u32 id,
    // u64 guest address, u64 length, u64 offset in the pool).
    SNAPSHOT_PAGE_REF = 24,
    // Host-side Wayland compositor & kernel socket state (display/wayland_kernel.h).
    SNAPSHOT_WAYLAND = 25,
    // Where the pages are that a lazy restore leaves for later: u32 count, then for each run of them u64 guest
    // address, u32 length, u64 offset, u8 flags (SNAPSHOT_COLD_*). The offset is in SNAPSHOT_POOL's bytes: that of
    // the session, or of this process's own image.
    SNAPSHOT_COLD_PAGES = 26,
    // Generic virtual device state section (core/snapshot/device.h): device_type, instance_name,
    // format_version, flags (REQUIRED/OPTIONAL), and device-owned TLV stream.
    SNAPSHOT_DEVICE = 28,
    // What a personality keeps for a process (core/snapshot/personality.h).
    SNAPSHOT_PERSONALITY_PROCESS = 29,
    // Session-level KernelChannels state (open channels, holders, queued slots/payloads).
    SNAPSHOT_CHANNELS = 30,
    // Session-level: the shared objects of a personality that mappings and its own state name.
    SNAPSHOT_PERSONALITY_OBJECTS = 31,
    // Required, even for cold pages. u64 guest address, byte offset in pinned root, length.
    SNAPSHOT_PACK_PAGES = 32,
    // Optional: where the content of the mount before it can be had again (KernelFsSnapshot.source):
    // string prefix, string url. A restore ignores it; `vmia restore` without --root fetches a root
    // pack from it (refactor/11-snapshot.md, "根从哪里来").
    SNAPSHOT_ROOT_SOURCE = 33,
    // Optional, after SNAPSHOT_PROCESS: u64 the process's hard RLIMIT_NOFILE (its record's, else the
    // instance's), which a process table of version 12 or older does not carry. A reader without it gives the
    // process its own caller's.
    SNAPSHOT_LIMITS = 34,
    // The memory SNAPSHOT_COLD_PAGES name (core/snapshot/pool.h): the last section before the end.
    SNAPSHOT_POOL = 35,
    // The instance's virtio-gpu, before the memory that maps its resources: what the resources and contexts are,
    // then what the resources hold, a run of bytes a section (core/gpu/virtgpu_snapshot.c).
    SNAPSHOT_GPU = 36,
    SNAPSHOT_GPU_DATA = 37,
    // Section 14 is the first record in a session envelope, or the System V
    // namespace inside a process image, which always starts with SNAPSHOT_HEADER.
    SNAPSHOT_SYSV_IPC = 14,
};

enum {
    SNAPSHOT_REQUIRED = 1,
    SNAPSHOT_PACKED = 1 << 8, // the payload is u64 its size, u8 codec (core/snapshot/codec.h), then it compressed
};

enum {
    SNAPSHOT_COLD_PACK = 1,   // the offset is in the instance's root pack, which has the same bytes
    SNAPSHOT_COLD_ENTRY = 21, // bytes of an entry
};

// A section's version in its flags, and back.
#define SNAPSHOT_VERSION(version) ((uint32_t)(version) << 16)
static inline uint32_t snapshot_version_of(uint32_t flags) { return flags >> 16; }

typedef struct SnapshotWriter {
    // Takes the next `size` bytes of the stream. Returns 0 or a negative Linux errno.
    int (*emit)(void *context, const void *data, size_t size);
    void *context;
    unsigned char *buffer; // the open section's payload, emitted when it ends
    size_t used, capacity;
    uint32_t type, flags;  // the open section's
    int open;
    int pack;              // compresses what sections are worth it (SNAPSHOT_PACKED)
    int error;             // the first error; later calls do nothing
} SnapshotWriter;

// Starts a stream: its header goes out at once.
void snapshot_writer_init(SnapshotWriter *writer, int (*emit)(void *context, const void *data, size_t size),
                          void *context);
void snapshot_begin(SnapshotWriter *writer, uint32_t type, uint32_t flags);
void snapshot_end(SnapshotWriter *writer);
void snapshot_section(SnapshotWriter *writer, uint32_t type, uint32_t flags, const void *data, size_t size);
void snapshot_section_header(SnapshotWriter *writer, uint32_t type, uint32_t flags, uint64_t size);
void snapshot_section_chunk(SnapshotWriter *writer, const void *data, size_t size);
// Drops the open section, as if it had not begun.
void snapshot_cancel(SnapshotWriter *writer);
void snapshot_put_u8(SnapshotWriter *writer, uint8_t value);
void snapshot_put_u16(SnapshotWriter *writer, uint16_t value);
void snapshot_put_u32(SnapshotWriter *writer, uint32_t value);
void snapshot_put_u64(SnapshotWriter *writer, uint64_t value);
void snapshot_put_bytes(SnapshotWriter *writer, const void *data, size_t size);
// u32 length, then the bytes (no NUL).
void snapshot_put_string(SnapshotWriter *writer, const char *text);
// A nested record: u32 size, then its fields, which a reader takes with snapshot_get_record. Like
// a section, it grows at its end: the reader reads the fields it knows (snapshot_more tells
// whether a field added later is there) and skips the rest. snapshot_open_record returns what
// snapshot_close_record needs to fill in the size.
size_t snapshot_open_record(SnapshotWriter *writer);
void snapshot_close_record(SnapshotWriter *writer, size_t opened);
// The SNAPSHOT_END section. Returns 0, or the first error of the whole stream.
int snapshot_writer_finish(SnapshotWriter *writer);
void snapshot_writer_release(SnapshotWriter *writer);

// A stream, or one section's payload, in memory. Reading past its end yields zeros and sets
// `error` (-LINUX_EINVAL: the snapshot is truncated).
typedef struct SnapshotReader {
    const unsigned char *data;
    size_t size, position;
    int error;
} SnapshotReader;

// Checks the stream's header. 0, or -LINUX_EINVAL (not a snapshot) or -LINUX_ENOTSUP (a newer format).
int snapshot_reader_init(SnapshotReader *reader, const void *data, size_t size);
// The next section: its type and flags, and a reader of its payload. Returns 1, or 0 at
// SNAPSHOT_END, or a negative Linux errno for a stream that ends without it.
int snapshot_next(SnapshotReader *reader, uint32_t *type, uint32_t *flags, SnapshotReader *payload);
uint8_t snapshot_get_u8(SnapshotReader *reader);
uint16_t snapshot_get_u16(SnapshotReader *reader);
uint32_t snapshot_get_u32(SnapshotReader *reader);
uint64_t snapshot_get_u64(SnapshotReader *reader);

enum { SNAPSHOT_OBJECT_PIPE = 19 }; // a pipe's queued bytes, referenced by its open ends
typedef enum {
    SNAPSHOT_STANDALONE, SNAPSHOT_SESSION_LEADER, SNAPSHOT_SESSION_PEER,
} SnapshotMemberRole;
typedef struct {
    uint32_t pid;
    SnapshotReader image;
} SnapshotMember;

typedef struct {
    uint32_t type;
    SnapshotReader record;
} SnapshotSessionObject;

typedef struct {
    unsigned members, objects;
    SnapshotMember member[SNAPSHOT_SESSION_LIMIT];
    SnapshotSessionObject object[SNAPSHOT_SESSION_OBJECT_LIMIT];
    struct SnapshotPoolReader *pool; // the memory of all members, or NULL: they have none, or only names were read
} SnapshotSession;

typedef struct {
    unsigned char *data;
    size_t size, capacity;
} SnapshotBuffer;

int snapshot_collect(void *context, const void *data, size_t size);
// Makes a session of the images of its processes `pids`, each a whole snapshot of its own (SNAPSHOT_SESSION_LEADER,
// SNAPSHOT_SESSION_PEER). Their memory is moved into the session's pool: the images are the caller's to free, but
// restore nothing any more.
int snapshot_session_write(SnapshotWriter *writer, const uint32_t *pids, SnapshotBuffer *images, unsigned count);

typedef struct {
    uint32_t pid;
    uint64_t offset; // byte offset in the parent SnapshotSource where this member's VMIASNAP starts
    uint64_t size;   // byte size of this member's VMIASNAP stream
} SnapshotSessionMemberSpan;

typedef struct {
    SnapshotSession session;
    SnapshotSessionMemberSpan member_span[SNAPSHOT_SESSION_LIMIT];
    unsigned char *object_bufs[SNAPSHOT_SESSION_OBJECT_LIMIT];
} SnapshotSessionSource;


// Reads a VMIASNAP stream from a random-access SnapshotSource without loading member page payloads.
// Returns 1 for a multi-process SNAPSHOT_SESSION (filling *out), 0 for a standalone snapshot, or
// a negative Linux errno. Only what is 1 needs its release.
int snapshot_session_read_source(const struct SnapshotSource *source, SnapshotSessionSource *out);
// The same of a snapshot in memory, which must stay there: the members' images point into it.
int snapshot_session_read(const void *data, size_t size, SnapshotSessionSource *out);
void snapshot_session_source_release(SnapshotSessionSource *out);
// The ids of the processes a snapshot holds, a session's in its members' order: how many, or a negative Linux errno.
int snapshot_pids(const struct SnapshotSource *source, uint32_t pids[SNAPSHOT_SESSION_LIMIT]);

struct KernelSnapshotRestore;
struct KernelSnapshotObject;

typedef struct SnapshotPool SnapshotPool; // pool.h

// A store outside of this address space for what a save has made and the stream has no place for yet: a host whose
// memory the guest may fill (4 GiB of WebAssembly) hands one in. Parts are numbered from 0 in the order they are kept.
typedef struct SnapshotSpool {
    void *context;
    int (*keep)(void *context, const void *data, uint32_t size); // 0 or a negative Linux errno, as `read`
    int (*read)(void *context, uint32_t part, uint32_t offset, void *data, uint32_t size);
    void (*drop)(void *context, uint32_t part); // not read again
} SnapshotSpool;

// Unified multi-process snapshot session save (core/snapshot/session_format.c): every host
// supplies only how it captures one member process.
typedef struct KernelSnapshotSessionSaveOps {
    // Hands the member's own stream to emit(context, ...).
    int (*capture_member)(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                          int (*emit)(void *context, const void *data, size_t size), void *context,
                          char *err_msg, size_t err_cap);
    // Optional: receives the pool that the captures put their memory in (KernelSnapshotSave.pool) before the first,
    // and NULL after the last. Without it each capture has a pool of its own, which is taken over.
    void (*set_pool)(void *host, SnapshotPool *pool);
    const SnapshotSpool *spool; // where the pool waits; NULL: in memory
} KernelSnapshotSessionSaveOps;

// Saves 1..SNAPSHOT_SESSION_LIMIT processes (SNAPSHOT_STANDALONE if count == 1, else
// SNAPSHOT_SESSION) and emits the complete VMIASNAP stream via emit(emit_ctx, data, size).
int kernel_snapshot_session_save(int (*emit)(void *context, const void *data, size_t size), void *emit_ctx,
                                 const uint32_t *pids, unsigned count,
                                 const KernelSnapshotSessionSaveOps *ops, void *host,
                                 char *err_msg, size_t err_cap);

// Unified multi-process snapshot session restore (eager or --lazy): works identically for
// standalone snapshots and multi-process SNAPSHOT_SESSION streams.
typedef struct KernelSnapshotSessionRestoreOps {
    int (*prepare_member)(void *host, unsigned index, uint32_t pid, int is_leader,
                          const struct SnapshotSource *parent_source, uint64_t member_offset,
                          struct KernelSnapshotRestore *restore_out, char *err_msg, size_t err_cap);
    int (*finish_member)(void *host, unsigned index, uint32_t pid, int is_leader,
                         struct KernelSnapshotRestore *restore, char *err_msg, size_t err_cap);
    // Optional: called once after all members restored, before shared_objects & tmpfs staging drop.
    int (*after_all)(void *host, struct KernelSnapshotObject **shared_objects, char *err_msg, size_t err_cap);
    // Optional: custom cross-process description sharing (multi-host-process hosts).
    // When NULL, core manages an in-process GuestFileDescription* sharing table automatically.
    int (*share_file)(struct KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file);
} KernelSnapshotSessionRestoreOps;

int kernel_snapshot_session_restore(const struct SnapshotSource *source,
                                    const KernelSnapshotSessionRestoreOps *ops, void *host,
                                    char *err_msg, size_t err_cap);
// Once every member of a session has restored, by the leader (`files` its files): drops the staging
// references of the tmpfs files and mappings they imported, and ends the loopback connections whose
// other end none of them had.
void kernel_snapshot_finish_session(struct Instance *instance, const KernelFiles *files);
// What a section holds, from its flags and its payload in `reader`, which reads it afterwards: the payload as it
// is, or, of a packed one, what it was made of, in *owned, which the caller frees (else NULL).
int snapshot_unpack(uint32_t flags, SnapshotReader *reader, unsigned char **owned);
// The same of a section's payload at [offset, offset + size) of a source, read into *owned. Of one that is not
// packed only the first `most` bytes are read.
int snapshot_section_read(const struct SnapshotSource *source, uint32_t flags, uint64_t offset, uint64_t size, size_t most,
                          SnapshotReader *reader, unsigned char **owned);
void snapshot_get_bytes(SnapshotReader *reader, void *out, size_t size);
// `size` bytes in place, or NULL past the end.
const void *snapshot_get_view(SnapshotReader *reader, size_t size);
// A string, NUL-terminated in `out`; one that does not fit sets `error`.
void snapshot_get_string(SnapshotReader *reader, char *out, size_t capacity);
// The next nested record (snapshot_open_record), as a reader of its own. 0, or -LINUX_EINVAL
// (and `error`) when the reader holds no whole record.
int snapshot_get_record(SnapshotReader *reader, SnapshotReader *record);
// Whether the reader has bytes left: a field that a newer writer added at a record's end is there.
static inline int snapshot_more(const SnapshotReader *reader) {
    return !reader->error && reader->position < reader->size;
}

// The tmpfs of `files` attached by `name` (kernel_tmpfs_attach), mounted itself or as an overlay's
// upper layer, or NULL: where a restore, or a new worker of the instance (core/task/exec_record.h), opens
// a tmpfs file again.
struct KernelTmpFs *kernel_snapshot_tmpfs_named(const KernelFiles *files, const char *name);

// ---- Open files ----------------------------------------------------------------------------------
//
// An open file description is recorded by its kind, which says how a restore makes it again. Any
// file a mount names (KernelFsOps.describe_file) is recorded by its path, offset and flags, and
// reopened through the mount table. Objects no path names record themselves
// (KernelFileOps.snapshot): the first thing they write is their kind's id, then what that kind's
// restore reads. A socket without a snapshot hook is recorded as closed: after a restore it is a
// descriptor whose every operation fails with ECONNRESET (connections do not survive). Any other
// file makes the snapshot fail, naming it.
//
// Kind ids are recorded: never renumber them. core/ restores its own kinds; a host's kinds (its
// pipes and standard streams) are restored by the KernelSnapshotFileKind table it hands the restore.
//
// The u32 that starts a record is its kind id in the low 16 bits and the record's version in the
// top 16 (KERNEL_SNAPSHOT_KIND), 0 for the form each kind had before records had versions, which
// is the plain id. A kind that changes its record other than by growing at the end writes a new
// version, and its restore reads every older one (KernelSnapshotFileKind.version says which).
#define KERNEL_SNAPSHOT_KIND(id, version) ((uint32_t)(id) | (uint32_t)(version) << 16)
static inline uint32_t kernel_snapshot_kind_id(uint32_t word) { return word & 0xffff; }
static inline uint32_t kernel_snapshot_kind_version(uint32_t word) { return word >> 16; }
enum {
    KERNEL_SNAPSHOT_FILE_PATH = 1,
    KERNEL_SNAPSHOT_FILE_CLOSED = 2,
    KERNEL_SNAPSHOT_FILE_EVENTFD = 3,
    KERNEL_SNAPSHOT_FILE_TIMERFD = 4,
    KERNEL_SNAPSHOT_FILE_EPOLL = 5,
    KERNEL_SNAPSHOT_FILE_SIGNALFD = 6,
    KERNEL_SNAPSHOT_FILE_PIPE = 7,       // a shared anonymous pipe end (core/event/shared_pipe.c)
    KERNEL_SNAPSHOT_FILE_GENERATED = 8,  // a generated file (core/fs/kernfs.c): its text and offset
    KERNEL_SNAPSHOT_FILE_TMPFS = 9,      // a tmpfs file (core/fs/tmpfs.h): mount name, ino, offset, flags
    KERNEL_SNAPSHOT_FILE_CAMERA = 10,    // a retired capture descriptor
    KERNEL_SNAPSHOT_FILE_UEVENT = 11,    // the guest's hotplug subscription
    KERNEL_SNAPSHOT_FILE_PROC_FDINFO = 12, // procfs descriptor slot and its read cursor
    KERNEL_SNAPSHOT_FILE_PIDFD = 13,     // a pidfd (core/task/pidfd.h): pid, identity, flags
    KERNEL_SNAPSHOT_FILE_PTY = 14,       // a pseudo-terminal master or replica end (core/tty/pty.c)
    KERNEL_SNAPSHOT_FILE_UNLINKED = 15,  // an unlinked regular file: flags, offset, mode, size, bytes
    KERNEL_SNAPSHOT_FILE_UNIX = 16,      // an AF_UNIX socket endpoint (core/net/unix_socket.c)
    KERNEL_SNAPSHOT_FILE_GPU = 17,       // a retired GPU render-node descriptor (core/gpu/virtgpu.c)
    KERNEL_SNAPSHOT_FILE_IMAGE = 18, // pinned root image record and open description state
    KERNEL_SNAPSHOT_FILE_SOUND = 19, // a device of the sound card (core/audio/card.h)
    KERNEL_SNAPSHOT_FILE_INET = 20,  // a TCP socket on the instance's loopback (core/net/socket.c)
    KERNEL_SNAPSHOT_FILE_HOST = 64,      // host kinds from here on
    KERNEL_SNAPSHOT_FILE_HOST_STREAM = 64, // a standard stream of the worker (host/posix/host_file.c)
    KERNEL_SNAPSHOT_FILE_HOST_PIPE = 65,   // an end of a host pipe, with what it holds
};

// The records of the host kinds, which every host writes and reads alike, so that a snapshot of
// one host restores on another: a standard stream of the worker, by its number (the restoring
// worker gives the guest its own), and an end of a host pipe, with the bytes the pipe holds (on the
// descriptions with read access) and the pipe it belongs to, which pairs the descriptions (keys
// are the snapshot's own).
typedef struct {
    uint32_t stream; // 0, 1 or 2
    uint32_t flags;  // the open flags
} KernelSnapshotHostStream;

typedef struct {
    uint64_t pipe;      // the same for both ends of one pipe
    int write_end;      // write-only descriptions omit the queue
    uint32_t flags;     // open flags including the access mode
    const void *held;   // what the pipe holds, read without taking it
    uint32_t size;
    uint32_t capacity; // 0 when a version 0 record did not report it
    int has_owner;    // version 2 records a guest-owned pipe inode
    uint32_t uid, gid;
} KernelSnapshotHostPipe;

// The record of a socket whose connection does not outlive the snapshot, for its KernelFileOps.snapshot:
// after a restore its calls say ECONNRESET.
void kernel_snapshot_put_closed_socket(SnapshotWriter *out, uint32_t open_flags);
void kernel_snapshot_put_host_stream(SnapshotWriter *out, const KernelSnapshotHostStream *stream);
void kernel_snapshot_put_host_pipe(SnapshotWriter *out, const KernelSnapshotHostPipe *pipe);
// What the hooks of KERNEL_SNAPSHOT_FILE_HOST_STREAM and _HOST_PIPE read (after the kind id), of
// record version `version` (KernelSnapshotFileKind.restore's). A pipe's key comes back with its top
// bit set, which tells it apart from other kinds' keys (kernel_snapshot_keep). 0, or -LINUX_EINVAL
// for a damaged record.
enum {
    KERNEL_SNAPSHOT_HOST_STREAM_VERSION = 0,
    KERNEL_SNAPSHOT_HOST_PIPE_CAPACITY = 1,
    KERNEL_SNAPSHOT_HOST_PIPE_VERSION = 2,
};
int kernel_snapshot_get_host_stream(SnapshotReader *in, uint32_t version, KernelSnapshotHostStream *stream);
int kernel_snapshot_get_host_pipe(SnapshotReader *in, uint32_t version, KernelSnapshotHostPipe *pipe);

typedef struct KernelSnapshotRestore KernelSnapshotRestore;

typedef struct KernelSnapshotFileKind {
    uint32_t id;
    uint32_t version; // the newest version of its record that `restore` reads
    // Makes the object again from what its snapshot hook wrote (after the kind id), a record of
    // version `version` (this one's, or an older one), as a resource with the description's open
    // flags. Returns 0 or a negative Linux errno.
    int (*restore)(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out);
    // Optional: once every descriptor is back, finishes the object, which is open as `fd`, from the
    // same record (epoll's interest list names other descriptors).
    int (*link)(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int fd);
} KernelSnapshotFileKind;

// ---- Taking a snapshot ---------------------------------------------------------------------------

typedef struct {
    KernelTask *task;
    const GuestContext *regs; // its registers at its safe point (its tid is task->tid)
    uint64_t tls;             // the thread pointer: the FS base on x86-64, TPIDR_EL0 on aarch64
    uint64_t gs_base;         // x86-64's GS base (arch_prctl ARCH_SET_GS); 0 on aarch64
    uint64_t clear_child_tid; // set_tid_address's, or 0
} KernelSnapshotThread;

typedef struct KernelSnapshotSave {
    KernelProcess *process;
    const struct KernelSnapshotPersonality *personality; // what it saves of its own (personality.h), or NULL
    KernelFiles *files;
    const MmSpace *memory;      // its region list and stack; its host reads unreadable regions
    uint64_t brk_start, brk;    // the heap (core/mm/mm.h's mm_brk)
    const GuestCpuModel *cpu; // what the guest is shown of its CPU (abi/cpu_model.h)
    // The instruction set the engine holds the guest to (abi/isa_policy.h): whether it is
    // enforced is recorded, and the restoring engine must hold the guest as this one did.
    const GuestIsaPolicy *isa;
    // A model of baseline GUEST_CPU_HOST restores only on a CPU with every feature this one has.
    // Without this flag such a snapshot is refused: start the guest with a named baseline.
    int same_cpu_only;
    struct KernelProcFs *proc;  // the program /proc/self shows; optional
    const KernelSnapshotThread *threads; // every thread of the process, stopped
    size_t thread_count;
    // Optional: marks in `map` (one byte per page) the pages of anonymous memory
    // [start, start + size) the process has never touched, which read as zero and are left out
    // without reading them. 0 or a negative Linux errno (then every page is read).
    int (*untouched)(void *host, uint64_t start, uint64_t size, unsigned char *map);
    // A host may read file-backed pages through an API that reports a mapping fault as an error.
    int (*read_file_page)(void *host, const void *address, void *page, size_t size);
    // Reports the guest path and current identity of a shared regular file mapping, after
    // flushing its pages. Optional on hosts that do not save these mappings.
    int (*mapped_file)(void *host, const GuestRegion *region, char *path, size_t cap, KernelStat *status);
    void *host;
    // For kernel_snapshot_take, which lists the threads itself: what the host keeps of `task`, a
    // thread of the process, out of its KernelTask: `thread`'s tls, gs_base and clear_child_tid.
    // Optional (NULL: they are 0).
    void (*thread_state)(void *host, KernelTask *task, KernelSnapshotThread *thread);
    SnapshotMemberRole session_member;
    uint64_t (*description_key)(const GuestFdResource *file);
    // The process may hold memory that a lazy restore has not loaded (core/snapshot/lazy.h): what is stored of it
    // is copied into this snapshot as it is, without loading it. When nonzero, such memory of a source that has an
    // address (snapshot_lazy_set_primary_ref) is named there instead (SNAPSHOT_BASE_REF, SNAPSHOT_PAGE_REF): the
    // snapshot is small, and restores only while that source is there, unchanged.
    int incremental;
    // Optional: the pool that the memory goes into (core/snapshot/pool.h), which a session writes after its members;
    // NULL: one of its own. A snapshot of one process has it before its end.
    SnapshotPool *pool;
    // Optional: emits worker/subsystem sections (e.g. SNAPSHOT_WAYLAND) before SNAPSHOT_END.
    int (*extra_save)(void *host, SnapshotWriter *out);
    char message[256]; // why the snapshot failed
} KernelSnapshotSave;

// Writes the whole snapshot. The caller holds the process lock and has every thread stopped at a
// safe point. Returns 0, or a negative Linux errno with save->message saying why.
int kernel_snapshot_save(KernelSnapshotSave *save, SnapshotWriter *out);

// What a worker's control channel does to take a snapshot of its running process, whatever the
// host. `control` is the control thread's task: a task of save->process that is none of its
// threads (not in its thread list), whose host thread takes no signal. The call takes the SIGNAL
// class's locks, freezes every thread at a safe point (kernel_signal_freeze), lists the threads
// in save->threads (the process's first thread first, which a restore runs on its main host
// thread; ending threads, which never parked, are left out) with what save->thread_state says of
// each, and writes the snapshot (kernel_snapshot_save). It returns with the process still frozen
// and the locks held, whatever the result: kernel_snapshot_resume lets the threads go on, and a
// worker that ends the process after a snapshot need not call it. 0, or a negative Linux errno
// with save->message saying why.
int kernel_snapshot_take(KernelTask *control, KernelSnapshotSave *save, SnapshotWriter *out);
void kernel_snapshot_freeze(KernelTask *control);
int kernel_snapshot_capture(KernelTask *control, KernelSnapshotSave *save, SnapshotWriter *out);
void kernel_snapshot_resume(KernelTask *control);

// What KernelFileOps.snapshot writes into: the FILE section, kind id first.
typedef SnapshotWriter KernelSnapshotFileOut;

// ---- Restoring one -------------------------------------------------------------------------------

typedef struct {
    uint32_t tid;
    uint64_t tls, clear_child_tid;
    uint64_t gs_base; // KernelSnapshotThread.gs_base; 0 in a record of version 0
    const unsigned char *regs; // GuestAbi.context_encode's record
    size_t regs_size;
} KernelSnapshotThreadRecord;

struct KernelSnapshotObject;
struct SnapshotLazy;

struct KernelSnapshotRestore {
    // The process to continue: set up by the worker as for a new program (its abi, host,
    // instance, memory), with nothing mapped, no thread and no descriptor; and its mount table,
    // which the restore checks against the snapshot's.
    KernelProcess *process;
    const struct KernelSnapshotPersonality *personality; // what it saves of its own (personality.h), or NULL
    KernelFiles *files;
    const MmSpace *memory;
    struct KernelProcFs *proc;           // optional
    struct KernelEpollRegistry *epolls;  // for epoll instances; optional
    const KernelBlockHooks *block;       // what host files the restore opens drop the locks with
    int saved_clock; // the guest's wall clock goes on from the snapshot's time, as its monotonic clock does
    // The host CPU (guest_cpu_host); NULL when the host cannot be asked: the recorded model is
    // then taken on trust.
    const GuestCpuModel *host_cpu;
    // What the restoring engine's translator can do (abi/isa_policy.h): what it emulates where
    // the host lacks it counts as had (guest_isa_restore).
    const GuestIsaTranslator *translator;
    // A supervisor may reserve the restored process's logical PID before starting the worker.
    int32_t required_pid;
    int64_t process_host; // publish its new host in the restored table before restoring files
    const KernelSnapshotFileKind *host_kinds; // the host's file kinds
    size_t host_kind_count;
    const SnapshotSession *session;
    // With *file NULL, gets an already-imported open description (1 if found).
    // With *file set, keeps the freshly reopened description for other members.
    int (*share_file)(KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file);
    // Returns a mappable handle borrowed from an already reopened and verified guest file.
    int64_t (*mapped_file_handle)(const GuestFdResource *file, KernelObjectId object);
    // Optional: opens an external base snapshot source referenced by SNAPSHOT_BASE_REF
    // (zero-drain incremental snapshots). Returns 0 or a negative Linux errno.
    int (*open_base_source)(void *host, const char *url, const char *etag,
                            struct SnapshotSource *out_source, void **out_handle,
                            void (**out_close)(void *handle));
    // Mount prefixes, comma-separated ("/,/data"), whose file system here stands for the
    // snapshot's whatever its kind and identity: the person restoring says it holds the same
    // files (a rootfs pack in place of the host directory it was unpacked to). NULL: none. Every
    // other mount must be of the snapshot's kind here, and the same one unless the snapshot says it
    // may be bound anew (KernelFsSnapshot.rebind: a host directory, which the restoring worker is
    // given by guest path).
    const char *remap;
    // Makes a thread of the process from its record, not running yet, and returns its task of
    // `process`; the restore then gives the task its signal state. The host links the task into
    // the process (kernel_task_link) as it starts the thread, once the restore is done. Returns
    // 0 or a negative Linux errno.
    int (*thread)(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task);
    // The host's own state for its hooks (`thread`, `host_kinds`); core never reads it.
    void *host;
    // Out: what the snapshot recorded.
    GuestCpuModel cpu;             // the guest's CPU model
    GuestIsaPolicy isa;            // and the instruction set to hold it to here, as it was held
    uint64_t brk_start, brk;
    // Optional lazy-restore pager (core/snapshot/lazy.h). When non-NULL, SNAPSHOT_COLD_PAGES
    // are registered for on-demand faulting instead of copied eagerly into guest memory; the
    // restore gives it the pool they are in.
    struct SnapshotLazy *lazy;
    // Optional: every read of the snapshot's memory is noted in it (snapshot_pool_trace).
    SnapshotSourceTrace *trace;
    // Local pagers whose fault path can temporarily expose a writable view.
    // Prefault code and mutable memory before releasing multiple threads.
    int prefault_threads;
    // How much of the snapshot's records is read at once (0: 1 MiB; a host with little memory less).
    size_t head_read_cap;
    // Keyed objects that the files of one restore share (the two ends of a pipe or PTY).
    // When shared_objects is non-NULL (a multi-process session restore), all members share one list
    // released once via kernel_snapshot_objects_release() after every member has restored.
    struct KernelSnapshotObject *objects;
    struct KernelSnapshotObject **shared_objects;
    void *session_share_ctx; // internal to kernel_snapshot_session_restore
    // Optional: handles worker/subsystem sections (e.g. SNAPSHOT_DEVICE) not in core's table.
    int (*extra_section)(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags, SnapshotReader *in);
    void *extra_section_ctx;
    char message[256]; // why the restore failed
};

// Restores the snapshot at [data, data + size) into restore->process, which must then not run
// any guest code until it returns 0. Order: the CPU model is checked first, so nothing changes
// on a host that cannot run the guest. Returns 0, or a negative Linux errno with
// restore->message saying why; what the restore made by then is the worker's to throw away (it
// exits).
int kernel_snapshot_restore(KernelSnapshotRestore *restore, const void *data, size_t size);
// Streamed restore from a random-access SnapshotSource (core/snapshot/lazy.h). When restore->lazy
// is non-NULL, SNAPSHOT_POOL's bytes are not fetched during the restore, but as they are used:
// `source` must stay readable until then.
int kernel_snapshot_restore_source(KernelSnapshotRestore *restore, const struct SnapshotSource *source);
// The guest machine of the snapshot `data` (one process's image), from its header: what picks the
// engine a worker restores it with. 0, or a negative errno for data that is not a snapshot.
int kernel_snapshot_machine(const void *data, size_t size, GuestMachine *machine);
// The same of the snapshot `source` holds, a single process's or a session's (whose members are of
// one machine), reading only its header: what a launcher reads before it chooses the worker that
// restores it (host/darwin/launch.c, refactor/06-hosts.md section 6.4.7). 0, or a negative errno.
int kernel_snapshot_source_machine(const struct SnapshotSource *source, GuestMachine *machine);
// The threads a restore made (KernelSnapshotRestore.thread), in the snapshot's order (the
// process's first thread first), each with a copy of its register record: what a worker keeps
// until its engine takes the registers (x86_shadow_thread_restore, aarch64_shadow_thread_restore)
// and it starts the threads, once the restore is done. `thread` is the worker's own object.
typedef struct {
    void *thread;
    unsigned char *regs;
    size_t regs_size;
    uint64_t gs_base; // the record's
} KernelSnapshotRestoredThread;

typedef struct {
    KernelSnapshotRestoredThread *threads;
    size_t count;
} KernelSnapshotRestoredThreads;

// Adds `thread` with a copy of record->regs. 0 or -LINUX_ENOMEM.
int kernel_snapshot_threads_add(KernelSnapshotRestoredThreads *list, void *thread,
                                const KernelSnapshotThreadRecord *record);
// Frees the copies and the list (not the threads).
void kernel_snapshot_threads_release(KernelSnapshotRestoredThreads *list);

// Releases what the restore kept (keyed objects). Call once the threads run.
void kernel_snapshot_restore_release(KernelSnapshotRestore *restore);
void kernel_snapshot_objects_release(struct KernelSnapshotObject **objects);

// The object kept under `key`, or NULL; and keeping one, which `release` frees at the end of the
// restore (NULL: nothing to free). 0 or -LINUX_ENOMEM.
void *kernel_snapshot_object(KernelSnapshotRestore *restore, uint64_t key);
int kernel_snapshot_keep(KernelSnapshotRestore *restore, uint64_t key, void *object, void (*release)(void *object));
// Releases a temporary restore object once all descriptions using it have been constructed.
void kernel_snapshot_drop(KernelSnapshotRestore *restore, uint64_t key);

// For a kind's restore: sets the message (printf-style) and returns `error`.
int kernel_snapshot_fail(char *message, size_t capacity, int error, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

// Normalizes a parked M:1 thread's register context for checkpointing using the guest ABI's
// syscall restart table (abi->restart_kind / abi->syscall_restart / abi->syscall_return):
//   - GUEST_RESTART_NEVER returns -LINUX_EINTR;
//   - a parked sleep whose monotonic timeout (`task->park.timeout_ns`) has already expired
//     completes immediately with 0;
//   - all other restartable syscalls rewind PC onto the syscall instruction with the syscall
//     number restored so any restoring host (x86-64 or AArch64) transparently re-enters the call.
int kernel_snapshot_prepare_parked(const KernelTask *task, const struct GuestAbi *abi,
                                   GuestContext *regs, uint64_t syscall_number);

#endif
