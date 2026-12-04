#define _GNU_SOURCE
#include "checkpoint_s3.h"

#ifdef VMIA_S3
#include <curl/curl.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>

enum { S3_ETAG_MAX = 256, S3_URL_MAX = 4096 };

typedef struct {
    _Atomic uint64_t metadata_requests, metadata_bytes, page_requests, page_bytes;
} S3Stats;

typedef struct {
    long status;
    size_t used, size;
    unsigned char *body;
    char etag[S3_ETAG_MAX], content_range[96];
    char expected_range[96];
} Transfer;

static struct {
    CURL *connection;
    struct curl_slist *headers;
    S3Stats *stats;
    uint64_t size;
    char url[S3_URL_MAX], etag[S3_ETAG_MAX], signature[96];
    const char *access_key, *secret_key;
} object;

static int setup_stats(void) {
    const char *value = getenv("VMIA_S3_STATS_FD");
    if (!value) return 0;
    char *end;
    long fd = strtol(value, &end, 10);
    struct stat file;
    if (fd < 3 || fd > INT_MAX || *end || fstat((int)fd, &file) ||
        !S_ISREG(file.st_mode) || file.st_size < (off_t)sizeof(S3Stats)) return -EINVAL;
    void *mapping = mmap(NULL, sizeof(S3Stats), PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
    if (mapping == MAP_FAILED) return -errno;
    object.stats = mapping;
    *object.stats = (S3Stats){0};
    return 0;
}

static bool word_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int setup_url(const char *endpoint, const char *name) {
    if (!endpoint) return -EINVAL;
    const char *host = !strncmp(endpoint, "http://", 7) ? endpoint + 7 :
                       !strncmp(endpoint, "https://", 8) ? endpoint + 8 : NULL;
    if (!host || !*host || *host == '/' || strpbrk(host, "@?#\\ \r\n\t")) return -EINVAL;
    const char *tail = strchr(host, '/');
    if (tail && tail[1]) return -EINVAL;
    const char *key = strchr(name, '/');
    if (!key || key == name || !key[1]) return -EINVAL;
    for (const char *p = name; p < key; ++p)
        if (!word_char(*p) && *p != '-' && *p != '.') return -EINVAL;
    // libcurl normalizes dot segments before SigV4. Reject ambiguous keys.
    for (const char *part = key + 1; ; ) {
        size_t length = strcspn(part, "/");
        if ((length == 1 && part[0] == '.') || (length == 2 && part[0] == '.' && part[1] == '.'))
            return -EINVAL;
        if (!part[length]) break;
        part += length + 1;
    }
    // A path-style endpoint keeps local MinIO and DNS-independent development usable.
    size_t endpoint_length = tail ? (size_t)(tail - endpoint) : strlen(endpoint);
    int prefix = snprintf(object.url, sizeof(object.url), "%.*s/%.*s", (int)endpoint_length,
                          endpoint, (int)(key - name), name);
    if (prefix < 0 || (size_t)prefix >= sizeof(object.url)) return -ENAMETOOLONG;
    size_t used = (size_t)prefix;
    for (const unsigned char *p = (const unsigned char *)key; *p; ++p) {
        if (used + 3 >= sizeof(object.url)) return -ENAMETOOLONG;
        if (word_char(*p) || strchr("/-._~", *p)) object.url[used++] = (char)*p;
        else {
            static const char hex[] = "0123456789ABCDEF";
            object.url[used++] = '%';
            object.url[used++] = hex[*p >> 4];
            object.url[used++] = hex[*p & 15];
        }
    }
    object.url[used] = 0;
    return 0;
}

static size_t receive_header(char *data, size_t width, size_t count, void *opaque) {
    Transfer *t = opaque;
    size_t size = width * count;
    if (size >= 5 && !memcmp(data, "HTTP/", 5)) {
        const char *space = memchr(data, ' ', size);
        if (!space || data + size - space < 4 || !isdigit((unsigned char)space[1]) ||
            !isdigit((unsigned char)space[2]) || !isdigit((unsigned char)space[3])) return 0;
        t->status = 100 * (space[1] - '0') + 10 * (space[2] - '0') + space[3] - '0';
        t->etag[0] = t->content_range[0] = 0;
        return size;
    }
    char *out;
    size_t capacity, name;
    if (size >= 5 && !strncasecmp(data, "ETag:", 5)) {
        out = t->etag; capacity = sizeof(t->etag); name = 5;
    } else if (size >= 14 && !strncasecmp(data, "Content-Range:", 14)) {
        out = t->content_range; capacity = sizeof(t->content_range); name = 14;
    } else return size;
    const char *first = data + name, *last = data + size;
    while (first < last && (*first == ' ' || *first == '\t')) ++first;
    while (last > first && isspace((unsigned char)last[-1])) --last;
    if (first == last || (size_t)(last - first) >= capacity) return 0;
    for (const char *p = first; p < last; ++p)
        if ((unsigned char)*p < 32 || (unsigned char)*p == 127) return 0;
    memcpy(out, first, (size_t)(last - first));
    out[last - first] = 0;
    return size;
}

static size_t receive_data(char *data, size_t width, size_t count, void *opaque) {
    Transfer *t = opaque;
    size_t size = width * count;
    if (t->status != 206 || strcmp(t->etag, object.etag) ||
        strcmp(t->content_range, t->expected_range) || size > t->size - t->used) return 0;
    memcpy(t->body + t->used, data, size);
    t->used += size;
    return size;
}

static int add_header(const char *header, const char *value) {
    if (strpbrk(value, "\r\n")) return -EINVAL;
    char *line;
    if (asprintf(&line, "%s: %s", header, value) < 0) return -ENOMEM;
    struct curl_slist *next = curl_slist_append(object.headers, line);
    free(line);
    if (!next) return -ENOMEM;
    object.headers = next;
    return 0;
}

static int connect_s3(void) {
    if (object.connection) return 0;
    CURL *c = curl_easy_init();
    if (!c) return -ENOMEM;
    if (curl_easy_setopt(c, CURLOPT_URL, object.url) ||
        curl_easy_setopt(c, CURLOPT_PROXY, "") ||
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L) ||
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 1500L) ||
        curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 5000L) ||
        curl_easy_setopt(c, CURLOPT_HTTP_CONTENT_DECODING, 0L) ||
        curl_easy_setopt(c, CURLOPT_AWS_SIGV4, object.signature) ||
        curl_easy_setopt(c, CURLOPT_USERNAME, object.access_key) ||
        curl_easy_setopt(c, CURLOPT_PASSWORD, object.secret_key) ||
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, receive_header) ||
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive_data)) {
        curl_easy_cleanup(c);
        return -EIO;
    }
    object.connection = c;
    return 0;
}

