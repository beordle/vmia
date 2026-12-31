#ifndef ELF_RUNTIME_CORE_UTIL_JSON_H
#define ELF_RUNTIME_CORE_UTIL_JSON_H

// Reading values out of a JSON text that ends in a NUL, without a tree of it: for the small answers of
// registries and stores. It does not check the text: what it makes of one that is not JSON is some value
// of it or none, never a byte past its end. A "\\u" escape is not decoded.
//
// A value is where its text begins.

#include <stddef.h>
#include <stdint.h>

const char *json_skip_ws(const char *p);
// The string at `p` into `out` (cut to fit; NULL: nowhere): what follows it, or NULL when there is none.
const char *json_read_string(const char *p, char *out, size_t cap);
// What follows the value at `p`, or NULL.
const char *json_skip_value(const char *p);

// The value of key `want` of the object at `obj`, or NULL.
const char *json_obj_find(const char *obj, const char *want);
// The same as a string, or as a number to 2^64 - 1, written as one or as a string of its digits (which every
// reader of JSON keeps whole). 0, or -1 when it is not one.
int json_obj_string(const char *obj, const char *want, char *out, size_t cap);
int json_obj_uint(const char *obj, const char *want, uint64_t *out);

// The value after `previous` in the array at `array` (NULL: its first), or NULL at its end.
const char *json_array_next(const char *array, const char *previous);

#endif
