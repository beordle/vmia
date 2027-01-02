// cloudfs's stores at servers (http_store.h).

#include "core/fs/cloudfs/http_store.h"

#include "core/fs/cloudfs/image.h"
#include "core/linux_errno.h"
#include "core/util/json.h"
#include "core/util/sha256.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int cloudfs_plain_name(const char *text, int slashes) {
    for (const char *p = text; *p; ++p) {
        const int letter = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9');
        if (!letter && *p != '-' && *p != '_' && *p != '.' && !(slashes && *p == '/')) return 0;
    }
    return strcmp(text, ".") && strcmp(text, "..") && !strstr(text, "//");
}

int cloudfs_http_store_open(CloudfsHttpStore *store, FetchClient *client, const char *metadata_url, const char *objects_url) {
    store->why[0] = 0;
    store->metadata = fetch_session_new(client, metadata_url, 1, store->why, sizeof(store->why));
    if (!store->metadata) return -1;
    store->objects = fetch_session_new(client, objects_url, 1, store->why, sizeof(store->why));
    if (!store->objects) return -1;
    if (cloudfs_plain_name(fetch_session_target(store->metadata), 1) && cloudfs_plain_name(fetch_session_target(store->objects), 1))
        return 0;
    snprintf(store->why, sizeof(store->why), "a store's URL has a query, or characters in its path but letters, digits, '-', '_' and '.'");
    return -1;
}

void cloudfs_http_store_close(CloudfsHttpStore *store) {
    fetch_session_free(store->metadata);
    fetch_session_free(store->objects);
    store->metadata = store->objects = NULL;
}

void cloudfs_http_store_rest(const CloudfsHttpStore *store) {
    fetch_session_rest(store->metadata);
    fetch_session_rest(store->objects);
}

// ---- What both ask with

// An answer's text, with a NUL after it.
typedef struct {
    char *data;
    size_t size, capacity;
} Text;

static int text_write(void *context, const void *data, size_t size) {
    enum { TEXT_MOST = 16 << 20 };
    Text *text = context;
    if (size > TEXT_MOST - text->size) return -1;
    if (text->size + size + 1 > text->capacity) {
        size_t capacity = (text->size + size + 1) * 2;
        char *grown = realloc(text->data, capacity);
        if (!grown) return -1;
        text->data = grown;
        text->capacity = capacity;
    }
    memcpy(text->data + text->size, data, size);
    text->size += size;
    text->data[text->size] = 0;
    return 0;
}

// Of the path a session's URL has and what follows it, one with a '/' between.
static size_t path_size(const FetchSession *session) {
    size_t size = strlen(fetch_session_target(session));
    while (size && fetch_session_target(session)[size - 1] == '/') --size;
    return size;
}

static int read_credentials(CloudfsHttpStore *store, CloudfsCredentials **out) {
    store->why[0] = 0;
    *out = calloc(1, sizeof(**out));
    int error = *out ? store->credentials(store->context, *out) : -LINUX_ENOMEM;
    if (error) snprintf(store->why, sizeof(store->why), "cannot read the credentials");
    return error;
}

static void forget_credentials(CloudfsCredentials *credentials) {
    if (!credentials) return;
    volatile char *bytes = (volatile char *)credentials;
    for (size_t i = 0; i < sizeof(*credentials); ++i) bytes[i] = 0;
    free(credentials);
}

// What a status that is not a success is to the caller, when the answer's text says no more.
static int status_error(int status) {
    if (status / 100 == 5 || status == 429) return -LINUX_EAGAIN;
    return status == 401 || status == 403 ? -LINUX_EACCES : status == 404 ? -LINUX_ENOENT : -LINUX_EIO;
}

