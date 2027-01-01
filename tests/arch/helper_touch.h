#ifndef VMIA_TESTS_ARCH_HELPER_TOUCH_H
#define VMIA_TESTS_ARCH_HELPER_TOUCH_H

// Whether one call of a helper touched only what it says it touches (IrHelper.touch for these
// arguments, else IrHelper.reads and IrHelper.writes): the call runs on `state`, and once more on
// a copy in which every byte of `registers` (spans, 0 ends them) that it says it does not read is
// another. It may have changed nothing outside what it says it writes, the two runs must give the
// same value, and a byte it says it writes is the same after both, or left alone by both (it says
// what it may write). NULL when so, else what was wrong; `at` is then the byte. A helper that says
// nothing of its reads or of its writes just runs. `room`: two states.

#include "arch/ir/ir.h"

#include <stddef.h>
#include <string.h>

static inline int helper_touch_said(const uint64_t *spans, size_t at) {
    for (; *spans; ++spans)
        if (at >= ir_state_span_offset(*spans) && at < (size_t)ir_state_span_offset(*spans) + ir_state_span_bytes(*spans)) return 1;
    return 0;
}

static inline const char *helper_touch_check(const IrHelper *h, uint64_t a, uint64_t b, uint64_t c, unsigned char *state, size_t bytes,
                                             const uint64_t *registers, unsigned char *room, uint64_t *value, size_t *at) {
    IrHelperTouch t = {0};
    const uint64_t *reads = h->reads, *writes = h->writes;
    if (h->touch && h->touch(a, b, c, &t)) reads = t.reads, writes = t.writes;
    if (!reads || !writes) return *value = h->fn(state, a, b, c), NULL;
    unsigned char *before = room, *other = room + bytes;
    memcpy(before, state, bytes);
    memcpy(other, state, bytes);
    for (size_t i = 0; i < bytes; ++i)
        if (helper_touch_said(registers, i) && !helper_touch_said(reads, i)) other[i] ^= 0x5a;
    *value = h->fn(state, a, b, c);
    uint64_t value2 = h->fn(other, a, b, c);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char was = before[i], other_was = helper_touch_said(registers, i) && !helper_touch_said(reads, i) ? was ^ 0x5a : was;
        *at = i;
        if (!helper_touch_said(writes, i)) {
            if (state[i] != was || other[i] != other_was) return "writes what it does not say it writes";
        } else if (state[i] != other[i] && !(state[i] == was && other[i] == other_was)) {
            return "what it writes depends on what it does not say it reads";
        }
    }
    if (*value != value2) return "its value depends on what it does not say it reads";
    if (!t.exact) return NULL;
    // The same of what it says it needs: with every other byte of the registers another, it makes the
    // same bytes and value, and leaves each other byte as it was in that run.
    const uint64_t makes[2] = {t.makes, 0};
    unsigned char *after = other;
    memcpy(after, before, bytes);
    for (size_t i = 0; i < bytes; ++i)
        if (helper_touch_said(registers, i) && !helper_touch_said(t.needs, i)) after[i] ^= 0x5a;
    value2 = h->fn(after, a, b, c);
    for (size_t i = 0; i < bytes; ++i) {
        unsigned char was = helper_touch_said(registers, i) && !helper_touch_said(t.needs, i) ? before[i] ^ 0x5a : before[i];
        *at = i;
        if (helper_touch_said(makes, i) ? after[i] != state[i] : after[i] != was && !(helper_touch_said(t.needs, i) && after[i] == state[i]))
            return helper_touch_said(makes, i) ? "what it makes depends on what it does not say it needs" : "changes what it says it leaves";
    }
    return *value != value2 ? "its value depends on what it does not say it needs" : NULL;
}

#endif
