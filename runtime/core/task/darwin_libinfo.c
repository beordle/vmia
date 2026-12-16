#include "core/task/darwin_libinfo.h"

#include "core/fd/files.h"
#include "core/fs/fs.h"
#include "core/linux_errno.h"
#include "core/task/darwin_xpc.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LIBINFO_FILE_MAX = 64 * 1024,
    LIBINFO_GROUPS_MAX = 64,
    LIBINFO_MEM_MAX = 32,
};

typedef struct {
    char name[64];
    char passwd[64];
    uint32_t uid;
    uint32_t gid;
    char gecos[128];
    char dir[256];
    char shell[128];
    uint8_t uuid[16];
} LibinfoPasswd;

typedef struct {
    char name[64];
    char passwd[64];
    uint32_t gid;
    uint8_t uuid[16];
    char members[LIBINFO_MEM_MAX][64];
    size_t member_count;
} LibinfoGroup;

static void libinfo_copy_str(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

static void libinfo_make_pw_uuid(uint32_t uid, uint8_t out[16]) {
    static const uint8_t prefix[12] = {
        0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa,
    };
    memcpy(out, prefix, 12);
    out[12] = (uint8_t)(uid >> 24);
    out[13] = (uint8_t)(uid >> 16);
    out[14] = (uint8_t)(uid >> 8);
    out[15] = (uint8_t)uid;
}

static void libinfo_make_gr_uuid(uint32_t gid, uint8_t out[16]) {
    static const uint8_t prefix[12] = {
        0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef,
    };
    memcpy(out, prefix, 12);
    out[12] = (uint8_t)(gid >> 24);
    out[13] = (uint8_t)(gid >> 16);
    out[14] = (uint8_t)(gid >> 8);
    out[15] = (uint8_t)gid;
}

static int libinfo_parse_u32(const char *s, uint32_t *out) {
    if (!s || !s[0]) return 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (end == s || *end != '\0') return 0;
    *out = (uint32_t)v;
    return 1;
}

static int vfs_path_exists(KernelFiles *files, const char *path) {
    if (!files || !path || !path[0]) return 0;
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &kp))
        return 0;
    kernel_path_release(&kp);
    return 1;
}

static char *vfs_read_etc_file(KernelFiles *files, const char *path, size_t *len_out) {
    *len_out = 0;
    if (!files || !path || !path[0]) return NULL;
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &kp))
        return NULL;
    const KernelMount *m = kp.mount;
    KernelOpened opened = {0};
    int err = (m && m->ops && m->ops->open)
                  ? m->ops->open(m->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)
                  : -LINUX_ENOENT;
    if (err == -LINUX_ENOENT && m && m->fallback && m->fallback->ops && m->fallback->ops->open) {
        const char *rel = kernel_mount_relative_path(m->fallback, path);
        if (rel) err = m->fallback->ops->open(m->fallback->fs, m->fallback->root, rel, KOPEN_RDONLY, 0, NULL, &opened);
    }
    char *buf = NULL;
    if (!err) {
        GuestFdResource res = opened.resource;
        buf = malloc(LIBINFO_FILE_MAX + 1);
        if (buf) {
            size_t total = 0;
            while (total < LIBINFO_FILE_MAX) {
                int64_t n = -1;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, buf + total, LIBINFO_FILE_MAX - total, (int64_t)total);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, buf + total, LIBINFO_FILE_MAX - total, 0);
                if (n <= 0) break;
                total += (size_t)n;
            }
            buf[total] = '\0';
            *len_out = total;
        }
        kernel_opened_release(&opened);
    }
    kernel_path_release(&kp);
    return buf;
}