// ---- The metadata proxy ------------------------------------------------------------------------------
//
//   POST URL/sessions/SESSION/open                                  {"term", "version", "committed_term",
//                                                                    "log_position", "pack_count"}
//   GET  URL/sessions/SESSION/versions/VERSION/packs?first=&count=  {"packs": [PACK...]}
//   POST URL/sessions/SESSION/commits                               {"version"}
//        {"term", "base_version", "commit", "log_position", "added": PACK, "removed": [ID...]}
//   PACK {"id", "size", "flags", "blocks", "digest"}
//
// Every number is a string of decimal digits (an answer may have it as a number too), since many readers of
// JSON lose the last bits of a large one; a digest is hexadecimal. A refusal is a 409 with
// {"error": "stale_term"} or {"error": "stale_version"}: no other answer is taken for one, so that nothing
// between here and the engine makes an instance give its session up.

static int text_read(void *context, uint64_t offset, void *buffer, size_t size) {
    memcpy(buffer, (const char *)context + offset, size);
    return 0;
}

// What a refusal with `text` for a body is.
static int refusal(CloudfsHttpStore *store, int status, const char *text) {
    char said[64] = "";
    (void)json_obj_string(text, "error", said, sizeof(said));
    snprintf(store->why, sizeof(store->why), "the metadata proxy %s answered %d%s%s", fetch_session_host(store->metadata), status,
             *said ? ": " : "", said);
    if (status == 409 && !strcmp(said, "stale_term")) return -LINUX_ESTALE;
    if (status == 409 && !strcmp(said, "stale_version")) return -LINUX_EEXIST;
    return status_error(status);
}

// An answer that cannot be what it should.
static int not_understood(CloudfsHttpStore *store) {
    snprintf(store->why, sizeof(store->why), "the metadata proxy %s gave an answer that is not understood",
             fetch_session_host(store->metadata));
    return -LINUX_EIO;
}

// Asks for `path` below the session's own, with `body` when it is a POST. 0 with the answer's text in
// `answer`, or a negative errno.
static int ask_metadata(CloudfsHttpStore *store, const char *session, const char *path, const char *body, Text *answer) {
    enum { HEADERS = CLOUDFS_TOKEN_MAX + 128 };
    const size_t base = path_size(store->metadata), room = base + strlen(session) + strlen(path) + 32;
    CloudfsCredentials *credentials;
    int error = read_credentials(store, &credentials);
    char *target = malloc(room), *headers = malloc(HEADERS);
    if (!error && (!target || !headers)) error = -LINUX_ENOMEM;
    if (error) goto done;
    const char *token = credentials->metadata_token;
    snprintf(target, room, "%.*s/sessions/%s/%s", (int)base, fetch_session_target(store->metadata), session, path);
    snprintf(headers, HEADERS, "Accept: application/json\r\n%s%s%s%s", body ? "Content-Type: application/json\r\n" : "",
             *token ? "Authorization: Bearer " : "", token, *token ? "\r\n" : "");
    const ByteSink sink = {text_write, answer};
    const FetchBody sent = {body ? strlen(body) : 0, (void *)(uintptr_t)body, text_read};
    const FetchRequest request = {.method = body ? "POST" : "GET", .target = target, .headers = headers,
                                  .body = body ? &sent : NULL, .answer = &sink, .refusal = &sink};
    const int status = fetch_session_request(store->metadata, &request, store->why, sizeof(store->why));
    memset(headers, 0, HEADERS);
    if (status < 0) error = -LINUX_EAGAIN;
    else if (status / 100 != 2) error = refusal(store, status, answer->data ? answer->data : "");
    else if (!answer->data) error = not_understood(store);
done:
    free(headers);
    free(target);
    forget_credentials(credentials);
    return error;
}

static int metadata_open(void *context, const char *session, CloudfsOpening *out) {
    CloudfsHttpStore *store = context;
    Text answer = {0};
    int error = ask_metadata(store, session, "open", "{}", &answer);
    if (!error && (json_obj_uint(answer.data, "term", &out->term) || json_obj_uint(answer.data, "version", &out->version) ||
                   json_obj_uint(answer.data, "committed_term", &out->committed_term) ||
                   json_obj_uint(answer.data, "log_position", &out->log_position) ||
                   json_obj_uint(answer.data, "pack_count", &out->pack_count) || !out->term || out->term > UINT32_MAX))
        error = not_understood(store);
    free(answer.data);
    return error;
}

