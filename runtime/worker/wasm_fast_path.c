// Architecture-agnostic host fast paths for Wasm workers (wasm_fast_path.h).

#include "wasm_fast_path.h"

#include <string.h>

static inline int is_lazy(const int *lazy_pending) { return lazy_pending && *lazy_pending; }

int wasm_native_intrinsic_eval(const GuestMemory *mm, uint32_t kind, uint64_t a0, uint64_t a1, uint64_t a2,
                               size_t wchar_bytes, const int *lazy_pending, uint64_t *ret_out) {
    if (!mm || is_lazy(lazy_pending)) return 0;
    uint64_t ret_val = a0;
    switch (kind) {
    case IR_NATIVE_MEMCPY:
    case IR_NATIVE_MEMMOVE: {
        uint64_t dst = a0, src = a1, n = a2;
        if (n > (UINT64_C(64) << 20)) return 0;
        if (n && dst != src) {
            if (guest_memory_prefix(mm, (GuestAddress){dst}, (size_t)n, GUEST_READ | GUEST_WRITE) != (size_t)n ||
                guest_memory_prefix(mm, (GuestAddress){src}, (size_t)n, GUEST_READ) != (size_t)n ||
                is_lazy(lazy_pending))
                return 0;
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
            if (guest_memory_prefix(mm, (GuestAddress){dst}, (size_t)n, GUEST_READ | GUEST_WRITE) != (size_t)n ||
                is_lazy(lazy_pending))
                return 0;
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
            if (guest_memory_prefix(mm, (GuestAddress){p1}, (size_t)n, GUEST_READ) != (size_t)n ||
                guest_memory_prefix(mm, (GuestAddress){p2}, (size_t)n, GUEST_READ) != (size_t)n ||
                is_lazy(lazy_pending))
                return 0;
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
            size_t avail = guest_memory_piece_prefix(mm, (GuestAddress){p + len}, 65536, GUEST_READ);
            if (!avail || is_lazy(lazy_pending)) return 0;
            const unsigned char *h = guest_memory_data(mm, p + len);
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
            size_t avail = guest_memory_piece_prefix(mm, (GuestAddress){p + chars * elem}, 65536, GUEST_READ);
            if (avail < elem || is_lazy(lazy_pending)) return 0;
            size_t count = avail / elem;
            const unsigned char *h = guest_memory_data(mm, p + chars * elem);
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
            size_t avail = guest_memory_piece_prefix(mm, (GuestAddress){p + done}, (size_t)n - done, GUEST_READ);
            if (!avail || is_lazy(lazy_pending)) return 0;
            const unsigned char *h = guest_memory_data(mm, p + done);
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
                if (!chunk || is_lazy(lazy_pending)) return 0;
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
