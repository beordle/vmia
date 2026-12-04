#ifndef VMIA_TESTS_CORE_CHECK_H
#define VMIA_TESTS_CORE_CHECK_H

// Minimal assertions for tests/core. A failed CHECK prints where and what, then the test
// continues so one run reports every failure. main() returns check_result().

#include <inttypes.h>
#include <stdio.h>

static int check_failures;

#define CHECK(expr)                                                                   \
    do {                                                                              \
        if (!(expr)) {                                                                \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #expr);  \
            ++check_failures;                                                         \
        }                                                                             \
    } while (0)

// Compares two integers (any width, signed or not) and prints both values on failure.
#define CHECK_EQ(actual, expected)                                                    \
    do {                                                                              \
        int64_t check_a_ = (int64_t)(actual), check_e_ = (int64_t)(expected);         \
        if (check_a_ != check_e_) {                                                   \
            fprintf(stderr, "%s:%d: %s == %" PRId64 ", expected %s == %" PRId64 "\n", \
                    __FILE__, __LINE__, #actual, check_a_, #expected, check_e_);      \
            ++check_failures;                                                         \
        }                                                                             \
    } while (0)

static inline int check_result(void) {
    if (check_failures) fprintf(stderr, "%d check(s) failed\n", check_failures);
    return check_failures != 0;
}

#endif
