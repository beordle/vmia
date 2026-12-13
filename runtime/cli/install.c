// The default environment's files in the state directory (refactor/31-cli.md, section 2.1): made
// before `vmia shell` runs, the image fetched on first use or imported from a file. What it asks of
// the host is core/instance/launch.h's; the rules (where, which archive, its digest) are here.

#include "environment.h"
#include "oci.h"

#include "core/fetch/fetch.h"
#include "core/instance/launch.h"
#include "core/util/archive.h"
#include "core/util/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Whether the file `path` has the SHA-256 `expected` (hexadecimal). Says why not on stderr.
static int digest_matches(const char *path, const char *expected) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "vmia: cannot read %s\n", path);
        return 0;
    }
    Sha256 hash;
    sha256_init(&hash);
    unsigned char block[65536];
    size_t count;
    while ((count = fread(block, 1, sizeof(block), file))) sha256_update(&hash, block, count);
    int failed = ferror(file);
    fclose(file);
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256_final(&hash, digest);
    char text[2 * SHA256_DIGEST_BYTES + 1];
    for (int i = 0; i < SHA256_DIGEST_BYTES; ++i) snprintf(text + 2 * i, 3, "%02x", digest[i]);
    if (failed) fprintf(stderr, "vmia: cannot read %s\n", path);
    else if (strcmp(text, expected)) fprintf(stderr, "vmia: %s has SHA-256 %s, not %s\n", path, text, expected);
    return !failed && !strcmp(text, expected);
}

// The archive's bytes, from a file.
static long file_read(void *context, void *buffer, size_t capacity) {
    FILE *file = context;
    size_t got = fread(buffer, 1, capacity, file);
    return got || !ferror(file) ? (long)got : -1;
}

// The archive's entries, made in the tree.
static int tree_entry(void *tree, const TarEntry *entry) { return instance_tree_add(tree, entry); }
static int tree_data(void *tree, const void *data, size_t size) { return instance_tree_write(tree, data, size); }
static int tree_end(void *tree) { return instance_tree_end_file(tree); }

// Unpacks the archive `path` (tar, plain or compressed with zstd or gzip) as the image at
// `directory`, which appears whole or not at all.
static int unpack(const char *path, const char *directory) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "vmia: cannot open %s\n", path);
        return INSTANCE_FAILED;
    }
    InstanceTree *tree = instance_tree_begin(directory);
    if (!tree) {
        fclose(file);
        return INSTANCE_FAILED;
    }
    ByteSource source = {file_read, file};
    TarVisitor visitor = {tree_entry, tree_data, tree_end, tree};
    char message[512];
    int status = archive_read(&source, &visitor, message, sizeof(message));
    fclose(file);
    if (status) {
        // The host said why already when it was the one that failed.
        if (status < 0) fprintf(stderr, "vmia: cannot unpack %s: %s\n", path, message);
        instance_tree_abort(tree);
        return INSTANCE_FAILED;
    }
    return instance_tree_commit(tree);
}

enum { ARCHIVE_BYTES_MAX = 1u << 30 }; // an image's archive, at most

// An environment variable's value, or NULL when it is not set or empty.
static const char *setting(const char *upper, const char *lower) {
    const char *value = getenv(lower);
    if (!value || !*value) value = getenv(upper);
    return value && *value ? value : NULL;
}

typedef struct {
    InstanceFile *file;
    uint64_t next_update;
} Download;

static int file_write(void *context, const void *data, size_t size) {
    Download *download = context;
    return instance_file_write(download->file, data, size);
}

static void progress(void *context, uint64_t received, int64_t total) {
    Download *download = context;
    if (received < download->next_update && (total < 0 || received != (uint64_t)total)) return;
    // Roughly twenty updates for a known length, or one per 128 KiB otherwise.
    download->next_update = received + (total > 0 ? (uint64_t)total / 20 + 1 : 128 * 1024);
    unsigned long long kib = (received + 1023) / 1024;
    if (total > 0)
        fprintf(stderr, "\rvmia: downloading Alpine %3u%%  %llu / %llu KiB",
                (unsigned)(100 * received / (uint64_t)total), kib, ((unsigned long long)total + 1023) / 1024);
    else
        fprintf(stderr, "\rvmia: downloading Alpine %llu KiB", kib);
    fflush(stderr);
}

