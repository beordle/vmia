// Values read out of a JSON text (core/util/json.h), and what becomes of texts that are none: every
// prefix and many mutations of one, in memory that ends where they do (AddressSanitizer sees a byte past it).

#include "core/util/json.h"
#include "check.h"

#include <stdlib.h>
#include <string.h>

static const char text[] = " {\"a\" : \"x\\\"y\\n\", \"n\":18446744073709551615, \"s\":\"42\",\"big\":\"18446744073709551616\","
                           "\"f\":1.5, \"list\": [ {\"i\":1} , [2,\"]\"], \"}\", 4 ], \"none\":[ ], \"last\":true}";

static void test_values(void) {
    char out[8];
    uint64_t n = 0;
    CHECK(!json_obj_string(text, "a", out, sizeof(out)) && !strcmp(out, "x\"y\n"));
    CHECK(!json_obj_string(text, "a", out, 3) && !strcmp(out, "x\""));
    CHECK(!json_obj_uint(text, "n", &n) && n == UINT64_MAX);
    CHECK(!json_obj_uint(text, "s", &n) && n == 42);
    CHECK(json_obj_uint(text, "big", &n) && json_obj_uint(text, "f", &n) && json_obj_uint(text, "a", &n));
    CHECK(json_obj_uint(text, "last", &n) && json_obj_uint(text, "no", &n) && json_obj_string(text, "n", out, sizeof(out)));
    CHECK(!json_obj_find(text, "i"));
    const char *list = json_obj_find(text, "list"), *at = json_array_next(list, NULL);
    CHECK(at && !json_obj_uint(at, "i", &n) && n == 1);
    at = json_array_next(list, at);
    CHECK(at && *at == '[');
    at = json_array_next(list, at);
    CHECK(at && !strncmp(at, "\"}\"", 3));
    at = json_array_next(list, at);
    CHECK(at && *at == '4' && !json_array_next(list, at));
    CHECK(!json_array_next(json_obj_find(text, "none"), NULL) && !json_array_next(text, NULL));
}

static void read_all(const char *some, size_t size) {
    char *copy = malloc(size + 1), out[8];
    CHECK(copy != NULL);
    memcpy(copy, some, size);
    copy[size] = 0;
    static const char *const keys[] = {"a", "n", "list", "none", "last", "no"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        uint64_t n;
        (void)json_obj_string(copy, keys[i], out, sizeof(out));
        (void)json_obj_uint(copy, keys[i], &n);
        const char *list = json_obj_find(copy, keys[i]);
        size_t count = 0;
        for (const char *at = NULL; list && (at = json_array_next(list, at));) CHECK(++count <= size);
    }
    free(copy);
}

static void test_not_json(void) {
    for (size_t size = 0; size < sizeof(text); ++size) read_all(text, size);
    char changed[sizeof(text)];
    static const char bytes[] = "\"\\{}[],: 0a";
    for (size_t at = 0; at + 1 < sizeof(text); ++at)
        for (size_t i = 0; i + 1 < sizeof(bytes); ++i) {
            memcpy(changed, text, sizeof(text));
            changed[at] = bytes[i];
            read_all(changed, sizeof(text) - 1);
        }
}

int main(void) {
    test_values();
    test_not_json();
    return check_result();
}
