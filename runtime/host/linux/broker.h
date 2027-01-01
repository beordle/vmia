#ifndef ELF_RUNTIME_LINUX_BROKER_H
#define ELF_RUNTIME_LINUX_BROKER_H

// The Linux worker's instance broker (refactor/13-broker.md, core/instance/broker.h): a host process that
// vmia forks before the instance's first guest process, and that stays what the caller
// started and waits for. It is the host's child subreaper, so every process of the instance stays
// its descendant, and that is what makes a host process a member. Members reach it on a
// SOCK_SEQPACKET socket that they all inherit; the host attaches each request's sender
// (SCM_CREDENTIALS). It takes a member's descriptor with pidfd_getfd, which Yama's ptrace scope 1
// allows to an ancestor.
//
// When guest pid 1 ends, the instance ends: the broker closes the write end of its watch pipe,
// which ends every member (linux_broker_watch), kills the members it knows of, reaps, and exits as
// pid 1 did. When the broker ends, the members end the same way.

#include "core/instance/instance.h"
#include "host/linux/instance_control.h"
#include "host/posix/host_file.h"
#include <stdint.h>
#include <sys/types.h>

// Makes the broker for the instance whose shared memory is `shared`, which this function formats,
// and the table's host part `table_host`. Returns in the child, which goes on as the instance's
// first guest process (a member, with its channel set up and watched); the broker itself never
// returns. Ends the process with a message when the host refuses.
// `shared` is zeroed memory of KERNEL_DARWIN_INSTANCE_BYTES (personality/darwin/shared.h): the
// broker lays out the personality's part after core's.
// `egress` is the instance's egress setting (RunSpec.egress), which may hold a proxy's credentials:
// the broker wipes its copy of the text once it has read it.
// `control` is what the instance has of its name, which outlives the broker: the broker answers at it
// (core/instance/control.h). It ends the instance for `stop` itself, and hands every other command
// to the first process, which takes them at linux_broker_control(). The name is removed as the
// instance ends.
void linux_broker_start(KernelInstanceShared *shared, const KernelProcessTableHost *table_host, char *egress,
                        LinuxInstanceControl *control);

// The broker as a thread of this host process (the in-process transport, refactor/13-broker.md,
// section 13), where every guest process of the instance runs in it (guest windows with in-process
// fork): no second host process. Makes `instance`, the host process's view, which the worker
// formatted, reach the broker directly (kernel_broker_inprocess_install), installs the system call
// filter and starts the thread, which steps the proxied dials of `egress` (RunSpec.egress, read
// here before the worker wipes it), hears of the realtime clock's changes and follows pid 1's
// terminal stops (linux_broker_first_stopped) with `stop`, which stops this host process as a job
// (linux_signals_stop_host). There is no channel, no watch and no subreaper: the
// host process ending is the instance ending. The control name is the first process's to answer at
// itself. Ends the process with a message when the host refuses.
void linux_broker_start_inprocess(Instance *instance, const char *egress, void (*stop)(void));

// Pid 1 stopped or went on in the kernel (HostProc.job_stopped): the broker follows a terminal stop
// so that the caller's shell sees its job stop. The broker process hears of it as its host child's
// SIGCHLD; the in-process broker's thread is woken.
void linux_broker_first_stopped(void);

// In the instance's first process: the descriptor it takes the control channel's commands at
// (posix_control_take), or -1 when the instance has no name or the broker is in-process.
int linux_broker_control(void);
// A restored peer is not the named first process; drop the control socket it inherited at fork.
void linux_broker_control_discard(void);

// Arms this member's watch of the broker: the process ends (SIGKILL) when the broker does. The
// host kernel sends the signal as the watch pipe's last write end closes, through the member's own
// open file description of the read end (O_ASYNC, F_SETSIG); without /proc to open one, a thread
// waits for the hangup instead. A fork child calls it again, since the description it inherits
// names its parent.
void linux_broker_watch(void);

