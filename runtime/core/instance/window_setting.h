#ifndef ELF_RUNTIME_CORE_INSTANCE_WINDOW_SETTING_H
#define ELF_RUNTIME_CORE_INSTANCE_WINDOW_SETTING_H

// The guest window an instance's processes keep their memory in (arch/window.h,
// core/mm/guest_window.h; refactor/22-single-process.md, sections 13 to 16), an experiment that is
// off by default, as the user asks for it on every host:
//
//   --debug window=linear[:GIB]                   one window of GIB GiB (a multiple of 4, default 64;
//                                                 4 is AArch64's 4 GiB mode, which holds every access)
//   --debug window=chunked[:ARENA_GIB[:SHIFT]]    the guest's whole address space in chunks of 2^SHIFT
//                                                 bytes (21 to 40, default 30), the kernel's
//                                                 placements in an arena of ARENA_GIB (default 64)
//   --debug window-fork=host|inprocess            with a window, a fork as the host's (for a
//                                                 comparison), or in this host process (the default)
//
// The syntax is parsed here, once, for every worker: the Linux and Windows workers read the switches
// their command line set (core/util/debug_options.h), the iOS worker those of its RunSpec, and the
// macOS worker, whose command line is not the shared one yet (refactor/31-cli.md), the text its
// launcher's ELFRUN_WINDOW* variables make of them (worker/darwin_aarch64.c). What a host can do with
// a valid setting (a size it cannot reserve, a kind it has no variant of) is the host's to refuse.
//
// This is in core, not in cli/: the macOS and iOS workers do not link the command line, and the
// Windows x64 worker's fork children read the setting again from the switches they inherit.

#include "core/util/debug_options.h"

#include <stdint.h>

typedef enum {
    WINDOW_SETTING_NONE,    // the process's memory at the guest's own addresses (or the host's)
    WINDOW_SETTING_LINEAR,  // one window of `bytes`
    WINDOW_SETTING_CHUNKED, // chunks of 2^`shift` bytes, an arena of `bytes`
} WindowSettingKind;

typedef struct WindowSetting {
    WindowSettingKind kind;
    uint64_t bytes; // a linear window's size; a chunked one's arena
    unsigned shift; // a chunked window's chunks are 2^shift bytes
    int fork_host;  // --debug window-fork=host: a fork is the host's, not one in this host process
} WindowSetting;

enum { WINDOW_SETTING_DEFAULT_GIB = 64, WINDOW_SETTING_DEFAULT_SHIFT = 30 };

// The switches above, for a worker's list of tables (instance_debug_options).
extern const DebugOptionInfo window_debug_options[];

// Parses `window` (the value of --debug window; NULL: none) and `fork` (of --debug window-fork;
// NULL: inprocess) into *setting. NULL, or what is wrong, as a whole message that names the switch.
const char *window_setting_parse(const char *window, const char *fork, WindowSetting *setting);

// The same, of the process's debugging switches (debug_option).
const char *window_setting_from_debug(WindowSetting *setting);

#endif
