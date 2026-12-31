// Reading JSON (json.h).

#include "core/util/json.h"

#include <ctype.h>
#include <string.h>

const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

const char *json_read_string(const char *p, char *out, size_t cap) {
    p = json_skip_ws(p);
    if (*p != '"') return NULL;
    ++p;
    size_t o = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        if (out && o + 1 < cap) out[o++] = c;
    }
    if (*p != '"') return NULL;
    if (out && cap) out[o] = 0;
    return p + 1;
}

const char *json_skip_value(const char *p) {
    p = json_skip_ws(p);
    if (*p == '"') return json_read_string(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        char open = *p++, close = open == '{' ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = json_read_string(p, NULL, 0);
                if (!p) return NULL;
                continue;
            }
            if (*p == open) ++depth;
            else if (*p == close) --depth;
            ++p;
        }
        return depth == 0 ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) ++p;
    return p;
}

const char *json_obj_find(const char *obj, const char *want) {
    const char *p = json_skip_ws(obj);
    if (*p != '{') return NULL;
    ++p;
    char key[128];
    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') return NULL;
        p = json_read_string(p, key, sizeof(key));
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        p = json_skip_ws(p + 1);
        if (!strcmp(key, want)) return p;
        p = json_skip_value(p);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return NULL;
}

int json_obj_string(const char *obj, const char *want, char *out, size_t cap) {
    const char *v = json_obj_find(obj, want);
    return v && json_read_string(v, out, cap) ? 0 : -1;
}

int json_obj_uint(const char *obj, const char *want, uint64_t *out) {
    const char *p = json_obj_find(obj, want);
    if (!p) return -1;
    const int quoted = *p == '"';
    p += quoted;
    uint64_t value = 0;
    const char *first = p;
    for (; *p >= '0' && *p <= '9'; ++p) {
        const uint64_t digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10) return -1;
        value = value * 10 + digit;
    }
    if (p == first || (quoted ? *p != '"' : *p == '.' || *p == 'e' || *p == 'E')) return -1;
    *out = value;
    return 0;
}

const char *json_array_next(const char *array, const char *previous) {
    const char *p = previous ? json_skip_value(previous) : json_skip_ws(array);
    if (!p || (!previous && *p != '[')) return NULL;
    if (!previous) ++p;
    p = json_skip_ws(p);
    if (previous && *p != ',') return NULL;
    if (previous) p = json_skip_ws(p + 1);
    return *p && *p != ']' ? p : NULL;
}
