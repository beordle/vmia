#include "unwind.h"

#include <stdlib.h>
#include <string.h>

// What is left of some bytes, and where they lie. A read past the end sets `bad` and gives 0.
typedef struct Cursor {
    const unsigned char *at, *end;
    uint64_t address; // of `at`
    int bad;
} Cursor;

static uint64_t fixed(Cursor *c, unsigned bytes) {
    uint64_t v = 0;
    if ((size_t)(c->end - c->at) < bytes) return c->bad = 1, 0;
    for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)c->at[i] << (8 * i);
    c->at += bytes, c->address += bytes;
    return v;
}

static void leb(Cursor *c) { // skipped: none is of use here but for its length
    while (!c->bad && (fixed(c, 1) & 0x80)) continue;
}

static uint64_t uleb(Cursor *c) {
    uint64_t v = 0;
    for (unsigned shift = 0;; shift += 7) {
        uint64_t b = fixed(c, 1);
        if (shift < 64) v |= (b & 0x7f) << shift;
        if (c->bad || !(b & 0x80)) return v;
    }
}

// A value in the encoding `how` (DW_EH_PE_*): its format, and unless `plain` what it is relative to.
static uint64_t encoded(Cursor *c, uint8_t how, uint64_t header, int plain) {
    uint64_t here = c->address, v;
    switch (how & 0x0f) {
    case 0x00: case 0x04: case 0x0c: v = fixed(c, 8); break;
    case 0x02: v = fixed(c, 2); break;
    case 0x03: v = fixed(c, 4); break;
    case 0x0a: v = (uint64_t)(int64_t)(int16_t)fixed(c, 2); break;
    case 0x0b: v = (uint64_t)(int64_t)(int32_t)fixed(c, 4); break;
    default: return c->bad = 1, 0;
    }
    if (plain) return v;
    switch (how & 0x70) {
    case 0x00: return v;
    case 0x10: return v + here;
    case 0x30: return v + header;
    default: return c->bad = 1, 0;
    }
}

// The bytes at `address`, to the end of them all.
static Cursor from(const unsigned char *bytes, size_t size, uint64_t address, uint64_t at) {
    Cursor c = {bytes, bytes + size, address, 0};
    if (at < address || at - address > size) c.bad = 1;
    else c.at += at - address, c.address = at;
    return c;
}

// The length of the entry at c, which then ends with it; 0: the last, or none that can be read.
static uint64_t entry(Cursor *c) {
    uint64_t length = fixed(c, 4);
    if (length == 0xffffffff) length = fixed(c, 8);
    if (c->bad || length > (uint64_t)(c->end - c->at)) return 0;
    c->end = c->at + length;
    return length;
}

// How the entries that name the common entry at `at` encode addresses, or -1.
static int address_encoding(const unsigned char *bytes, size_t size, uint64_t address, uint64_t at, uint64_t header) {
    Cursor c = from(bytes, size, address, at);
    if (c.bad || !entry(&c) || fixed(&c, 4) != 0) return -1;
    uint64_t version = fixed(&c, 1);
    const char *kind = (const char *)c.at;
    size_t n = strnlen(kind, (size_t)(c.end - c.at));
    if (c.bad || n == (size_t)(c.end - c.at) || (version != 1 && version != 3)) return -1;
    c.at += n + 1, c.address += n + 1;
    leb(&c), leb(&c); // the alignment factors
    if (version == 1) fixed(&c, 1);
    else leb(&c);
    if (kind[0] != 'z') return kind[0] || c.bad ? -1 : 0;
    uleb(&c);
    for (size_t i = 1; i < n && !c.bad; ++i) {
        if (kind[i] == 'R') {
            uint64_t how = fixed(&c, 1);
            return c.bad ? -1 : (int)how;
        }
        if (kind[i] == 'L') fixed(&c, 1);
        else if (kind[i] == 'P') encoded(&c, (uint8_t)fixed(&c, 1), header, 1);
        else if (kind[i] != 'S' && kind[i] != 'B') return -1;
    }
    return c.bad ? -1 : 0;
}

static int by_start(const void *a, const void *b) {
    const RcRange *x = a, *y = b;
    if (x->from != y->from) return x->from < y->from ? -1 : 1;
    return x->to < y->to ? 1 : x->to > y->to ? -1 : 0; // the longest first
}

int rc_unwind_extents(const unsigned char *bytes, size_t size, uint64_t address, uint64_t header, RcRange **out, size_t *n) {
    size_t cap = 0;
    *out = NULL, *n = 0;
    Cursor c = from(bytes, size, address, header);
    if (c.bad || fixed(&c, 1) != 1) return 0;
    uint8_t how = (uint8_t)fixed(&c, 1);
    fixed(&c, 2);
    c = from(bytes, size, address, encoded(&c, how, header, 0));
    uint64_t common = 0;
    int how_common = -1;
    while (!c.bad) {
        Cursor e = c;
        if (!entry(&e)) break;
        c.address += (uint64_t)(e.end - c.at), c.at = e.end;
        uint64_t id_at = e.address, id = fixed(&e, 4);
        if (e.bad || !id) continue; // a common entry
        if (how_common < 0 || common != id_at - id) common = id_at - id, how_common = address_encoding(bytes, size, address, common, header);
        if (how_common < 0) continue;
        uint64_t start = encoded(&e, (uint8_t)how_common, header, 0), length = encoded(&e, (uint8_t)how_common, header, 1);
        if (e.bad || !start || !length || start + length < start) continue;
        if (*n == cap) {
            cap = cap ? cap * 2 : 256;
            RcRange *p = realloc(*out, cap * sizeof *p);
            if (!p) return free(*out), *out = NULL, *n = 0, -1;
            *out = p;
        }
        (*out)[(*n)++] = (RcRange){start, start + length};
    }
    if (*n) qsort(*out, *n, sizeof **out, by_start);
    size_t kept = 0;
    for (size_t i = 0; i < *n; ++i)
        if (!kept || (*out)[kept - 1].from != (*out)[i].from) (*out)[kept++] = (*out)[i];
    *n = kept;
    return 0;
}
