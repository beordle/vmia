#include "debug_options.h"

#include <string.h>

static const char *const *set_settings;
static size_t set_count;

// The entry of `tables` for the key that is the first `length` bytes of `key`.
static const DebugOptionInfo *find(DebugOptionTables tables, const char *key, size_t length) {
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

const char *debug_options_take(int *argc, char ***argv, DebugOptionTables tables) {
    static const char prefix[] = "--debug=";
    char **args = *argv, *name = args[0];
    int count = 0;
    // The switches move down one place, into the array debug_options_set keeps, and the worker's
    // name follows them.
    for (; count + 1 < *argc && !strncmp(args[count + 1], prefix, sizeof(prefix) - 1); ++count)
        args[count] = args[count + 1] + sizeof(prefix) - 1;
    args[count] = name;
    *argv = args + count;
    *argc -= count;
    return debug_options_set((const char *const *)args, (size_t)count, tables);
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

int debug_option_decimal(const char *key, unsigned long long min, unsigned long long max, unsigned long long *value) {
    const char *text = debug_option(key);
    if (!text) return 0;
    unsigned long long n = 0;
    if (!*text) return -1;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
        unsigned digit = (unsigned)(*p - '0');
        if (digit > max || n > (max - digit) / 10) return -1; // past max, before it can wrap
        n = n * 10 + digit;
    }
    if (n < min) return -1;
    *value = n;
    return 1;
}

void debug_options_print(FILE *out, DebugOptionTables tables) {
    for (; tables && *tables; ++tables)
        for (const DebugOptionInfo *info = *tables; info->key; ++info) {
            char name[64];
            snprintf(name, sizeof(name), "%s%s%s", info->key, info->value ? "=" : "", info->value ? info->value : "");
            fprintf(out, "  %-34s %s\n", name, info->help);
        }
}
