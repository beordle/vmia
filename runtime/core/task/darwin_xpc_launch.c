#include "darwin_xpc_launch.h"

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/fs/fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- XML plist extraction ----------------------------------------------------------------------

static int xml_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int xml_extract_key_string(const char *xml, size_t len, const char *key,
                                  char *out, size_t out_cap) {
    if (!xml || !key || !out || out_cap < 2) return 0;
    size_t klen = strlen(key);
    const char *p = xml;
    const char *end = xml + len;
    while (p + 5 + klen + 6 < end) {
        const char *open = memchr(p, '<', (size_t)(end - p));
        if (!open || open + 5 + klen + 6 >= end) break;
        if (memcmp(open, "<key>", 5) == 0 &&
            memcmp(open + 5, key, klen) == 0 &&
            memcmp(open + 5 + klen, "</key>", 6) == 0) {
            const char *v = open + 5 + klen + 6;
            while (v < end && xml_is_space(*v)) ++v;
            if (v + 8 < end && memcmp(v, "<string>", 8) == 0) {
                v += 8;
                const char *close = v;
                while (close + 9 <= end && memcmp(close, "</string>", 9) != 0) ++close;
                if (close + 9 <= end) {
                    size_t slen = (size_t)(close - v);
                    if (slen > 0 && slen < out_cap) {
                        memcpy(out, v, slen);
                        out[slen] = '\0';
                        return 1;
                    }
                    return 0;
                }
            }
            p = open + 5 + klen + 6;
        } else {
            p = open + 1;
        }
    }
    return 0;
}

// ---- Binary plist (bplist00) extraction --------------------------------------------------------

typedef struct {
    const unsigned char *data;
    size_t len;
    uint8_t off_size;
    uint8_t ref_size;
    uint64_t num_objects;
    uint64_t root_index;
    uint64_t off_table;
} Bplist;

