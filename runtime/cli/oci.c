// Native OCI Distribution v2 puller, ELFROOT3 packer, and VMIAHTML1 bundler (cli/oci.h).
// Linked only into native CLI targets ([cli-main] in sources.txt); zero bytes in vmia.wasm.

#include "oci.h"
#include "environment.h"

#include "core/fetch/fetch.h"
#include "core/instance/launch.h"
#include "core/util/archive.h"
#include "core/util/byte_stream.h"
#include "core/util/sha256.h"
#include "core/util/tar.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OCI_BLOB_MAX = 512u << 20,      // 512 MiB per layer
    OCI_MANIFEST_MAX = 4u << 20,    // 4 MiB manifest / token JSON
    OCI_LAYERS_MAX = 128,
    VMIAHTML_PAGE = 4096,
    VMIAHTML_FOOTER = 256,
};

static const char OCI_MANIFEST_ACCEPT[] =
    "application/vnd.oci.image.index.v1+json, "
    "application/vnd.docker.distribution.manifest.list.v2+json, "
    "application/vnd.oci.image.manifest.v1+json, "
    "application/vnd.docker.distribution.manifest.v2+json";

// ---- Dynamic byte buffer ------------------------------------------------------------------------

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} MemBuf;

static int membuf_append(MemBuf *b, const void *src, size_t n) {
    if (!n) return 0;
    if (b->len + n + 1 > b->cap) {
        size_t next = b->cap ? b->cap * 2 : 4096;
        while (next < b->len + n + 1) next *= 2;
        unsigned char *grown = realloc(b->data, next);
        if (!grown) return -1;
        b->data = grown;
        b->cap = next;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = 0;
    return 0;
}

static int membuf_sink_write(void *ctx, const void *data, size_t size) {
    return membuf_append(ctx, data, size);
}

static void membuf_free(MemBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

// ---- Reference parsing & URL encoding -----------------------------------------------------------

typedef struct {
    char registry[256];
    char repo[512];
    char ref[256];
} OciRef;

int oci_looks_like_ref(const char *word) {
    if (!word || !*word) return 0;
    if (!strncmp(word, "http://", 7) || !strncmp(word, "https://", 8)) return 0;
    return strchr(word, ':') != NULL || strchr(word, '/') != NULL;
}

void oci_default_image_name(const char *ref, char *out, size_t cap) {
    if (!cap) return;
    const char *at = strchr(ref, '@');
    size_t len = at ? (size_t)(at - ref) : strlen(ref);
    const char *slash = NULL;
    for (size_t i = 0; i < len; ++i)
        if (ref[i] == '/') slash = ref + i;
    const char *start = slash ? slash + 1 : ref;
    size_t n = (size_t)((ref + len) - start);
    if (n >= cap) n = cap - 1;
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; ++i) {
        unsigned char c = (unsigned char)start[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-') out[o++] = (char)c;
        else out[o++] = '-';
    }
    if (!o) {
        snprintf(out, cap, "oci");
        return;
    }
    out[o] = 0;
}

// `text` into `out`, whole: -1 when it does not fit, so that a reference is never cut short.
static int copy_text(char *out, size_t cap, const char *text) {
    size_t length = strlen(text);
    if (length >= cap) return -1;
    memcpy(out, text, length + 1);
    return 0;
}

static int oci_parse_ref(const char *input, OciRef *out) {
    memset(out, 0, sizeof(*out));
    char buf[1024];
    if (copy_text(buf, sizeof(buf), input)) return -1;

    char *at = strchr(buf, '@');
    char digest[256] = {0};
    if (at) {
        *at = 0;
        if (copy_text(digest, sizeof(digest), at + 1)) return -1;
    }

    char *first_slash = strchr(buf, '/');
    const char *rest = buf;
    int has_registry = 0;
    if (first_slash) {
        size_t prefix_len = (size_t)(first_slash - buf);
        for (size_t i = 0; i < prefix_len; ++i) {
            if (buf[i] == '.' || buf[i] == ':') {
                has_registry = 1;
                break;
            }
        }
        if (prefix_len == 9 && !memcmp(buf, "localhost", 9)) has_registry = 1;
    }
    if (has_registry) {
        *first_slash = 0;
        if (copy_text(out->registry, sizeof(out->registry), buf)) return -1;
        rest = first_slash + 1;
    } else {
        (void)copy_text(out->registry, sizeof(out->registry), "registry-1.docker.io");
    }
    if (!strcmp(out->registry, "docker.io") || !strcmp(out->registry, "index.docker.io"))
        (void)copy_text(out->registry, sizeof(out->registry), "registry-1.docker.io");

    char repo_buf[512];
    if (copy_text(repo_buf, sizeof(repo_buf), rest)) return -1;
    char tag[256] = "latest";
    if (!digest[0]) {
        char *last_colon = strrchr(repo_buf, ':');
        char *last_slash = strrchr(repo_buf, '/');
        if (last_colon && (!last_slash || last_colon > last_slash)) {
            *last_colon = 0;
            if (copy_text(tag, sizeof(tag), last_colon + 1)) return -1;
        }
    }
    int official = !strcmp(out->registry, "registry-1.docker.io") && !strchr(repo_buf, '/');
    if (snprintf(out->repo, sizeof(out->repo), "%s%s", official ? "library/" : "", repo_buf) >= (int)sizeof(out->repo))
        return -1;
    if (copy_text(out->ref, sizeof(out->ref), digest[0] ? digest : tag)) return -1;
    return out->repo[0] && out->ref[0] ? 0 : -1;
}

static void url_encode(const char *src, char *dst, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *src && o + 1 < cap; ++src) {
        unsigned char c = (unsigned char)*src;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else if (o + 3 < cap) {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        } else {
            break;
        }
    }
    dst[o] = 0;
}

// ---- Minimal JSON helpers for OCI manifests & Bearer token responses ----------------------------

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

static const char *json_read_string(const char *p, char *out, size_t cap) {
    p = json_skip_ws(p);
    if (*p != '"') return NULL;
    ++p;
    size_t o = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        if (out && o + 1 < cap) out[o++] = c;
    }
    if (*p != '"') return NULL;
    if (out && cap) out[o] = 0;
    return p + 1;
}