// Instance.import_handle, .hold_handle, .fetch_handle and .release_handle (core/instance/instance.h) for
// a member.
int linux_broker_import(Instance *instance, int32_t from, int64_t handle, int64_t *out);
int linux_broker_hold(Instance *instance, int64_t handle, int64_t *id);
int linux_broker_fetch(Instance *instance, int64_t id, int release, int64_t *out);
int linux_broker_release(Instance *instance, int64_t id);
int linux_broker_pin_socket(Instance *instance, KernelObjectId description, uintptr_t socket);
// Instance.export_socket and .fetch_socket: an internet socket in SCM_RIGHTS (core/net/socket.c,
// guest_socket_right_export). The sender gives the broker its descriptor for the socket's open
// description, and a receiver that holds the description takes a copy of it.
int linux_broker_export_socket(Instance *instance, KernelObjectId description, uintptr_t socket);
int linux_broker_fetch_socket(Instance *instance, KernelObjectId description, uintptr_t *socket);
// KERNEL_BROKER_DIAL: the broker connects the description through the instance's proxy (Instance.dial).
struct KernelNetEndpoint;
int linux_broker_dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                      const struct KernelNetEndpoint *destination);
void linux_broker_reap_sockets(Instance *instance);

// Zero-trust Brokered I/O (refactor/45-sandbox.md, Phase 2): allows a seccomp-caged Linux worker
// (with zero direct path/socket syscalls) to execute dir_fd-relative single-component filesystem
// ops and socket creation through the broker via SCM_RIGHTS.
int linux_broker_openat(int dir_fd, const char *name, int flags, unsigned mode);
int linux_broker_open_no_links(int dir_fd, const char *path, int flags);
int linux_broker_stat_whole(int dir_fd, const char *path, int nofollow, void *stat_buf, size_t stat_size,
                            unsigned char *owner_buf, size_t owner_cap, size_t *owner_len,
                            char *link_buf, size_t link_cap, size_t *link_len);
int linux_broker_fstatat(int dir_fd, const char *name, void *stat_buf, size_t stat_size, int flags);
ssize_t linux_broker_readlinkat(int dir_fd, const char *name, char *out, size_t cap);
int linux_broker_mkdirat(int dir_fd, const char *name, unsigned mode);
int linux_broker_mknodat(int dir_fd, const char *name, unsigned mode);
int linux_broker_unlinkat(int dir_fd, const char *name, int flags);
int linux_broker_fchmodat(int dir_fd, const char *name, unsigned mode);
int linux_broker_utimensat(int dir_fd, const char *name, const void *times_buf, size_t times_size, int flags);
int linux_broker_symlinkat(const char *target, int dir_fd, const char *name);
int linux_broker_renameat2(int from_dir, const char *from_name, int to_dir, const char *to_name, unsigned flags);
int linux_broker_linkat(int from_dir, const char *from_name, int to_dir, const char *to_name, int flags);
ssize_t linux_broker_fdpath(int fd, char *out, size_t cap);
// A new open of descriptor `fd`'s file (a regular file or a pipe) with host open flags `flags`, as
// /proc/self/fd/N's (BIO_REOPEN): the descriptor, or -1 with errno.
int linux_broker_reopen(int fd, int flags);
int linux_broker_socket(int domain, int type, int protocol);
void linux_broker_forget_dir(int dir_fd);
int linux_broker_fchmod(int fd, unsigned mode);
// Translations kept for later instances (refactor/30-persistent-translations.md, section 4.3): the
// directory they are in, set before linux_broker_start (NULL: none), and its budget (0: one from its
// disk, core/util/cache_budget.h). Only the broker names paths in it.
void linux_broker_set_translation_cache(const char *directory, uint64_t budget);
// A step of the instance's first process with its file, the broker's (or, with no broker process, its
// own): OPEN names it (`name`: 16 hexadecimal digits, once, before the guest runs) and returns a
// descriptor that reads it; TAKEN says it was taken (it is touched), REFUSED that it could not be (it
// goes); CLAIM asks to be the one that replaces what OPEN found, until KEEP, DISCARD or DROP (ESTALE:
// another instance did already; EBUSY: one is doing so), so that of many instances that took one file
// and end together one writes the next; WRITE returns a descriptor of a new file to write in its
// place; KEEP puts that in its place, DISCARD drops it, DROP drops it and the file. -1 with errno on
// failure (ENOENT: no file, or none kept; EFBIG: KEEP's file alone was larger than the directory's
// budget, and went). ROOM is linux_broker_cache_room's step.
typedef enum {
    LINUX_BROKER_CACHE_OPEN = 1,
    LINUX_BROKER_CACHE_TAKEN,
    LINUX_BROKER_CACHE_REFUSED,
    LINUX_BROKER_CACHE_WRITE,
    LINUX_BROKER_CACHE_KEEP,
    LINUX_BROKER_CACHE_DISCARD,
    LINUX_BROKER_CACHE_DROP,
    LINUX_BROKER_CACHE_ROOM,
    LINUX_BROKER_CACHE_CLAIM,
} LinuxBrokerCache;
// The instance keeps a file of each, named once by the engine that makes it: the shadow engine's
// translations (host/linux/shadow_share.c: the guests of the host's own instruction set) and the IR
// JIT's (worker/linux_cross_engine.c: AArch64 guests' on an x86-64 host, AArch32 ones' on both).
typedef enum {
    LINUX_BROKER_CACHE_SHADOW,
    LINUX_BROKER_CACHE_CROSS,
    LINUX_BROKER_CACHE_FILES,
} LinuxBrokerCacheFile;
int linux_broker_cache(LinuxBrokerCache step, LinuxBrokerCacheFile which, const char *name);
// How many bytes the instance's file `which` may take now: the budget of its directory
// (core/util/cache_budget.h), which a file written no larger is kept within. 0 when nothing is kept.
uint64_t linux_broker_cache_room(LinuxBrokerCacheFile which);