// Fetches `url` into the file `path`, which appears whole or not at all. The caller's network
// settings are the conventional variables (refactor/34-fetch.md, section 5): the proxy (HTTPS_PROXY,
// NO_PROXY, either case) and the trusted roots (SSL_CERT_FILE, SSL_CERT_DIR); else the host's own.
void environment_fetch_settings(FetchSettings *out, uint64_t max_bytes) {
    *out = (FetchSettings){
        .https_proxy = setting("HTTPS_PROXY", "https_proxy"),
        .no_proxy = setting("NO_PROXY", "no_proxy"),
        .roots_file = setting("SSL_CERT_FILE", "SSL_CERT_FILE"),
        .roots_directory = setting("SSL_CERT_DIR", "SSL_CERT_DIR"),
        .max_bytes = max_bytes,
    };
}

static int download(const char *url, const char *path, int alpine) {
    FetchSettings settings;
    environment_fetch_settings(&settings, ARCHIVE_BYTES_MAX);
    FetchHeaders headers = {.progress = alpine && instance_stderr_terminal() ? progress : NULL};
    for (unsigned attempt = 1;; ++attempt) {
        Download state = {.file = instance_file_begin(path)};
        if (!state.file) return INSTANCE_FAILED;
        ByteSink sink = {file_write, &state};
        FetchResponse response;
        char message[1024];
        int error = fetch_url_ex(&settings, url, &headers, &sink, &response, message, sizeof(message));
        if (error == 1) snprintf(message, sizeof(message), "HTTP 401 Unauthorized");
        if (state.next_update) fputc('\n', stderr);
        if (!error) return instance_file_commit(state.file);
        instance_file_abort(state.file);
        if (!alpine || !response.retryable || attempt >= 3) {
            fprintf(stderr, "vmia: cannot fetch %s: %s\nvmia: fetch the archive yourself and run vmia import FILE\n",
                    url, message);
            return INSTANCE_FAILED;
        }
        fprintf(stderr, "vmia: %s\nvmia: retrying in %u s (attempt %u/3)\n", message, attempt, attempt + 1);
        instance_delay_seconds(attempt);
    }
}

// Fetches the pinned archive of `platform`, checks it, and unpacks it as the image.
static int fetch_image(const DefaultEnvironment *environment, const char *platform) {
    const DefaultArchive *archive = default_environment_archive(platform);
    if (!archive) {
        fprintf(stderr, "vmia: there is no default environment for %s: import one with vmia import FILE\n", platform);
        return INSTANCE_FAILED;
    }
    char file[ENVIRONMENT_PATH_MAX];
    if (snprintf(file, sizeof(file), "%s/%s", environment->downloads, archive->name) >= (int)sizeof(file)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", environment->downloads);
        return INSTANCE_FAILED;
    }
    fprintf(stderr, "vmia: the default environment is not installed: fetching %s\n", archive->url);
    if (instance_make_directory(environment->downloads) || download(archive->url, file, 1)) return INSTANCE_FAILED;
    if (instance_stderr_terminal()) fputs("vmia: verifying SHA-256 and installing Alpine\n", stderr);
    int status = digest_matches(file, archive->sha256) ? unpack(file, environment->root) : INSTANCE_FAILED;
    remove(file);
    return status;
}

int environment_prepare(const DefaultEnvironment *environment, const char *platform) {
    if (instance_make_directory(environment->home) || instance_make_directory(environment->layer)) return INSTANCE_FAILED;
    if (instance_path_kind(environment->root) != INSTANCE_PATH_NONE) return 0;
    if (instance_make_directory(environment->image)) return INSTANCE_FAILED;
    return fetch_image(environment, platform);
}

static int valid_image_name(const char *name) {
    if (!name || !*name || name[0] == '.') return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || *p == '\\' || *p == ':' || (unsigned char)*p <= ' ') return 0;
    return 1;
}