static const char *json_skip_value(const char *p) {
    p = json_skip_ws(p);
    if (*p == '"') return json_read_string(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        char open = *p++, close = open == '{' ? '}' : ']';
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '"') {
                p = json_read_string(p, NULL, 0);
                if (!p) return NULL;
                continue;
            }
            if (*p == open) ++depth;
            else if (*p == close) --depth;
            ++p;
        }
        return depth == 0 ? p : NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) ++p;
    return p;
}

// Finds key `want` at the top level of JSON object starting at `obj` ('{').
// Returns pointer to the value, or NULL.
static const char *json_obj_find(const char *obj, const char *want) {
    const char *p = json_skip_ws(obj);
    if (*p != '{') return NULL;
    ++p;
    char key[128];
    while (*p) {
        p = json_skip_ws(p);
        if (*p == '}') return NULL;
        p = json_read_string(p, key, sizeof(key));
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p != ':') return NULL;
        p = json_skip_ws(p + 1);
        if (!strcmp(key, want)) return p;
        p = json_skip_value(p);
        if (!p) return NULL;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return NULL;
}

static int json_obj_string(const char *obj, const char *want, char *out, size_t cap) {
    const char *v = json_obj_find(obj, want);
    return v && json_read_string(v, out, cap) ? 0 : -1;
}

// ---- OCI HTTP client with Bearer challenge ------------------------------------------------------

typedef struct {
    char host[256];
    char scheme[16];
    char token[4096];
    int allow_http;
} OciClient;

static void parse_bearer_param(const char *www, const char *key, char *out, size_t cap) {
    out[0] = 0;
    size_t klen = strlen(key);
    const char *p = www;
    while ((p = strstr(p, key)) != NULL) {
        if (p[klen] == '=' && p[klen + 1] == '"') {
            p += klen + 2;
            size_t o = 0;
            while (*p && *p != '"' && o + 1 < cap) out[o++] = *p++;
            out[o] = 0;
            return;
        }
        p += klen;
    }
}

static int oci_fetch_bearer_token(OciClient *c, const char *www, char *message, size_t cap) {
    char realm[512], service[256], scope[512];
    parse_bearer_param(www, "realm", realm, sizeof(realm));
    parse_bearer_param(www, "service", service, sizeof(service));
    parse_bearer_param(www, "scope", scope, sizeof(scope));
    if (!realm[0]) {
        snprintf(message, cap, "OCI 401 challenge missing Bearer realm");
        return -1;
    }
    char esc_svc[512] = {0}, esc_scope[1024] = {0}, url[2048];
    url_encode(service, esc_svc, sizeof(esc_svc));
    url_encode(scope, esc_scope, sizeof(esc_scope));
    int has_q = strchr(realm, '?') != NULL;
    if (service[0] && scope[0])
        snprintf(url, sizeof(url), "%s%cservice=%s&scope=%s", realm, has_q ? '&' : '?', esc_svc, esc_scope);
    else if (service[0])
        snprintf(url, sizeof(url), "%s%cservice=%s", realm, has_q ? '&' : '?', esc_svc);
    else
        snprintf(url, sizeof(url), "%s", realm);

    FetchSettings settings;
    environment_fetch_settings(&settings, OCI_MANIFEST_MAX);
    FetchHeaders hdrs = {.accept = "application/json", .allow_http = c->allow_http};
    MemBuf body = {0};
    ByteSink sink = {membuf_sink_write, &body};
    int rc = fetch_url_ex(&settings, url, &hdrs, &sink, NULL, message, cap);
    if (rc != 0) {
        membuf_free(&body);
        return -1;
    }
    int ok = json_obj_string((const char *)body.data, "token", c->token, sizeof(c->token)) == 0 ||
             json_obj_string((const char *)body.data, "access_token", c->token, sizeof(c->token)) == 0;
    membuf_free(&body);
    if (!ok) {
        snprintf(message, cap, "OCI token response missing token field");
        return -1;
    }
    return 0;
}

static int oci_get(OciClient *c, const char *path, const char *accept, const ByteSink *sink,
                   uint64_t max_bytes, char *message, size_t cap) {
    char url[1536];
    if (snprintf(url, sizeof(url), "%s://%s%s", c->scheme, c->host, path) >= (int)sizeof(url)) {
        snprintf(message, cap, "OCI request URL too long");
        return -1;
    }
    FetchSettings settings;
    environment_fetch_settings(&settings, max_bytes);

    for (int attempt = 0; attempt < 2; ++attempt) {
        char auth[4200] = {0};
        if (c->token[0]) snprintf(auth, sizeof(auth), "Bearer %s", c->token);
        FetchHeaders hdrs = {
            .accept = accept,
            .authorization = auth[0] ? auth : NULL,
            .allow_http = c->allow_http,
        };
        FetchResponse resp = {0};
        int rc = fetch_url_ex(&settings, url, &hdrs, sink, &resp, message, cap);
        if (rc == 0) return 0;
        if (rc == 1 && attempt == 0 && resp.www_authenticate[0]) {
            if (oci_fetch_bearer_token(c, resp.www_authenticate, message, cap) != 0) return -1;
            continue;
        }
        // The status leads; a URL longer than the message ends with "...".
        if (!message[0] && snprintf(message, cap, "HTTP %d for %s", resp.status, url) >= (int)cap && cap > 4)
            memcpy(message + cap - 4, "...", 4);
        return -1;
    }
    return -1;
}

// ---- In-memory OCI layer tree with whiteouts & ELFROOT3 writer ----------------------------------