static uint64_t bp_read_be(const unsigned char *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

static int bp_init(const unsigned char *data, size_t len, Bplist *bp) {
    if (!data || len < 40 || memcmp(data, "bplist00", 8) != 0) return 0;
    const unsigned char *t = data + len - 32;
    bp->data = data;
    bp->len = len;
    bp->off_size = t[6];
    bp->ref_size = t[7];
    bp->num_objects = bp_read_be(t + 8, 8);
    bp->root_index = bp_read_be(t + 16, 8);
    bp->off_table = bp_read_be(t + 24, 8);
    if (bp->off_size < 1 || bp->off_size > 8 || bp->ref_size < 1 || bp->ref_size > 8) return 0;
    if (bp->num_objects == 0 || bp->root_index >= bp->num_objects) return 0;
    if (bp->off_table < 8 || bp->off_table > len - 32) return 0;
    if (bp->num_objects > (len - 32 - bp->off_table) / bp->off_size) return 0;
    return 1;
}

static int bp_obj_offset(const Bplist *bp, uint64_t idx, uint64_t *off_out) {
    if (idx >= bp->num_objects) return 0;
    uint64_t off = bp_read_be(bp->data + bp->off_table + idx * bp->off_size, bp->off_size);
    if (off < 8 || off >= bp->off_table) return 0;
    *off_out = off;
    return 1;
}

static int bp_read_count(const Bplist *bp, uint64_t *pos, uint8_t low_nibble, uint64_t *count_out) {
    if (low_nibble < 0x0f) {
        *count_out = low_nibble;
        return 1;
    }
    if (*pos >= bp->off_table) return 0;
    uint8_t marker = bp->data[(*pos)++];
    if ((marker & 0xf0) != 0x10) return 0;
    size_t nbytes = (size_t)1u << (marker & 0x0f);
    if (nbytes > 8 || *pos + nbytes > bp->off_table) return 0;
    *count_out = bp_read_be(bp->data + *pos, nbytes);
    *pos += nbytes;
    return 1;
}

static int bp_read_string(const Bplist *bp, uint64_t idx, char *out, size_t out_cap) {
    uint64_t off = 0;
    if (!out || out_cap < 2 || !bp_obj_offset(bp, idx, &off)) return 0;
    uint8_t marker = bp->data[off++];
    uint8_t kind = marker & 0xf0;
    uint64_t count = 0;
    if (!bp_read_count(bp, &off, marker & 0x0f, &count)) return 0;
    if (kind == 0x50) { // ASCII string
        if (count == 0 || count >= out_cap || off + count > bp->off_table) return 0;
        memcpy(out, bp->data + off, (size_t)count);
        out[count] = '\0';
        return 1;
    }
    if (kind == 0x60) { // UTF-16BE string (ASCII subset for bundle IDs / exec names)
        if (count == 0 || count >= out_cap || count > (bp->off_table - off) / 2) return 0;
        for (uint64_t i = 0; i < count; ++i) {
            uint16_t ch = (uint16_t)bp_read_be(bp->data + off + i * 2, 2);
            if (ch == 0 || ch > 0x7f) return 0;
            out[i] = (char)ch;
        }
        out[count] = '\0';
        return 1;
    }
    return 0;
}

static int bplist_extract(const unsigned char *data, size_t len,
                          char *bundle_id, size_t id_cap,
                          char *executable, size_t exec_cap) {
    Bplist bp;
    if (!bp_init(data, len, &bp)) return 0;
    uint64_t off = 0;
    if (!bp_obj_offset(&bp, bp.root_index, &off)) return 0;
    uint8_t marker = bp.data[off++];
    if ((marker & 0xf0) != 0xd0) return 0; // root must be a dictionary
    uint64_t count = 0;
    if (!bp_read_count(&bp, &off, marker & 0x0f, &count)) return 0;
    if (count == 0 || count > 4096 || count > (bp.off_table - off) / (2u * bp.ref_size)) return 0;

    int got_id = 0, got_exec = 0;
    uint64_t vals_off = off + count * bp.ref_size;
    for (uint64_t i = 0; i < count && !(got_id && got_exec); ++i) {
        uint64_t kref = bp_read_be(bp.data + off + i * bp.ref_size, bp.ref_size);
        uint64_t vref = bp_read_be(bp.data + vals_off + i * bp.ref_size, bp.ref_size);
        char key[64];
        if (!bp_read_string(&bp, kref, key, sizeof(key))) continue;
        if (!got_id && strcmp(key, "CFBundleIdentifier") == 0)
            got_id = bp_read_string(&bp, vref, bundle_id, id_cap);
        else if (!got_exec && strcmp(key, "CFBundleExecutable") == 0)
            got_exec = bp_read_string(&bp, vref, executable, exec_cap);
    }
    return got_id && got_exec;
}

int darwin_xpc_plist_extract(const unsigned char *data, size_t len,
                             char *bundle_id, size_t id_cap,
                             char *executable, size_t exec_cap) {
    if (!data || len < 16 || !bundle_id || id_cap < 2 || !executable || exec_cap < 2) return 0;
    bundle_id[0] = '\0';
    executable[0] = '\0';
    if (len >= 40 && memcmp(data, "bplist00", 8) == 0)
        return bplist_extract(data, len, bundle_id, id_cap, executable, exec_cap);
    int got_id = xml_extract_key_string((const char *)data, len, "CFBundleIdentifier", bundle_id, id_cap);
    int got_exec = xml_extract_key_string((const char *)data, len, "CFBundleExecutable", executable, exec_cap);
    return got_id && got_exec;
}

// ---- VFS bundle scanning -----------------------------------------------------------------------

enum { XPC_PLIST_MAX = 65536 };

static int vfs_read_file(KernelFiles *files, const char *path,
                         unsigned char *buf, size_t cap, size_t *out_len) {
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, 0, &kp)) return 0;
    size_t total = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)) {
            const GuestFdResource res = opened.resource;
            while (total < cap) {
                int64_t n = 0;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, buf + total, cap - total, (int64_t)total);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, buf + total, cap - total, 0);
                if (n <= 0) break;
                total += (size_t)n;
            }
            kernel_opened_release(&opened);
        }
    }
    kernel_path_release(&kp);
    *out_len = total;
    return total > 0;
}

static int vfs_file_exists(KernelFiles *files, const char *path) {
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, 0, &kp)) return 0;
    int exists = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)) {
            exists = 1;
            kernel_opened_release(&opened);
        }
    }
    kernel_path_release(&kp);
    return exists;
}

static int has_suffix(const char *s, const char *suffix) {
    size_t sl = strlen(s), su = strlen(suffix);
    return sl > su && memcmp(s + sl - su, suffix, su) == 0;
}

static int check_xpc_bundle(KernelFiles *files, const char *xpc_dir, const char *service_name,
                            char *exec_out, size_t exec_cap) {
    char plist_path[1024];
    int n = snprintf(plist_path, sizeof(plist_path), "%s/Contents/Info.plist", xpc_dir);
    if (n <= 0 || (size_t)n >= sizeof(plist_path)) return 0;

    unsigned char *buf = malloc(XPC_PLIST_MAX);
    if (!buf) return 0;
    size_t len = 0;
    int ok = vfs_read_file(files, plist_path, buf, XPC_PLIST_MAX, &len);
    char bid[256], exe[256];
    int matched = ok && darwin_xpc_plist_extract(buf, len, bid, sizeof(bid), exe, sizeof(exe)) &&
                  strcmp(bid, service_name) == 0 && !strchr(exe, '/');
    free(buf);
    if (!matched) return 0;

    n = snprintf(exec_out, exec_cap, "%s/Contents/MacOS/%s", xpc_dir, exe);
    if (n <= 0 || (size_t)n >= exec_cap) return 0;
    return vfs_file_exists(files, exec_out);
}