static int is_pack_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    char magic[7] = {0};
    size_t got = fread(magic, 1, sizeof(magic), file);
    fclose(file);
    return got == sizeof(magic) && memcmp(magic, "ELFROOT", 7) == 0;
}

static int copy_pack(const char *src_path, const char *dst_path) {
    FILE *in = fopen(src_path, "rb");
    if (!in) {
        fprintf(stderr, "vmia: cannot open %s\n", src_path);
        return INSTANCE_FAILED;
    }
    InstanceFile *out = instance_file_begin(dst_path);
    if (!out) {
        fclose(in);
        return INSTANCE_FAILED;
    }
    unsigned char buf[65536];
    size_t n;
    int status = 0;
    while (!status && (n = fread(buf, 1, sizeof(buf), in)) > 0) status = instance_file_write(out, buf, n);
    if (!status && ferror(in)) {
        fprintf(stderr, "vmia: cannot read %s\n", src_path);
        status = INSTANCE_FAILED;
    }
    fclose(in);
    if (status) {
        instance_file_abort(out);
        return status;
    }
    return instance_file_commit(out);
}

static int install_archive_or_pack(const char *src_path, const char *image_dir, const char *root_path) {
    if (instance_make_directory(image_dir)) return INSTANCE_FAILED;
    return is_pack_file(src_path) ? copy_pack(src_path, root_path) : unpack(src_path, root_path);
}

int environment_import(const char *state_dir, const RunStrings *words) {
    if (words->count < 1 || words->count > 2) {
        fputs("vmia: import takes FILE [NAME]\n", stderr);
        return 2;
    }
    const char *name = words->count == 2 ? words->items[1] : "default";
    if (!valid_image_name(name)) {
        fprintf(stderr, "vmia: invalid image name '%s'\n", name);
        return 2;
    }
    char image_dir[ENVIRONMENT_PATH_MAX], root_path[ENVIRONMENT_PATH_MAX];
    if (snprintf(image_dir, sizeof(image_dir), "%s/images/%s", state_dir, name) >= (int)sizeof(image_dir) ||
        snprintf(root_path, sizeof(root_path), "%s/rootfs", image_dir) >= (int)sizeof(root_path)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
        return INSTANCE_FAILED;
    }
    if (instance_path_kind(root_path) != INSTANCE_PATH_NONE) {
        fprintf(stderr, "vmia: image '%s' is installed already (run vmia rm %s to replace it)\n", name, name);
        return INSTANCE_FAILED;
    }
    return install_archive_or_pack(words->items[0], image_dir, root_path);
}

typedef struct {
    const char *images_dir;
    char **items;
    size_t count, capacity;
} ImageList;

static void collect_image(const char *name, void *context) {
    ImageList *list = context;
    if (!valid_image_name(name)) return;
    char root_path[ENVIRONMENT_PATH_MAX];
    if (snprintf(root_path, sizeof(root_path), "%s/%s/rootfs", list->images_dir, name) >= (int)sizeof(root_path))
        return;
    InstancePathKind kind = instance_path_kind(root_path);
    if (kind == INSTANCE_PATH_NONE) return;
    const char *tag = kind == INSTANCE_PATH_FILE ? "pack" : "dir";
    size_t len = strlen(name) + strlen(tag) + 2;
    char *line = malloc(len);
    if (!line) return;
    snprintf(line, len, "%s\t%s", name, tag);
    if (list->count == list->capacity) {
        size_t next = list->capacity ? list->capacity * 2 : 16;
        char **grown = realloc(list->items, next * sizeof(*grown));
        if (!grown) {
            free(line);
            return;
        }
        list->items = grown;
        list->capacity = next;
    }
    list->items[list->count++] = line;
}