typedef struct {
    char *path; // normalized "/a/b"
    uint32_t mode;
    uint32_t mtime;
    uint32_t uid, gid;
    unsigned char *data;
    size_t len;
    int removed;
} OciEntry;

typedef struct {
    OciEntry *items;
    size_t count;
    size_t cap;
    // Active tar file being streamed
    OciEntry *cur;
    size_t cur_cap;
    int skip_cur;
} OciTree;

static void oci_tree_free(OciTree *t) {
    for (size_t i = 0; i < t->count; ++i) {
        free(t->items[i].path);
        free(t->items[i].data);
    }
    free(t->items);
    memset(t, 0, sizeof(*t));
}

static OciEntry *oci_tree_find(OciTree *t, const char *path) {
    for (size_t i = 0; i < t->count; ++i)
        if (!t->items[i].removed && !strcmp(t->items[i].path, path)) return &t->items[i];
    return NULL;
}

static void oci_tree_remove_subtree(OciTree *t, const char *path) {
    size_t n = strlen(path);
    for (size_t i = 0; i < t->count; ++i) {
        if (t->items[i].removed) continue;
        if (!strcmp(t->items[i].path, path) ||
            (!strncmp(t->items[i].path, path, n) && t->items[i].path[n] == '/'))
            t->items[i].removed = 1;
    }
}

static void oci_tree_remove_children(OciTree *t, const char *dir) {
    size_t n = strlen(dir);
    for (size_t i = 0; i < t->count; ++i) {
        if (t->items[i].removed) continue;
        if (n == 1 && dir[0] == '/') {
            t->items[i].removed = 1;
        } else if (!strncmp(t->items[i].path, dir, n) && t->items[i].path[n] == '/') {
            t->items[i].removed = 1;
        }
    }
}

static OciEntry *oci_tree_put(OciTree *t, const char *path, uint32_t mode, uint32_t uid, uint32_t gid) {
    OciEntry *e = oci_tree_find(t, path);
    if (e) {
        free(e->data);
        e->data = NULL;
        e->len = 0;
        e->mode = mode;
        e->uid = uid;
        e->gid = gid;
        return e;
    }
    if (t->count == t->cap) {
        size_t next = t->cap ? t->cap * 2 : 256;
        OciEntry *grown = realloc(t->items, next * sizeof(*grown));
        if (!grown) return NULL;
        t->items = grown;
        t->cap = next;
    }
    e = &t->items[t->count++];
    memset(e, 0, sizeof(*e));
    e->path = strdup(path);
    if (!e->path) {
        --t->count;
        return NULL;
    }
    e->mode = mode;
    e->uid = uid;
    e->gid = gid;
    return e;
}

static int oci_tree_ensure_parents(OciTree *t, const char *path) {
    char buf[4096];
    if (snprintf(buf, sizeof(buf), "%s", path) >= (int)sizeof(buf)) return -1;
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') {
            *p = 0;
            if (!oci_tree_find(t, buf) && !oci_tree_put(t, buf, 0040755u, 0, 0)) return -1;
            *p = '/';
        }
    }
    return 0;
}

static int oci_tar_entry(void *ctx, const TarEntry *e) {
    OciTree *t = ctx;
    t->cur = NULL;
    t->cur_cap = 0;
    t->skip_cur = 1;
    if (!e->path || !e->path[0]) return 0;

    char full[4096];
    if (snprintf(full, sizeof(full), "/%s", e->path) >= (int)sizeof(full)) return 0;

    const char *slash = strrchr(full, '/');
    const char *base = slash ? slash + 1 : full;
    if (!strcmp(base, ".wh..wh..opq")) {
        char dir[4096];
        if (slash == full) snprintf(dir, sizeof(dir), "/");
        else {
            size_t dlen = (size_t)(slash - full);
            memcpy(dir, full, dlen);
            dir[dlen] = 0;
        }
        oci_tree_remove_children(t, dir);
        return 0;
    }
    if (!strncmp(base, ".wh.", 4)) {
        char victim[4096];
        size_t dlen = (size_t)(slash - full);
        if (dlen == 0) snprintf(victim, sizeof(victim), "/%s", base + 4);
        else snprintf(victim, sizeof(victim), "%.*s/%s", (int)dlen, full, base + 4);
        oci_tree_remove_subtree(t, victim);
        return 0;
    }

    if (oci_tree_ensure_parents(t, full)) return 1;
    uint32_t perm = e->mode & 07777u;
    uint32_t mtime = e->mtime <= 0 ? 0u : (e->mtime > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)e->mtime);

    if (e->type == TAR_DIRECTORY) {
        OciEntry *ent = oci_tree_put(t, full, 0040000u | perm, e->uid, e->gid);
        if (!ent) return 1;
        ent->mtime = mtime;
        return 0;
    }
    if (e->type == TAR_SYMLINK) {
        OciEntry *ent = oci_tree_put(t, full, 0120000u | perm, e->uid, e->gid);
        if (!ent) return 1;
        ent->mtime = mtime;
        size_t l = strlen(e->link);
        ent->data = malloc(l ? l : 1);
        if (!ent->data) return 1;
        memcpy(ent->data, e->link, l);
        ent->len = l;
        return 0;
    }
    if (e->type == TAR_HARDLINK) {
        char src[4096];
        if (snprintf(src, sizeof(src), "/%s", e->link) >= (int)sizeof(src)) return 0;
        OciEntry *first = oci_tree_find(t, src);
        if (!first) return 0;
        // Copy fields before oci_tree_put (which may realloc t->items)
        size_t flen = first->len;
        unsigned char *copy = malloc(flen ? flen : 1);
        if (!copy) return 1;
        if (flen) memcpy(copy, first->data, flen);
        OciEntry *ent = oci_tree_put(t, full, 0100000u | perm, e->uid, e->gid);
        if (!ent) {
            free(copy);
            return 1;
        }
        ent->mtime = mtime;
        ent->data = copy;
        ent->len = flen;
        return 0;
    }
    if (e->type == TAR_FILE) {
        OciEntry *ent = oci_tree_put(t, full, 0100000u | perm, e->uid, e->gid);
        if (!ent) return 1;
        ent->mtime = mtime;
        if (e->size > 0) {
            ent->data = malloc((size_t)e->size);
            if (!ent->data) return 1;
            t->cur_cap = (size_t)e->size;
        }
        t->cur = ent;
        t->skip_cur = 0;
        return 0;
    }
    return 0;
}

