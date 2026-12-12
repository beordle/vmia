#include "core/fs/namecodec.h"
#include "core/linux_errno.h"

#include <stdint.h>
#include <string.h>

int namecodec_windows_device(const char *name, size_t len) {
    // Strip extension (anything from first '.')
    size_t base = len;
    for (size_t i = 0; i < len; ++i) {
        if (name[i] == '.') { base = i; break; }
    }
    if (base < 3 || base > 4) return 0;
    char up[5] = {0};
    for (size_t i = 0; i < base; ++i) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        up[i] = c;
    }
    if (base == 3) {
        return !strcmp(up, "CON") || !strcmp(up, "PRN") ||
               !strcmp(up, "AUX") || !strcmp(up, "NUL");
    }
    if ((!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && up[3] >= '1' && up[3] <= '9')
        return 1;
    return 0;
}

static int needs_encoding(const char *name, size_t len) {
    if (len == 0) return 0;
    if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.'))
        return 0;
    if (len >= 4 && !memcmp(name, ".vx~", 4)) return 1;
    if (len >= 4 && !memcmp(name, ".vc~", 4)) return 1;
    if (namecodec_is_unnamed(name, len)) return 1;
    if (name[len - 1] == '.' || name[len - 1] == ' ') return 1;
    if (namecodec_windows_device(name, len)) return 1;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        // Allow lowercase ASCII, digits, '.', '_', '-' verbatim (case-insensitive safe).
        int safe = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '.' || c == '_' || c == '-';
        if (!safe) return 1;
    }
    return 0;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t put_utf8_cjk(uint32_t cp, char *out) {
    out[0] = (char)(0xE0u | ((cp >> 12) & 0x0Fu));
    out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[2] = (char)(0x80u | (cp & 0x3Fu));
    return 3;
}

int namecodec_encode(const char *guest_name, size_t guest_len, char *host_out, size_t host_cap) {
    if (!guest_name || !host_out || !host_cap) return -LINUX_EINVAL;
    if (!needs_encoding(guest_name, guest_len)) {
        if (guest_len + 1 > host_cap) return -LINUX_ENAMETOOLONG;
        memcpy(host_out, guest_name, guest_len);
        host_out[guest_len] = '\0';
        return (int)guest_len;
    }
    return namecodec_escape(guest_name, guest_len, host_out, host_cap);
}

int namecodec_escape(const char *guest_name, size_t guest_len, char *host_out, size_t host_cap) {
    if (!guest_name || !guest_len || !host_out || !host_cap) return -LINUX_EINVAL;
    // Use hex encoding (.vx~) when result fits within 255 bytes (<= 125 input bytes).
    static const char hex[] = "0123456789abcdef";
    if (guest_len <= 125) {
        size_t need = 4 + guest_len * 2;
        if (need + 1 > host_cap) return -LINUX_ENAMETOOLONG;
        memcpy(host_out, ".vx~", 4);
        for (size_t i = 0; i < guest_len; ++i) {
            unsigned char b = (unsigned char)guest_name[i];
            host_out[4 + i * 2]     = hex[b >> 4];
            host_out[4 + i * 2 + 1] = hex[b & 0xf];
        }
        host_out[need] = '\0';
        return (int)need;
    }
    // Compact CJK 14-bit encoding (.vc~<len_hex2><cjk...>) for names 126..255 bytes:
    // Each CJK char U+4E00..U+8DFF packs 14 bits (1 UTF-16 code unit, 3 UTF-8 bytes;
    // 255 bytes = 2040 bits -> 146 CJK chars + 6 ASCII prefix = 152 UTF-16 code units < 255).
    if (guest_len > 255) return -LINUX_ENAMETOOLONG;
    size_t pos = 0;
    if (host_cap < 7) return -LINUX_ENAMETOOLONG;
    memcpy(host_out, ".vc~", 4);
    host_out[4] = hex[(guest_len >> 4) & 0xf];
    host_out[5] = hex[guest_len & 0xf];
    pos = 6;
    uint32_t bitbuf = 0;
    unsigned bits = 0;
    for (size_t i = 0; i < guest_len; ++i) {
        bitbuf = (bitbuf << 8) | (unsigned char)guest_name[i];
        bits += 8;
        while (bits >= 14) {
            bits -= 14;
            uint32_t v = (bitbuf >> bits) & 0x3fffu;
            if (pos + 4 > host_cap) return -LINUX_ENAMETOOLONG;
            pos += put_utf8_cjk(0x4E00u + v, host_out + pos);
        }
    }
    if (bits > 0) {
        uint32_t v = (bitbuf << (14 - bits)) & 0x3fffu;
        if (pos + 4 > host_cap) return -LINUX_ENAMETOOLONG;
        pos += put_utf8_cjk(0x4E00u + v, host_out + pos);
    }
    host_out[pos] = '\0';
    return (int)pos;
}