static int compare_lines(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int environment_images(const char *state_dir) {
    char images_dir[ENVIRONMENT_PATH_MAX];
    if (snprintf(images_dir, sizeof(images_dir), "%s/images", state_dir) >= (int)sizeof(images_dir)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
        return INSTANCE_FAILED;
    }
    ImageList list = {.images_dir = images_dir};
    int status = instance_list_dir(images_dir, collect_image, &list);
    if (!status && list.count) {
        qsort(list.items, list.count, sizeof(*list.items), compare_lines);
        for (size_t i = 0; i < list.count; ++i) puts(list.items[i]);
    }
    for (size_t i = 0; i < list.count; ++i) free(list.items[i]);
    free(list.items);
    return status;
}

int environment_rm(const char *state_dir, const RunStrings *names) {
    int status = 0;
    for (size_t i = 0; i < names->count; ++i) {
        const char *name = names->items[i];
        if (!valid_image_name(name)) {
            fprintf(stderr, "vmia: invalid image name '%s'\n", name);
            status = INSTANCE_FAILED;
            continue;
        }
        char image_dir[ENVIRONMENT_PATH_MAX];
        if (snprintf(image_dir, sizeof(image_dir), "%s/images/%s", state_dir, name) >= (int)sizeof(image_dir)) {
            fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
            status = INSTANCE_FAILED;
            continue;
        }
        if (instance_path_kind(image_dir) == INSTANCE_PATH_NONE) {
            fprintf(stderr, "vmia: image '%s' is not installed\n", name);
            status = INSTANCE_FAILED;
            continue;
        }
        if (instance_remove_tree(image_dir)) status = INSTANCE_FAILED;
    }
    return status;
}

int environment_pull(const DefaultEnvironment *environment, const char *state_dir, const char *platform,
                     const RunStrings *words) {
    if (words->count == 0 || (words->count == 1 && (!strcmp(words->items[0], "default") || !strcmp(words->items[0], "alpine")))) {
        const char *name = words->count == 1 ? words->items[0] : "default";
        char image_dir[ENVIRONMENT_PATH_MAX], root_path[ENVIRONMENT_PATH_MAX];
        if (snprintf(image_dir, sizeof(image_dir), "%s/images/%s", state_dir, name) >= (int)sizeof(image_dir) ||
            snprintf(root_path, sizeof(root_path), "%s/rootfs", image_dir) >= (int)sizeof(root_path)) {
            fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
            return INSTANCE_FAILED;
        }
        if (instance_path_kind(root_path) != INSTANCE_PATH_NONE) {
            fprintf(stderr, "vmia: image '%s' is installed already\n", name);
            return 0;
        }
        const DefaultArchive *archive = default_environment_archive(platform);
        if (!archive) {
            fprintf(stderr, "vmia: there is no built-in image for %s: use vmia import FILE %s\n", platform, name);
            return INSTANCE_FAILED;
        }
        char file[ENVIRONMENT_PATH_MAX];
        if (snprintf(file, sizeof(file), "%s/%s", environment->downloads, archive->name) >= (int)sizeof(file)) {
            fprintf(stderr, "vmia: %s: the path is too long\n", environment->downloads);
            return INSTANCE_FAILED;
        }
        fprintf(stderr, "vmia: pulling %s (%s)\n", name, archive->url);
        if (instance_make_directory(environment->downloads) || download(archive->url, file, 1)) return INSTANCE_FAILED;
        int status = digest_matches(file, archive->sha256) ? install_archive_or_pack(file, image_dir, root_path)
                                                           : INSTANCE_FAILED;
        remove(file);
        return status;
    }
    // OCI image reference: `vmia pull alpine:3.21 [NAME] [--mirror HOST] [--arch arm64|amd64] [--token TOK]`
    if (words->count >= 1 && oci_looks_like_ref(words->items[0])) {
        const char *ref = words->items[0], *name = NULL, *mirror = NULL, *token = NULL;
        const char *arch = (platform && strstr(platform, "arm64")) ? "arm64" : "amd64";
        int strip = 1;
        for (size_t i = 1; i < words->count; ++i) {
            const char *w = words->items[i];
            if (!strcmp(w, "--mirror") && i + 1 < words->count) mirror = words->items[++i];
            else if (!strcmp(w, "--arch") && i + 1 < words->count) arch = words->items[++i];
            else if (!strcmp(w, "--token") && i + 1 < words->count) token = words->items[++i];
            else if (!strcmp(w, "--no-strip")) strip = 0;
            else if (w[0] == '-') {
                fprintf(stderr, "vmia: pull: unknown option '%s'\n", w);
                return 2;
            } else if (!name) {
                name = w;
            } else {
                fprintf(stderr, "vmia: pull: unexpected argument '%s'\n", w);
                return 2;
            }
        }
        char derived[128];
        if (!name) {
            oci_default_image_name(ref, derived, sizeof(derived));
            name = derived;
        }
        if (!valid_image_name(name)) {
            fprintf(stderr, "vmia: invalid image name '%s'\n", name);
            return 2;
        }
        char image_dir[ENVIRONMENT_PATH_MAX], root_path[ENVIRONMENT_PATH_MAX];
        if (snprintf(image_dir, sizeof(image_dir), "%s/images/%s", state_dir, name) >= (int)sizeof(image_dir) ||
            snprintf(root_path, sizeof(root_path), "%s/rootfs", image_dir) >= (int)sizeof(root_path)) {
            fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
            return INSTANCE_FAILED;
        }
        if (instance_path_kind(root_path) != INSTANCE_PATH_NONE) {
            fprintf(stderr, "vmia: image '%s' is installed already (run vmia rm %s to replace it)\n", name, name);
            return INSTANCE_FAILED;
        }
        if (instance_make_directory(image_dir)) return INSTANCE_FAILED;
        char chosen[32] = {0};
        int rc = oci_pull_to_pack(state_dir, ref, arch, mirror, token, strip, root_path, chosen, sizeof(chosen));
        if (rc) {
            instance_remove_tree(image_dir);
            return rc;
        }
        fprintf(stderr, "vmia: installed OCI image '%s' (linux/%s pack)\n", name, chosen);
        return 0;
    }
    if (words->count != 2 || (strncmp(words->items[0], "https://", 8) && strncmp(words->items[0], "http://", 7))) {
        fputs("vmia: pull takes [default|alpine], OCI_REF [NAME] [--mirror HOST], or https://URL NAME\n", stderr);
        return 2;
    }
    const char *url = words->items[0], *name = words->items[1];
    if (!valid_image_name(name)) {
        fprintf(stderr, "vmia: invalid image name '%s'\n", name);
        return 2;
    }
    char image_dir[ENVIRONMENT_PATH_MAX], root_path[ENVIRONMENT_PATH_MAX], file[ENVIRONMENT_PATH_MAX];
    if (snprintf(image_dir, sizeof(image_dir), "%s/images/%s", state_dir, name) >= (int)sizeof(image_dir) ||
        snprintf(root_path, sizeof(root_path), "%s/rootfs", image_dir) >= (int)sizeof(root_path) ||
        snprintf(file, sizeof(file), "%s/%s.download", environment->downloads, name) >= (int)sizeof(file)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
        return INSTANCE_FAILED;
    }
    if (instance_path_kind(root_path) != INSTANCE_PATH_NONE) {
        fprintf(stderr, "vmia: image '%s' is installed already (run vmia rm %s to replace it)\n", name, name);
        return INSTANCE_FAILED;
    }
    if (instance_make_directory(environment->downloads) || download(url, file, 0)) return INSTANCE_FAILED;
    int status = install_archive_or_pack(file, image_dir, root_path);
    remove(file);
    return status;
}

int environment_resolve_image(const char *state_dir, const char *name, char *root_out, size_t cap) {
    if (!valid_image_name(name)) {
        fprintf(stderr, "vmia: invalid image name '%s'\n", name);
        return INSTANCE_FAILED;
    }
    if (snprintf(root_out, cap, "%s/images/%s/rootfs", state_dir, name) >= (int)cap) {
        fprintf(stderr, "vmia: %s: the path is too long\n", state_dir);
        return INSTANCE_FAILED;
    }
    if (instance_path_kind(root_out) == INSTANCE_PATH_NONE) {
        fprintf(stderr, "vmia: image '%s' is not installed (run vmia images or vmia import FILE %s)\n", name, name);
        return INSTANCE_FAILED;
    }
    return 0;
}