static int read_digest(const char *text, unsigned char out[CLOUDFS_DIGEST_BYTES]) {
    if (strlen(text) != 2 * CLOUDFS_DIGEST_BYTES) return -1;
    for (size_t i = 0; i < CLOUDFS_DIGEST_BYTES; ++i) {
        unsigned byte = 0;
        for (size_t j = 2 * i; j < 2 * i + 2; ++j) {
            static const char digits[] = "0123456789abcdef";
            const char *digit = strchr(digits, text[j]);
            if (!digit) return -1;
            byte = byte << 4 | (unsigned)(digit - digits);
        }
        out[i] = (unsigned char)byte;
    }
    return 0;
}

static void write_hex(char *out, const unsigned char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) snprintf(out + 2 * i, 3, "%02x", bytes[i]);
}

static int read_pack(const char *at, CloudfsPackRef *out) {
    uint64_t flags, blocks;
    char digest[2 * CLOUDFS_DIGEST_BYTES + 2];
    if (json_obj_uint(at, "id", &out->id) || json_obj_uint(at, "size", &out->size) || json_obj_uint(at, "flags", &flags) ||
        json_obj_uint(at, "blocks", &blocks) || flags > UINT32_MAX || blocks > UINT32_MAX ||
        json_obj_string(at, "digest", digest, sizeof(digest)) || read_digest(digest, out->digest))
        return -1;
    out->flags = (uint32_t)flags;
    out->blocks = (uint32_t)blocks;
    return 0;
}

static int64_t metadata_manifest(void *context, const char *session, uint64_t version, uint64_t first, CloudfsPackRef *out,
                                 size_t capacity) {
    CloudfsHttpStore *store = context;
    char path[128];
    snprintf(path, sizeof(path), "versions/%" PRIu64 "/packs?first=%" PRIu64 "&count=%zu", version, first, capacity);
    Text answer = {0};
    int error = ask_metadata(store, session, path, NULL, &answer);
    const char *packs = error ? NULL : json_obj_find(answer.data, "packs");
    if (!error && (!packs || *packs != '[')) error = not_understood(store);
    size_t count = 0;
    for (const char *at = NULL; !error && (at = json_array_next(packs, at));)
        if (count == capacity || read_pack(at, &out[count++])) error = not_understood(store);
    free(answer.data);
    return error ? error : (int64_t)count;
}

static int metadata_commit(void *context, const char *session, const CloudfsCommit *commit, uint64_t *version) {
    enum { FIXED = 1024, REMOVED = 24 };
    CloudfsHttpStore *store = context;
    const size_t room = FIXED + commit->removed_count * REMOVED;
    char *body = malloc(room), digest[2 * CLOUDFS_DIGEST_BYTES + 1];
    if (!body) return -LINUX_ENOMEM;
    write_hex(digest, commit->added.digest, sizeof(commit->added.digest));
    size_t size = (size_t)snprintf(body, room,
                                   "{\"term\":\"%" PRIu64 "\",\"base_version\":\"%" PRIu64 "\",\"commit\":\"%" PRIu64
                                   "\",\"log_position\":\"%" PRIu64 "\",\"added\":{\"id\":\"%" PRIu64 "\",\"size\":\"%" PRIu64
                                   "\",\"flags\":\"%" PRIu32 "\",\"blocks\":\"%" PRIu32 "\",\"digest\":\"%s\"},\"removed\":[",
                                   commit->term, commit->base_version, commit->commit, commit->log_position, commit->added.id,
                                   commit->added.size, commit->added.flags, commit->added.blocks, digest);
    for (size_t i = 0; i < commit->removed_count; ++i)
        size += (size_t)snprintf(body + size, room - size, "%s\"%" PRIu64 "\"", i ? "," : "", commit->removed[i]);
    snprintf(body + size, room - size, "]}");
    Text answer = {0};
    int error = ask_metadata(store, session, "commits", body, &answer);
    if (!error && json_obj_uint(answer.data, "version", version)) error = not_understood(store);
    free(answer.data);
    free(body);
    return error;
}