static int oci_tar_data(void *ctx, const void *bytes, size_t size) {
    OciTree *t = ctx;
    if (t->skip_cur || !t->cur || !size) return 0;
    if (t->cur->len + size > t->cur_cap) {
        size_t next = t->cur->len + size;
        unsigned char *grown = realloc(t->cur->data, next);
        if (!grown) return 1;
        t->cur->data = grown;
        t->cur_cap = next;
    }
    memcpy(t->cur->data + t->cur->len, bytes, size);
    t->cur->len += size;
    return 0;
}

static int oci_tar_end(void *ctx) {
    OciTree *t = ctx;
    t->cur = NULL;
    t->cur_cap = 0;
    t->skip_cur = 1;
    return 0;
}

static long oci_file_read(void *ctx, void *buf, size_t cap) {
    FILE *f = ctx;
    size_t got = fread(buf, 1, cap, f);
    return got || !ferror(f) ? (long)got : -1;
}

static int oci_apply_layer_file(OciTree *t, const char *blob_path) {
    FILE *f = fopen(blob_path, "rb");
    if (!f) {
        fprintf(stderr, "vmia: cannot open %s\n", blob_path);
        return -1;
    }
    ByteSource src = {oci_file_read, f};
    TarVisitor vis = {oci_tar_entry, oci_tar_data, oci_tar_end, t};
    char msg[512];
    int rc = archive_read(&src, &vis, msg, sizeof(msg));
    (void)fclose(f);
    if (rc != 0) {
        fprintf(stderr, "vmia: cannot unpack layer %s: %s\n", blob_path, rc < 0 ? msg : "out of memory");
        return -1;
    }
    return 0;
}

static void oci_tree_strip_bloat(OciTree *t) {
    static const char *prefixes[] = {
        "/usr/share/doc/", "/usr/share/man/", "/usr/share/info/",
        "/var/cache/apk/", "/var/lib/apt/lists/",
    };
    for (size_t i = 0; i < t->count; ++i) {
        if (t->items[i].removed) continue;
        for (size_t j = 0; j < sizeof(prefixes) / sizeof(*prefixes); ++j) {
            if (!strncmp(t->items[i].path, prefixes[j], strlen(prefixes[j]))) {
                t->items[i].removed = 1;
                break;
            }
        }
    }
}

static int cmp_entry_ptr(const void *a, const void *b) {
    const OciEntry *ea = *(const OciEntry *const *)a;
    const OciEntry *eb = *(const OciEntry *const *)b;
    return strcmp(ea->path, eb->path);
}

