#ifndef ELF_RUNTIME_WINDOWS_WORKER_H
#define ELF_RUNTIME_WINDOWS_WORKER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stddef.h>

// Everything a Windows worker starts a guest with, whichever guest architecture it runs: what the
// launcher (host/win32/launcher.c) made of the command line's RunSpec (core/instance/run_spec.h)
// for a process that can open no host path. It hands it to the worker in a read-only section
// (host/win32/worker_options.h): the worker reads nothing from its own Windows environment, which
// the AppContainer worker does not get.
//
// Handles are open, inheritable handles that the worker owns; INVALID_HANDLE_VALUE stands for an
// absent one. Strings are UTF-8.
enum { WINDOWS_WORKER_MOUNTS = 8 };

// A host directory in the guest (-v, or --root for the one at "/"), opened by the launcher
// (FILE_LIST_DIRECTORY).
typedef struct {
    const char *guest_path;
    HANDLE root;
    int read_only;
    int immutable; // nothing changes it while the instance runs (core/fs/indexfs.h); read-only
} WindowsWorkerMount;

typedef struct {
    // The root file system, when no mount is at "/": a read-only Linux root file system pack
    // (core/fs/imagefs.h), or absent for an empty one in memory.
    HANDLE rootfs;
    int rootfs_writable;           // the pack is the lower layer of an overlay over a tmpfs (core/fs/overlayfs.h)
    HANDLE rootfs_upper;           // or over this host directory, which keeps the changes (FILE_LIST_DIRECTORY)
    WindowsWorkerMount mounts[WINDOWS_WORKER_MOUNTS];
    size_t mount_count;
    size_t argc;
    char **argv;                   // the guest's argv; argv[0] is the program, a path of the guest
    size_t envc;
    char **environment;            // the guest's "NAME=VALUE" strings, in order
    const char *cwd;               // the guest's working directory; NULL: "/"
    const char *trace;             // "1", or categories such as "sys,fs" (core/trace.h); NULL: off
    // Where the guest's network traffic goes (kernel_egress_parse, core/net/egress.h): "deny",
    // "socks5://[USER[:PASSWORD]@]HOST:PORT" or "http://[USER[:PASSWORD]@]HOST:PORT"; NULL: directly. It may hold credentials, which the
    // guest never sees.
    const char *egress;
    // The DNS rules (kernel_egress_set_dns, core/net/dns.h), as text: the launcher reads a rules
    // file (--dns rules:FILE) and passes its contents. NULL: the egress setting's default; "": none.
    const char *dns;
    const char *cpu;               // the CPU baseline the guest is shown (abi/cpu_model.h), such as
                                   // "x86-64-v3"; NULL: the host's own
    // The instance the guest's first process starts (host/win32/broker.h): the section of its shared
    // memory, read-write, and the name of its broker's pipe. The x86-64 worker needs both.
    HANDLE instance;
    const char *broker;
    // The x86-64 engine's instruction policy (x86_shadow_configure, engine/shadow/x86_64.h); NULL:
    // the default.
    const char *insn_policy;
    // The guest's identity (refactor/15-credentials.md): "UID" or "UID:GID" as --user takes it;
    // NULL: root. And whether execve honors set-ID bits (--allow-setuid).
    const char *user;
    int allow_setuid;
    // The debugging switches (--debug, core/util/debug_options.h), each "KEY" or "KEY=VALUE".
    size_t debugc;
    char **debug;
    // The ports the instance publishes (-p, core/net/loopback.h), each "[ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]"
    // as kernel_loopback_parse_publish takes it. The first process of the instance publishes them.
    size_t publishc;
    char **publish;
    // Snapshots (refactor/11-snapshot.md). `snapshot` is one to continue, read-only, in place of
    // a program: the arguments and environment are then absent, as the snapshot has them. `remap`
    // lists the mounts that stand for the snapshot's whatever they are
    // (KernelSnapshotRestore.remap); NULL: none. `control` is the pipe the launcher hands this worker
    // the commands of an instance that has a name on (host/win32/control.h); absent: none.
    HANDLE snapshot;
    unsigned snapshot_index;
    const char *remap;
    HANDLE control;
    // The launcher started the worker in no AppContainer (--sandbox none), which the worker then
    // does not require of itself or its fork children; 0: it must run in one.
    int unsandboxed;
    // `vmia run -d` (core/instance/launch.h): the write end of a pipe where the worker says, with
    // windows_worker_ready, that its first program is about to run or its snapshot to resume.
    HANDLE ready;
} WindowsWorkerOptions;

// The worker's entry points, which the launcher (host/win32/launcher.c) calls. Each worker build
// links one worker that defines both: worker/win32_x86_64.c for x86-64 guests, worker/win32_aarch64.c
// for AArch64 guests.
// The worker also states what its instances can be started with (instance_host,
// core/instance/launch.h): the platform and the devices are the worker's.

// Runs the guest `options` describes, in this process. Returns only on failure, with the status
// the worker exits with.
int windows_run_worker(const WindowsWorkerOptions *options);

// One byte on `ready` (WindowsWorkerOptions.ready), which is then closed, unless it is
// INVALID_HANDLE_VALUE: the guest is about to run. Once; a later call does nothing.
void windows_worker_ready(HANDLE ready);

// A fork child (host/win32/fork.h): rebuilds the process the snapshot in `section` describes, and
// goes on as its child. Returns only on failure; a worker that does not fork always fails.
int windows_run_fork(HANDLE section);

#endif
