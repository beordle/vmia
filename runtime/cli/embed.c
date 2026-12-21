// The command line of an embedded `vmia` (refactor/31-cli.md, refactor/34-wasm.md): a WebAssembly
// module that an embedder (runtime/embed/js/) drives from its own event loop, which may not block.
// The embedder calls vmia_main with the words of a command, as a shell hands them to `vmia`; only
// `vmia run` is taken, and it starts the instance (instance_start, core/instance/launch.h) and
// returns. The embedder then calls vmia_step until the instance ended.
//
// The command is the same as on every host (cli/command.h): `vmia run IMAGE PROGRAM [ARG...]`,
// where IMAGE names a root file system the embedder handed the module, with the options of
// `vmia run` this host takes (instance_host).

#include "cli/command.h"
#include "core/instance/launch.h"
#include "core/util/debug_options.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__wasm__)
#define EMBED_EXPORT(name) __attribute__((export_name(name)))
#else
#define EMBED_EXPORT(name)
#endif

// What the instance was started with, for as long as it runs (its strings point into argv).
static VmiaCommand command;
static char **words;

// Starts `vmia ARGV...` (argv[0] is the program's name, as main's). 0 once the instance runs; 2
// for a command line it does not understand, INSTANCE_FAILED when the instance could not start,
// with why on stderr either way. The module keeps argv's strings.
EMBED_EXPORT("vmia_main") int vmia_main(int argc, char **argv) {
    char message[256];
    words = argv;
    if (vmia_command_parse(argc, argv, &command, message, sizeof(message))) {
        fprintf(stderr, "vmia: %s\n", message);
        return 2;
    }
    if ((command.kind != VMIA_RUN && command.kind != VMIA_RESTORE) || command.shell) {
        fputs("vmia: only `vmia run IMAGE PROGRAM [ARG...]` and `vmia restore ...` are taken here\n", stderr);
        return 2;
    }
    RunSpec *spec = &command.spec;
    if (run_spec_check(spec, &instance_host, message, sizeof(message))) {
        fprintf(stderr, "vmia: %s\n", message);
        return INSTANCE_FAILED;
    }
    const char *unknown = debug_options_set(spec->debug.items, spec->debug.count, instance_debug_options);
    if (unknown) {
        fprintf(stderr, "vmia: --debug %s: no such switch, or its value is missing, not wanted or not one it takes\n", unknown);
        return 2; // a command line it does not understand, as cli/main.c says
    }
    int status = instance_start(spec);
    fflush(stderr);
    return status;
}

// Runs the instance for about `budget_ns` nanoseconds: instance_step's answer, with the status in
// *status once it ended.
EMBED_EXPORT("vmia_step") int64_t vmia_step(int64_t budget_ns, int *status) {
    int64_t next = instance_step(budget_ns, status);
    fflush(stdout);
    fflush(stderr);
    return next;
}
