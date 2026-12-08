// The default environment's files in the state directory (refactor/31-cli.md, section 2.1): made
// before `vmia shell` runs, the image fetched on first use or imported from a file. What it asks of
// the host is core/instance/launch.h's; the rules (where, which archive, its digest) are here.

#include "environment.h"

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

static int file_write(void *file, const void *data, size_t size) { return instance_file_write(file, data, size); }

// Fetches `url` into the file `path`, which appears whole or not at all. The caller's network
// settings are the conventional variables (refactor/34-fetch.md, section 5): the proxy (HTTPS_PROXY,
// NO_PROXY, either case) and the trusted roots (SSL_CERT_FILE, SSL_CERT_DIR); else the host's own.
static int download(const char *url, const char *path) {
    InstanceFile *file = instance_file_begin(path);
    if (!file) return INSTANCE_FAILED;
    FetchSettings settings = {
        .https_proxy = setting("HTTPS_PROXY", "https_proxy"),
        .no_proxy = setting("NO_PROXY", "no_proxy"),
        .roots_file = setting("SSL_CERT_FILE", "SSL_CERT_FILE"),
        .roots_directory = setting("SSL_CERT_DIR", "SSL_CERT_DIR"),
        .max_bytes = ARCHIVE_BYTES_MAX,
    };
    ByteSink sink = {file_write, file};
    char message[1024];
    if (fetch_url(&settings, url, &sink, message, sizeof(message))) {
        fprintf(stderr, "vmia: cannot fetch %s: %s\nvmia: fetch the archive yourself and run vmia import FILE\n", url, message);
        instance_file_abort(file);
        return INSTANCE_FAILED;
    }
    return instance_file_commit(file);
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
    if (instance_make_directory(environment->downloads) || download(archive->url, file)) return INSTANCE_FAILED;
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

int environment_import(const DefaultEnvironment *environment, const RunStrings *words) {
    if (words->count < 1 || words->count > 2 || (words->count == 2 && strcmp(words->items[1], "default"))) {
        fputs("vmia: import takes an archive of a root file system, and the image's name, which can only be default yet\n",
              stderr);
        return 2;
    }
    if (instance_path_kind(environment->root) != INSTANCE_PATH_NONE) {
        fprintf(stderr, "vmia: the default environment is installed already: remove %s to replace it\n",
                environment->root);
        return INSTANCE_FAILED;
    }
    if (instance_make_directory(environment->image)) return INSTANCE_FAILED;
    return unpack(words->items[0], environment->root);
}
