// cloudfs's stores at servers, as STORE/remote names them (cloudfs_servers.h).

#include "host/posix/cloudfs_servers.h"

#include "core/fs/cloudfs/http_store.h"
#include "core/linux_errno.h"
#include "core/util/sha256.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { VALUE_MAX = 4096 };

struct CloudfsServers {
    char session[CLOUDFS_SESSION_MAX], prefix[256], region[64];
    char metadata_url[VALUE_MAX], objects_url[VALUE_MAX];
    char credentials[PATH_MAX], roots[PATH_MAX], proxy[VALUE_MAX];
    FetchClient *client;
    CloudfsHttpStore store;
    CloudfsMetadata metadata;
    CloudfsObjects objects;
    void (*away)(void *context, int error); // cloudfs_servers_persist's, or NULL
    void *away_context;
};

// ---- Files of words and values

typedef struct {
    const char *word;
    char *value; // the caller's, "" at first
    size_t capacity;
} Setting;

static void wipe(void *data, size_t size) {
    volatile unsigned char *bytes = data;
    while (size--) bytes[size] = 0;
}

// Reads the lines of `path` into `settings`. 0, a negative Linux errno when it cannot be read, or -LINUX_EINVAL
// with the bad line in `message`.
static int read_settings(const char *path, const Setting *settings, size_t count, char *message, size_t capacity) {
    FILE *file = fopen(path, "re");
    if (!file) return -(int)linux_errno_from_posix(errno);
    char line[VALUE_MAX + 64];
    int error = setvbuf(file, NULL, _IONBF, 0) ? -LINUX_EIO : 0; // no copy but this one
    for (int number = 1; !error && fgets(line, sizeof(line), file); ++number) {
        const int whole = strchr(line, '\n') || feof(file);
        const char *word = line + strspn(line, " \t\r\n");
        size_t word_size = strcspn(word, " \t\r\n");
        if (whole && (!word_size || *word == '#')) continue;
        const char *value = word + word_size + strspn(word + word_size, " \t\r\n");
        const size_t value_size = strcspn(value, " \t\r\n");
        size_t i = 0;
        while (i < count && (strlen(settings[i].word) != word_size || memcmp(settings[i].word, word, word_size))) ++i;
        if (!whole || i == count || !value_size || value_size >= settings[i].capacity ||
            value[value_size + strspn(value + value_size, " \t\r\n")]) {
            snprintf(message, capacity, "%s: line %d is not a setting", path, number);
            error = -LINUX_EINVAL;
        } else {
            memcpy(settings[i].value, value, value_size);
            settings[i].value[value_size] = 0;
        }
    }
    if (!error && ferror(file)) error = -LINUX_EIO;
    (void)fclose(file);
    wipe(line, sizeof(line));
    return error;
}

#define SETTING(word, value) {word, value, sizeof(value)}

static int read_credentials(void *context, CloudfsCredentials *out) {
    struct CloudfsServers *servers = context;
    const Setting settings[] = {
        SETTING("access-key", out->access_key),
        SETTING("secret-key", out->secret_key),
        SETTING("session-token", out->session_token),
        SETTING("metadata-token", out->metadata_token),
    };
    char message[1];
    return read_settings(servers->credentials, settings, sizeof(settings) / sizeof(settings[0]), message, sizeof(message));
}

// ---- One request at a time

static pthread_mutex_t requests = PTHREAD_MUTEX_INITIALIZER;

// Whether what came to `error` is worth trying once more, a moment later, before the caller hears of it.
static int once_more(CloudfsServers *servers, int error, unsigned *tries) {
    enum { TRIES = 5, FIRST_MS = 100, LAST_MS = 10000 };
    const int passing = error == -LINUX_EAGAIN;
    if (passing) ++*tries;
    if (servers->away && (!passing || *tries >= TRIES)) servers->away(servers->away_context, passing ? error : 0);
    if (!passing || (!servers->away && *tries == TRIES)) return 0;
    const long wait = *tries < 7 ? ((long)FIRST_MS << *tries) / 2 : LAST_MS / 2;
    usleep((useconds_t)((wait + rand() % wait) * 1000)); // not every instance at once
    return 1;
}

static int metadata_open(void *context, const char *session, CloudfsOpening *out) {
    struct CloudfsServers *servers = context;
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        error = servers->metadata.open(servers->metadata.context, session, out);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    return error;
}

static int64_t metadata_manifest(void *context, const char *session, uint64_t version, uint64_t first, CloudfsPackRef *out,
                                 size_t capacity) {
    struct CloudfsServers *servers = context;
    int64_t count;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        count = servers->metadata.manifest(servers->metadata.context, session, version, first, out, capacity);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, (int)count, &tries));
    return count;
}

static int metadata_commit(void *context, const char *session, const CloudfsCommit *commit, uint64_t *version) {
    struct CloudfsServers *servers = context;
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        error = servers->metadata.commit(servers->metadata.context, session, commit, version);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    return error;
}

static int objects_put(void *context, const char *name, const CloudfsSource *source) {
    struct CloudfsServers *servers = context;
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        error = servers->objects.put(servers->objects.context, name, source);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    return error;
}

static int objects_get(void *context, const char *name, uint64_t offset, void *buffer, size_t size) {
    struct CloudfsServers *servers = context;
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        error = servers->objects.get(servers->objects.context, name, offset, buffer, size);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    return error;
}

static int objects_remove(void *context, const char *name) {
    struct CloudfsServers *servers = context;
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        error = servers->objects.remove(servers->objects.context, name);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    return error;
}

// Names, each with its NUL.
typedef struct {
    char *names;
    size_t size, capacity;
} Names;

