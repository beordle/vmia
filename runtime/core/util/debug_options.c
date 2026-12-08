#include "debug_options.h"

#include <string.h>

static const char *const *set_settings;

// core's own switches, which every program has (the other layers' come in `tables`).
static const DebugOptionInfo core_options[] = {
    {"loopback-transport", NULL,
     "TCP between the instance's own sockets on the instance's transport (refactor/38-loopback.md)"},
    {NULL, NULL, NULL},
};
static size_t set_count;

// The entry of `tables` for the key that is the first `length` bytes of `key`.
static const DebugOptionInfo *find(DebugOptionTables tables, const char *key, size_t length) {
    for (const DebugOptionInfo *info = core_options; info->key; ++info)
        if (strlen(info->key) == length && !memcmp(info->key, key, length)) return info;
    for (; tables && *tables; ++tables)
        for (const DebugOptionInfo *info = *tables; info->key; ++info)
            if (strlen(info->key) == length && !memcmp(info->key, key, length)) return info;
    return NULL;
}

const char *debug_options_set(const char *const *settings, size_t count, DebugOptionTables tables) {
    for (size_t i = 0; i < count; ++i) {
        const char *equals = strchr(settings[i], '=');
        size_t length = equals ? (size_t)(equals - settings[i]) : strlen(settings[i]);
        const DebugOptionInfo *info = find(tables, settings[i], length);
        if (!info || !info->value != !equals || (equals && !equals[1])) return settings[i];
    }
    set_settings = settings;
    set_count = count;
    return NULL;
}

const char *debug_option(const char *key) {
    size_t length = strlen(key);
    // The last setting of a key is the one that holds.
    for (size_t i = set_count; i-- > 0;) {
        const char *setting = set_settings[i];
        if (strncmp(setting, key, length)) continue;
        if (!setting[length]) return "";
        if (setting[length] == '=') return setting + length + 1;
    }
    return NULL;
}

static void print_table(FILE *out, const DebugOptionInfo *info) {
    for (; info->key; ++info) {
        char name[64];
        snprintf(name, sizeof(name), "%s%s%s", info->key, info->value ? "=" : "", info->value ? info->value : "");
        fprintf(out, "  %-34s %s\n", name, info->help);
    }
}

void debug_options_print(FILE *out, DebugOptionTables tables) {
    print_table(out, core_options);
    for (; tables && *tables; ++tables) print_table(out, *tables);
}