static int parse_passwd_line(char *line, LibinfoPasswd *pw) {
    if (!line || !line[0] || line[0] == '#') return 0;
    char *fields[7] = {NULL};
    size_t nf = 0;
    char *cur = line;
    for (;;) {
        if (nf < 7) fields[nf++] = cur;
        char *colon = strchr(cur, ':');
        if (!colon) break;
        *colon = '\0';
        cur = colon + 1;
    }
    if (nf < 7 || !fields[0][0]) return 0;
    uint32_t uid = 0, gid = 0;
    if (!libinfo_parse_u32(fields[2], &uid) || !libinfo_parse_u32(fields[3], &gid))
        return 0;
    memset(pw, 0, sizeof(*pw));
    libinfo_copy_str(pw->name, sizeof(pw->name), fields[0]);
    libinfo_copy_str(pw->passwd, sizeof(pw->passwd), fields[1][0] ? fields[1] : "*");
    pw->uid = uid;
    pw->gid = gid;
    libinfo_copy_str(pw->gecos, sizeof(pw->gecos), fields[4]);
    libinfo_copy_str(pw->dir, sizeof(pw->dir), fields[5]);
    libinfo_copy_str(pw->shell, sizeof(pw->shell), fields[6][0] ? fields[6] : "/bin/sh");
    libinfo_make_pw_uuid(uid, pw->uuid);
    return 1;
}

static int parse_group_line(char *line, LibinfoGroup *gr) {
    if (!line || !line[0] || line[0] == '#') return 0;
    char *fields[4] = {NULL};
    size_t nf = 0;
    char *cur = line;
    for (;;) {
        if (nf < 4) fields[nf++] = cur;
        char *colon = strchr(cur, ':');
        if (!colon) break;
        *colon = '\0';
        cur = colon + 1;
    }
    if (nf < 3 || !fields[0][0]) return 0;
    uint32_t gid = 0;
    if (!libinfo_parse_u32(fields[2], &gid)) return 0;
    memset(gr, 0, sizeof(*gr));
    libinfo_copy_str(gr->name, sizeof(gr->name), fields[0]);
    libinfo_copy_str(gr->passwd, sizeof(gr->passwd), fields[1][0] ? fields[1] : "*");
    gr->gid = gid;
    libinfo_make_gr_uuid(gid, gr->uuid);
    if (nf >= 4 && fields[3][0]) {
        char *m = fields[3];
        while (m && *m && gr->member_count < LIBINFO_MEM_MAX) {
            char *comma = strchr(m, ',');
            if (comma) *comma = '\0';
            if (m[0]) libinfo_copy_str(gr->members[gr->member_count++], sizeof(gr->members[0]), m);
            m = comma ? comma + 1 : NULL;
        }
    }
    return 1;
}

static void build_active_passwd(KernelTask *task, const char *home, LibinfoPasswd *pw) {
    const KernelCredentials *cred = task ? kernel_task_cred(task) : NULL;
    uint32_t uid = cred ? kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->uid) : 0;
    uint32_t gid = cred ? kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid) : 0;
    memset(pw, 0, sizeof(*pw));
    pw->uid = uid;
    pw->gid = gid;
    libinfo_copy_str(pw->passwd, sizeof(pw->passwd), "*");
    if (uid == 0) {
        libinfo_copy_str(pw->name, sizeof(pw->name), "root");
        libinfo_copy_str(pw->gecos, sizeof(pw->gecos), "System Administrator");
        libinfo_copy_str(pw->dir, sizeof(pw->dir), (home && home[0]) ? home : "/var/root");
    } else {
        const char *base = NULL;
        if (home && home[0]) {
            const char *slash = strrchr(home, '/');
            if (slash && slash[1]) base = slash + 1;
        }
        libinfo_copy_str(pw->name, sizeof(pw->name), (base && base[0]) ? base : "user");
        libinfo_copy_str(pw->gecos, sizeof(pw->gecos), pw->name);
        libinfo_copy_str(pw->dir, sizeof(pw->dir), (home && home[0]) ? home : "/tmp");
    }
    const char *shell = (task && task->process && vfs_path_exists(task->process->files, "/bin/zsh"))
                            ? "/bin/zsh"
                            : "/bin/sh";
    libinfo_copy_str(pw->shell, sizeof(pw->shell), shell);
    libinfo_make_pw_uuid(uid, pw->uuid);
}