static void put_u32_le(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static void put_u64_le(unsigned char *p, uint64_t v) {
    put_u32_le(p, (uint32_t)(v & 0xffffffffu));
    put_u32_le(p + 4, (uint32_t)(v >> 32));
}

static int oci_write_elfroot3(OciTree *t, const char *out_path) {
    OciEntry **sorted = malloc((t->count ? t->count : 1) * sizeof(*sorted));
    if (!sorted) return -1;
    size_t n = 0;
    for (size_t i = 0; i < t->count; ++i)
        if (!t->items[i].removed) sorted[n++] = &t->items[i];
    qsort(sorted, n, sizeof(*sorted), cmp_entry_ptr);

    uint64_t pool_start = 24u + (uint64_t)n * 40u;
    uint64_t pool_size = 0;
    for (size_t i = 0; i < n; ++i) pool_size += strlen(sorted[i]->path) + 1;
    uint64_t pool_end = pool_start + pool_size;

    InstanceFile *file = instance_file_begin(out_path);
    if (!file) {
        free(sorted);
        return -1;
    }

    unsigned char hdr[24];
    memcpy(hdr, "ELFROOT3", 8);
    put_u64_le(hdr + 8, (uint64_t)n);
    put_u64_le(hdr + 16, pool_end);
    int failed = instance_file_write(file, hdr, sizeof(hdr));

    uint64_t path_off = pool_start;
    uint64_t data_off = pool_end;
    for (size_t i = 0; !failed && i < n; ++i) {
        unsigned char rec[40];
        uint64_t len = (uint64_t)sorted[i]->len;
        put_u64_le(rec + 0, path_off);
        put_u64_le(rec + 8, data_off);
        put_u64_le(rec + 16, len);
        put_u32_le(rec + 24, sorted[i]->mode);
        put_u32_le(rec + 28, sorted[i]->mtime);
        put_u32_le(rec + 32, sorted[i]->uid);
        put_u32_le(rec + 36, sorted[i]->gid);
        failed = instance_file_write(file, rec, sizeof(rec));
        path_off += strlen(sorted[i]->path) + 1;
        data_off += len;
    }
    for (size_t i = 0; !failed && i < n; ++i)
        failed = instance_file_write(file, sorted[i]->path, strlen(sorted[i]->path) + 1);
    for (size_t i = 0; !failed && i < n; ++i)
        if (sorted[i]->len) failed = instance_file_write(file, sorted[i]->data, sorted[i]->len);

    free(sorted);
    if (failed) {
        instance_file_abort(file);
        return -1;
    }
    return instance_file_commit(file) ? -1 : 0;
}

// ---- Manifest parsing & blob caching ------------------------------------------------------------

static int select_platform_digest(const char *index_json, const char *req_arch,
                                  char *digest_out, size_t dcap,
                                  char *chosen_arch_out, size_t acap) {
    const char *arr = json_obj_find(index_json, "manifests");
    if (!arr) return 0; // not an index
    arr = json_skip_ws(arr);
    if (*arr != '[') return 0;

    const char *prefs[2];
    int nprefs = 0;
    if (!req_arch || !strcmp(req_arch, "auto")) {
        prefs[0] = "arm64";
        prefs[1] = "amd64";
        nprefs = 2;
    } else {
        prefs[0] = req_arch;
        nprefs = 1;
    }

    for (int pi = 0; pi < nprefs; ++pi) {
        const char *p = arr + 1;
        while (*p) {
            p = json_skip_ws(p);
            if (*p == ']') break;
            if (*p != '{') break;
            const char *obj = p;
            const char *plat = json_obj_find(obj, "platform");
            char os_name[32] = {0}, arch_name[32] = {0}, variant[32] = {0}, dig[128] = {0};
            if (plat && json_obj_string(plat, "os", os_name, sizeof(os_name)) == 0 &&
                json_obj_string(plat, "architecture", arch_name, sizeof(arch_name)) == 0 &&
                json_obj_string(obj, "digest", dig, sizeof(dig)) == 0) {
                json_obj_string(plat, "variant", variant, sizeof(variant));
                if (!strcmp(os_name, "linux") && !strcmp(arch_name, prefs[pi]) && strcmp(variant, "v7") != 0) {
                    snprintf(digest_out, dcap, "%s", dig);
                    snprintf(chosen_arch_out, acap, "%s", arch_name);
                    return 1;
                }
            }
            p = json_skip_value(obj);
            if (!p) break;
            p = json_skip_ws(p);
            if (*p == ',') ++p;
        }
    }
    return -1;
}

static int parse_layer_digests(const char *manifest_json, char digests[][128], int max_layers) {
    if (!manifest_json) return 0; // an empty answer: no manifest
    const char *arr = json_obj_find(manifest_json, "layers");
    if (!arr) return 0;
    arr = json_skip_ws(arr);
    if (*arr != '[') return 0;
    int count = 0;
    const char *p = arr + 1;
    while (*p && count < max_layers) {
        p = json_skip_ws(p);
        if (*p == ']') break;
        if (*p != '{') break;
        if (json_obj_string(p, "digest", digests[count], 128) == 0) ++count;
        p = json_skip_value(p);
        if (!p) break;
        p = json_skip_ws(p);
        if (*p == ',') ++p;
    }
    return count;
}

static int verify_file_sha256(const char *path, const char *expected_hex) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    Sha256 h;
    sha256_init(&h);
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) sha256_update(&h, buf, n);
    int err = ferror(f);
    (void)fclose(f);
    if (err) return -1;
    unsigned char dig[SHA256_DIGEST_BYTES];
    sha256_final(&h, dig);
    char hex[2 * SHA256_DIGEST_BYTES + 1];
    for (int i = 0; i < SHA256_DIGEST_BYTES; ++i) snprintf(hex + 2 * i, 3, "%02x", dig[i]);
    return strcmp(hex, expected_hex) == 0 ? 0 : -1;
}

static int oci_file_sink(void *file, const void *data, size_t size) {
    return instance_file_write(file, data, size);
}