static int perform(Transfer *transfer, const char *range) {
    int error = connect_s3();
    if (error) return error;
    CURL *c = object.connection;
    char failure[CURL_ERROR_SIZE] = {0};
    if (curl_easy_setopt(c, CURLOPT_ERRORBUFFER, failure) ||
        curl_easy_setopt(c, CURLOPT_HEADERDATA, transfer) ||
        curl_easy_setopt(c, CURLOPT_WRITEDATA, transfer) ||
        curl_easy_setopt(c, CURLOPT_NOBODY, range ? 0L : 1L) ||
        curl_easy_setopt(c, CURLOPT_HTTPGET, range ? 1L : 0L) ||
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, object.headers) ||
        curl_easy_setopt(c, CURLOPT_RANGE, range)) return -EIO;
    CURLcode result = curl_easy_perform(c);
    (void)curl_easy_setopt(c, CURLOPT_ERRORBUFFER, NULL);
    if (transfer->status == 412) return -ESTALE;
    if (transfer->status == 403) return -EACCES;
    if (transfer->status == 404) return -ENOENT;
    if (result == CURLE_OPERATION_TIMEDOUT) return -ETIMEDOUT;
    if (result != CURLE_OK && !transfer->status)
        fprintf(stderr, "vmia: S3 %s transport: %s\n", range ? "Range" : "HEAD",
                failure[0] ? failure : curl_easy_strerror(result));
    if (transfer->status != (range ? 206 : 200)) return transfer->status ? -EPROTO : -EIO;
    if (result != CURLE_OK && result != CURLE_WRITE_ERROR) return -EIO;
    if (range && (strcmp(transfer->etag, object.etag) ||
                  strcmp(transfer->content_range, transfer->expected_range) ||
                  transfer->used != transfer->size)) return -EPROTO;
    return result == CURLE_OK ? 0 : -EIO;
}

int linux_s3_open(const char *name, uint64_t *size) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return -EIO;
    int error = setup_url(getenv("VMIA_S3_ENDPOINT"), name);
    if (error) return error;
    object.access_key = getenv("AWS_ACCESS_KEY_ID");
    object.secret_key = getenv("AWS_SECRET_ACCESS_KEY");
    if (!object.access_key || !*object.access_key || !object.secret_key || !*object.secret_key) return -EACCES;
    const char *region = getenv("AWS_REGION");
    if (!region || !*region) region = getenv("AWS_DEFAULT_REGION");
    if (!region || !*region) region = "us-east-1";
    for (const char *p = region; *p; ++p)
        if (!word_char(*p) && *p != '-') return -EINVAL;
    int length = snprintf(object.signature, sizeof(object.signature), "aws:amz:%s:s3", region);
    if (length < 0 || (size_t)length >= sizeof(object.signature)) return -EINVAL;
    const char *token = getenv("AWS_SESSION_TOKEN");
    if (token && *token && (error = add_header("x-amz-security-token", token))) return error;
    if ((error = setup_stats())) return error;

    Transfer head = {0};
    if ((error = perform(&head, NULL))) return error;
    curl_off_t bytes;
    if (curl_easy_getinfo(object.connection, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &bytes) || bytes <= 0)
        return -EPROTO;
    size_t etag_length = strlen(head.etag);
    if (etag_length < 3 || head.etag[0] != '"' || head.etag[etag_length - 1] != '"') return -EPROTO;
    memcpy(object.etag, head.etag, etag_length + 1);
    if ((error = add_header("If-Match", object.etag))) return error;
    *size = object.size = (uint64_t)bytes;
    return 0;
}

int linux_s3_read(void *buffer, size_t size, uint64_t offset, bool page) {
    if (offset > object.size || size > object.size - offset) return -EINVAL;
    if (!size) return 0;
    char range[64];
    Transfer get = {.body = buffer, .size = size};
    uint64_t end = offset + size - 1;
    snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, offset, end);
    snprintf(get.expected_range, sizeof(get.expected_range), "bytes %s/%" PRIu64, range, object.size);
    int error = perform(&get, range);
    if (!error && object.stats) {
        atomic_fetch_add_explicit(page ? &object.stats->page_requests : &object.stats->metadata_requests,
                                  1, memory_order_relaxed);
        atomic_fetch_add_explicit(page ? &object.stats->page_bytes : &object.stats->metadata_bytes,
                                  size, memory_order_relaxed);
    }
    return error;
}

void linux_s3_disconnect(void) {
    if (object.connection) curl_easy_cleanup(object.connection);
    object.connection = NULL;
}
#endif