static int scan_xpc_services_dir(KernelFiles *files, const char *xpc_services_dir,
                                 const char *service_name, char *exec_out, size_t exec_cap) {
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, xpc_services_dir, 0, &kp)) return 0;
    int found = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened)) {
            unsigned char dents[4096];
            while (opened.resource.ops && opened.resource.ops->getdents) {
                int64_t n = opened.resource.ops->getdents(opened.resource.metadata, dents, sizeof(dents));
                if (n <= 0) break;
                for (int64_t pos = 0; pos + 19 < n;) {
                    uint16_t reclen = 0;
                    memcpy(&reclen, dents + pos + 16, sizeof(reclen));
                    if (reclen < 20 || pos + reclen > n) break;
                    const char *name = (const char *)(dents + pos + 19);
                    if (has_suffix(name, ".xpc")) {
                        char xpc_path[1024];
                        int plen = snprintf(xpc_path, sizeof(xpc_path), "%s/%s", xpc_services_dir, name);
                        if (plen > 0 && (size_t)plen < sizeof(xpc_path) &&
                            check_xpc_bundle(files, xpc_path, service_name, exec_out, exec_cap)) {
                            found = 1;
                            break;
                        }
                    }
                    pos += reclen;
                }
                if (found) break;
            }
            kernel_opened_release(&opened);
        }
    }
    kernel_path_release(&kp);
    return found;
}

static int scan_nested_bundles(KernelFiles *files, const char *parent_dir,
                               const char *ext, const char *subpath,
                               const char *service_name, char *exec_out, size_t exec_cap) {
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, parent_dir, 0, &kp)) return 0;
    int found = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened)) {
            unsigned char dents[4096];
            while (opened.resource.ops && opened.resource.ops->getdents) {
                int64_t n = opened.resource.ops->getdents(opened.resource.metadata, dents, sizeof(dents));
                if (n <= 0) break;
                for (int64_t pos = 0; pos + 19 < n;) {
                    uint16_t reclen = 0;
                    memcpy(&reclen, dents + pos + 16, sizeof(reclen));
                    if (reclen < 20 || pos + reclen > n) break;
                    const char *name = (const char *)(dents + pos + 19);
                    if (has_suffix(name, ext)) {
                        char sub[1024];
                        int slen = snprintf(sub, sizeof(sub), "%s/%s/%s", parent_dir, name, subpath);
                        if (slen > 0 && (size_t)slen < sizeof(sub) &&
                            scan_xpc_services_dir(files, sub, service_name, exec_out, exec_cap)) {
                            found = 1;
                            break;
                        }
                    }
                    pos += reclen;
                }
                if (found) break;
            }
            kernel_opened_release(&opened);
        }
    }
    kernel_path_release(&kp);
    return found;
}

int darwin_xpc_find_service_exec(KernelFiles *files,
                                 const char *caller_exe, const char *service_name,
                                 char *exec_out, size_t exec_cap) {
    if (!files || !caller_exe || !caller_exe[0] || !service_name || !service_name[0] ||
        !exec_out || exec_cap < 16)
        return 0;

    // Locate the enclosing `.app/Contents` directory from caller_exe.
    const char *contents = strstr(caller_exe, ".app/Contents/");
    if (!contents) return 0;
    size_t prefix_len = (size_t)(contents - caller_exe) + sizeof(".app/Contents") - 1;
    if (prefix_len >= 768) return 0;

    char base[768];
    memcpy(base, caller_exe, prefix_len);
    base[prefix_len] = '\0';

    char dir[1024];
    // 1. <App>.app/Contents/XPCServices/*.xpc
    if (snprintf(dir, sizeof(dir), "%s/XPCServices", base) < (int)sizeof(dir) &&
        scan_xpc_services_dir(files, dir, service_name, exec_out, exec_cap))
        return 1;

    // 2. <App>.app/Contents/Frameworks/*.framework/XPCServices/*.xpc
    if (snprintf(dir, sizeof(dir), "%s/Frameworks", base) < (int)sizeof(dir) &&
        scan_nested_bundles(files, dir, ".framework", "XPCServices",
                            service_name, exec_out, exec_cap))
        return 1;

    // 3. <App>.app/Contents/PlugIns/*.appex/Contents/XPCServices/*.xpc
    if (snprintf(dir, sizeof(dir), "%s/PlugIns", base) < (int)sizeof(dir) &&
        scan_nested_bundles(files, dir, ".appex", "Contents/XPCServices",
                            service_name, exec_out, exec_cap))
        return 1;

    return 0;
}