CloudfsMetadata cloudfs_http_metadata(CloudfsHttpStore *store) {
    return (CloudfsMetadata){store, metadata_open, metadata_manifest, metadata_commit};
}

// ---- The object store: S3's PutObject, GetObject with a range, DeleteObject and ListObjects ------------
//
// Signed with AWS Signature Version 4, in the header, the body's SHA-256 with it. ListObjects is the first
// version's, which every server that calls itself S3's has.

typedef struct {
    const char *method;
    const char *name;  // of the object, after the store's prefix; NULL: the bucket
    const char *query; // canonical, or ""
    const char *range; // the line, or ""
    const CloudfsSource *source;
} Operation;

static void hmac(const void *key, size_t key_size, const void *text, size_t size, unsigned char out[SHA256_DIGEST_BYTES]) {
    unsigned char block[64] = {0}, pad[64], inner[SHA256_DIGEST_BYTES];
    if (key_size > sizeof(block)) sha256(key, key_size, block);
    else memcpy(block, key, key_size);
    Sha256 hash;
    for (size_t i = 0; i < sizeof(pad); ++i) pad[i] = block[i] ^ 0x36;
    sha256_init(&hash);
    sha256_update(&hash, pad, sizeof(pad));
    sha256_update(&hash, text, size);
    sha256_final(&hash, inner);
    for (size_t i = 0; i < sizeof(pad); ++i) pad[i] = block[i] ^ 0x5c;
    sha256_init(&hash);
    sha256_update(&hash, pad, sizeof(pad));
    sha256_update(&hash, inner, sizeof(inner));
    sha256_final(&hash, out);
}

static int hash_source(const CloudfsSource *source, char out[2 * SHA256_DIGEST_BYTES + 1]) {
    enum { PART = 64 << 10 };
    unsigned char digest[SHA256_DIGEST_BYTES], *part = malloc(PART);
    int error = part ? 0 : -LINUX_ENOMEM;
    Sha256 hash;
    sha256_init(&hash);
    for (uint64_t at = 0; !error && source && at < source->size; at += PART) {
        const size_t size = source->size - at < PART ? (size_t)(source->size - at) : PART;
        error = source->read(source->context, at, part, size);
        if (!error) sha256_update(&hash, part, size);
    }
    free(part);
    sha256_final(&hash, digest);
    write_hex(out, digest, sizeof(digest));
    return error;
}

// The header lines that sign the request for `path`, whose body has the digest `payload`.
static int sign(const CloudfsHttpStore *store, const CloudfsCredentials *credentials, const Operation *operation, const char *path,
                const char *payload, char *out, size_t capacity) {
    char host[300], stamp[20], day[12];
    const time_t now = time(NULL);
    struct tm utc;
    if (fetch_session_authority(store->objects, host, sizeof(host)) || !gmtime_r(&now, &utc) ||
        !strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc) || !strftime(day, sizeof(day), "%Y%m%d", &utc))
        return -LINUX_EINVAL;
    const char *token = credentials->session_token;
    const char *signed_headers = *token ? "host;x-amz-content-sha256;x-amz-date;x-amz-security-token" : "host;x-amz-content-sha256;x-amz-date";

    const size_t room = strlen(path) + strlen(operation->query) + CLOUDFS_TOKEN_MAX + 1024;
    char *canonical = malloc(room);
    if (!canonical) return -LINUX_ENOMEM;
    int size = snprintf(canonical, room, "%s\n%s\n%s\nhost:%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n%s%s%s\n%s\n%s", operation->method,
                        path, operation->query, host, payload, stamp, *token ? "x-amz-security-token:" : "", token, *token ? "\n" : "",
                        signed_headers, payload);
    unsigned char digest[SHA256_DIGEST_BYTES];
    char hex[2 * SHA256_DIGEST_BYTES + 1], scope[CLOUDFS_KEY_MAX + 48], text[sizeof(scope) + 128];
    sha256(canonical, (size_t)size, digest);
    memset(canonical, 0, room);
    free(canonical);
    write_hex(hex, digest, sizeof(digest));
    snprintf(scope, sizeof(scope), "%s/%s/s3/aws4_request", day, store->region);
    size = snprintf(text, sizeof(text), "AWS4-HMAC-SHA256\n%s\n%s\n%s", stamp, scope, hex);

    char first[CLOUDFS_KEY_MAX + 8];
    unsigned char key[SHA256_DIGEST_BYTES];
    const int first_size = snprintf(first, sizeof(first), "AWS4%s", credentials->secret_key);
    hmac(first, (size_t)first_size, day, strlen(day), key);
    hmac(key, sizeof(key), store->region, strlen(store->region), key);
    hmac(key, sizeof(key), "s3", 2, key);
    hmac(key, sizeof(key), "aws4_request", 12, key);
    hmac(key, sizeof(key), text, (size_t)size, digest);
    memset(first, 0, sizeof(first));
    memset(key, 0, sizeof(key));
    write_hex(hex, digest, sizeof(digest));
    size = snprintf(out, capacity,
                    "%sx-amz-content-sha256: %s\r\nx-amz-date: %s\r\n%s%s%s"
                    "Authorization: AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s\r\n",
                    operation->range, payload, stamp, *token ? "x-amz-security-token: " : "", token, *token ? "\r\n" : "",
                    credentials->access_key, scope, signed_headers, hex);
    return size < 0 || (size_t)size >= capacity ? -LINUX_EINVAL : 0;
}

