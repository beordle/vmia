#include "debug_options.h"

#include <string.h>

static const char *const *set_settings;
static size_t set_count;

// Whether `text` is a whole number with no sign, space or suffix, in base 10, or as C writes one
// (`any_base`: 0x for 16, a leading 0 for 8), from `min` to `max`.
static int number(const char *text, int any_base, unsigned long long min, unsigned long long max) {
    unsigned base = 10;
    if (any_base && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) base = 16, text += 2;
    else if (any_base && text[0] == '0' && text[1]) base = 8, ++text;
    if (!*text) return 0;
    unsigned long long n = 0;
    for (; *text; ++text) {
        unsigned digit = *text >= '0' && *text <= '9'   ? (unsigned)(*text - '0')
                         : *text >= 'a' && *text <= 'f' ? (unsigned)(*text - 'a' + 10)
                         : *text >= 'A' && *text <= 'F' ? (unsigned)(*text - 'A' + 10)
                                                        : 16;
        if (digit >= base || n > (max - digit) / base) return 0; // not a digit, or past max before it wraps
        n = n * base + digit;
    }
    return n >= min;
}

// Whether `value` is a word of `alternatives`, "a|b|c". -1 when `alternatives` is not such a list
// of lower-case words (letters, digits, '-').
static int one_of(const char *alternatives, const char *value) {
    for (const char *c = alternatives; *c; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '|')) return -1;
    size_t length = strlen(value);
    for (const char *word = alternatives;;) {
        const char *bar = strchr(word, '|');
        size_t size = bar ? (size_t)(bar - word) : strlen(word);
        if (size == length && !memcmp(word, value, length)) return 1;
        if (!bar) return 0;
        word = bar + 1;
    }
}

// Whether `info` takes `value` (NULL: none), as its `value` says (debug_options.h).
static int takes(const DebugOptionInfo *info, const char *value) {
    if (!info->value != !value) return 0;
    if (!value) return 1;
    if (!*value) return 0;
    if (!strcmp(info->value, "PORT")) return number(value, 0, 1, 65535);
    if (!strcmp(info->value, "N") || !strcmp(info->value, "MIB")) return number(value, 0, 0, ~0ull);
    if (!strcmp(info->value, "BYTES")) return number(value, 1, 0, ~0ull);
    return one_of(info->value, value) != 0;
}

// Whether a table has the key that is the first `length` bytes of `key`, with an entry that takes
// `value`: a key two layers declare (macOS's engine=) takes what either takes.
static int known(DebugOptionTables tables, const char *key, size_t length, const char *value) {
    for (; tables && *tables; ++tables)
        for (const DebugOptionInfo *info = *tables; info->key; ++info)
            if (strlen(info->key) == length && !memcmp(info->key, key, length) && takes(info, value)) return 1;
    return 0;
}

const char *debug_options_set(const char *const *settings, size_t count, DebugOptionTables tables) {
    for (size_t i = 0; i < count; ++i) {
        const char *equals = strchr(settings[i], '=');
        size_t length = equals ? (size_t)(equals - settings[i]) : strlen(settings[i]);
        if (!known(tables, settings[i], length, equals ? equals + 1 : NULL)) return settings[i];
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