static int lookup_passwd(KernelTask *task, const char *home,
                         int by_uid, uint32_t target_uid, const char *target_name,
                         LibinfoPasswd *out) {
    KernelFiles *files = (task && task->process) ? task->process->files : NULL;
    LibinfoPasswd active;
    build_active_passwd(task, home, &active);

    // Non-root active user takes precedence when UID != 0 so container/guest user matches $HOME.
    if (active.uid != 0 &&
        ((by_uid && target_uid == active.uid) || (!by_uid && target_name && !strcmp(target_name, active.name)))) {
        *out = active;
        return 1;
    }

    size_t len = 0;
    char *raw = vfs_read_etc_file(files, "/etc/passwd", &len);
    int found = 0;
    if (raw) {
        char *p = raw;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            size_t llen = strlen(p);
            if (llen > 0 && p[llen - 1] == '\r') p[llen - 1] = '\0';
            LibinfoPasswd row;
            if (parse_passwd_line(p, &row)) {
                if ((by_uid && row.uid == target_uid) ||
                    (!by_uid && target_name && !strcmp(row.name, target_name))) {
                    *out = row;
                    found = 1;
                    break;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        free(raw);
    }
    if (found) return 1;

    if ((by_uid && target_uid == active.uid) || (!by_uid && target_name && !strcmp(target_name, active.name))) {
        *out = active;
        return 1;
    }
    if ((by_uid && target_uid == 0) || (!by_uid && target_name && !strcmp(target_name, "root"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "root");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->uid = 0;
        out->gid = 0;
        libinfo_copy_str(out->gecos, sizeof(out->gecos), "System Administrator");
        libinfo_copy_str(out->dir, sizeof(out->dir), "/var/root");
        libinfo_copy_str(out->shell, sizeof(out->shell), "/bin/sh");
        libinfo_make_pw_uuid(0, out->uuid);
        return 1;
    }
    if ((by_uid && target_uid == (uint32_t)-2) || (!by_uid && target_name && !strcmp(target_name, "nobody"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "nobody");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->uid = (uint32_t)-2;
        out->gid = (uint32_t)-2;
        libinfo_copy_str(out->gecos, sizeof(out->gecos), "Unprivileged User");
        libinfo_copy_str(out->dir, sizeof(out->dir), "/var/empty");
        libinfo_copy_str(out->shell, sizeof(out->shell), "/usr/bin/false");
        libinfo_make_pw_uuid(out->uid, out->uuid);
        return 1;
    }
    return 0;
}

static int lookup_group(KernelTask *task, int by_gid, uint32_t target_gid, const char *target_name,
                        LibinfoGroup *out) {
    KernelFiles *files = (task && task->process) ? task->process->files : NULL;
    size_t len = 0;
    char *raw = vfs_read_etc_file(files, "/etc/group", &len);
    int found = 0;
    if (raw) {
        char *p = raw;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            size_t llen = strlen(p);
            if (llen > 0 && p[llen - 1] == '\r') p[llen - 1] = '\0';
            LibinfoGroup row;
            if (parse_group_line(p, &row)) {
                if ((by_gid && row.gid == target_gid) ||
                    (!by_gid && target_name && !strcmp(row.name, target_name))) {
                    *out = row;
                    found = 1;
                    break;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        free(raw);
    }
    if (found) return 1;

    if ((by_gid && target_gid == 0) || (!by_gid && target_name && !strcmp(target_name, "wheel"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "wheel");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->gid = 0;
        libinfo_make_gr_uuid(0, out->uuid);
        libinfo_copy_str(out->members[out->member_count++], sizeof(out->members[0]), "root");
        return 1;
    }
    if ((by_gid && target_gid == 20) || (!by_gid && target_name && !strcmp(target_name, "staff"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "staff");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->gid = 20;
        libinfo_make_gr_uuid(20, out->uuid);
        libinfo_copy_str(out->members[out->member_count++], sizeof(out->members[0]), "root");
        return 1;
    }
    if ((by_gid && target_gid == (uint32_t)-2) || (!by_gid && target_name && !strcmp(target_name, "nobody"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "nobody");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->gid = (uint32_t)-2;
        libinfo_make_gr_uuid(out->gid, out->uuid);
        return 1;
    }

    const KernelCredentials *cred = task ? kernel_task_cred(task) : NULL;
    uint32_t active_gid = cred ? kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid) : 0;
    if ((by_gid && target_gid == active_gid) || (!by_gid && target_name && !strcmp(target_name, "usergroup"))) {
        memset(out, 0, sizeof(*out));
        libinfo_copy_str(out->name, sizeof(out->name), "usergroup");
        libinfo_copy_str(out->passwd, sizeof(out->passwd), "*");
        out->gid = active_gid;
        libinfo_make_gr_uuid(active_gid, out->uuid);
        return 1;
    }
    return 0;
}

static size_t collect_grouplist(KernelTask *task, const char *home, const char *username,
                                uint64_t max_groups, int32_t gids_out[LIBINFO_GROUPS_MAX]) {
    size_t count = 0;
    LibinfoPasswd pw;
    if (username && username[0] && lookup_passwd(task, home, 0, 0, username, &pw)) {
        gids_out[count++] = (int32_t)pw.gid;
    } else {
        const KernelCredentials *cred = task ? kernel_task_cred(task) : NULL;
        uint32_t active_gid = cred ? kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid) : 0;
        gids_out[count++] = (int32_t)active_gid;
    }

    KernelFiles *files = (task && task->process) ? task->process->files : NULL;
    size_t len = 0;
    char *raw = vfs_read_etc_file(files, "/etc/group", &len);
    if (raw && username && username[0]) {
        char *p = raw;
        while (*p && count < LIBINFO_GROUPS_MAX) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            size_t llen = strlen(p);
            if (llen > 0 && p[llen - 1] == '\r') p[llen - 1] = '\0';
            LibinfoGroup row;
            if (parse_group_line(p, &row)) {
                int match = 0;
                for (size_t i = 0; i < row.member_count; ++i) {
                    if (!strcmp(row.members[i], username)) {
                        match = 1;
                        break;
                    }
                }
                if (match) {
                    int32_t g = (int32_t)row.gid;
                    int dup = 0;
                    for (size_t i = 0; i < count; ++i) {
                        if (gids_out[i] == g) {
                            dup = 1;
                            break;
                        }
                    }
                    if (!dup) gids_out[count++] = g;
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    free(raw);

    if (max_groups > 0 && count > (size_t)max_groups)
        count = (size_t)max_groups;
    return count;
}

static size_t write_not_found(int64_t rpc_version, void *out_buf, size_t out_cap) {
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", rpc_version);
    darwin_xpc_write_kv_i64(&w, "error", 2);
    darwin_xpc_write_kv_str(&w, "error_desc", "record not found");
    darwin_xpc_end_container(&w, root, 3u);
    return w.overflow ? 0 : w.pos;
}

static size_t write_passwd_reply(int64_t rpc_version, const LibinfoPasswd *pw,
                                 void *out_buf, size_t out_cap) {
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 9u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", rpc_version);
    darwin_xpc_write_kv_str(&w, "pw_name", pw->name);
    darwin_xpc_write_kv_str(&w, "pw_passwd", pw->passwd);
    darwin_xpc_write_kv_i64(&w, "pw_uid", (int64_t)(int32_t)pw->uid);
    darwin_xpc_write_kv_i64(&w, "pw_gid", (int64_t)(int32_t)pw->gid);
    darwin_xpc_write_kv_str(&w, "pw_gecos", pw->gecos);
    darwin_xpc_write_kv_str(&w, "pw_dir", pw->dir);
    darwin_xpc_write_kv_str(&w, "pw_shell", pw->shell);
    darwin_xpc_write_kv_uuid(&w, "pw_uuid", pw->uuid);
    darwin_xpc_end_container(&w, root, 9u);
    return w.overflow ? 0 : w.pos;
}

static size_t write_group_reply(int64_t rpc_version, const LibinfoGroup *gr,
                                void *out_buf, size_t out_cap) {
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 6u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", rpc_version);
    darwin_xpc_write_kv_str(&w, "gr_name", gr->name);
    darwin_xpc_write_kv_str(&w, "gr_passwd", gr->passwd);
    darwin_xpc_write_kv_i64(&w, "gr_gid", (int64_t)(int32_t)gr->gid);
    darwin_xpc_write_kv_uuid(&w, "gr_uuid", gr->uuid);
    darwin_xpc_write_key(&w, "gr_mem");
    size_t arr = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, (uint32_t)gr->member_count);
    for (size_t i = 0; i < gr->member_count; ++i)
        darwin_xpc_write_str(&w, gr->members[i]);
    darwin_xpc_end_container(&w, arr, (uint32_t)gr->member_count);
    darwin_xpc_end_container(&w, root, 6u);
    return w.overflow ? 0 : w.pos;
}

static size_t write_mbr_reply(int64_t rpc_version, int64_t rectype,
                              const void *ident, size_t ident_len,
                              void *out_buf, size_t out_cap) {
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", rpc_version);
    darwin_xpc_write_kv_i64(&w, "rectype", rectype);
    darwin_xpc_write_kv_data(&w, "identifier", ident, ident_len);
    darwin_xpc_end_container(&w, root, 3u);
    return w.overflow ? 0 : w.pos;
}

static int parse_pw_uuid(const uint8_t uuid[16], uint32_t *uid_out) {
    static const uint8_t prefix[12] = {
        0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa,
    };
    if (memcmp(uuid, prefix, 12) != 0) return 0;
    *uid_out = ((uint32_t)uuid[12] << 24) | ((uint32_t)uuid[13] << 16) |
               ((uint32_t)uuid[14] << 8) | (uint32_t)uuid[15];
    return 1;
}

static int parse_gr_uuid(const uint8_t uuid[16], uint32_t *gid_out) {
    static const uint8_t prefix[12] = {
        0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef,
    };
    if (memcmp(uuid, prefix, 12) != 0) return 0;
    *gid_out = ((uint32_t)uuid[12] << 24) | ((uint32_t)uuid[13] << 16) |
               ((uint32_t)uuid[14] << 8) | (uint32_t)uuid[15];
    return 1;
}

static size_t handle_mbr_translate(struct KernelTask *task, const char *home,
                                   int64_t rpc_version, int has_type, int64_t type,
                                   int has_req, int64_t requesting,
                                   const unsigned char *ident, size_t ident_len,
                                   void *out_buf, size_t out_cap) {
    enum {
        LIBINFO_ID_UID = 0,
        LIBINFO_ID_GID = 1,
        LIBINFO_ID_USERNAME = 4,
        LIBINFO_ID_GROUPNAME = 5,
        LIBINFO_ID_UUID = 6,
        LIBINFO_ID_UID_OR_GID = 30,
        LIBINFO_REC_USER = 1,
        LIBINFO_REC_GROUP = 2,
    };
    if (!has_type || !has_req || !ident || !ident_len)
        return write_not_found(rpc_version, out_buf, out_cap);

    int64_t rectype = 0;
    uint32_t id_val = 0;
    uint8_t uuid_val[16] = {0};
    int found = 0;

    if (type == LIBINFO_ID_UID && ident_len == 4) {
        memcpy(&id_val, ident, 4);
        LibinfoPasswd pw;
        if (lookup_passwd(task, home, 1, id_val, NULL, &pw)) {
            memcpy(uuid_val, pw.uuid, 16);
            rectype = LIBINFO_REC_USER;
            found = 1;
        }
    } else if (type == LIBINFO_ID_GID && ident_len == 4) {
        memcpy(&id_val, ident, 4);
        LibinfoGroup gr;
        if (lookup_group(task, 1, id_val, NULL, &gr)) {
            memcpy(uuid_val, gr.uuid, 16);
            rectype = LIBINFO_REC_GROUP;
            found = 1;
        }
    } else if (type == LIBINFO_ID_USERNAME && ident_len <= 256) {
        char name[257];
        size_t copy = strnlen((const char *)ident, ident_len);
        memcpy(name, ident, copy);
        name[copy] = '\0';
        LibinfoPasswd pw;
        if (name[0] && lookup_passwd(task, home, 0, 0, name, &pw)) {
            id_val = pw.uid;
            memcpy(uuid_val, pw.uuid, 16);
            rectype = LIBINFO_REC_USER;
            found = 1;
        }
    } else if (type == LIBINFO_ID_GROUPNAME && ident_len <= 256) {
        char name[257];
        size_t copy = strnlen((const char *)ident, ident_len);
        memcpy(name, ident, copy);
        name[copy] = '\0';
        LibinfoGroup gr;
        if (name[0] && lookup_group(task, 0, 0, name, &gr)) {
            id_val = gr.gid;
            memcpy(uuid_val, gr.uuid, 16);
            rectype = LIBINFO_REC_GROUP;
            found = 1;
        }
    } else if (type == LIBINFO_ID_UUID && ident_len == 16) {
        uint32_t parsed = 0;
        if (parse_pw_uuid(ident, &parsed)) {
            LibinfoPasswd pw;
            if (lookup_passwd(task, home, 1, parsed, NULL, &pw)) {
                id_val = pw.uid;
                memcpy(uuid_val, pw.uuid, 16);
                rectype = LIBINFO_REC_USER;
                found = 1;
            }
        } else if (parse_gr_uuid(ident, &parsed)) {
            LibinfoGroup gr;
            if (lookup_group(task, 1, parsed, NULL, &gr)) {
                id_val = gr.gid;
                memcpy(uuid_val, gr.uuid, 16);
                rectype = LIBINFO_REC_GROUP;
                found = 1;
            }
        }
    }

    if (!found) return write_not_found(rpc_version, out_buf, out_cap);
    if (requesting == LIBINFO_ID_UUID)
        return write_mbr_reply(rpc_version, rectype, uuid_val, sizeof(uuid_val), out_buf, out_cap);
    if (requesting == LIBINFO_ID_UID_OR_GID ||
        (requesting == LIBINFO_ID_UID && rectype == LIBINFO_REC_USER) ||
        (requesting == LIBINFO_ID_GID && rectype == LIBINFO_REC_GROUP)) {
        uint8_t le4[4];
        memcpy(le4, &id_val, sizeof(le4));
        return write_mbr_reply(rpc_version, rectype, le4, sizeof(le4), out_buf, out_cap);
    }
    return write_not_found(rpc_version, out_buf, out_cap);
}

size_t darwin_libinfo_handle_xpc(struct KernelTask *task, const char *home,
                                 const void *xpc_in, size_t xpc_len,
                                 void *out_buf, size_t out_cap) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!out_buf || out_cap < 128) return 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end))
        return 0;

    const unsigned char *data = xpc_in;
    int64_t rpc_version = 2;
    char rpc_name[64] = {0};
    char req_name[256] = {0};
    uint64_t req_uid = 0, req_gid = 0, req_ngroups = 0;
    uint64_t req_type = 0, req_requesting = 0;
    int has_uid = 0, has_gid = 0, has_name = 0, has_uuid = 0;
    int has_type = 0, has_requesting = 0;
    uint8_t req_uuid[16] = {0};
    const unsigned char *req_ident = NULL;
    size_t req_ident_len = 0;

    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) return 0;
        if (!strcmp(key, "rpc_version")) {
            uint64_t v = 2;
            if (!darwin_xpc_read_u64(data, end, &pos, &v)) return 0;
            rpc_version = (int64_t)v;
        } else if (!strcmp(key, "rpc_name")) {
            if (!darwin_xpc_read_string(data, end, &pos, rpc_name, sizeof(rpc_name))) return 0;
        } else if (!strcmp(key, "name")) {
            if (!darwin_xpc_read_string(data, end, &pos, req_name, sizeof(req_name))) return 0;
            has_name = 1;
        } else if (!strcmp(key, "uid")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req_uid)) return 0;
            has_uid = 1;
        } else if (!strcmp(key, "gid")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req_gid)) return 0;
            has_gid = 1;
        } else if (!strcmp(key, "ngroups")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req_ngroups)) return 0;
        } else if (!strcmp(key, "uuid")) {
            if (!darwin_xpc_read_uuid(data, end, &pos, req_uuid)) return 0;
            has_uuid = 1;
        } else if (!strcmp(key, "type")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req_type)) return 0;
            has_type = 1;
        } else if (!strcmp(key, "requesting")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req_requesting)) return 0;
            has_requesting = 1;
        } else if (!strcmp(key, "identifier")) {
            if (!darwin_xpc_read_data(data, end, &pos, &req_ident, &req_ident_len)) return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) return 0;
        }
    }

    if (!strcmp(rpc_name, "mbr_identifier_translate")) {
        return handle_mbr_translate(task, home, rpc_version,
                                    has_type, (int64_t)req_type,
                                    has_requesting, (int64_t)req_requesting,
                                    req_ident, req_ident_len, out_buf, out_cap);
    }

    if (!strcmp(rpc_name, "getpwuid") || !strcmp(rpc_name, "getpwuid_r")) {
        LibinfoPasswd pw;
        if (has_uid && lookup_passwd(task, home, 1, (uint32_t)req_uid, NULL, &pw))
            return write_passwd_reply(rpc_version, &pw, out_buf, out_cap);
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getpwnam") || !strcmp(rpc_name, "getpwnam_r")) {
        LibinfoPasswd pw;
        if (has_name && lookup_passwd(task, home, 0, 0, req_name, &pw))
            return write_passwd_reply(rpc_version, &pw, out_buf, out_cap);
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getpwuuid") || !strcmp(rpc_name, "getpwuuid_r")) {
        uint32_t uid = 0;
        if (has_uuid && parse_pw_uuid(req_uuid, &uid)) {
            LibinfoPasswd pw;
            if (lookup_passwd(task, home, 1, uid, NULL, &pw))
                return write_passwd_reply(rpc_version, &pw, out_buf, out_cap);
        }
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getgrgid") || !strcmp(rpc_name, "getgrgid_r")) {
        LibinfoGroup gr;
        if (has_gid && lookup_group(task, 1, (uint32_t)req_gid, NULL, &gr))
            return write_group_reply(rpc_version, &gr, out_buf, out_cap);
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getgrnam") || !strcmp(rpc_name, "getgrnam_r")) {
        LibinfoGroup gr;
        if (has_name && lookup_group(task, 0, 0, req_name, &gr))
            return write_group_reply(rpc_version, &gr, out_buf, out_cap);
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getgruuid") || !strcmp(rpc_name, "getgruuid_r")) {
        uint32_t gid = 0;
        if (has_uuid && parse_gr_uuid(req_uuid, &gid)) {
            LibinfoGroup gr;
            if (lookup_group(task, 1, gid, NULL, &gr))
                return write_group_reply(rpc_version, &gr, out_buf, out_cap);
        }
        return write_not_found(rpc_version, out_buf, out_cap);
    }
    if (!strcmp(rpc_name, "getgrouplist")) {
        int32_t gids[LIBINFO_GROUPS_MAX];
        size_t n = collect_grouplist(task, home, has_name ? req_name : NULL, req_ngroups, gids);
        DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
        darwin_xpc_write_header(&w);
        size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_i64(&w, "rpc_version", rpc_version);
        darwin_xpc_write_kv_i64(&w, "count", (int64_t)n);
        darwin_xpc_write_kv_data(&w, "groups", gids, n * sizeof(gids[0]));
        darwin_xpc_end_container(&w, root, 3u);
        return w.overflow ? 0 : w.pos;
    }

    return write_not_found(rpc_version, out_buf, out_cap);
}
