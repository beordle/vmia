#ifndef ELF_RUNTIME_WINDOWS_WORKER_H
#define ELF_RUNTIME_WINDOWS_WORKER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stddef.h>

// Everything a Windows worker starts a guest with, whichever guest architecture it runs. The
// launcher (host/win32/launcher.c) decides all of it, and hands it to a sandboxed worker in a
// read-only section (host/win32/worker_options.h): the worker reads nothing from its own Windows
// environment, which the AppContainer worker does not get.
//
// Handles are open, inheritable, read-only handles that the worker owns; INVALID_HANDLE_VALUE
// stands for an absent one. Strings that the guest sees are UTF-8.
typedef struct {
    HANDLE program;                // the ELF to run
    HANDLE interpreter;            // the PT_INTERP the program names, at guest path interpreter_path
    const char *interpreter_path;  // "" when there is no interpreter
    HANDLE replacement;            // the ELF a guest execve of replacement_path runs
    const char *replacement_path;  // "" when there is no replacement
    HANDLE rootfs;                 // read-only Linux root file system pack (core/fs/imagefs.h)
    int rootfs_writable;           // the pack is the lower layer of an overlay over a tmpfs (core/fs/overlayfs.h)
    HANDLE rootfs_upper;           // or over this host directory, which keeps the changes (FILE_LIST_DIRECTORY)
    size_t argc;
    char **argv;                   // the guest's argv; argv[0] is the name it was started by
    size_t envc;
    char **environment;            // the guest's "NAME=VALUE" strings, in order
    struct {
        const char *guest_path;    // where the directory appears in the guest; NULL: no mount
        const wchar_t *host_path;  // the directory on the host, for messages
        HANDLE root;               // the directory, opened by the launcher (FILE_LIST_DIRECTORY)
        int read_only;
        int immutable;             // nothing changes it while the instance runs (core/fs/indexfs.h); read-only
    } mount;
    const char *trace;             // ELFRUN_TRACE syntax: "1", or categories such as "sys,fs"; NULL: off
    // Where the guest's network traffic goes (kernel_egress_parse, core/net/egress.h): "deny",
    // "socks5://[USER[:PASSWORD]@]HOST:PORT" or "http://[USER[:PASSWORD]@]HOST:PORT"; NULL: directly. It may hold credentials, which the
    // guest never sees.
    const char *egress;
    // The DNS rules (kernel_egress_set_dns, core/net/dns.h), as text: the launcher reads a rules
    // file (--dns rules:FILE) and passes its contents. NULL: the egress setting's default; "": none.
    const char *dns;
    int stats;                    // print system call statistics when the guest exits
    const char *cpu;               // the CPU baseline the guest is shown (abi/cpu_model.h), such as
                                   // "x86-64-v3"; NULL: the worker's default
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
    // Snapshots (refactor/11-snapshot.md). `snapshot` is one to continue, read-only, in place of
    // `program`, which is then absent, as are the arguments and environment: the snapshot has
    // them. `remap` lists the mounts that stand for the snapshot's whatever they are
    // (KernelSnapshotRestore.remap); NULL: none. `control` is the server end of a named pipe the
    // worker takes control commands on (host/win32/control.h), such as taking a snapshot; absent:
    // none.
    HANDLE snapshot;
    unsigned snapshot_index;
    const char *remap;
    HANDLE control;
    // The launcher started the worker in no AppContainer (--sandbox=none), which the worker then
    // does not require of itself or its fork children; 0: it must run in one.
    int unsandboxed;
} WindowsWorkerOptions;

// The worker's entry points, which the launcher (host/win32/launcher.c) calls. Each worker build
// links one worker that defines both: worker/win32_x86_64.c for x86-64 guests, worker/win32_aarch64.c
// for AArch64 guests.
//
// Runs the guest `options` describes, in this process. Returns only on failure, with the status
// the worker exits with.
int windows_run_worker(const WindowsWorkerOptions *options);

// A fork child (host/win32/fork.h): rebuilds the process the snapshot in `section` describes, and
// goes on as its child. Returns only on failure; a worker that does not fork always fails.
int windows_run_fork(HANDLE section);

#endif