// The text between <name> and </name> after `*at`, which goes past it: its size with where it begins in
// `out`, or -1.
static long xml_next(const char **at, const char *name, const char **out) {
    char open[32], close[32];
    snprintf(open, sizeof(open), "<%s>", name);
    snprintf(close, sizeof(close), "</%s>", name);
    const char *begin = strstr(*at, open), *end = begin ? strstr(begin, close) : NULL;
    if (!end) return -1;
    *out = begin + strlen(open);
    *at = end + strlen(close);
    return (long)(end - *out);
}

static int ask_objects(CloudfsHttpStore *store, const Operation *operation, const ByteSink *answer) {
    enum { HEADERS = CLOUDFS_TOKEN_MAX + 1024 };
    const size_t base = path_size(store->objects);
    const size_t room = base + strlen(store->prefix) + (operation->name ? strlen(operation->name) : 0) + strlen(operation->query) + 8;
    CloudfsCredentials *credentials;
    Text said = {0};
    char payload[2 * SHA256_DIGEST_BYTES + 1];
    int error = read_credentials(store, &credentials);
    char *target = malloc(room), *headers = malloc(HEADERS);
    if (!error && (!target || !headers)) error = -LINUX_ENOMEM;
    if (!error) error = hash_source(operation->source, payload);
    if (error) goto done;
    size_t size = (size_t)snprintf(target, room, "%.*s/%s%s%s", (int)base, fetch_session_target(store->objects),
                                   operation->name ? store->prefix : "", operation->name && *store->prefix ? "/" : "",
                                   operation->name ? operation->name : "");
    error = sign(store, credentials, operation, target, payload, headers, HEADERS);
    if (error) {
        snprintf(store->why, sizeof(store->why), "cannot sign a request");
        goto done;
    }
    if (*operation->query) snprintf(target + size, room - size, "?%s", operation->query);
    const CloudfsSource *source = operation->source;
    const FetchBody body = source ? (FetchBody){source->size, source->context, source->read} : (FetchBody){0};
    const ByteSink refusal = {text_write, &said};
    const FetchRequest request = {.method = operation->method, .target = target, .headers = headers, .body = source ? &body : NULL,
                                  .answer = answer, .refusal = &refusal};
    const int status = fetch_session_request(store->objects, &request, store->why, sizeof(store->why));
    memset(headers, 0, HEADERS);
    if (status < 0) error = -LINUX_EAGAIN;
    else if (status != (*operation->range ? 206 : 200) && status != 204) {
        const char *at = said.data ? said.data : "", *code = "";
        long length = xml_next(&at, "Code", &code);
        error = status / 100 == 2 ? -LINUX_EIO : status_error(status);
        snprintf(store->why, sizeof(store->why), "the object store %s answered %d%s%.*s", fetch_session_host(store->objects), status,
                 length > 0 ? ": " : "", length > 64 ? 64 : length > 0 ? (int)length : 0, code);
    }
done:
    free(said.data);
    free(headers);
    free(target);
    forget_credentials(credentials);
    return error;
}

