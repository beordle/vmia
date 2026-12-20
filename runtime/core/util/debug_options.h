#ifndef ELF_RUNTIME_CORE_UTIL_DEBUG_OPTIONS_H
#define ELF_RUNTIME_CORE_UTIL_DEBUG_OPTIONS_H

// Debugging switches of one process (refactor/31-cli.md, section 3): what `vmia run --debug
// KEY[=VALUE]` sets. A switch is read where it is used, with debug_option; the layer that reads
// it declares it in a table (DebugOptionInfo), and whoever assembles a program lists the tables
// of its layers, so that an unknown key is refused and `--debug help` shows every one. No part
// of the runtime reads a switch from the environment.
//
// The switches are set once, before any other thread runs, and only read after; a fork's child
// has its parent's.

#include <stddef.h>
#include <stdio.h>

// What a switch's value is (`value`) is its format, which debug_options_set checks, the same on
// every host. It is one or more alternatives, "a|b", each a sequence of
//   lower-case words, digits, '-', ':' and ','   themselves
//   [...]                                   what is inside, or nothing ("[N]": the value may be
//                                           left out; "linear[:GIB]")
//   NAME (upper-case)                       a value: up to the next ':', ',' or the end ("X,Y":
//                                           two numbers),
//     PORT                                  a decimal number from 1 to 65535
//     BYTES                                 a number as C writes one: decimal, 0x hexadecimal or 0 octal
//     FILE, PATH, DIR                       any text, the rest of the value (last in its sequence)
//     any other (N, MIB, COUNT, GIB, ...)   a decimal number
// A number takes no sign, space or suffix, and is refused past 64 bits (PORT: past 65535). Its range
// within that is the reader's to check, as is anything else a format cannot say ("GIB a multiple
// of 4"); what a reader does with a value it refuses is in refactor/31-cli.md, section 3.
typedef struct DebugOptionInfo {
    const char *key;
    const char *value; // what the value is (above); NULL for a switch without one
    const char *help;  // one line
} DebugOptionInfo;

// A list of tables, each ended by an entry with a NULL key, itself ended by NULL.
typedef const DebugOptionInfo *const *DebugOptionTables;

// Takes `count` settings, each "KEY" or "KEY=VALUE", which must outlive the process's use of
// them. Returns NULL, or the first setting whose key no table has, or that has a value where its
// key takes none, lacks one where it takes one, or has one its key's format does not take (above),
// an empty one included. A key that two tables have takes what either entry takes.
const char *debug_options_set(const char *const *settings, size_t count, DebugOptionTables tables);

// For a worker that a launcher of its host spawns as a program of its own, with its switches as
// the leading arguments "--debug=SETTING" of its command line (macOS's, refactor/31-cli.md section
// 3): sets them as debug_options_set does and takes them off the command line, so that (*argv)[0]
// is still the worker's name and (*argv)[1] the first argument after the switches. The settings
// stay in the command line's own storage. Returns NULL, or the setting refused (without "--debug=").
const char *debug_options_take(int *argc, char ***argv, DebugOptionTables tables);

// The value of `key`: NULL when it is not set, "" when it is set and takes no value.
const char *debug_option(const char *key);

// The value of `key` as a whole decimal number from `min` to `max` into *value: 1, or 0 when `key` is
// not set (*value unchanged), or -1 when its value is anything else (a sign, a space, another base,
// a suffix, out of range), which the caller refuses as a command line it does not understand
// (exit status 2, naming the switch and the range).
int debug_option_decimal(const char *key, unsigned long long min, unsigned long long max, unsigned long long *value);

// One line per switch of `tables`.
void debug_options_print(FILE *out, DebugOptionTables tables);

#endif
