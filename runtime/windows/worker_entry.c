// windows_run_worker on top of windows_run_elf, the entry point windows/worker.c has today. It
// goes away when worker.c takes WindowsWorkerOptions itself (windows/worker.h).
//
// Until then this adapter loses part of the options:
// - The guest environment: worker.c gives every guest "PATH=/usr/bin:/bin" and "HOME=/root".
// - The mount's directory handle: windows/host_dir.c opens the directory again by its path, from
//   ELFRUN_MOUNT, which a sandboxed worker cannot do.
// The worker settings reach worker.c through the variables it reads from its own environment,
// which this process sets here from the options, and its fork children inherit.

#include "worker_options.h"
#include "../core/guest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(const char *what) {
    fprintf(stderr, "elfrun: %s\n", what);
    return 125;
}

static int set_mount(const WindowsWorkerOptions *options) {
    if (!options->mount.guest_path) return 1;
    wchar_t *guest = windows_wide_from_utf8(options->mount.guest_path);
    size_t length = guest ? wcslen(guest) + 1 + wcslen(options->mount.host_path) + 4 : 0;
    wchar_t *value = guest ? malloc(length * sizeof(*value)) : NULL;
    int ok = value && swprintf(value, length, L"%ls=%ls%ls", guest, options->mount.host_path,
                               options->mount.read_only ? L":ro" : L"") > 0 &&
             SetEnvironmentVariableW(L"ELFRUN_MOUNT", value);
    free(value);
    free(guest);
    return ok;
}

int windows_run_worker(const WindowsWorkerOptions *options) {
    // The options are the worker's only settings: none come from the environment it started with.
    SetEnvironmentVariableW(L"ELFRUN_TRACE", NULL);
    SetEnvironmentVariableW(L"ELFRUN_STATS", NULL);
    SetEnvironmentVariableW(L"ELFRUN_MOUNT", NULL);
    if (options->trace) {
        wchar_t *trace = windows_wide_from_utf8(options->trace);
        int ok = trace && SetEnvironmentVariableW(L"ELFRUN_TRACE", trace);
        free(trace);
        if (!ok) return fail("cannot apply the trace setting");
    }
    linux_trace_set_mask(linux_trace_parse_env(options->trace));
    if (options->stats && !SetEnvironmentVariableW(L"ELFRUN_STATS", L"1")) return fail("cannot apply the stats setting");
    if (!set_mount(options)) return fail("cannot apply the mount setting");
    if (options->mount.root != INVALID_HANDLE_VALUE) CloseHandle(options->mount.root);

    wchar_t *interpreter_path = windows_wide_from_utf8(options->interpreter_path);
    wchar_t *replacement_path = windows_wide_from_utf8(options->replacement_path);
    wchar_t **argv = calloc(options->argc + 1, sizeof(*argv));
    int ok = interpreter_path && replacement_path && argv;
    for (size_t index = 0; ok && index < options->argc; ++index)
        ok = (argv[index] = windows_wide_from_utf8(options->argv[index])) != NULL;
    if (!ok) return fail("cannot convert the worker options to UTF-16");
    return windows_run_elf(options->program, options->interpreter, interpreter_path,
                           options->replacement, replacement_path, options->rootfs, options->argc, argv);
}