struct HostSerialConfig;
// The instance's --serial ports (host/posix/serial.h), set before linux_broker_start: the broker
// opens them for its workers, which open no host path in their sandbox.
void linux_broker_set_serials(const struct HostSerialConfig *config);
// Opens guest port `port` (1-based) with the guest's KOPEN_* `flags` in the broker: 0 with the
// descriptor in *out, or a host errno as host_serial_open's.
int linux_broker_serial_open(unsigned port, unsigned flags, int *out);
// Open regular file `file` gets the name `name` in `dir_fd` (DirFsBrokerOps.link_file): an unnamed
// one that open(O_TMPFILE) without O_EXCL made, or one with names already. 0, or -1 with errno.
int linux_broker_link_file(int file, int dir_fd, const char *name);
// `count` (at most 512) of the worker's own /proc pagemap entries from page `first_page`, their
// flags alone (no frame numbers): 0, or -1 with errno. For a caged worker, which opens no /proc path.
int linux_broker_pagemap(uint64_t first_page, size_t count, uint64_t *entries);
// The first run of the worker's own pages, of the `pages` from host page `first_page`, that are present
// or swapped out (linux_pagemap_held), through the broker for a caged worker: in *run_first and
// *run_pages (0: none), and in *looked the pages looked at. 0, or -1 with errno.
int linux_broker_held(uint64_t first_page, uint64_t pages, uint64_t *run_first, uint64_t *run_pages, uint64_t *looked);
// The same of the process whose /proc pagemap `map` is open: PAGEMAP_SCAN (Linux 6.7) where the kernel
// has it, which goes past what has no page tables at once (a terabyte reservation: microseconds), and
// looks at all `pages`. Before it, the entries a batch at a time, of 2^18 pages (1 GiB) at most: about
// 0.7 ms of a reservation without pages, 0.7 s for a terabyte in all. *looked says how many pages it
// looked at; where that is fewer than `pages`, the first run is in none of them, or goes on to their
// end, and the caller asks again from there (linux_memory_held), so that the broker, which answers the
// instance's other workers too, is not held for a whole reservation. 0, or a negative Linux errno.
int linux_pagemap_held(int map, uint64_t first_page, uint64_t pages, uint64_t *run_first, uint64_t *run_pages,
                       uint64_t *looked);
// The "lock:" lines of the worker's descriptor `fd`'s /proc fdinfo (what a snapshot lists of its
// locks), NUL-terminated in `out`: their length, or -1 with errno (ENOSPC: more than fit).
ssize_t linux_broker_fd_locks(int fd, char *out, size_t cap);
// futimens(fd, times) of an open file: BIO_UTIMENSAT of its "." (the file itself).
int linux_broker_futimens(int fd, const struct timespec times[2]);
// The owner calls of host/posix/host_file.h (HostOwnerBroker), made by the broker for a caged worker.
ssize_t linux_broker_owner(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size);
// A guest's extended attribute calls of host/posix/host_file.h (HostXattrBroker), made by the broker
// for a caged worker (BIO_XATTR).
ssize_t linux_broker_xattr(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                           void *value, size_t size, unsigned flags);
// Internal VMIA directory/storage attributes (user.vmia.dirflags, user.vmia.rootless) on a held fd (BIO_INTERNAL_XATTR).
ssize_t linux_broker_internal_xattr(int fd, KernelXattrOperation op, const char *attribute, void *value, size_t size);
void linux_broker_add_mount(const char *host_path, int read_only);
void linux_broker_set_caged(int caged);
int linux_broker_is_caged(void);

#endif