static int keep_name(void *argument, const char *name) {
    Names *names = argument;
    const size_t size = strlen(name) + 1;
    if (names->size + size > names->capacity) {
        const size_t capacity = (names->size + size) * 2;
        char *grown = realloc(names->names, capacity);
        if (!grown) return -LINUX_ENOMEM;
        names->names = grown;
        names->capacity = capacity;
    }
    memcpy(names->names + names->size, name, size);
    names->size += size;
    return 0;
}

// `found` makes requests of its own: it is called once the listing's are done.
static int objects_list(void *context, const char *prefix, int (*found)(void *argument, const char *name), void *argument) {
    struct CloudfsServers *servers = context;
    Names names = {0};
    int error;
    unsigned tries = 0;
    do {
        pthread_mutex_lock(&requests);
        names.size = 0;
        error = servers->objects.list(servers->objects.context, prefix, keep_name, &names);
        pthread_mutex_unlock(&requests);
    } while (once_more(servers, error, &tries));
    for (size_t at = 0; !error && at < names.size; at += strlen(names.names + at) + 1) error = found(argument, names.names + at);
    free(names.names);
    return error;
}

CloudfsMetadata cloudfs_servers_metadata(CloudfsServers *servers) {
    return (CloudfsMetadata){servers, metadata_open, metadata_manifest, metadata_commit};
}

CloudfsObjects cloudfs_servers_objects(CloudfsServers *servers) {
    return (CloudfsObjects){servers, objects_put, objects_get, objects_remove, objects_list};
}

// ---- Opening

static int configured(CloudfsServers *servers, const char *path, const char *store, char *message, size_t capacity) {
    char credentials[PATH_MAX] = "credentials";
    const Setting settings[] = {
        SETTING("session", servers->session),
        SETTING("metadata", servers->metadata_url),
        SETTING("objects", servers->objects_url),
        SETTING("prefix", servers->prefix),
        SETTING("region", servers->region),
        SETTING("credentials", credentials),
        SETTING("proxy", servers->proxy),
        SETTING("roots", servers->roots),
    };
    strcpy(servers->region, "us-east-1");
    int error = read_settings(path, settings, sizeof(settings) / sizeof(settings[0]), message, capacity);
    if (error) return error;
    const char *wrong = !*servers->session || !cloudfs_plain_name(servers->session, 0) ? "session"
                        : !*servers->metadata_url                                      ? "metadata"
                        : !*servers->objects_url                                       ? "objects"
                        : !cloudfs_plain_name(servers->prefix, 1) || servers->prefix[0] == '/' ||
                                (*servers->prefix && servers->prefix[strlen(servers->prefix) - 1] == '/')
                            ? "prefix"
                        : !cloudfs_plain_name(servers->region, 0) ? "region"
                                                                  : NULL;
    if (!wrong && snprintf(servers->credentials, sizeof(servers->credentials), "%s%s%s", *credentials == '/' ? "" : store,
                           *credentials == '/' ? "" : "/", credentials) >= (int)sizeof(servers->credentials))
        wrong = "credentials";
    if (!wrong) return 0;
    snprintf(message, capacity, "%s: %s is missing, or not one that can be", path, wrong);
    return -LINUX_EINVAL;
}

void cloudfs_servers_close(CloudfsServers *servers) {
    if (!servers) return;
    cloudfs_http_store_close(&servers->store);
    fetch_client_free(servers->client);
    free(servers);
}

int cloudfs_servers_open(CloudfsServers **out, const char *store, char *message, size_t capacity) {
    char path[PATH_MAX + 16];
    *out = NULL;
    *message = 0;
    CloudfsServers *servers = calloc(1, sizeof(*servers));
    if (!servers) return -LINUX_ENOMEM;
    snprintf(path, sizeof(path), "%s/remote", store);
    int error = configured(servers, path, store, message, capacity);
    if (error) {
        free(servers);
        return error == -LINUX_ENOENT ? 0 : error;
    }
    const FetchSettings settings = {.https_proxy = *servers->proxy ? servers->proxy : NULL,
                                    .roots_file = *servers->roots ? servers->roots : NULL};
    servers->client = fetch_client_new(&settings);
    servers->store = (CloudfsHttpStore){.credentials = read_credentials, .context = servers, .region = servers->region,
                                        .prefix = servers->prefix};
    if (!servers->client || cloudfs_http_store_open(&servers->store, servers->client, servers->metadata_url, servers->objects_url)) {
        snprintf(message, capacity, "%s: %s", path, servers->client ? servers->store.why : "out of memory");
        cloudfs_servers_close(servers);
        return -LINUX_EINVAL;
    }
    servers->metadata = cloudfs_http_metadata(&servers->store);
    servers->objects = cloudfs_s3_objects(&servers->store);
    *out = servers;
    return 0;
}

const char *cloudfs_servers_session(const CloudfsServers *servers) { return servers->session; }

void cloudfs_servers_identity(const CloudfsServers *servers, unsigned char out[CLOUDFS_DIGEST_BYTES]) {
    // Each with its NUL. Not where its objects are: the engine says what those are.
    Sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, servers->metadata_url, strlen(servers->metadata_url) + 1);
    sha256_update(&hash, servers->session, strlen(servers->session) + 1);
    sha256_final(&hash, out);
}

const char *cloudfs_servers_why(const CloudfsServers *servers) { return servers->store.why; }

void cloudfs_servers_persist(CloudfsServers *servers, void (*away)(void *context, int error), void *context) {
    servers->away = away;
    servers->away_context = context;
}

void cloudfs_servers_rest(CloudfsServers *servers) {
    pthread_mutex_lock(&requests);
    cloudfs_http_store_rest(&servers->store);
    fetch_client_rest(servers->client);
    pthread_mutex_unlock(&requests);
}