int oci_pull_to_pack(const char *state_dir, const char *image_ref, const char *arch,
                     const char *mirror, const char *bearer_token, int strip_bloat,
                     const char *out_pack_path, char *chosen_arch_out, size_t chosen_cap) {
    OciRef ref;
    if (oci_parse_ref(image_ref, &ref)) {
        fprintf(stderr, "vmia: invalid OCI image reference '%s'\n", image_ref);
        return INSTANCE_FAILED;
    }
    OciClient client = {0};
    const char *host = (mirror && *mirror) ? mirror : ref.registry;
    if (!strncmp(host, "http://", 7)) {
        snprintf(client.scheme, sizeof(client.scheme), "http");
        snprintf(client.host, sizeof(client.host), "%s", host + 7);
        client.allow_http = 1;
    } else if (!strncmp(host, "https://", 8)) {
        snprintf(client.scheme, sizeof(client.scheme), "https");
        snprintf(client.host, sizeof(client.host), "%s", host + 8);
    } else {
        snprintf(client.scheme, sizeof(client.scheme), "%s",
                 !strncmp(host, "localhost", 9) ? "http" : "https");
        snprintf(client.host, sizeof(client.host), "%s", host);
        client.allow_http = !strncmp(host, "localhost", 9);
    }
    if (bearer_token && *bearer_token) snprintf(client.token, sizeof(client.token), "%s", bearer_token);

    char chosen_arch[32];
    snprintf(chosen_arch, sizeof(chosen_arch), "%s", (arch && strcmp(arch, "auto")) ? arch : "arm64");

    fprintf(stderr, "vmia: pulling %s/%s:%s (arch=%s)\n", client.host, ref.repo, ref.ref,
            arch ? arch : "auto");

    char path[1024], msg[512] = {0};
    snprintf(path, sizeof(path), "/v2/%s/manifests/%s", ref.repo, ref.ref);
    MemBuf manifest = {0};
    ByteSink msink = {membuf_sink_write, &manifest};
    if (oci_get(&client, path, OCI_MANIFEST_ACCEPT, &msink, OCI_MANIFEST_MAX, msg, sizeof(msg))) {
        fprintf(stderr, "vmia: cannot fetch manifest for %s: %s\n", image_ref, msg);
        membuf_free(&manifest);
        return INSTANCE_FAILED;
    }

    char plat_digest[128] = {0};
    int idx_rc = select_platform_digest((const char *)manifest.data, arch,
                                        plat_digest, sizeof(plat_digest),
                                        chosen_arch, sizeof(chosen_arch));
    if (idx_rc < 0) {
        fprintf(stderr, "vmia: no linux/%s manifest in %s\n", arch ? arch : "auto", image_ref);
        membuf_free(&manifest);
        return INSTANCE_FAILED;
    }
    if (idx_rc == 1) {
        fprintf(stderr, "vmia: selected linux/%s (%.19s...)\n", chosen_arch, plat_digest);
        membuf_free(&manifest);
        snprintf(path, sizeof(path), "/v2/%s/manifests/%s", ref.repo, plat_digest);
        if (oci_get(&client, path, OCI_MANIFEST_ACCEPT, &msink, OCI_MANIFEST_MAX, msg, sizeof(msg))) {
            fprintf(stderr, "vmia: cannot fetch platform manifest: %s\n", msg);
            membuf_free(&manifest);
            return INSTANCE_FAILED;
        }
    }

    char layers[OCI_LAYERS_MAX][128];
    int nlayers = parse_layer_digests((const char *)manifest.data, layers, OCI_LAYERS_MAX);
    membuf_free(&manifest);
    if (nlayers <= 0) {
        fprintf(stderr, "vmia: manifest for %s has no layers\n", image_ref);
        return INSTANCE_FAILED;
    }

    char cache_dir[ENVIRONMENT_PATH_MAX];
    if (snprintf(cache_dir, sizeof(cache_dir), "%s/oci-cache", state_dir) >= (int)sizeof(cache_dir) ||
        instance_make_directory(cache_dir)) {
        return INSTANCE_FAILED;
    }

    OciTree tree = {0};
    int status = 0;
    for (int i = 0; i < nlayers; ++i) {
        const char *colon = strchr(layers[i], ':');
        const char *hex = colon ? colon + 1 : layers[i];
        char blob_path[ENVIRONMENT_PATH_MAX];
        if (snprintf(blob_path, sizeof(blob_path), "%s/sha256_%s.blob", cache_dir, hex) >= (int)sizeof(blob_path)) {
            status = INSTANCE_FAILED;
            break;
        }
        if (instance_path_kind(blob_path) != INSTANCE_PATH_FILE) {
            fprintf(stderr, "vmia: [%d/%d] fetching layer %.19s...\n", i + 1, nlayers, layers[i]);
            InstanceFile *bf = instance_file_begin(blob_path);
            if (!bf) {
                status = INSTANCE_FAILED;
                break;
            }
            ByteSink bsink = {oci_file_sink, bf};
            snprintf(path, sizeof(path), "/v2/%s/blobs/%s", ref.repo, layers[i]);
            msg[0] = 0;
            if (oci_get(&client, path, "*/*", &bsink, OCI_BLOB_MAX, msg, sizeof(msg))) {
                fprintf(stderr, "vmia: layer fetch failed: %s\n", msg);
                instance_file_abort(bf);
                status = INSTANCE_FAILED;
                break;
            }
            if (instance_file_commit(bf)) {
                status = INSTANCE_FAILED;
                break;
            }
            if (!strncmp(layers[i], "sha256:", 7) && verify_file_sha256(blob_path, hex) != 0) {
                fprintf(stderr, "vmia: SHA-256 mismatch for layer %s\n", layers[i]);
                (void)remove(blob_path);
                status = INSTANCE_FAILED;
                break;
            }
        } else {
            fprintf(stderr, "vmia: [%d/%d] cached layer %.19s...\n", i + 1, nlayers, layers[i]);
        }
        if (oci_apply_layer_file(&tree, blob_path) != 0) {
            status = INSTANCE_FAILED;
            break;
        }
    }

    if (!status) {
        if (strip_bloat) oci_tree_strip_bloat(&tree);
        if (oci_write_elfroot3(&tree, out_pack_path) != 0) {
            fprintf(stderr, "vmia: cannot write ELFROOT3 pack %s\n", out_pack_path);
            status = INSTANCE_FAILED;
        } else if (chosen_arch_out && chosen_cap) {
            snprintf(chosen_arch_out, chosen_cap, "%s", chosen_arch);
        }
    }
    oci_tree_free(&tree);
    return status;
}

// ---- Pure-C VMIAHTML1 rootfs slot patcher -------------------------------------------------------

static char *base64_encode(const unsigned char *src, size_t len, size_t *out_len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((len + 2) / 3) * 4;
    char *out = malloc(olen + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i < len) {
        uint32_t a = src[i++];
        uint32_t b = i < len ? src[i++] : 0;
        uint32_t c = i < len ? src[i++] : 0;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[o++] = tbl[(t >> 18) & 63];
        out[o++] = tbl[(t >> 12) & 63];
        out[o++] = (i > len + 1) ? '=' : tbl[(t >> 6) & 63];
        out[o++] = (i > len) ? '=' : tbl[t & 63];
    }
    // Fix padding for len % 3 == 1 or 2
    if (len % 3 == 1) {
        out[olen - 2] = '=';
        out[olen - 1] = '=';
    } else if (len % 3 == 2) {
        out[olen - 1] = '=';
    }
    out[olen] = 0;
    if (out_len) *out_len = olen;
    return out;
}

// Reads a JSON array of integers `[a, b, ...]` and returns element `idx`.
static int json_array_u64(const char *arr, int idx, uint64_t *out) {
    const char *p = json_skip_ws(arr);
    if (*p != '[') return -1;
    ++p;
    for (int i = 0; i <= idx; ++i) {
        p = json_skip_ws(p);
        char *end = NULL;
        unsigned long long v = strtoull(p, &end, 10);
        if (!end || end == p) return -1;
        if (i == idx) {
            *out = (uint64_t)v;
            return 0;
        }
        p = json_skip_ws(end);
        if (*p != ',') return -1;
        ++p;
    }
    return -1;
}

