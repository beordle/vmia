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

// A name of a value (debug_options.h) is upper-case letters, digits and '_'.
static int name_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// Whether `value` is all of `pattern`, one sequence without '[', ']' or '|': each of its other
// characters as written, each NAME a value of that NAME, a number up to the next ':' or the
// end, a text (FILE, PATH, DIR) the rest.
static int sequence(const char *pattern, const char *value) {
    while (*pattern) {
        if (!(*pattern >= 'A' && *pattern <= 'Z')) {
            if (*pattern++ != *value++) return 0;
            continue;
        }
        const char *name = pattern;
        while (name_char(*pattern)) ++pattern;
        size_t length = (size_t)(pattern - name);
        if ((length == 4 && !memcmp(name, "FILE", 4)) || (length == 4 && !memcmp(name, "PATH", 4)) ||
            (length == 3 && !memcmp(name, "DIR", 3)))
            return !*pattern && *value; // a text is the last of its value
        const char *colon = strchr(value, ':');
        size_t size = colon ? (size_t)(colon - value) : strlen(value);
        char digits[32];
        if (!size || size >= sizeof(digits)) return 0; // longer than any number of 64 bits
        memcpy(digits, value, size);
        digits[size] = 0;
        int taken = length == 4 && !memcmp(name, "PORT", 4)    ? number(digits, 0, 1, 65535)
                    : length == 5 && !memcmp(name, "BYTES", 5) ? number(digits, 1, 0, ~0ull)
                                                               : number(digits, 0, 0, ~0ull);
        if (!taken) return 0;
        value += size;
    }
    return !*value;
}

// The ']' that closes the '[' at `open`, or NULL.
static const char *closing(const char *open) {
    int depth = 0;
    for (const char *c = open; *c; ++c)
        if (*c == '[') ++depth;
        else if (*c == ']' && !--depth) return c;
    return NULL;
}

enum { PATTERN_MAX = 128 }; // longer than any descriptor of a table

// Whether `value` is one of the sequences that `done` (the first `used` bytes, without brackets)
// followed by `rest` (one alternative, which may have brackets) stands for: a bracket's contents
// there or not.
static int expands(char *done, size_t used, const char *rest, const char *value) {
    const char *open = strchr(rest, '[');
    size_t plain = open ? (size_t)(open - rest) : strlen(rest);
    if (used + plain >= PATTERN_MAX) return 0;
    memcpy(done + used, rest, plain);
    used += plain;
    if (!open) {
        done[used] = 0;
        return sequence(done, value);
    }
    const char *close = closing(open);
    if (!close) return 0;
    char with[PATTERN_MAX]; // the contents, then what follows the bracket
    size_t inside = (size_t)(close - open - 1), after = strlen(close + 1);
    if (inside + after >= sizeof(with)) return 0;
    memcpy(with, open + 1, inside);
    memcpy(with + inside, close + 1, after + 1);
    return expands(done, used, with, value) || expands(done, used, close + 1, value);
}

// Whether `value` is what `descriptor` describes (debug_options.h): one of its alternatives.
static int describes(const char *descriptor, const char *value) {
    for (const char *alternative = descriptor;;) {
        const char *bar = alternative;
        for (int depth = 0; *bar && (*bar != '|' || depth); ++bar) depth += *bar == '[' ? 1 : *bar == ']' ? -1 : 0;
        size_t size = (size_t)(bar - alternative);
        char one[PATTERN_MAX], done[PATTERN_MAX];
        if (size < sizeof(one)) {
            memcpy(one, alternative, size);
            one[size] = 0;
            if (expands(done, 0, one, value)) return 1;
        }
        if (!*bar) return 0;
        alternative = bar + 1;
    }
}

// Whether `info` takes `value` (NULL: none), as its `value` says (debug_options.h).
static int takes(const DebugOptionInfo *info, const char *value) {
    if (!info->value) return !value;
    if (!value) return describes(info->value, ""); // "[N]": the value may be left out
    return *value && describes(info->value, value);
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
