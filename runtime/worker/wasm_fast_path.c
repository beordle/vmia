// Architecture-agnostic host fast paths for Wasm workers (wasm_fast_path.h).

#include "wasm_fast_path.h"

#include <string.h>

static inline int is_lazy(const int *lazy_pending) { return lazy_pending && *lazy_pending; }

static const GuestRegion *near_region(WasmMuslMemory mem, unsigned slot, uint64_t src) {
    const GuestMemory *mm = mem.mm;
    const GuestRegion *r = &mm->stack;
    if (src - r->start.value >= r->size) {
        if (!guest_memory_region_near(mm, src, &mem.hints[slot])) return 0;
        r = guest_region_at(mm, mem.hints[slot]);
    }
    return r;
}

// One readable guest page at most. Do not fetch the next page just to decide
// whether a string ends here. Return to musl if the prefix is insufficient.
static size_t read_prefix(WasmMuslMemory mem, unsigned slot, uint64_t src, size_t limit,
                          const unsigned char **bytes) {
    const GuestMemory *mm = mem.mm;
    size_t n = 4096 - (src & 4095);
    if (n > limit) n = limit;
    uintptr_t host = wasm_direct_span(mm, src, (unsigned)n, GUEST_WINDOW_PAGE_READ);
    if (host && !is_lazy(mem.pending)) {
        *bytes = (const unsigned char *)host;
        return n;
    }
    const GuestRegion *r = near_region(mem, slot, src);
    if (!r || !(r->permissions & GUEST_READ)) return 0;
    uint64_t available = r->size - (src - r->start.value);
    if (n > available) n = (size_t)available;
    n = guest_memory_piece(mm, src, n);
    if (!n || guest_memory_ready(mm, src, n) || is_lazy(mem.pending)) return 0;
    *bytes = guest_memory_data(mm, src);
    return n;
}

// The hint only selects a candidate. Recheck bounds and permissions even
// after a hit. Cross-region ranges use the ordinary full mapping walk.
static int memory_range(WasmMuslMemory mem, unsigned slot, uint64_t addr, size_t n, unsigned access) {
    const GuestRegion *r = near_region(mem, slot, addr);
    if (!r || (r->permissions & access) != access) return 0;
    if (n > r->size - (addr - r->start.value))
        return guest_memory_prefix(mem.mm, (GuestAddress){addr}, n, access) == n &&
               !guest_memory_ready(mem.mm, addr, n) && !is_lazy(mem.pending);
    if (guest_memory_ready(mem.mm, addr, n) || is_lazy(mem.pending)) return 0;
    return !(access & GUEST_WRITE) || !guest_memory_own(mem.mm, addr, n);
}

int wasm_native_intrinsic_eval(const GuestMemory *mm, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                               size_t wchar_bytes, const int *lazy_pending, uint64_t *ret_out) {
    size_t hints[2] = {0};
    return wasm_memory_eval((WasmMuslMemory){mm, lazy_pending, hints}, kind, a0, a1, a2, wchar_bytes, ret_out);
}