static int objects_put(void *context, const char *name, const CloudfsSource *source) {
    return ask_objects(context, &(Operation){"PUT", name, "", "", source}, NULL);
}

typedef struct {
    unsigned char *out;
    size_t left;
} Range;

static int range_write(void *context, const void *data, size_t size) {
    Range *range = context;
    if (size > range->left) return -1;
    memcpy(range->out, data, size);
    range->out += size;
    range->left -= size;
    return 0;
}

static int objects_get(void *context, const char *name, uint64_t offset, void *buffer, size_t size) {
    CloudfsHttpStore *store = context;
    if (!size) return 0;
    char line[80];
    snprintf(line, sizeof(line), "Range: bytes=%" PRIu64 "-%" PRIu64 "\r\n", offset, offset + size - 1);
    Range range = {buffer, size};
    const int error = ask_objects(store, &(Operation){"GET", name, "", line, NULL}, &(ByteSink){range_write, &range});
    if (error || !range.left) return error;
    snprintf(store->why, sizeof(store->why), "the object store %s gave less of an object than it has", fetch_session_host(store->objects));
    return -LINUX_EIO;
}

static int objects_remove(void *context, const char *name) {
    const int error = ask_objects(context, &(Operation){"DELETE", name, "", "", NULL}, NULL);
    return error == -LINUX_ENOENT ? 0 : error;
}

// `text`, a plain name, as a query's value.
static size_t query_value(char *out, size_t room, const char *text, size_t size) {
    size_t at = 0;
    for (size_t i = 0; i < size && at + 4 < room; ++i) {
        if (text[i] == '/') at += (size_t)snprintf(out + at, room - at, "%%2F");
        else out[at++] = text[i];
    }
    out[at] = 0;
    return at;
}

static int objects_list(void *context, const char *prefix, int (*found)(void *argument, const char *name), void *argument) {
    CloudfsHttpStore *store = context;
    enum { NAME = 1024 };
    char marker[NAME] = "", *all = malloc(NAME), *query = malloc(8 * NAME);
    const size_t skip = *store->prefix ? strlen(store->prefix) + 1 : 0;
    int error = all && query ? 0 : -LINUX_ENOMEM;
    if (!error) snprintf(all, NAME, "%s%s%s", store->prefix, skip ? "/" : "", prefix);
    for (int more = 1; !error && more;) {
        size_t at = (size_t)snprintf(query, 8 * NAME, "marker=");
        at += query_value(query + at, 8 * NAME - at, marker, strlen(marker));
        at += (size_t)snprintf(query + at, 8 * NAME - at, "&prefix=");
        (void)query_value(query + at, 8 * NAME - at, all, strlen(all));
        Text answer = {0};
        error = ask_objects(store, &(Operation){"GET", NULL, query, "", NULL}, &(ByteSink){text_write, &answer});
        const char *begin = answer.data ? answer.data : "", *next = begin, *value;
        long size = xml_next(&next, "IsTruncated", &value);
        more = size == 4 && !memcmp(value, "true", 4);
        size_t seen = 0;
        while (!error && (size = xml_next(&begin, "Key", &value)) >= 0) {
            if ((size_t)size >= NAME) continue; // no name of cloudfs's
            memcpy(marker, value, (size_t)size);
            marker[size] = 0;
            ++seen;
            if ((size_t)size > skip && !strncmp(marker, all, strlen(all)) && cloudfs_plain_name(marker, 1)) error = found(argument, marker + skip);
        }
        if (!seen) more = 0;
        free(answer.data);
    }
    free(query);
    free(all);
    return error;
}

CloudfsObjects cloudfs_s3_objects(CloudfsHttpStore *store) {
    return (CloudfsObjects){store, objects_put, objects_get, objects_remove, objects_list};
}