// The size of the regular file `file`, which is then read from its start; -1 when it cannot be had
// (a pipe, a device), whose bytes could not be read twice.
static long oci_file_size(FILE *file) {
    if (fseek(file, 0, SEEK_END)) return -1;
    long size = ftell(file);
    return size >= 0 && !fseek(file, 0, SEEK_SET) ? size : -1;
}

static int oci_patch_html_template(const char *template_path, const char *pack_path, const char *out_html) {
    FILE *tf = fopen(template_path, "rb");
    if (!tf) {
        fprintf(stderr, "vmia: cannot open VMIAHTML1 template '%s'\n", template_path);
        return INSTANCE_FAILED;
    }
    long tsize = oci_file_size(tf);
    if (tsize < VMIAHTML_FOOTER) {
        (void)fclose(tf);
        fprintf(stderr, "vmia: '%s' is not a valid VMIAHTML1 file\n", template_path);
        return INSTANCE_FAILED;
    }
    char footer_in[VMIAHTML_FOOTER + 1];
    if (fseek(tf, tsize - VMIAHTML_FOOTER, SEEK_SET) || fread(footer_in, 1, VMIAHTML_FOOTER, tf) != VMIAHTML_FOOTER) {
        (void)fclose(tf);
        return INSTANCE_FAILED;
    }
    footer_in[VMIAHTML_FOOTER] = 0;
    const char *marker = strstr(footer_in, "<!-- VMIAHTML1 ");
    if (!marker) {
        (void)fclose(tf);
        fprintf(stderr, "vmia: '%s' missing VMIAHTML1 footer\n", template_path);
        return INSTANCE_FAILED;
    }
    const char *meta_json = marker + 15;
    uint64_t shell_off = 0, shell_len = 0, wasm_off = 0, wasm_len = 0, wasm_raw = 0, rootfs_off = 0;
    const char *shell_arr = json_obj_find(meta_json, "shell");
    const char *wasm_arr = json_obj_find(meta_json, "wasm");
    const char *rootfs_arr = json_obj_find(meta_json, "rootfs");
    if (!shell_arr || !wasm_arr ||
        json_array_u64(shell_arr, 0, &shell_off) || json_array_u64(shell_arr, 1, &shell_len) ||
        json_array_u64(wasm_arr, 0, &wasm_off) || json_array_u64(wasm_arr, 1, &wasm_len) ||
        json_array_u64(wasm_arr, 2, &wasm_raw)) {
        (void)fclose(tf);
        fprintf(stderr, "vmia: malformed VMIAHTML1 directory in '%s'\n", template_path);
        return INSTANCE_FAILED;
    }
    char wasm_sha[32] = "0000000000000000";
    // Extract 4th element (sha string) of wasm array
    const char *q = wasm_arr;
    int quotes = 0;
    while (*q && *q != ']') {
        if (*q == '"') {
            if (++quotes == 1) json_read_string(q, wasm_sha, sizeof(wasm_sha));
            break;
        }
        ++q;
    }
    if (rootfs_arr && json_array_u64(rootfs_arr, 0, &rootfs_off) == 0) {
        // use existing rootfs offset
    } else {
        rootfs_off = wasm_off + wasm_len;
    }
    if ((long)rootfs_off > tsize) {
        (void)fclose(tf);
        fprintf(stderr, "vmia: invalid rootfs offset in '%s'\n", template_path);
        return INSTANCE_FAILED;
    }

    // Read prefix (shell + wasm slots)
    unsigned char *prefix = malloc((size_t)rootfs_off);
    if (!prefix) {
        (void)fclose(tf);
        return INSTANCE_FAILED;
    }
    size_t pread = fseek(tf, 0, SEEK_SET) ? 0 : fread(prefix, 1, (size_t)rootfs_off, tf);
    (void)fclose(tf);
    if (pread != (size_t)rootfs_off) {
        free(prefix);
        return INSTANCE_FAILED;
    }

    // Read pack file
    FILE *pf = fopen(pack_path, "rb");
    if (!pf) {
        free(prefix);
        return INSTANCE_FAILED;
    }
    // A size it cannot have (-1) would be hashed and encoded as SIZE_MAX bytes of a one-byte buffer.
    long psize = oci_file_size(pf);
    unsigned char *pack = psize < 0 ? NULL : malloc(psize > 0 ? (size_t)psize : 1);
    if (!pack || (psize > 0 && fread(pack, 1, (size_t)psize, pf) != (size_t)psize)) {
        (void)fclose(pf);
        free(pack);
        free(prefix);
        return INSTANCE_FAILED;
    }
    (void)fclose(pf);

    // SHA-256 (16 hex chars) + base64
    Sha256 h;
    sha256_init(&h);
    sha256_update(&h, pack, (size_t)psize);
    unsigned char dig[SHA256_DIGEST_BYTES];
    sha256_final(&h, dig);
    char sha16[17];
    for (int i = 0; i < 8; ++i) snprintf(sha16 + 2 * i, 3, "%02x", dig[i]);

    size_t b64_len = 0;
    char *b64 = base64_encode(pack, (size_t)psize, &b64_len);
    free(pack);
    if (!b64) {
        free(prefix);
        return INSTANCE_FAILED;
    }

    char open_tag[256];
    int open_len = snprintf(open_tag, sizeof(open_tag),
                            "<script type=\"text/plain\" id=\"vmia-rootfs\" data-encoding=\"base64\" "
                            "data-raw=\"%ld\" data-sha256=\"%s\">\n",
                            psize, sha16);
    static const char close_tag[] = "\n</script>\n";
    size_t block_len = (size_t)open_len + b64_len + sizeof(close_tag) - 1;
    size_t slot_len = ((block_len + VMIAHTML_PAGE - 1) / VMIAHTML_PAGE) * VMIAHTML_PAGE;
    size_t gap = slot_len - block_len;

    char footer_out[VMIAHTML_FOOTER];
    memset(footer_out, ' ', sizeof(footer_out));
    char json_dir[220];
    snprintf(json_dir, sizeof(json_dir),
             "{\"v\":1,\"shell\":[%llu,%llu],\"wasm\":[%llu,%llu,%llu,\"%s\"],"
             "\"rootfs\":[%llu,%zu,%ld,\"%s\"]}",
             (unsigned long long)shell_off, (unsigned long long)shell_len,
             (unsigned long long)wasm_off, (unsigned long long)wasm_len,
             (unsigned long long)wasm_raw, wasm_sha,
             (unsigned long long)rootfs_off, slot_len, psize, sha16);
    int flen = snprintf(footer_out, sizeof(footer_out), "<!-- VMIAHTML1 %s ", json_dir);
    if (flen > 0 && flen < VMIAHTML_FOOTER - 4) footer_out[flen] = ' ';
    memcpy(footer_out + VMIAHTML_FOOTER - 4, "-->\n", 4);

    InstanceFile *out = instance_file_begin(out_html);
    if (!out) {
        free(b64);
        free(prefix);
        return INSTANCE_FAILED;
    }
    int fail = instance_file_write(out, prefix, (size_t)rootfs_off);
    if (!fail) fail = instance_file_write(out, open_tag, (size_t)open_len);
    if (!fail) fail = instance_file_write(out, b64, b64_len);
    if (!fail) fail = instance_file_write(out, close_tag, sizeof(close_tag) - 1);
    if (!fail && gap > 0) {
        unsigned char *pad = malloc(gap);
        if (!pad) {
            fail = 1;
        } else {
            if (gap < 8) {
                memset(pad, '\n', gap);
            } else {
                memcpy(pad, "<!--", 4);
                memset(pad + 4, ' ', gap - 8);
                memcpy(pad + gap - 4, "-->\n", 4);
            }
            fail = instance_file_write(out, pad, gap);
            free(pad);
        }
    }
    if (!fail) fail = instance_file_write(out, footer_out, VMIAHTML_FOOTER);
    free(b64);
    free(prefix);
    if (fail) {
        instance_file_abort(out);
        return INSTANCE_FAILED;
    }
    if (instance_file_commit(out)) return INSTANCE_FAILED;
    fprintf(stderr, "vmia: wrote %s (%.2f MiB, VMIAHTML1 offline)\n",
            out_html, (double)(rootfs_off + slot_len + VMIAHTML_FOOTER) / 1048576.0);
    return 0;
}

