#ifndef ELF_RUNTIME_DARWIN_FILE_H
#define ELF_RUNTIME_DARWIN_FILE_H

// The macOS worker's host files as guest open files: files and directories of the guest's host
// directories (proxy_fs.h), the standard streams and pipes, memfds, and the instance's terminals.
//
// Each is a host file (host/posix/host_file.h) with what the worker adds to it: a directory of a
// proxy file system lists its entries and changes its mode through the launcher, which the sandbox
// leaves to it; a write to a pipe whose reader is gone raises SIGPIPE in the writer; a stream that is
// a terminal takes Linux's termios; a memfd keeps its seals; and an instance's terminals answer
// Linux's terminal requests through the instance's job calls (instance_jobs.h). The resource's
// handle is the host descriptor and its kind says what the descriptor is (GUEST_FILE_NATIVE,
// GUEST_FILE_DIRECTORY, GUEST_FILE_STREAM, GUEST_FILE_PTY_MASTER, GUEST_FILE_PTY_SLAVE), for the
// worker's polling, mapping and descriptor passing.

#include "core/fd/fd_table.h"
#include "core/fd/serial.h"
#include "core/fs/fs.h"
#include "core/event/waiter.h"

typedef struct {
    GuestFdTable *table;          // where TIOCGPTPEER puts the terminal it opens, for a call of no task
    const KernelBlockHooks *block; // dropped while a host file waits
    int broker;                   // the launcher's channel (process.h), -1 without one
    void (*broken_pipe)(void);    // posts SIGPIPE to the thread whose write found no reader
} DarwinFileHost;

void darwin_files_init(const DarwinFileHost *host);

extern const KernelFileOps darwin_file_ops;
int darwin_serial_devices(KernelSerialDevices *out);

// Each takes `fd` in every case and returns 0 or a negative Linux errno.
// A file or directory that proxy file system `owner` opened (proxy_fs.h) with open flags
// `kflags`: KOPEN_PATH makes it a file that only names its file, as on Linux.
int darwin_proxy_file(int fd, const void *owner, uint64_t kflags, GuestFdResource *out);
// Like darwin_proxy_file when the caller has already verified `fd` is a regular file (S_ISREG).
int darwin_proxy_regular_file(int fd, const void *owner, uint64_t kflags, GuestFdResource *out);
// A regular file the worker made or was handed.
int darwin_native_file(int fd, GuestFdResource *out);
// A pipe, a FIFO or a standard stream.
int darwin_stream_file(int fd, GuestFdResource *out);
// The worker's standard stream `stream` (0 to 2), `fd` itself or a copy of it: a stream a snapshot
// records as that stream, which a restore gives the guest again.
int darwin_standard_file(int fd, int stream, GuestFdResource *out);
const struct KernelSnapshotFileKind *darwin_snapshot_files(size_t *count);
// A character device handed over a socket: a terminal of the instance, or else a stream.
int darwin_character_file(int fd, GuestFdResource *out);
// A memfd named `name`, with `seals` (Linux's F_SEAL_*), kept across descriptors and processes.
int darwin_memfd_file(int fd, const char *name, uint32_t seals, GuestFdResource *out);

// The proxy file system that opened `file`, NULL when it is not one of its files.
const void *darwin_file_owner(const GuestFdResource *file);
// The native descriptor of a pollable Darwin file, or -1.
int darwin_file_poll_fd(const GuestFdResource *file);
// The host descriptor of a file the guest may map, or read as the host's file (a regular file, a
// memfd, a standard stream), -1 for anything else.
int darwin_file_mappable(const GuestFdResource *file);
// Linux's memfd seals (F_SEAL_*).
enum {
    DARWIN_SEAL_SEAL = 1,
    DARWIN_SEAL_SHRINK = 2,
    DARWIN_SEAL_GROW = 4,
    DARWIN_SEAL_WRITE = 8,
    DARWIN_SEAL_FUTURE_WRITE = 16,
    DARWIN_SEAL_EXEC = 32,
};
// The seals of a memfd. Returns 0, or -1 when `fd` is no memfd.
int darwin_file_seals(int fd, uint32_t *seals);
// What readlink of /proc/self/fd/N shows for an open file (KernelProcFs.describe_host_fd).
int darwin_file_describe(GuestFdResource file, char *out, size_t cap);

// The lower layer of the kernel's /dev (KernelMount.fallback), whose `fs` is the root mount
// (KernelMount *): in an instance, its terminals tty, ptmx, pts/ptmx and pts/N; every other name,
// and every name outside an instance, is the root file system's own dev/<name>. It answers open
// and stat.
extern const KernelFsOps darwin_devices_ops;

#endif
