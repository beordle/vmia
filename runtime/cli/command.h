#ifndef VMIA_CLI_COMMAND_H
#define VMIA_CLI_COMMAND_H

// The one command line, `vmia`, the same on every host (refactor/31-cli.md, section 2). This is
// its syntax alone: what the words are and where they go. It opens nothing and starts nothing, so
// that every host parses a command the same way and a test needs no host. What a setting means
// is its owner's to say when the instance starts (core/instance/run_spec.h).

#include "core/instance/run_spec.h"

typedef enum {
    VMIA_HELP,
    VMIA_VERSION,
    VMIA_RUN,      // also `vmia shell`, and `vmia` alone: see VmiaCommand.shell
    VMIA_EXEC,     // one more process in a running instance
    VMIA_PS,
    VMIA_STOP,
    VMIA_WAIT,     // until an instance has ended, and why it did
    VMIA_RM,
    VMIA_VOLUME,   // what the volumes of a running instance take of this machine, and how much they may
    VMIA_SNAPSHOT, // a running instance into a file
    VMIA_PREFLIGHT, // inspect local snapshot mounts without restoring
    VMIA_RESTORE,  // an instance from a snapshot
    VMIA_COMPILE,  // an executable that carries a root file system or a snapshot
    VMIA_IMAGES,
    VMIA_PULL,
    VMIA_IMPORT,
    VMIA_OCI2HTML,
    VMIA_COMMIT,
    VMIA_DEVICE,
    VMIA_INSPECT,
    VMIA_TRACE_DARWIN,
} VmiaCommandKind;

typedef struct {
    VmiaCommandKind kind;

    // run, restore: the whole specification. exec: the program, its environment, working
    // directory, identity and standard streams.
    RunSpec spec;
    // run: the default environment, with its persistent home and packages (`vmia shell`).
    bool shell;
    // run, restore: `--debug help` asks for the list of debugging switches instead.
    bool debug_help;
    // restore --yes: a snapshot from another machine's URL is restored without asking
    // (vmia_restore_remote_host).
    bool yes;

    // exec, snapshot, volume, wait: the one instance. stop, rm: one or more.
    RunStrings names;
    bool all;   // ps -a
    bool force; // rm -f

    // volume: the volume at this guest path is to take at most so many bytes. NULL: none is changed.
    const char *volume;
    uint64_t limit;

    // snapshot: the file to write, whether the instance ends once it is published, and whether
    // the snapshot may be one that only resumes on a CPU like this one (an instance that is shown
    // the host's own CPU has no other).
    // compile: the executable to write.
    const char *output;
    bool exit_after, hold, defer_sync;
    bool same_cpu;
    bool mappable; // --mappable: restores map the file and share its memory

    // compile: the executable to start from (NULL for the running one), and what it is to carry.
    const char *template_path;
    const char *rootfs;
    const char *snapshot;

    // images, pull, import, commit, device: their arguments, which they parse themselves.
    RunStrings rest;
} VmiaCommand;

extern const char vmia_usage[];

// Parses argv[1..argc-1] into *command, which the caller releases with vmia_command_free whatever
// the result. Returns 0, or -1 with one line in `error` that says what is wrong.
//
// The command's strings point into argv, which must outlive it. A setting that holds several
// parts (-v HOST:GUEST:ro) is cut in place: the function writes into argv's strings.
int vmia_command_parse(int argc, char **argv, VmiaCommand *command, char *error, size_t error_size);

void vmia_command_free(VmiaCommand *command);

// Whether restoring `snapshot` runs a program that another machine gave (refactor/31-cli.md,
// section 5.3): true when it is a URL (SCHEME://HOST...) whose host is not this machine's loopback
// (localhost, 127.0.0.0/8, ::1), and then its host, cut to `size`, is in `host`. A restored program
// runs with the caller's permissions, so vmia asks before it restores one, unless --yes.
bool vmia_restore_remote_host(const char *snapshot, char *host, size_t size);

#endif