int wasm_memory_eval(WasmMuslMemory mem, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                     size_t wchar_bytes, uint64_t *ret_out) {
    const GuestMemory *mm = mem.mm;
    const int *lazy_pending = mem.pending;
    if (!mm || is_lazy(lazy_pending)) return 0;
    uint64_t ret_val = a0;
    switch (kind) {
    case IR_NATIVE_MEMCPY:
    case IR_NATIVE_MEMMOVE: {
        uint64_t dst = a0, src = a1, n = a2;
        if (n > (UINT64_C(64) << 20)) return 0;
        if (n && dst != src) {
            // Resolve both ends without a page-in or COW between translations.
            uintptr_t to = wasm_direct_span(mm, dst, (unsigned)n, GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
            uintptr_t from = wasm_direct_span(mm, src, (unsigned)n, GUEST_WINDOW_PAGE_READ);
            if (to && from) {
                memmove((void *)to, (const void *)from, (size_t)n);
                *ret_out = dst;
                return 1;
            }
            if (!memory_range(mem, 0, dst, (size_t)n, GUEST_READ | GUEST_WRITE) ||
                !memory_range(mem, 1, src, (size_t)n, GUEST_READ)) return 0;
            if (dst < src || dst >= src + n) {
                for (size_t done = 0; done < (size_t)n;) {
                    size_t pd = guest_memory_piece(mm, dst + done, (size_t)n - done);
                    size_t ps = guest_memory_piece(mm, src + done, (size_t)n - done);
                    size_t chunk = pd < ps ? pd : ps;
                    if (!chunk) return 0;
                    memmove(guest_memory_data(mm, dst + done), guest_memory_data(mm, src + done), chunk);
                    done += chunk;
                }
            } else {
                for (size_t rem = (size_t)n; rem > 0;) {
                    size_t off_d = (size_t)((dst + rem - 1) & 0xfffu) + 1;
                    size_t off_s = (size_t)((src + rem - 1) & 0xfffu) + 1;
                    size_t step = off_d < off_s ? off_d : off_s;
                    if (step > rem) step = rem;
                    size_t at = rem - step;
                    size_t pd = guest_memory_piece(mm, dst + at, step);
                    size_t ps = guest_memory_piece(mm, src + at, step);
                    if (pd < step || ps < step) return 0;
                    memmove(guest_memory_data(mm, dst + at), guest_memory_data(mm, src + at), step);
                    rem = at;
                }
            }
        }
        ret_val = dst;
        break;
    }
    case IR_NATIVE_MEMSET: {
        uint64_t dst = a0, n = a2;
        int ch = (int)(a1 & 0xffu);
        if (n > (UINT64_C(64) << 20)) return 0;
        if (n) {
            if (!memory_range(mem, 0, dst, (size_t)n, GUEST_READ | GUEST_WRITE)) return 0;
            for (size_t done = 0; done < (size_t)n;) {
                size_t chunk = guest_memory_piece(mm, dst + done, (size_t)n - done);
                if (!chunk) return 0;
                memset(guest_memory_data(mm, dst + done), ch, chunk);
                done += chunk;
            }
        }
        ret_val = dst;
        break;
    }
    case IR_NATIVE_MEMCMP: {
        uint64_t p1 = a0, p2 = a1, n = a2;
        if (n > (UINT64_C(64) << 20)) return 0;
        int diff = 0;
        if (n && p1 != p2) {
            if (!memory_range(mem, 0, p1, (size_t)n, GUEST_READ) ||
                !memory_range(mem, 1, p2, (size_t)n, GUEST_READ)) return 0;
            for (size_t done = 0; done < (size_t)n;) {
                size_t l1 = guest_memory_piece(mm, p1 + done, (size_t)n - done);
                size_t l2 = guest_memory_piece(mm, p2 + done, (size_t)n - done);
                size_t chunk = l1 < l2 ? l1 : l2;
                if (!chunk) return 0;
                diff = memcmp(guest_memory_data(mm, p1 + done), guest_memory_data(mm, p2 + done), chunk);
                if (diff) break;
                done += chunk;
            }
        }
        ret_val = (uint64_t)(int64_t)diff;
        break;
    }
    case IR_NATIVE_STRLEN: {
        uint64_t p = a0;
        size_t len = 0;
        int found = 0;
        while (len < (16u << 20)) {
            const unsigned char *h;
            size_t avail = read_prefix(mem, 0, p + len, 65536, &h);
            if (!avail) return 0;
            const unsigned char *nul = memchr(h, 0, avail);
            if (nul) {
                len += (size_t)(nul - h);
                found = 1;
                break;
            }
            len += avail;
        }
        if (!found) return 0;
        ret_val = len;
        break;
    }
    case IR_NATIVE_WCSLEN: {
        uint64_t p = a0;
        size_t elem = wchar_bytes == 2u ? 2u : 4u;
        if (p & (elem - 1)) return 0;
        size_t chars = 0;
        int found = 0;
        while (chars < (4u << 20)) {
            const unsigned char *h;
            size_t avail = read_prefix(mem, 0, p + chars * elem, 65536, &h);
            if (avail < elem) return 0;
            size_t count = avail / elem;
            if (elem == 2u) {
                for (size_t i = 0; i < count; ++i) {
                    if (h[2 * i] == 0 && h[2 * i + 1] == 0) {
                        chars += i;
                        found = 1;
                        break;
                    }
                }
            } else {
                for (size_t i = 0; i < count; ++i) {
                    if ((h[4 * i] | h[4 * i + 1] | h[4 * i + 2] | h[4 * i + 3]) == 0) {
                        chars += i;
                        found = 1;
                        break;
                    }
                }
            }
            if (found) break;
            chars += count;
        }
        if (!found) return 0;
        ret_val = chars;
        break;
    }
    case IR_NATIVE_MEMCHR: {
        uint64_t p = a0, n = a2;
        int ch = (int)(a1 & 0xffu);
        if (n > (UINT64_C(64) << 20)) return 0;
        ret_val = 0;
        for (size_t done = 0; done < (size_t)n;) {
            const unsigned char *h;
            size_t avail = read_prefix(mem, 0, p + done, (size_t)n - done, &h);
            if (!avail) return 0;
            const unsigned char *hit = memchr(h, ch, avail);
            if (hit) {
                ret_val = p + done + (size_t)(hit - h);
                break;
            }
            done += avail;
        }
        break;
    }
    case IR_NATIVE_STRCMP: {
        uint64_t p1 = a0, p2 = a1;
        int diff = 0;
        if (p1 != p2) {
            size_t done = 0;
            int ended = 0;
            while (done < (16u << 20)) {
                size_t l1 = guest_memory_piece_prefix(mm, (GuestAddress){p1 + done}, 65536, GUEST_READ);
                size_t l2 = guest_memory_piece_prefix(mm, (GuestAddress){p2 + done}, 65536, GUEST_READ);
                size_t chunk = l1 < l2 ? l1 : l2;
                if (!chunk || guest_memory_ready(mm, p1 + done, chunk) ||
                    guest_memory_ready(mm, p2 + done, chunk) || is_lazy(lazy_pending)) return 0;
                const unsigned char *h1 = guest_memory_data(mm, p1 + done);
                const unsigned char *h2 = guest_memory_data(mm, p2 + done);
                for (size_t i = 0; i < chunk; ++i) {
                    if (h1[i] != h2[i] || h1[i] == 0) {
                        diff = (int)h1[i] - (int)h2[i];
                        ended = 1;
                        break;
                    }
                }
                if (ended) break;
                done += chunk;
            }
            if (!ended) return 0;
        }
        ret_val = (uint64_t)(int64_t)diff;
        break;
    }
    default: return 0;
    }
    *ret_out = ret_val;
    return 1;
}

static int space_byte(unsigned ch) { return ch == ' ' || ch - '\t' < 5u; }

// Decimal subset for the C locale. Keeping both sides of the fraction below
// 10^18 leaves room for normalization and doubling the remainder in uint64_t.
// The binary exponent is in [-60,59], so no nonzero result needs range handling.
static int digit(unsigned char c) { return c >= '0' && c <= '9'; }

int wasm_decimal(const unsigned char *s, size_t n, int single, WasmNumber *out) {
    size_t i = 0;
    while (i < n && space_byte(s[i])) ++i;
    int neg = i < n && s[i] == '-';
    if (neg || (i < n && s[i] == '+')) ++i;
    uint64_t num = 0, den = 1;
    int dot = 0, digits = 0, scale = 0;
    while (i < n) {
        if (digit(s[i])) {
            if (++digits > 18) return 0;
            num = num * 10 + s[i] - '0';
            scale -= dot;
        } else if (!dot && s[i] == '.') {
            dot = 1;
        } else break;
        ++i;
    }
    if (!digits || i == n || s[i] == 'x' || s[i] == 'X') return 0;
    if (s[i] == 'e' || s[i] == 'E') {
        ++i;
        int minus = i < n && s[i] == '-';
        if (minus || (i < n && s[i] == '+')) ++i;
        if (i == n || !digit(s[i])) return 0;
        int exp = 0;
        while (i < n && digit(s[i])) {
            exp = 10 * exp + s[i++] - '0';
            if (exp > 36) return 0;
        }
        scale += minus ? -exp : exp;
    }
    if (i == n || scale < -18 || scale + digits > 18) return 0;
    for (; scale < 0; ++scale) den *= 10;
    for (; scale > 0; --scale) num *= 10;

    uint64_t bits = (uint64_t)neg << (single ? 31 : 63);
    if (num) {
        int exponent = 0, fraction = single ? 23 : 52;
        while (num < den) num <<= 1, --exponent;
        while (num >= 2 * den) den <<= 1, ++exponent;
        uint64_t significand = 1;
        num -= den;
        for (int k = 0; k < fraction; ++k) {
            num <<= 1;
            significand <<= 1;
            if (num >= den) num -= den, ++significand;
        }
        // Round once, ties to even. A carry into the exponent is intentional.
        if (2 * num > den || (2 * num == den && (significand & 1))) ++significand;
        bits |= ((uint64_t)(exponent + (single ? 126 : 1022)) << fraction) + significand;
    }
    *out = (WasmNumber){.bits = bits, .used = i, .inexact = num != 0};
    return 1;
}

static unsigned digit_value(unsigned char c) {
    if (digit(c)) return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'z' ? c - 'a' + 10u : 36u;
}

int wasm_musl_number(WasmMuslMemory mem, WasmMuslFn fn, uint64_t src, unsigned base, WasmNumber *out) {
    const unsigned char *s;
    size_t n = read_prefix(mem, 0, src, 96, &s);
    if (!n) return 0;
    if (fn == MUSL_STRTOF || fn == MUSL_STRTOD) return wasm_decimal(s, n, fn == MUSL_STRTOF, out);
    if (base == 1 || base > 36) return 0;
    size_t i = 0;
    while (i < n && space_byte(s[i])) ++i;
    int neg = i < n && s[i] == '-';
    if (neg || (i < n && s[i] == '+')) ++i;
    if (i == n) return 0;
    if (s[i] == '0' && i + 1 < n) {
        unsigned char next = s[i + 1] | 32;
        if ((!base || base == 2) && next == 'b') return 0; // version-dependent prefix
        if ((!base || base == 16) && next == 'x') base = 16, i += 2;
    }
    if (!base) base = s[i] == '0' ? 8 : 10;
    uint64_t limit = fn == MUSL_STRTOUL ? UINT64_MAX : (uint64_t)INT64_MAX + neg;
    uint64_t value = 0, cutoff = limit / base;
    size_t start = i;
    for (; i < n; ++i) {
        unsigned d = digit_value(s[i]);
        if (d >= base) break;
        if (value > cutoff || (value == cutoff && d > limit % base)) return 0;
        value = value * base + d;
    }
    if (i == start || i == n) return 0; // no conversion, incomplete prefix or missing delimiter
    *out = (WasmNumber){.bits = neg ? 0 - value : value, .used = i};
    return 1;
}

int wasm_musl_string(WasmMuslMemory mem, WasmMuslFn fn, uint64_t a, uint64_t b, uint64_t n, uint64_t *out) {
    if (fn == MUSL_STRNCMP && !n) {
        *out = 0;
        return 1;
    }
    const unsigned char *x, *y;
    size_t limit = fn == MUSL_STRNCMP && n < 4096 ? (size_t)n : 4096;
    size_t len = read_prefix(mem, 0, a, limit, &x);
    if (!len) return 0;
    if (fn == MUSL_STRCHR) {
        for (size_t i = 0; i < len; ++i) {
            if (x[i] == (unsigned char)b || !x[i]) {
                *out = x[i] == (unsigned char)b ? a + i : 0;
                return 1;
            }
        }
        return 0;
    }
    size_t len2 = read_prefix(mem, 1, b, len, &y);
    for (size_t i = 0; i < len2; ++i) {
        if (x[i] != y[i] || !x[i]) {
            *out = (uint32_t)((int)x[i] - (int)y[i]);
            return 1;
        }
    }
    if (fn != MUSL_STRNCMP || len2 != n) return 0;
    *out = 0;
    return 1;
}

// Only operate under the caller's default MXCSR. For normal |x| < 2^-27,
// sin(x) rounds to x and cos(x) to 1. Both are inexact for nonzero x.
int wasm_musl_math(WasmMuslFn fn, uint64_t bits, uint64_t *out, int *inexact) {
    uint64_t abs = bits & INT64_MAX;
    unsigned exp = (unsigned)(abs >> 52);
    if (abs && (!exp || exp == 2047)) return 0;
    if (fn == MUSL_SIN || fn == MUSL_COS) {
        if (exp >= 1023 - 27) return 0;
        *out = fn == MUSL_SIN ? bits : UINT64_C(0x3ff0000000000000);
        *inexact = abs != 0;
        return 1;
    }
    if (fn != MUSL_SQRT) return 0;
    if (!abs) {
        *out = bits; // preserve negative zero
        *inexact = 0;
        return 1;
    }
    if (bits != abs) return 0;
    double x;
    memcpy(&x, &bits, 8);
    double y = __builtin_sqrt(x);
    memcpy(out, &y, 8);
    // A rounded root is exact iff its square is representable in binary64.
    // Strip powers of two so the squared significand is odd. If it fits
    // in 53 bits, multiplying back is exact and must reproduce the input.
    uint64_t m = (*out & ((UINT64_C(1) << 52) - 1)) | (UINT64_C(1) << 52);
    m >>= __builtin_ctzll(m);
    *inexact = m >= (UINT64_C(1) << 27) || m * m >= (UINT64_C(1) << 53) || y * y != x;
    return 1;
}

// Restricted formatting for SysV AMD64's three remaining integer argument
// registers. Never forward guest text as a host format. Stage the entire result
// before touching guest memory, including when the caller requests truncation.
int wasm_musl_format(WasmMuslMemory mem, uint64_t fmt, const uint64_t args[3],
                     unsigned char out[WASM_FORMAT_LIMIT], size_t *length) {
    const unsigned char *s;
    size_t n = read_prefix(mem, 0, fmt, WASM_FORMAT_LIMIT, &s);
    const unsigned char *end = n ? memchr(s, 0, n) : NULL;
    if (!end) return 0;
    size_t written = 0, arg = 0;
    while (s < end) {
        if (written >= WASM_FORMAT_LIMIT - 1) return 0;
        if (*s != '%') {
            out[written++] = *s++;
            continue;
        }
        ++s;
        if (*s == '%') {
            out[written++] = *s++;
            continue;
        }
        if (arg == 3) return 0;
        uint64_t value = args[arg++];
        if (*s == 's') {
            ++s;
            const unsigned char *str;
            size_t size = read_prefix(mem, 1, value, WASM_FORMAT_LIMIT - written, &str);
            const unsigned char *nul = size ? memchr(str, 0, size) : NULL;
            if (!nul) return 0;
            memcpy(out + written, str, (size_t)(nul - str));
            written += (size_t)(nul - str);
            continue;
        }
        if (*s == 'c') {
            ++s;
            out[written++] = (unsigned char)value;
            continue;
        }
        unsigned width = 0;
        int zero = *s == '0';
        while (digit(*s)) {
            width = width * 10 + *s++ - '0';
            if (width >= WASM_FORMAT_LIMIT) return 0;
        }
        int wide = *s == 'l' || *s == 'z';
        if (wide) {
            unsigned char modifier = *s++;
            if (modifier == 'l' && *s == 'l') ++s;
        }
        unsigned char type = *s++;
        int sign = type == 'd' || type == 'i';
        unsigned base = type == 'x' || type == 'X' ? 16 : 10;
        if (!sign && type != 'u' && base == 10) return 0;
        if (!wide) value = sign ? (uint64_t)(int64_t)(int32_t)value : (uint32_t)value;
        int negative = sign && value > INT64_MAX;
        if (negative) value = 0 - value;
        const char *digits = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
        unsigned char tmp[20];
        unsigned count = 0;
        do {
            tmp[count++] = digits[value % base];
            value /= base;
        } while (value);
        unsigned size = count + negative;
        unsigned pad = width > size ? width - size : 0;
        if (written + size + pad >= WASM_FORMAT_LIMIT) return 0;
        if (negative && zero) out[written++] = '-';
        memset(out + written, zero ? '0' : ' ', pad);
        written += pad;
        if (negative && !zero) out[written++] = '-';
        while (count) out[written++] = tmp[--count];
    }
    out[written] = 0;
    *length = written;
    return 1;
}

// A bounded SysV word/character scan. Zero means run the guest, including
// for zero assignments, where EOF and matching failure have different results.
// Keep the input stable and validate every destination before the first store.
unsigned wasm_musl_scan(WasmMuslMemory mem, uint64_t src, uint64_t fmt, const uint64_t args[4], uint64_t sp) {
    unsigned char input[WASM_FORMAT_LIMIT];
    const unsigned char *s, *f;
    size_t n = read_prefix(mem, 0, src, sizeof input, &s);
    const unsigned char *end = n ? memchr(s, 0, n) : NULL;
    if (!end) return 0;
    n = (size_t)(end - s);
    memcpy(input, s, n);
    size_t size = read_prefix(mem, 1, fmt, WASM_FORMAT_LIMIT, &f);
    const unsigned char *limit = size ? memchr(f, 0, size) : NULL;
    if (!limit) return 0;

    struct {
        unsigned char *dst;
        size_t start, len;
        int terminate;
    } writes[4];
    unsigned count = 0;
    size_t pos = 0;
    while (f < limit) {
        if (space_byte(*f)) {
            do ++f; while (space_byte(*f));
            while (pos < n && space_byte(input[pos])) ++pos;
            continue;
        }
        if (*f != '%') {
            if (pos == n || input[pos] != *f) break;
            ++pos;
            ++f;
            continue;
        }
        ++f;
        int skip = *f == '*';
        if (skip) ++f;
        unsigned width = 0;
        while (digit(*f)) {
            width = width * 10 + *f++ - '0';
            if (!width || width >= WASM_FORMAT_LIMIT) return 0;
        }
        int word = *f == 's';
        if (!word && *f != 'c') return 0;
        ++f;
        if (word) {
            while (pos < n && space_byte(input[pos])) ++pos;
        } else if (!width) width = 1;
        if (pos == n) break;
        size_t start = pos;
        if (word) {
            while (pos < n && (!width || pos - start < width) && !space_byte(input[pos])) ++pos;
        } else {
            if (width > n - pos) return 0;
            pos += width;
        }
        if (skip) continue;
        if (count == 4) return 0;
        uint64_t dst = args[count];
        unsigned bytes = (unsigned)(pos - start) + word;
        if (dst - sp < 8 || sp - dst < bytes) return 0;
        uintptr_t host = wasm_direct_span(mem.mm, dst, bytes, GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
        if (!host) return 0;
        writes[count].dst = (unsigned char *)host;
        writes[count].start = start;
        writes[count].len = pos - start;
        writes[count].terminate = word;
        ++count;
    }
    for (unsigned i = 0; i < count; ++i) {
        memcpy(writes[i].dst, input + writes[i].start, writes[i].len);
        if (writes[i].terminate) writes[i].dst[writes[i].len] = 0;
    }
    return count;
}
