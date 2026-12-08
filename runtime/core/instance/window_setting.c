#include "window_setting.h"

#include <stdlib.h>
#include <string.h>

const DebugOptionInfo window_debug_options[] = {
    {"window", "linear[:GIB]|chunked[:ARENA_GIB[:SHIFT]]",
     "an experiment: each guest process's memory in a guest window"},
    {"window-fork", "host|inprocess", "with --debug window: a fork as the host's (for comparison), or in this host process"},
    {NULL, NULL, NULL},
};

// The bounds of the numbers: 64 TiB of window or arena at most, half a 47-bit address space.
enum { MAX_GIB = 65536, MIN_SHIFT = 21, MAX_SHIFT = 40 };

static const char WINDOW_SYNTAX[] =
    "--debug window: expected linear, linear:GIB (a multiple of 4), chunked, chunked:ARENA_GIB or "
    "chunked:ARENA_GIB:SHIFT (21 to 40)";

// ":N" at *text, decimal digits only, into *value, and *text past it; else *value stays `otherwise`.
// 0, or -1 when there is a ':' and no number after it.
static int number_after(const char **text, uint64_t otherwise, uint64_t *value) {
    *value = otherwise;
    if (**text != ':') return 0;
    const char *digits = *text + 1;
    if (*digits < '0' || *digits > '9') return -1;
    char *end;
    unsigned long long parsed = strtoull(digits, &end, 10);
    if (end - digits > 6) return -1; // past every bound below, and short of overflow
    *value = parsed;
    *text = end;
    return 0;
}

const char *window_setting_parse(const char *window, const char *fork, WindowSetting *setting) {
    *setting = (WindowSetting){.kind = WINDOW_SETTING_NONE};
    if (fork && strcmp(fork, "host") && strcmp(fork, "inprocess"))
        return "--debug window-fork: expected host or inprocess";
    setting->fork_host = fork && !strcmp(fork, "host");
    if (!window) return NULL;
    const char *rest;
    uint64_t gib, shift = WINDOW_SETTING_DEFAULT_SHIFT;
    if (!strncmp(window, "linear", 6)) {
        rest = window + 6;
        if (number_after(&rest, WINDOW_SETTING_DEFAULT_GIB, &gib) || *rest || !gib || gib % 4 || gib > MAX_GIB)
            return WINDOW_SYNTAX;
        setting->kind = WINDOW_SETTING_LINEAR;
    } else if (!strncmp(window, "chunked", 7)) {
        rest = window + 7;
        if (number_after(&rest, WINDOW_SETTING_DEFAULT_GIB, &gib) ||
            number_after(&rest, WINDOW_SETTING_DEFAULT_SHIFT, &shift) || *rest || !gib || gib > MAX_GIB ||
            shift < MIN_SHIFT || shift > MAX_SHIFT)
            return WINDOW_SYNTAX;
        setting->kind = WINDOW_SETTING_CHUNKED;
    } else {
        return WINDOW_SYNTAX;
    }
    setting->bytes = gib << 30;
    setting->shift = setting->kind == WINDOW_SETTING_CHUNKED ? (unsigned)shift : 0;
    return NULL;
}

const char *window_setting_from_debug(WindowSetting *setting) {
    return window_setting_parse(debug_option("window"), debug_option("window-fork"), setting);
}
