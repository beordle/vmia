#ifndef ELF_RUNTIME_CORE_UTIL_DEBUG_OPTIONS_H
#define ELF_RUNTIME_CORE_UTIL_DEBUG_OPTIONS_H

// Debugging switches of one process (refactor/31-cli.md, section 3): what `vmia run --debug
// KEY[=VALUE]` sets. A switch is read where it is used, with debug_option; the layer that reads
// it declares it in a table (DebugOptionInfo), and whoever assembles a program lists the tables
// of its layers (core's own are always there), so that an unknown key is refused and `--debug help`
// shows every one. No part
// of the runtime reads a switch from the environment.
//
// The switches are set once, before any other thread runs, and only read after; a fork's child
// has its parent's.

#include <stddef.h>
#include <stdio.h>

typedef struct DebugOptionInfo {
    const char *key;
    const char *value; // what the value is, such as "N" or "FILE"; NULL for a switch without one
    const char *help;  // one line
} DebugOptionInfo;

// A list of tables, each ended by an entry with a NULL key, itself ended by NULL.
typedef const DebugOptionInfo *const *DebugOptionTables;

// Takes `count` settings, each "KEY" or "KEY=VALUE", which must outlive the process's use of
// them. Returns NULL, or the first setting whose key no table has, or that has a value where its
// key takes none or lacks one where it takes one.
const char *debug_options_set(const char *const *settings, size_t count, DebugOptionTables tables);

// The value of `key`: NULL when it is not set, "" when it is set and takes no value.
const char *debug_option(const char *key);

// One line per switch of `tables`.
void debug_options_print(FILE *out, DebugOptionTables tables);

#endif