// ---- `vmia oci2html` CLI entry point ------------------------------------------------------------

int oci_cmd_oci2html(const char *state_dir, const RunStrings *words) {
    const char *image = NULL, *output = NULL, *arch = "auto";
    const char *mirror = NULL, *token = NULL, *tmpl = NULL;
    int strip = 1, pack_only = 0;

    for (size_t i = 0; i < words->count; ++i) {
        const char *w = words->items[i];
        if (!strcmp(w, "-o") || !strcmp(w, "--output")) {
            if (++i >= words->count) {
                fputs("vmia: oci2html: -o requires a file path\n", stderr);
                return 2;
            }
            output = words->items[i];
        } else if (!strcmp(w, "--arch")) {
            if (++i >= words->count) return 2;
            arch = words->items[i];
        } else if (!strcmp(w, "--mirror")) {
            if (++i >= words->count) return 2;
            mirror = words->items[i];
        } else if (!strcmp(w, "--token")) {
            if (++i >= words->count) return 2;
            token = words->items[i];
        } else if (!strcmp(w, "--template")) {
            if (++i >= words->count) return 2;
            tmpl = words->items[i];
        } else if (!strcmp(w, "--no-strip")) {
            strip = 0;
        } else if (!strcmp(w, "--pack-only")) {
            pack_only = 1;
        } else if (w[0] == '-') {
            fprintf(stderr, "vmia: oci2html: unknown option '%s'\n", w);
            return 2;
        } else if (!image) {
            image = w;
        } else {
            fprintf(stderr, "vmia: oci2html: unexpected argument '%s'\n", w);
            return 2;
        }
    }

    if (!image || !output) {
        fputs("usage: vmia oci2html IMAGE -o OUT.html [--arch auto|arm64|amd64] [--mirror HOST] "
              "[--token TOK] [--template VMIAHTML1] [--no-strip] [--pack-only]\n",
              stderr);
        return 2;
    }

    char chosen_arch[32] = {0};
    if (pack_only) {
        int rc = oci_pull_to_pack(state_dir, image, arch, mirror, token, strip, output,
                                  chosen_arch, sizeof(chosen_arch));
        if (!rc) fprintf(stderr, "vmia: wrote %s (linux/%s ELFROOT3)\n", output, chosen_arch);
        return rc;
    }

    char default_tmpl[ENVIRONMENT_PATH_MAX];
    if (!tmpl) {
        snprintf(default_tmpl, sizeof(default_tmpl), "%s/wasm/template.html", state_dir);
        if (instance_path_kind(default_tmpl) == INSTANCE_PATH_FILE) tmpl = default_tmpl;
    }
    if (!tmpl) {
        fprintf(stderr,
                "vmia: oci2html needs a VMIAHTML1 template (--template FILE or %s)\n"
                "vmia: pass --pack-only to write an ELFROOT3 .pack file without a template\n",
                default_tmpl);
        return INSTANCE_FAILED;
    }

    char tmp_pack[ENVIRONMENT_PATH_MAX];
    if (snprintf(tmp_pack, sizeof(tmp_pack), "%s/oci-cache/oci2html.tmp.pack", state_dir) >= (int)sizeof(tmp_pack))
        return INSTANCE_FAILED;

    int rc = oci_pull_to_pack(state_dir, image, arch, mirror, token, strip, tmp_pack,
                              chosen_arch, sizeof(chosen_arch));
    if (rc) return rc;
    rc = oci_patch_html_template(tmpl, tmp_pack, output);
    (void)remove(tmp_pack);
    return rc;
}