int namecodec_is_unnamed(const char *host_name, size_t host_len) {
    return host_len >= 4 && !memcmp(host_name, NAMECODEC_UNNAMED, 4);
}

int namecodec_decode(const char *host_name, size_t host_len, char *guest_out, size_t guest_cap) {
    if (!host_name || !guest_out || !guest_cap) return -LINUX_EINVAL;
    if (namecodec_is_unnamed(host_name, host_len)) return -LINUX_ENOENT;
    if (host_len >= 4 && !memcmp(host_name, ".vx~", 4)) {
        size_t hex_len = host_len - 4;
        if (hex_len & 1) goto literal;
        size_t out_len = hex_len / 2;
        if (out_len + 1 > guest_cap) return -LINUX_ENAMETOOLONG;
        for (size_t i = 0; i < out_len; ++i) {
            int hi = hex_val(host_name[4 + i * 2]);
            int lo = hex_val(host_name[4 + i * 2 + 1]);
            if (hi < 0 || lo < 0) goto literal;
            guest_out[i] = (char)((hi << 4) | lo);
        }
        guest_out[out_len] = '\0';
        return (int)out_len;
    }
    if (host_len >= 6 && !memcmp(host_name, ".vc~", 4)) {
        int hi = hex_val(host_name[4]), lo = hex_val(host_name[5]);
        if (hi < 0 || lo < 0) goto literal;
        size_t target_len = (size_t)((hi << 4) | lo);
        if (target_len + 1 > guest_cap) return -LINUX_ENAMETOOLONG;
        size_t pos = 6, out_pos = 0;
        uint32_t bitbuf = 0;
        unsigned bits = 0;
        while (pos + 3 <= host_len && out_pos < target_len) {
            unsigned char b0 = (unsigned char)host_name[pos];
            unsigned char b1 = (unsigned char)host_name[pos + 1];
            unsigned char b2 = (unsigned char)host_name[pos + 2];
            if ((b0 & 0xF0u) != 0xE0u || (b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u)
                goto literal;
            uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                          ((uint32_t)(b1 & 0x3Fu) << 6) |
                          (uint32_t)(b2 & 0x3Fu);
            if (cp < 0x4E00u || cp > 0x8DFFu) goto literal;
            bitbuf = (bitbuf << 14) | (cp - 0x4E00u);
            bits += 14;
            pos += 3;
            while (bits >= 8 && out_pos < target_len) {
                bits -= 8;
                guest_out[out_pos++] = (char)((bitbuf >> bits) & 0xFFu);
            }
        }
        if (out_pos != target_len) goto literal;
        guest_out[out_pos] = '\0';
        return (int)out_pos;
    }
literal:
    if (host_len + 1 > guest_cap) return -LINUX_ENAMETOOLONG;
    memcpy(guest_out, host_name, host_len);
    guest_out[host_len] = '\0';
    return (int)host_len;
}
